package httpapi

import (
	"bytes"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"io"
	"math/big"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"
)

/* ------------------------- PKI helpers for tests -------------------------- */

type testCA struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	pool *x509.CertPool
}

func newTestCA(t *testing.T, commonName string) *testCA {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate CA key: %v", err)
	}
	now := time.Now().UTC()
	template := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: commonName, Organization: []string{"RenameHub Test"}},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create CA certificate: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse CA certificate: %v", err)
	}
	pool := x509.NewCertPool()
	pool.AddCert(cert)
	return &testCA{cert: cert, key: key, pool: pool}
}

// issueClientCert creates a client-auth certificate signed by the CA and
// returns the TLS certificate, the parsed certificate, its PEM text and its
// SHA-256 fingerprint.
func (ca *testCA) issueClientCert(t *testing.T, commonName string, dnsNames []string) (tls.Certificate, *x509.Certificate, string, string) {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate client key: %v", err)
	}
	serial, err := rand.Int(rand.Reader, big.NewInt(1<<62))
	if err != nil {
		t.Fatalf("generate serial: %v", err)
	}
	now := time.Now().UTC()
	template := &x509.Certificate{
		SerialNumber:          serial,
		Subject:               pkix.Name{CommonName: commonName, Organization: []string{"RenameHub Agent"}},
		DNSNames:              dnsNames,
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, template, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		t.Fatalf("create client certificate: %v", err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse client certificate: %v", err)
	}
	tlsCert := tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key, Leaf: cert}
	pemText := string(pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}))
	digest := sha256.Sum256(der)
	return tlsCert, cert, pemText, hex.EncodeToString(digest[:])
}

func tlsClientWithCert(ts *httptest.Server, cert *tls.Certificate) *http.Client {
	base := ts.Client()
	transport := base.Transport.(*http.Transport).Clone()
	if cert != nil {
		transport.TLSClientConfig.Certificates = []tls.Certificate{*cert}
	}
	return &http.Client{Transport: transport, Timeout: 15 * time.Second}
}

// tlsClientForcingCert forces the client to send the given certificate even
// when its issuer is not in the server's acceptable CA list, so tests can
// observe how the server rejects an untrusted certificate.
func tlsClientForcingCert(ts *httptest.Server, cert *tls.Certificate) *http.Client {
	base := ts.Client()
	transport := base.Transport.(*http.Transport).Clone()
	transport.TLSClientConfig.GetClientCertificate = func(*tls.CertificateRequestInfo) (*tls.Certificate, error) {
		return cert, nil
	}
	return &http.Client{Transport: transport, Timeout: 15 * time.Second}
}

func newMTLSTestServer(t *testing.T, server *Server, ca *testCA) *httptest.Server {
	t.Helper()
	ts := httptest.NewUnstartedServer(server)
	ts.TLS = &tls.Config{
		MinVersion:   tls.VersionTLS12,
		ClientCAs:    ca.pool,
		ClientAuth:   tls.VerifyClientCertIfGiven,
	}
	ts.StartTLS()
	t.Cleanup(ts.Close)
	return ts
}

/* ----------------------------- HTTP helpers ------------------------------- */

type httpResult struct {
	Status  int
	Payload map[string]any
	Body    string
}

func (r httpResult) code() string {
	code, _ := r.Payload["code"].(string)
	return code
}

func (r httpResult) data() map[string]any {
	data, _ := r.Payload["data"].(map[string]any)
	return data
}

func doJSON(t *testing.T, client *http.Client, method, target, body, token string, headers map[string]string) httpResult {
	t.Helper()
	var reader io.Reader
	if body != "" {
		reader = strings.NewReader(body)
	}
	request, err := http.NewRequest(method, target, reader)
	if err != nil {
		t.Fatalf("build request %s %s: %v", method, target, err)
	}
	if body != "" {
		request.Header.Set("Content-Type", "application/json")
	}
	if token != "" {
		request.Header.Set("Authorization", "Bearer "+token)
	}
	for key, value := range headers {
		request.Header.Set(key, value)
	}
	response, err := client.Do(request)
	if err != nil {
		t.Fatalf("%s %s: %v", method, target, err)
	}
	defer response.Body.Close()
	raw, _ := io.ReadAll(response.Body)
	result := httpResult{Status: response.StatusCode, Body: string(raw)}
	_ = json.Unmarshal(raw, &result.Payload)
	return result
}

func expectHTTPStatus(t *testing.T, label string, result httpResult, want int) {
	t.Helper()
	if result.Status != want {
		t.Fatalf("%s: expected HTTP %d, got %d; body=%s", label, want, result.Status, result.Body)
	}
}

func expectHTTPCode(t *testing.T, label string, result httpResult, wantCode string) {
	t.Helper()
	if result.code() != wantCode {
		t.Fatalf("%s: expected code %q, got %q; body=%s", label, wantCode, result.code(), result.Body)
	}
}

