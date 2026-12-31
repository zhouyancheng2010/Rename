package httpapi

import (
	"crypto/sha256"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/pem"
	"errors"
	"fmt"
	"net"
	"net/http"
	"net/url"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// Agent mTLS (ENT-008): agent API calls can be bound to a client certificate.
// Two transport modes are supported:
//
//  1. Go TLS listener (RH_TLS_CERT/RH_TLS_KEY + RH_TLS_CLIENT_CA): the client
//     certificate is verified during the handshake and exposed as
//     r.TLS.PeerCertificates.
//  2. Reverse-proxy header (RH_AGENT_MTLS_PROXY_HEADER, e.g. X-SSL-Client-Cert):
//     a trusted proxy terminates TLS and forwards the client certificate; the
//     server re-verifies it against RH_AGENT_MTLS_CA_FILE and only trusts the
//     header from RH_AGENT_MTLS_TRUSTED_PROXIES peers.
//
// The SHA-256 fingerprint of the verified certificate is bound to the agent at
// registration (or pre-bound by an administrator). Subject and SANs are stored
// for display and audit. Revoking the agent invalidates the binding; the same
// certificate can then be registered to a new agent.

// Stable agent mTLS error codes.
const (
	agentMTLSCodeRequired       = "agent_mtls_required"
	agentMTLSCodeMismatch       = "agent_mtls_mismatch"
	agentMTLSCodeInvalid        = "agent_mtls_invalid"
	agentMTLSCodeUntrustedProxy = "agent_mtls_untrusted_proxy"
)

// agentMTLSError carries a stable code for a rejected client certificate.
type agentMTLSError struct {
	Code    string
	Message string
}

func (e *agentMTLSError) Error() string { return e.Message }

func newAgentMTLSError(code, message string) *agentMTLSError {
	return &agentMTLSError{Code: code, Message: message}
}

// presentedAgentCert is the client certificate extracted from a request.
type presentedAgentCert struct {
	Cert        *x509.Certificate
	Fingerprint string
	Subject     string
	SANs        []string
	Source      string
}

// certFingerprint returns the lowercase hex SHA-256 fingerprint of a
// certificate's DER encoding.
func certFingerprint(cert *x509.Certificate) string {
	digest := sha256.Sum256(cert.Raw)
	return hex.EncodeToString(digest[:])
}

// normalizeFingerprint accepts a SHA-256 fingerprint written as 64 hex digits,
// optionally with colons or spaces, and returns the canonical lowercase hex
// form. An empty input stays empty; malformed values return an error.
func normalizeFingerprint(value string) (string, error) {
	cleaned := strings.Map(func(character rune) rune {
		switch character {
		case ':', ' ', '\t', '-':
			return -1
		}
		return character
	}, strings.TrimSpace(value))
	if cleaned == "" {
		return "", nil
	}
	if len(cleaned) != 64 {
		return "", fmt.Errorf("fingerprint must be 64 hex characters (SHA-256)")
	}
	if _, err := hex.DecodeString(cleaned); err != nil {
		return "", fmt.Errorf("fingerprint must be hexadecimal")
	}
	return strings.ToLower(cleaned), nil
}

// certSANs renders the certificate subject alternative names for display.
func certSANs(cert *x509.Certificate) []string {
	sans := make([]string, 0, len(cert.DNSNames)+len(cert.IPAddresses)+len(cert.EmailAddresses)+len(cert.URIs))
	for _, name := range cert.DNSNames {
		sans = append(sans, "DNS:"+name)
	}
	for _, address := range cert.IPAddresses {
		sans = append(sans, "IP:"+address.String())
	}
	for _, email := range cert.EmailAddresses {
		sans = append(sans, "EMAIL:"+email)
	}
	for _, uri := range cert.URIs {
		sans = append(sans, "URI:"+uri.String())
	}
	if len(sans) > 32 {
		sans = sans[:32]
	}
	return sans
}

func certSubject(cert *x509.Certificate) string {
	subject := cert.Subject.String()
	if len(subject) > 256 {
		subject = subject[:256]
	}
	return subject
}

// parseClientCertFromHeader decodes a client certificate forwarded by a reverse
// proxy. Accepted encodings: PEM, URL-encoded PEM, base64 DER and URL-encoded
// base64 DER (the formats used by nginx/HAProxy/IIS client-certificate headers).
func parseClientCertFromHeader(raw string) (*x509.Certificate, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return nil, errors.New("client certificate header is empty")
	}
	if unescaped, err := url.QueryUnescape(value); err == nil && unescaped != "" {
		value = strings.TrimSpace(unescaped)
	}
	if block, _ := pem.Decode([]byte(value)); block != nil {
		if block.Type != "CERTIFICATE" {
			return nil, fmt.Errorf("unexpected PEM block type %q", block.Type)
		}
		cert, err := x509.ParseCertificate(block.Bytes)
		if err != nil {
			return nil, fmt.Errorf("parse forwarded client certificate: %w", err)
		}
		return cert, nil
	}
	compact := strings.Map(func(character rune) rune {
		switch character {
		case ' ', '\t', '\r', '\n':
			return -1
		}
		return character
	}, value)
	der, err := base64.StdEncoding.DecodeString(compact)
	if err != nil {
		return nil, errors.New("forwarded client certificate is neither PEM nor base64 DER")
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		return nil, fmt.Errorf("parse forwarded client certificate: %w", err)
	}
	return cert, nil
}