func loginOverHTTP(t *testing.T, client *http.Client, baseURL, name, password string) string {
	t.Helper()
	result := doJSON(t, client, http.MethodPost, baseURL+"/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": name, "pass": password}), "", nil)
	expectHTTPStatus(t, "login "+name, result, http.StatusOK)
	token, _ := result.data()["token"].(string)
	if token == "" {
		t.Fatalf("login %s returned no token: %s", name, result.Body)
	}
	return token
}

func createAgentOverHTTP(t *testing.T, client *http.Client, baseURL, adminToken, name string, extra map[string]any) (agentID, code string) {
	t.Helper()
	body := map[string]any{"name": name}
	for key, value := range extra {
		body[key] = value
	}
	result := doJSON(t, client, http.MethodPost, baseURL+"/api/v1/agents", mustJSON(t, body), adminToken, nil)
	expectHTTPStatus(t, "create agent "+name, result, http.StatusOK)
	data := result.data()
	agent, _ := data["agent"].(map[string]any)
	agentID, _ = agent["id"].(string)
	code, _ = data["registration_code"].(string)
	if agentID == "" || code == "" {
		t.Fatalf("agent creation response incomplete: %s", result.Body)
	}
	return agentID, code
}

func registerAgentOverHTTP(t *testing.T, client *http.Client, baseURL, code string, headers map[string]string) httpResult {
	t.Helper()
	return doJSON(t, client, http.MethodPost, baseURL+"/api/v1/agents/register",
		mustJSON(t, map[string]any{"code": code}), "", headers)
}

func heartbeatOverHTTP(t *testing.T, client *http.Client, baseURL, token string, body map[string]any, headers map[string]string) httpResult {
	t.Helper()
	payload := "{}"
	if body != nil {
		payload = mustJSON(t, body)
	}
	return doJSON(t, client, http.MethodPost, baseURL+"/api/v1/agents/heartbeat", payload, token, headers)
}

/* --------------------------- TLS binding tests ---------------------------- */