// verifyClientCertificate validates a client certificate chain and client-auth
// key usage against the configured CA bundle.
func (s *Server) verifyClientCertificate(cert *x509.Certificate) error {
	if s.agentMTLSCAs == nil {
		return newAgentMTLSError(agentMTLSCodeInvalid,
			"client certificate verification is not configured (set RH_AGENT_MTLS_CA_FILE or RH_TLS_CLIENT_CA)")
	}
	intermediates := x509.NewCertPool()
	_, err := cert.Verify(x509.VerifyOptions{
		Roots:         s.agentMTLSCAs,
		Intermediates: intermediates,
		CurrentTime:   s.nowTime(),
		KeyUsages:     []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	})
	if err != nil {
		return newAgentMTLSError(agentMTLSCodeInvalid, "client certificate is not trusted: "+err.Error())
	}
	return nil
}

// presentedAgentCert extracts and verifies the client certificate presented on
// a request, from the TLS connection or a trusted reverse-proxy header. It
// returns (nil, nil) when no certificate was presented at all.
func (s *Server) presentedAgentCert(r *http.Request) (*presentedAgentCert, error) {
	if r.TLS != nil && len(r.TLS.PeerCertificates) > 0 {
		cert := r.TLS.PeerCertificates[0]
		if err := s.verifyClientCertificate(cert); err != nil {
			return nil, err
		}
		return &presentedAgentCert{
			Cert:        cert,
			Fingerprint: certFingerprint(cert),
			Subject:     certSubject(cert),
			SANs:        certSANs(cert),
			Source:      "tls",
		}, nil
	}
	if s.agentMTLSProxyHeader == "" {
		return nil, nil
	}
	values := r.Header.Values(s.agentMTLSProxyHeader)
	if len(values) == 0 {
		return nil, nil
	}
	raw := strings.TrimSpace(values[0])
	if raw == "" {
		return nil, nil
	}
	if !s.trustedProxyPeer(r) {
		return nil, newAgentMTLSError(agentMTLSCodeUntrustedProxy,
			"the client certificate header was supplied by an untrusted proxy peer")
	}
	cert, err := parseClientCertFromHeader(raw)
	if err != nil {
		return nil, newAgentMTLSError(agentMTLSCodeInvalid, err.Error())
	}
	if err := s.verifyClientCertificate(cert); err != nil {
		return nil, err
	}
	return &presentedAgentCert{
		Cert:        cert,
		Fingerprint: certFingerprint(cert),
		Subject:     certSubject(cert),
		SANs:        certSANs(cert),
		Source:      "proxy_header",
	}, nil
}