func TestAgentMTLSBindingOverTLS(t *testing.T) {
	ca := newTestCA(t, "RenameHub Agent CA")
	certA, _, _, fpA := ca.issueClientCert(t, "agent-a", []string{"agent-a.test"})
	certB, _, _, _ := ca.issueClientCert(t, "agent-b", []string{"agent-b.test"})
	otherCA := newTestCA(t, "Untrusted CA")
	untrustedCert, _, _, _ := otherCA.issueClientCert(t, "agent-x", nil)

	server, backend, _ := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentMTLSRequired = true
		cfg.AgentMTLSClientCAs = ca.pool
		cfg.AgentMTLSProxyHeader = ""
	})
	ts := newMTLSTestServer(t, server, ca)
	adminClient := tlsClientWithCert(ts, nil)
	agentAClient := tlsClientWithCert(ts, &certA)
	agentBClient := tlsClientWithCert(ts, &certB)
	adminToken := loginOverHTTP(t, adminClient, ts.URL, "admin", "test-password")

	// Agent creation without a pre-bound certificate.
	agentID, code := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "tls-agent", nil)

	// Registration without a client certificate is rejected while the code is
	// still pending (not consumed).
	noCert := registerAgentOverHTTP(t, adminClient, ts.URL, code, nil)
	expectHTTPStatus(t, "register without certificate", noCert, http.StatusForbidden)
	expectHTTPCode(t, "register without certificate", noCert, "agent_mtls_required")
	// A certificate from an untrusted CA fails the TLS handshake itself (the
	// client is forced to send it so the server can reject it).
	untrustedClient := tlsClientForcingCert(ts, &untrustedCert)
	request, _ := http.NewRequest(http.MethodPost, ts.URL+"/api/v1/agents/register",
		strings.NewReader(mustJSON(t, map[string]any{"code": code})))
	request.Header.Set("Content-Type", "application/json")
	if response, err := untrustedClient.Do(request); err == nil {
		response.Body.Close()
		if response.StatusCode < 400 {
			t.Fatalf("expected the server to reject an untrusted client certificate, got HTTP %d", response.StatusCode)
		}
	}

	// Registering with a trusted certificate binds it and returns a token.
	registered := registerAgentOverHTTP(t, agentAClient, ts.URL, code, nil)
	expectHTTPStatus(t, "register with certificate", registered, http.StatusOK)
	data := registered.data()
	agentToken, _ := data["token"].(string)
	mtls := data["mtls"].(map[string]any)
	if mtls["bound"] != true || mtls["fingerprint"] != fpA || mtls["source"] != "tls" {
		t.Fatalf("unexpected mtls binding payload: %v", mtls)
	}
	agentPayload := data["agent"].(map[string]any)
	if agentPayload["mtls_bound"] != true || agentPayload["mtls_fingerprint"] != fpA {
		t.Fatalf("agent payload missing mtls binding: %v", agentPayload)
	}
	if agentPayload["mtls_subject"] == "" || len(agentPayload["mtls_san"].([]any)) == 0 {
		t.Fatalf("agent payload should record subject and SANs: %v", agentPayload)
	}

	// Heartbeat with the bound certificate succeeds.
	beat := heartbeatOverHTTP(t, agentAClient, ts.URL, agentToken, map[string]any{"timestamp": time.Now().UTC().Format(time.RFC3339)}, nil)
	expectHTTPStatus(t, "heartbeat with bound certificate", beat, http.StatusOK)
	beatData := beat.data()
	if beatData["mtls_bound"] != true || beatData["mtls_required"] != true {
		t.Fatalf("unexpected heartbeat mtls fields: %v", beatData)
	}

	// No certificate: rejected (bound agent always requires its certificate).
	noCertBeat := heartbeatOverHTTP(t, adminClient, ts.URL, agentToken, nil, nil)
	expectHTTPStatus(t, "heartbeat without certificate", noCertBeat, http.StatusForbidden)
	expectHTTPCode(t, "heartbeat without certificate", noCertBeat, "agent_mtls_required")
	// Wrong certificate (same CA, different identity): mismatch.
	wrongCertBeat := heartbeatOverHTTP(t, agentBClient, ts.URL, agentToken, nil, nil)
	expectHTTPStatus(t, "heartbeat with wrong certificate", wrongCertBeat, http.StatusForbidden)
	expectHTTPCode(t, "heartbeat with wrong certificate", wrongCertBeat, "agent_mtls_mismatch")

	// Claim and fs/check enforce the same binding.
	queued := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "mtls task", "agent_id": agentID}), adminToken, nil)
	expectHTTPStatus(t, "create task", queued, http.StatusOK)
	claim := doJSON(t, agentAClient, http.MethodPost, ts.URL+"/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 1}), agentToken, nil)
	expectHTTPStatus(t, "claim with certificate", claim, http.StatusOK)
	claimNoCert := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 1}), agentToken, nil)
	expectHTTPStatus(t, "claim without certificate", claimNoCert, http.StatusForbidden)
	expectHTTPCode(t, "claim without certificate", claimNoCert, "agent_mtls_required")
	fsCheck := doJSON(t, agentAClient, http.MethodPost, ts.URL+"/api/v1/agent/fs/check",
		mustJSON(t, map[string]any{"path": `D:\Data`}), agentToken, nil)
	expectHTTPStatus(t, "fs check with certificate", fsCheck, http.StatusOK)
	fsCheckNoCert := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agent/fs/check",
		mustJSON(t, map[string]any{"path": `D:\Data`}), agentToken, nil)
	expectHTTPStatus(t, "fs check without certificate", fsCheckNoCert, http.StatusForbidden)

	// Revoking the agent invalidates token and certificate binding immediately.
	revoke := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+agentID+"/revoke", "{}", adminToken, nil)
	expectHTTPStatus(t, "revoke agent", revoke, http.StatusOK)
	afterRevoke := heartbeatOverHTTP(t, agentAClient, ts.URL, agentToken, nil, nil)
	expectHTTPStatus(t, "heartbeat after revoke", afterRevoke, http.StatusUnauthorized)

	// Re-registration: the same certificate can be bound to a new agent once the
	// old agent is revoked.
	newAgentID, newCode := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "tls-agent-2", nil)
	reRegistered := registerAgentOverHTTP(t, agentAClient, ts.URL, newCode, nil)
	expectHTTPStatus(t, "re-register with same certificate", reRegistered, http.StatusOK)
	newToken, _ := reRegistered.data()["token"].(string)
	reBeat := heartbeatOverHTTP(t, agentAClient, ts.URL, newToken, nil, nil)
	expectHTTPStatus(t, "heartbeat after re-registration", reBeat, http.StatusOK)
	_ = newAgentID

	for _, event := range []string{"agent_mtls_bound", "agent_mtls_denied"} {
		if !hasAuditEvent(backend, event) {
			t.Fatalf("expected audit event %q", event)
		}
	}
}

func TestAgentMTLSPreboundFingerprint(t *testing.T) {
	ca := newTestCA(t, "RenameHub Agent CA")
	certA, _, _, fpA := ca.issueClientCert(t, "agent-a", []string{"agent-a.test"})
	certB, _, _, _ := ca.issueClientCert(t, "agent-b", []string{"agent-b.test"})

	server, backend, _ := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentMTLSRequired = true
		cfg.AgentMTLSClientCAs = ca.pool
	})
	ts := newMTLSTestServer(t, server, ca)
	adminClient := tlsClientWithCert(ts, nil)
	agentAClient := tlsClientWithCert(ts, &certA)
	agentBClient := tlsClientWithCert(ts, &certB)
	adminToken := loginOverHTTP(t, adminClient, ts.URL, "admin", "test-password")

	// Pre-bind certificate A at creation time (fingerprint with colons is accepted).
	colonFingerprint := fpA[0:2] + ":" + fpA[2:4] + ":" + fpA[4:]
	agentID, code := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "prebound-agent",
		map[string]any{"mtls_fingerprint": colonFingerprint})

	// Presenting a different certificate is rejected and does not consume the code.
	mismatch := registerAgentOverHTTP(t, agentBClient, ts.URL, code, nil)
	expectHTTPStatus(t, "prebound mismatch", mismatch, http.StatusForbidden)
	expectHTTPCode(t, "prebound mismatch", mismatch, "agent_mtls_mismatch")
	if pending, ok := backend.agents[agentID]; !ok || pending.agent.Status != "pending" {
		t.Fatalf("registration code must not be consumed by a rejected certificate: %+v", pending)
	}
	// Presenting the pre-bound certificate succeeds.
	registered := registerAgentOverHTTP(t, agentAClient, ts.URL, code, nil)
	expectHTTPStatus(t, "prebound match", registered, http.StatusOK)
	agentToken, _ := registered.data()["token"].(string)

	// A second active agent cannot be pre-bound to the same certificate.
	duplicate := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents",
		mustJSON(t, map[string]any{"name": "duplicate-agent", "mtls_fingerprint": fpA}), adminToken, nil)
	expectHTTPStatus(t, "duplicate fingerprint at creation", duplicate, http.StatusConflict)
	expectHTTPCode(t, "duplicate fingerprint at creation", duplicate, "agent_mtls_fingerprint_in_use")

	// After revoking the first agent, the certificate can be re-used for a new one.
	revoke := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+agentID+"/revoke", "{}", adminToken, nil)
	expectHTTPStatus(t, "revoke prebound agent", revoke, http.StatusOK)
	_, newCode := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "replacement-agent",
		map[string]any{"mtls_fingerprint": fpA})
	replacement := registerAgentOverHTTP(t, agentAClient, ts.URL, newCode, nil)
	expectHTTPStatus(t, "replacement registration", replacement, http.StatusOK)
	replacementToken, _ := replacement.data()["token"].(string)
	beat := heartbeatOverHTTP(t, agentAClient, ts.URL, replacementToken, nil, nil)
	expectHTTPStatus(t, "replacement heartbeat", beat, http.StatusOK)
	_ = agentToken

	// Invalid fingerprints are rejected at creation and on admin rebind.
	invalid := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents",
		mustJSON(t, map[string]any{"name": "bad-fp-agent", "mtls_fingerprint": "not-a-fingerprint"}), adminToken, nil)
	expectHTTPStatus(t, "invalid fingerprint", invalid, http.StatusUnprocessableEntity)
	expectHTTPCode(t, "invalid fingerprint", invalid, "invalid_mtls_fingerprint")
}

func TestAgentMTLSProxyHeaderMode(t *testing.T) {
	ca := newTestCA(t, "RenameHub Proxy CA")
	certA, _, pemA, fpA := ca.issueClientCert(t, "agent-proxy", []string{"agent-proxy.test"})
	otherCA := newTestCA(t, "Untrusted CA")
	_, _, pemUntrusted, _ := otherCA.issueClientCert(t, "agent-x", nil)

	server, backend, _ := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentMTLSRequired = true
		cfg.AgentMTLSClientCAs = ca.pool
		cfg.AgentMTLSProxyHeader = "X-SSL-Client-Cert"
		cfg.AgentMTLSTrustedProxies = []string{"127.0.0.1/32", "::1/128"}
	})
	ts := httptest.NewServer(server)
	t.Cleanup(ts.Close)
	client := ts.Client()
	adminToken := loginOverHTTP(t, client, ts.URL, "admin", "test-password")
	_, code := createAgentOverHTTP(t, client, ts.URL, adminToken, "proxy-agent", nil)

	headerName := "X-SSL-Client-Cert"
	// URL-encoded PEM is the nginx-style forwarding format.
	urlEncoded := url.QueryEscape(pemA)
	encodedUntrusted := url.QueryEscape(pemUntrusted)
	registered := registerAgentOverHTTP(t, client, ts.URL, code, map[string]string{headerName: urlEncoded})
	expectHTTPStatus(t, "register via proxy header", registered, http.StatusOK)
	data := registered.data()
	agentToken, _ := data["token"].(string)
	if data["mtls"].(map[string]any)["source"] != "proxy_header" || data["mtls"].(map[string]any)["fingerprint"] != fpA {
		t.Fatalf("unexpected proxy mtls payload: %v", data["mtls"])
	}

	beat := heartbeatOverHTTP(t, client, ts.URL, agentToken, nil, map[string]string{headerName: urlEncoded})
	expectHTTPStatus(t, "heartbeat via proxy header (PEM)", beat, http.StatusOK)
	beatNoHeader := heartbeatOverHTTP(t, client, ts.URL, agentToken, nil, nil)
	expectHTTPStatus(t, "heartbeat without header", beatNoHeader, http.StatusForbidden)
	expectHTTPCode(t, "heartbeat without header", beatNoHeader, "agent_mtls_required")
	beatUntrusted := heartbeatOverHTTP(t, client, ts.URL, agentToken, nil, map[string]string{headerName: encodedUntrusted})
	expectHTTPStatus(t, "heartbeat with untrusted certificate", beatUntrusted, http.StatusUnauthorized)
	expectHTTPCode(t, "heartbeat with untrusted certificate", beatUntrusted, "agent_mtls_invalid")
	beatMalformed := heartbeatOverHTTP(t, client, ts.URL, agentToken, nil, map[string]string{headerName: "not-a-certificate"})
	expectHTTPStatus(t, "heartbeat with malformed header", beatMalformed, http.StatusUnauthorized)
	expectHTTPCode(t, "heartbeat with malformed header", beatMalformed, "agent_mtls_invalid")

	// An untrusted proxy peer cannot supply the header.
	untrustedServer, _, _ := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentMTLSRequired = true
		cfg.AgentMTLSClientCAs = ca.pool
		cfg.AgentMTLSProxyHeader = "X-SSL-Client-Cert"
		cfg.AgentMTLSTrustedProxies = []string{"10.0.0.0/8"}
	})
	untrustedTS := httptest.NewServer(untrustedServer)
	t.Cleanup(untrustedTS.Close)
	untrustedClient := untrustedTS.Client()
	untrustedAdmin := loginOverHTTP(t, untrustedClient, untrustedTS.URL, "admin", "test-password")
	_, untrustedCode := createAgentOverHTTP(t, untrustedClient, untrustedTS.URL, untrustedAdmin, "proxy-agent-untrusted", nil)
	blocked := registerAgentOverHTTP(t, untrustedClient, untrustedTS.URL, untrustedCode, map[string]string{headerName: urlEncoded})
	expectHTTPStatus(t, "header from untrusted peer", blocked, http.StatusForbidden)
	expectHTTPCode(t, "header from untrusted peer", blocked, "agent_mtls_untrusted_proxy")
	_ = backend
	_ = certA
}