// trustedProxyPeer reports whether the request peer may supply the
// client-certificate proxy header.
func (s *Server) trustedProxyPeer(r *http.Request) bool {
	if s.agentMTLSTrustAnyPeer {
		return true
	}
	host := r.RemoteAddr
	if parsedHost, _, err := net.SplitHostPort(host); err == nil {
		host = parsedHost
	}
	ip := net.ParseIP(strings.Trim(host, "[]"))
	if ip == nil {
		return false
	}
	for _, network := range s.agentMTLSTrustedNets {
		if network.Contains(ip) {
			return true
		}
	}
	return false
}

// verifyAgentRequestMTLS enforces the client-certificate binding for an
// authenticated agent. When the agent has a bound fingerprint, a matching
// verified certificate is always required. When the agent is unbound, a
// certificate is only required if RH_AGENT_MTLS_REQUIRED is enabled.
func (s *Server) verifyAgentRequestMTLS(r *http.Request, agent store.Agent) (*presentedAgentCert, error) {
	presented, err := s.presentedAgentCert(r)
	if err != nil {
		return nil, err
	}
	bound := strings.TrimSpace(agent.MTLSFingerprint)
	if bound != "" {
		if presented == nil {
			return nil, newAgentMTLSError(agentMTLSCodeRequired,
				"this agent is bound to a client certificate; present the bound certificate")
		}
		if presented.Fingerprint != strings.ToLower(bound) {
			return nil, newAgentMTLSError(agentMTLSCodeMismatch,
				"the presented client certificate does not match the certificate bound to this agent")
		}
		return presented, nil
	}
	if s.agentMTLSRequired {
		if presented == nil {
			return nil, newAgentMTLSError(agentMTLSCodeRequired,
				"client certificates are required for agents (RH_AGENT_MTLS_REQUIRED=1); present a registered certificate")
		}
		return nil, newAgentMTLSError(agentMTLSCodeRequired,
			"this agent has no bound client certificate; re-register it with a certificate or bind one via POST /api/v1/agents/{id}/mtls")
	}
	return presented, nil
}

// agentMTLSHTTPStatus maps an agent mTLS error to an HTTP status.
func agentMTLSHTTPStatus(err error) int {
	var mtlsErr *agentMTLSError
	if errors.As(err, &mtlsErr) {
		switch mtlsErr.Code {
		case agentMTLSCodeInvalid:
			return http.StatusUnauthorized
		case agentMTLSCodeUntrustedProxy:
			return http.StatusForbidden
		default:
			return http.StatusForbidden
		}
	}
	return http.StatusUnauthorized
}

// writeAgentMTLSError writes a stable error response for an mTLS rejection.
func writeAgentMTLSError(w http.ResponseWriter, err error) {
	var mtlsErr *agentMTLSError
	if errors.As(err, &mtlsErr) {
		writeError(w, agentMTLSHTTPStatus(err), mtlsErr.Code, mtlsErr.Message)
		return
	}
	writeError(w, http.StatusUnauthorized, agentMTLSCodeInvalid, "client certificate verification failed")
}

/* ------------------------------ clock skew ------------------------------- */

// Stable agent clock error codes.
const (
	agentClockCodeSkew    = "agent_clock_skew"
	agentClockCodeInvalid = "agent_clock_invalid"
)

// agentClockError reports a timestamp outside the configured tolerance.
type agentClockError struct {
	ClientTime time.Time
	ServerTime time.Time
	Skew       time.Duration
	Tolerance  time.Duration
}

func (e *agentClockError) Error() string {
	return fmt.Sprintf("agent clock is off by %.0fs (tolerance %.0fs)", e.Skew.Seconds(), e.Tolerance.Seconds())
}