func TestAgentMTLSOptionalModeAndAdminRebind(t *testing.T) {
	ca := newTestCA(t, "RenameHub Optional CA")
	certA, _, _, fpA := ca.issueClientCert(t, "agent-a", []string{"agent-a.test"})
	certB, _, _, fpB := ca.issueClientCert(t, "agent-b", []string{"agent-b.test"})

	// AgentMTLSRequired is false: agents without a bound certificate keep using
	// their bearer token, while agents that present a certificate get bound.
	server, backend, _ := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentMTLSClientCAs = ca.pool
	})
	ts := newMTLSTestServer(t, server, ca)
	adminClient := tlsClientWithCert(ts, nil)
	agentAClient := tlsClientWithCert(ts, &certA)
	agentBClient := tlsClientWithCert(ts, &certB)
	adminToken := loginOverHTTP(t, adminClient, ts.URL, "admin", "test-password")

	// Token-only agent works while mTLS is optional.
	unboundID, unboundCode := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "unbound-agent", nil)
	unboundRegistration := registerAgentOverHTTP(t, adminClient, ts.URL, unboundCode, nil)
	expectHTTPStatus(t, "register unbound agent", unboundRegistration, http.StatusOK)
	unboundToken, _ := unboundRegistration.data()["token"].(string)
	unboundBeat := heartbeatOverHTTP(t, adminClient, ts.URL, unboundToken, nil, nil)
	expectHTTPStatus(t, "token-only heartbeat", unboundBeat, http.StatusOK)
	if unboundBeat.data()["mtls_bound"] != false {
		t.Fatalf("expected mtls_bound=false: %v", unboundBeat.data())
	}

	// An agent registered with a certificate is bound and must keep presenting it.
	_, boundCode := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "bound-agent", nil)
	boundRegistration := registerAgentOverHTTP(t, agentAClient, ts.URL, boundCode, nil)
	expectHTTPStatus(t, "register bound agent", boundRegistration, http.StatusOK)
	boundID := boundRegistration.data()["agent"].(map[string]any)["id"].(string)
	boundToken, _ := boundRegistration.data()["token"].(string)
	boundBeat := heartbeatOverHTTP(t, agentAClient, ts.URL, boundToken, nil, nil)
	expectHTTPStatus(t, "bound heartbeat", boundBeat, http.StatusOK)
	missing := heartbeatOverHTTP(t, adminClient, ts.URL, boundToken, nil, nil)
	expectHTTPStatus(t, "bound agent without certificate", missing, http.StatusForbidden)
	expectHTTPCode(t, "bound agent without certificate", missing, "agent_mtls_required")

	// An untrusted certificate presented to an unbound agent is still rejected.
	otherCA := newTestCA(t, "Untrusted CA")
	untrustedCert, _, _, _ := otherCA.issueClientCert(t, "agent-x", nil)
	untrustedClient := tlsClientForcingCert(ts, &untrustedCert)
	request, _ := http.NewRequest(http.MethodPost, ts.URL+"/api/v1/agents/heartbeat", bytes.NewReader([]byte("{}")))
	request.Header.Set("Authorization", "Bearer "+unboundToken)
	if response, err := untrustedClient.Do(request); err == nil {
		response.Body.Close()
		if response.StatusCode < 400 {
			t.Fatalf("expected the server to reject an untrusted client certificate, got HTTP %d", response.StatusCode)
		}
	}

	// Admin rebind rotates the certificate binding: old certificate stops
	// working, the new one is accepted.
	rebind := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+boundID+"/mtls",
		mustJSON(t, map[string]any{"fingerprint": fpB, "subject": "CN=agent-b", "sans": []string{"DNS:agent-b.test"}}), adminToken, nil)
	expectHTTPStatus(t, "admin rebind", rebind, http.StatusOK)
	rebindAgent := rebind.data()["agent"].(map[string]any)
	if rebindAgent["mtls_fingerprint"] != fpB || rebindAgent["mtls_bound"] != true {
		t.Fatalf("unexpected rebound agent: %v", rebindAgent)
	}
	oldCertBeat := heartbeatOverHTTP(t, agentAClient, ts.URL, boundToken, nil, nil)
	expectHTTPStatus(t, "old certificate after rebind", oldCertBeat, http.StatusForbidden)
	expectHTTPCode(t, "old certificate after rebind", oldCertBeat, "agent_mtls_mismatch")
	newCertBeat := heartbeatOverHTTP(t, agentBClient, ts.URL, boundToken, nil, nil)
	expectHTTPStatus(t, "new certificate after rebind", newCertBeat, http.StatusOK)

	// Rebind conflicts with another active agent's fingerprint.
	_, secondCode := createAgentOverHTTP(t, adminClient, ts.URL, adminToken, "second-bound", map[string]any{"mtls_fingerprint": fpA})
	secondRegistration := registerAgentOverHTTP(t, agentAClient, ts.URL, secondCode, nil)
	expectHTTPStatus(t, "register second bound agent", secondRegistration, http.StatusOK)
	secondID := secondRegistration.data()["agent"].(map[string]any)["id"].(string)
	conflict := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+secondID+"/mtls",
		mustJSON(t, map[string]any{"fingerprint": fpB}), adminToken, nil)
	expectHTTPStatus(t, "rebind fingerprint conflict", conflict, http.StatusConflict)
	expectHTTPCode(t, "rebind fingerprint conflict", conflict, "agent_mtls_fingerprint_in_use")

	// Clearing the binding returns the agent to token-only mode while optional.
	clear := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+boundID+"/mtls",
		mustJSON(t, map[string]any{"clear": true}), adminToken, nil)
	expectHTTPStatus(t, "clear mtls binding", clear, http.StatusOK)
	if clear.data()["agent"].(map[string]any)["mtls_bound"] != false {
		t.Fatalf("expected mtls_bound=false after clear: %s", clear.Body)
	}
	tokenOnlyBeat := heartbeatOverHTTP(t, adminClient, ts.URL, boundToken, nil, nil)
	expectHTTPStatus(t, "heartbeat after clearing binding", tokenOnlyBeat, http.StatusOK)

	// Unknown agent and invalid rebind input.
	missingAgent := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/agt_missing/mtls",
		mustJSON(t, map[string]any{"fingerprint": fpA}), adminToken, nil)
	expectHTTPStatus(t, "rebind unknown agent", missingAgent, http.StatusNotFound)
	invalidRebind := doJSON(t, adminClient, http.MethodPost, ts.URL+"/api/v1/agents/"+secondID+"/mtls",
		mustJSON(t, map[string]any{"fingerprint": "xyz"}), adminToken, nil)
	expectHTTPStatus(t, "rebind invalid fingerprint", invalidRebind, http.StatusUnprocessableEntity)
	if !hasAuditEvent(backend, "agent_mtls_bound") || !hasAuditEvent(backend, "agent_mtls_cleared") {
		t.Fatal("expected agent mTLS audit events")
	}
	_ = unboundID
}

/* ----------------------------- clock skew tests --------------------------- */

func TestAgentClockSkew(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentClockSkew = 60 * time.Second
		cfg.AgentHeartbeatInterval = 15 * time.Second
	})
	agentID, agentToken := createAndRegisterAgent(t, server, adminToken, "clock-agent", "", nil, nil)

	now := time.Now().UTC()
	// Heartbeat within tolerance (including an explicit timestamp) succeeds and
	// advertises the clock configuration.
	okBeat := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat",
		mustJSON(t, map[string]any{"timestamp": now.Add(-20 * time.Second).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "heartbeat within skew", okBeat, http.StatusOK)
	okData := decodeData(t, okBeat)
	if okData["clock_skew_tolerance_seconds"].(float64) != 60 || okData["next_heartbeat_seconds"].(float64) != 15 {
		t.Fatalf("unexpected clock configuration in heartbeat response: %v", okData)
	}
	// Header timestamp is accepted as well.
	headerBeat := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat", "{}", agentToken)
	_ = headerBeat
	headerRequest := httptest.NewRequest(http.MethodPost, "/api/v1/agents/heartbeat", strings.NewReader("{}"))
	headerRequest.Header.Set("Authorization", "Bearer "+agentToken)
	headerRequest.Header.Set("X-Agent-Timestamp", now.Add(-10*time.Second).Format(time.RFC3339))
	headerRecorder := httptest.NewRecorder()
	server.ServeHTTP(headerRecorder, headerRequest)
	expectStatus(t, "heartbeat with X-Agent-Timestamp", headerRecorder, http.StatusOK)

	// Heartbeat behind the server clock beyond tolerance.
	behind := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat",
		mustJSON(t, map[string]any{"timestamp": now.Add(-5 * time.Minute).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "heartbeat behind clock", behind, http.StatusConflict)
	expectErrorCode(t, "heartbeat behind clock", behind, "agent_clock_skew")
	clockInfo := decodeResponse(t, behind)["clock"].(map[string]any)
	if clockInfo["direction"] != "agent_behind" || clockInfo["skew_seconds"].(float64) < 240 ||
		clockInfo["tolerance_seconds"].(float64) != 60 || clockInfo["server_time"] == "" || clockInfo["client_time"] == "" {
		t.Fatalf("unexpected clock skew payload: %v", clockInfo)
	}
	// Heartbeat ahead of the server clock beyond tolerance.
	ahead := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat",
		mustJSON(t, map[string]any{"timestamp": now.Add(5 * time.Minute).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "heartbeat ahead of clock", ahead, http.StatusConflict)
	expectErrorCode(t, "heartbeat ahead of clock", ahead, "agent_clock_skew")
	if decodeResponse(t, ahead)["clock"].(map[string]any)["direction"] != "agent_ahead" {
		t.Fatalf("expected direction agent_ahead: %s", ahead.Body.String())
	}
	// Malformed timestamps are rejected with a distinct code.
	invalid := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat",
		mustJSON(t, map[string]any{"timestamp": "yesterday"}), agentToken)
	expectStatus(t, "heartbeat invalid timestamp", invalid, http.StatusBadRequest)
	expectErrorCode(t, "heartbeat invalid timestamp", invalid, "agent_clock_invalid")

	// Claim, result and fs/check enforce the same tolerance.
	createTask := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "clock task", "agent_id": agentID}), adminToken)
	expectStatus(t, "create clock task", createTask, http.StatusOK)
	taskID := decodeData(t, createTask)["task"].(map[string]any)["id"].(string)
	staleClaim := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 1, "timestamp": now.Add(-5 * time.Minute).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "claim with stale clock", staleClaim, http.StatusConflict)
	expectErrorCode(t, "claim with stale clock", staleClaim, "agent_clock_skew")
	claim := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 1, "timestamp": now.Format(time.RFC3339)}), agentToken)
	expectStatus(t, "claim with fresh clock", claim, http.StatusOK)
	staleResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskID+"/result",
		mustJSON(t, map[string]any{"status": "completed", "timestamp": now.Add(-5 * time.Minute).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "result with stale clock", staleResult, http.StatusConflict)
	expectErrorCode(t, "result with stale clock", staleResult, "agent_clock_skew")
	staleFS := performRequest(server, http.MethodPost, "/api/v1/agent/fs/check",
		mustJSON(t, map[string]any{"path": `D:\Data`, "timestamp": now.Add(-5 * time.Minute).Format(time.RFC3339)}), agentToken)
	expectStatus(t, "fs check with stale clock", staleFS, http.StatusConflict)
	expectErrorCode(t, "fs check with stale clock", staleFS, "agent_clock_skew")

	if !hasAuditEvent(backend, "agent_clock_skew") {
		t.Fatal("clock skew rejections must be audited")
	}

	// RH_AGENT_CLOCK_SKEW_SECONDS=0 disables validation (negative duration).
	disabledServer, _, disabledAdmin := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AgentClockSkew = -time.Second
	})
	_, disabledToken := createAndRegisterAgent(t, disabledServer, disabledAdmin, "clock-disabled", "", nil, nil)
	oldBeat := performRequest(disabledServer, http.MethodPost, "/api/v1/agents/heartbeat",
		mustJSON(t, map[string]any{"timestamp": time.Now().Add(-2 * time.Hour).UTC().Format(time.RFC3339)}), disabledToken)
	expectStatus(t, "heartbeat with disabled clock check", oldBeat, http.StatusOK)
	if decodeData(t, oldBeat)["clock_skew_tolerance_seconds"].(float64) != 0 {
		t.Fatalf("expected tolerance 0 when disabled: %v", decodeData(t, oldBeat))
	}
}