// agentRequestTimestamp returns the agent-supplied timestamp: the body value
// when present, otherwise the X-Agent-Timestamp header.
func agentRequestTimestamp(r *http.Request, bodyTimestamp string) string {
	if trimmed := strings.TrimSpace(bodyTimestamp); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(r.Header.Get("X-Agent-Timestamp"))
}

// parseAgentTimestamp parses an RFC3339 (or RFC3339Nano) timestamp.
func parseAgentTimestamp(raw string) (time.Time, error) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return time.Time{}, nil
	}
	for _, layout := range []string{time.RFC3339Nano, time.RFC3339} {
		if parsed, err := time.Parse(layout, trimmed); err == nil {
			return parsed.UTC(), nil
		}
	}
	return time.Time{}, errors.New("timestamp must be RFC3339 (for example 2026-01-02T03:04:05Z)")
}

// checkAgentClock validates an optional agent timestamp against the server
// clock. An empty timestamp is allowed for backward compatibility. A skew
// beyond RH_AGENT_CLOCK_SKEW_SECONDS is rejected with agent_clock_skew and
// audited as agent_clock_skew (when the agent is known); an unparsable value is
// rejected with agent_clock_invalid. A zero tolerance disables the check.
func (s *Server) checkAgentClock(r *http.Request, agent store.Agent, bodyTimestamp string) error {
	raw := agentRequestTimestamp(r, bodyTimestamp)
	if raw == "" {
		return nil
	}
	clientTime, err := parseAgentTimestamp(raw)
	if err != nil {
		return &agentClockError{ClientTime: time.Time{}, ServerTime: s.nowTime(), Skew: 0, Tolerance: s.agentClockSkew}
	}
	serverTime := s.nowTime()
	if s.agentClockSkew <= 0 {
		return nil
	}
	diff := serverTime.Sub(clientTime)
	skew := diff
	if skew < 0 {
		skew = -skew
	}
	if skew > s.agentClockSkew {
		s.recordAuditOrg(r.Context(), "agent:"+agent.Name, "agent_clock_skew", "agent:"+agent.ID, "", clientIP(r))
		return &agentClockError{ClientTime: clientTime, ServerTime: serverTime, Skew: skew, Tolerance: s.agentClockSkew}
	}
	return nil
}

// writeAgentClockError writes the stable 409 agent_clock_skew /
// 400 agent_clock_invalid response with server and client timestamps so agents
// can resynchronise their clocks.
func (s *Server) writeAgentClockError(w http.ResponseWriter, err error) {
	var clockErr *agentClockError
	if !errors.As(err, &clockErr) {
		writeError(w, http.StatusBadRequest, agentClockCodeInvalid, "invalid agent timestamp")
		return
	}
	serverTime := clockErr.ServerTime
	if serverTime.IsZero() {
		serverTime = s.nowTime()
	}
	payload := map[string]any{
		"server_time":       serverTime.UTC().Format(time.RFC3339),
		"tolerance_seconds": int64(clockErr.Tolerance.Seconds()),
	}
	if clockErr.ClientTime.IsZero() {
		writeJSON(w, http.StatusBadRequest, map[string]any{
			"ok":      false,
			"code":    agentClockCodeInvalid,
			"message": "X-Agent-Timestamp/body timestamp must be an RFC3339 timestamp",
			"clock":   payload,
		})
		return
	}
	payload["client_time"] = clockErr.ClientTime.UTC().Format(time.RFC3339)
	payload["skew_seconds"] = int64(clockErr.Skew.Seconds())
	payload["direction"] = "agent_behind"
	if clockErr.ClientTime.After(serverTime) {
		payload["direction"] = "agent_ahead"
	}
	writeJSON(w, http.StatusConflict, map[string]any{
		"ok":      false,
		"code":    agentClockCodeSkew,
		"message": clockErr.Error() + "; resynchronise the agent clock and retry",
		"clock":   payload,
	})
}