/* ---------------------- reconnect / idempotent result --------------------- */

func TestAgentReconnectAndIdempotentResult(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	agentID, agentToken := createAndRegisterAgent(t, server, adminToken, "reconnect-agent", "", nil, nil)
	otherAgentID, otherToken := createAndRegisterAgent(t, server, adminToken, "other-agent", "", nil, nil)

	// Nothing to resume yet.
	empty := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 5, "reconnect": true}), agentToken)
	expectStatus(t, "empty reconnect claim", empty, http.StatusOK)
	emptyData := decodeData(t, empty)
	if emptyData["count"].(float64) != 0 || emptyData["resumed"].(float64) != 0 || emptyData["reconnect"] != true {
		t.Fatalf("unexpected empty reconnect payload: %v", emptyData)
	}

	// Two queued tasks: one assigned to this agent, one unassigned.
	taskA := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "task A", "agent_id": agentID}), adminToken)
	expectStatus(t, "create task A", taskA, http.StatusOK)
	taskAID := decodeData(t, taskA)["task"].(map[string]any)["id"].(string)
	taskB := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "task B"}), adminToken)
	expectStatus(t, "create task B", taskB, http.StatusOK)
	taskBID := decodeData(t, taskB)["task"].(map[string]any)["id"].(string)

	// First claim takes task A (assigned) and task B (unassigned).
	firstClaim := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 2}), agentToken)
	expectStatus(t, "first claim", firstClaim, http.StatusOK)
	firstData := decodeData(t, firstClaim)
	if firstData["count"].(float64) != 2 || firstData["resumed"].(float64) != 0 {
		t.Fatalf("unexpected first claim: %v", firstData)
	}

	// The connection drops and the agent reconnects: it receives the two
	// in-flight tasks again (resumed=2) instead of losing them.
	reconnect := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 5, "reconnect": true}), agentToken)
	expectStatus(t, "reconnect claim", reconnect, http.StatusOK)
	reconnectData := decodeData(t, reconnect)
	if reconnectData["count"].(float64) != 2 || reconnectData["resumed"].(float64) != 2 || reconnectData["reconnect"] != true {
		t.Fatalf("unexpected reconnect claim: %v", reconnectData)
	}
	seen := map[string]bool{}
	for _, item := range reconnectData["tasks"].([]any) {
		seen[item.(map[string]any)["id"].(string)] = true
	}
	if !seen[taskAID] || !seen[taskBID] {
		t.Fatalf("reconnect claim did not return the in-flight tasks: %v", seen)
	}

	// A new task arrives while the agent is reconnecting: it is claimed first,
	// then in-flight work is resumed up to the limit.
	taskC := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "task C", "agent_id": agentID}), adminToken)
	expectStatus(t, "create task C", taskC, http.StatusOK)
	taskCID := decodeData(t, taskC)["task"].(map[string]any)["id"].(string)
	mixed := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 2, "resume": true}), agentToken)
	expectStatus(t, "mixed reconnect claim", mixed, http.StatusOK)
	mixedData := decodeData(t, mixed)
	if mixedData["count"].(float64) != 2 || mixedData["resumed"].(float64) != 1 {
		t.Fatalf("expected 1 new + 1 resumed task, got: %v", mixedData)
	}
	firstTask := mixedData["tasks"].([]any)[0].(map[string]any)
	if firstTask["id"] != taskCID {
		t.Fatalf("queued task should be claimed before resuming in-flight work: %v", firstTask["id"])
	}

	// Idempotent result submission: the first report completes the task, an
	// identical retry returns the stored task with idempotent=true, and a
	// conflicting status is rejected.
	resultBody := map[string]any{"status": "completed", "output": "done", "result": map[string]any{"renamed": 3}}
	firstResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskAID+"/result", mustJSON(t, resultBody), agentToken)
	expectStatus(t, "first result", firstResult, http.StatusOK)
	if decodeData(t, firstResult)["idempotent"] != false {
		t.Fatalf("first result must report idempotent=false: %s", firstResult.Body.String())
	}
	retryResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskAID+"/result", mustJSON(t, resultBody), agentToken)
	expectStatus(t, "idempotent result retry", retryResult, http.StatusOK)
	retryData := decodeData(t, retryResult)
	if retryData["idempotent"] != true {
		t.Fatalf("retry must report idempotent=true: %s", retryResult.Body.String())
	}
	if retryData["task"].(map[string]any)["status"] != "completed" {
		t.Fatalf("idempotent retry must return the completed task: %v", retryData["task"])
	}
	conflictResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskAID+"/result",
		mustJSON(t, map[string]any{"status": "failed", "error": "late failure"}), agentToken)
	expectStatus(t, "conflicting result after completion", conflictResult, http.StatusConflict)
	expectErrorCode(t, "conflicting result after completion", conflictResult, "task_not_claimable")

	// Another agent cannot report on this agent's task.
	foreignResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskAID+"/result",
		mustJSON(t, resultBody), otherToken)
	expectStatus(t, "foreign agent result", foreignResult, http.StatusNotFound)
	// A queued (not claimed) task cannot be reported on.
	unclaimed := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskCID+"/result",
		mustJSON(t, map[string]any{"status": "completed"}), otherToken)
	expectStatus(t, "unclaimed task result", unclaimed, http.StatusNotFound)
	queuedResult := performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+taskBID+"/result",
		mustJSON(t, map[string]any{"status": "completed"}), agentToken)
	expectStatus(t, "result for claimed task B", queuedResult, http.StatusOK)

	// Tasks finished by another agent are not resumed for this agent.
	_ = otherAgentID
	_ = backend
}
