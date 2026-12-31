package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"math"
	"net"
	"net/http"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
	"renamehub.local/control-plane/internal/webauthn"
)

// WebAuthn (ENT-004) is disabled by default. When RH_WEBAUTHN_ENABLED is not
// set, the status endpoint reports available=false and every ceremony endpoint
// fails with the explicit webauthn_disabled error so clients never mistake the
// feature for active.
const (
	webAuthnDisabledNote = "WebAuthn/passkey support is disabled; set RH_WEBAUTHN_ENABLED=1 (and optionally RH_WEBAUTHN_RP_ID / RH_WEBAUTHN_ORIGINS) to enable registration and login."
	webAuthnEnabledNote  = "WebAuthn/passkey support is enabled. Register a credential from the security settings and then sign in with the passkey."
	webAuthnMaxNameRunes = 64
)

var webAuthnAllowedTransports = map[string]bool{
	"usb": true, "nfc": true, "ble": true, "internal": true, "hybrid": true,
}

func webAuthnSupportedAlgorithms() []map[string]any {
	return []map[string]any{
		{"type": webauthn.CredentialTypePublicKey, "alg": webauthn.AlgES256, "name": "ES256"},
		{"type": webauthn.CredentialTypePublicKey, "alg": webauthn.AlgRS256, "name": "RS256"},
	}
}

// webAuthnRPIDFor resolves the relying party id for a request: the configured
// RH_WEBAUTHN_RP_ID, otherwise the request host without its port.
func (s *Server) webAuthnRPIDFor(r *http.Request) string {
	if s.webAuthnRPID != "" {
		return strings.ToLower(s.webAuthnRPID)
	}
	host := strings.TrimSpace(r.Host)
	if host == "" {
		return "localhost"
	}
	if parsedHost, _, err := net.SplitHostPort(host); err == nil {
		host = parsedHost
	}
	host = strings.Trim(host, "[]")
	host = strings.ToLower(strings.TrimSpace(host))
	if host == "" {
		return "localhost"
	}
	return host
}

// webAuthnOriginFor resolves the expected origin: the first configured
// RH_WEBAUTHN_ORIGINS entry, otherwise the origin derived from the request
// (honouring X-Forwarded-Proto/Host set by a reverse proxy).
func (s *Server) webAuthnOriginFor(r *http.Request) string {
	if len(s.webAuthnOrigins) > 0 {
		return s.webAuthnOrigins[0]
	}
	return requestOrigin(r)
}

// webAuthnEnabledOrReject writes the stable webauthn_disabled error and
// returns false when WebAuthn is turned off.
func (s *Server) webAuthnEnabledOrReject(w http.ResponseWriter, r *http.Request) bool {
	if s.webAuthnEnabled {
		return true
	}
	writeError(w, http.StatusForbidden, "webauthn_disabled", webAuthnDisabledNote)
	return false
}

// writeWebAuthnVerificationError maps a verification failure to an HTTP status
// and stable API error code. Ceremony validation failures are 400; unknown,
// used or expired challenges and revoked/unknown credentials are 401.
func writeWebAuthnVerificationError(w http.ResponseWriter, err error) {
	code := webauthn.CodeOf(err)
	message := webauthn.MessageOf(err)
	if code == "" {
		code = "webauthn_failed"
	}
	status := http.StatusBadRequest
	switch code {
	case "webauthn_challenge_invalid", "webauthn_challenge_expired",
		"webauthn_credential_not_found", "webauthn_sign_count_regression":
		status = http.StatusUnauthorized
	}
	writeError(w, status, code, message)
}

// webAuthnChallengeForClient extracts and validates the challenge embedded in
// clientDataJSON. The returned raw clientDataJSON is needed by the verifier.
func decodeWebAuthnClientData(encoded string) ([]byte, webauthn.ClientData, error) {
	raw, err := webauthn.DecodeBase64URL(encoded)
	if err != nil {
		return nil, webauthn.ClientData{}, &webauthn.Error{
			Code:    webauthn.ErrCodeInvalidClientData,
			Message: "clientDataJSON is not valid base64url",
		}
	}
	clientData, err := webauthn.ParseClientData(raw)
	if err != nil {
		return nil, webauthn.ClientData{}, err
	}
	return raw, clientData, nil
}

// consumeWebAuthnChallenge resolves the stored challenge matching
// clientDataJSON and marks it as used. One-time semantics: any replay returns
// webauthn_challenge_invalid.
func (s *Server) consumeWebAuthnChallenge(ctx context.Context, clientData webauthn.ClientData, purpose, userID string, now time.Time) (store.WebAuthnChallenge, error) {
	challengeHash, err := webauthn.ChallengeHash(clientData.Challenge)
	if err != nil {
		return store.WebAuthnChallenge{}, &webauthn.Error{
			Code:    webauthn.ErrCodeChallengeMismatch,
			Message: "clientDataJSON challenge is not valid base64url",
		}
	}
	challenge, err := s.store.ConsumeWebAuthnChallenge(ctx, challengeHash, purpose, userID, now)
	if err != nil {
		switch {
		case errors.Is(err, store.ErrWebAuthnChallengeExpired):
			return store.WebAuthnChallenge{}, &webauthn.Error{
				Code:    "webauthn_challenge_expired",
				Message: "the WebAuthn challenge has expired; request a new challenge and try again",
			}
		case errors.Is(err, store.ErrWebAuthnChallengeNotFound):
			return store.WebAuthnChallenge{}, &webauthn.Error{
				Code:    "webauthn_challenge_invalid",
				Message: "the WebAuthn challenge is unknown, already used, or was issued for a different ceremony",
			}
		default:
			return store.WebAuthnChallenge{}, err
		}
	}
	return challenge, nil
}

// credentialDescriptors converts stored credentials to WebAuthn credential
// descriptors for allowCredentials / excludeCredentials.
func credentialDescriptors(credentials []store.WebAuthnCredential) []webauthn.CredentialDescriptor {
	descriptors := make([]webauthn.CredentialDescriptor, 0, len(credentials))
	for _, credential := range credentials {
		descriptors = append(descriptors, webauthn.CredentialDescriptor{
			Type:       webauthn.CredentialTypePublicKey,
			ID:         credential.CredentialID,
			Transports: nonNilStrings(credential.Transports),
		})
	}
	return descriptors
}

func webAuthnCredentialPayload(credential store.WebAuthnCredential) map[string]any {
	algName := webauthn.AlgorithmName(credential.Alg)
	return map[string]any{
		"id":            credential.ID,
		"credential_id": credential.CredentialID,
		"name":          credential.Name,
		"alg":           credential.Alg,
		"alg_name":      algName,
		"aaguid":        credential.AAGUID,
		"sign_count":    credential.SignCount,
		"transports":    nonNilStrings(credential.Transports),
		"created_at":    formatTime(credential.CreatedAt),
		"last_used_at":  optionalTime(credential.LastUsedAt),
	}
}

/* ------------------------------- status ---------------------------------- */

// handleWebAuthn reports WebAuthn availability and lists the caller's
// registered credentials. It stays readable when WebAuthn is disabled so the
// console can show the feature state and allow cleanup of stale credentials.
func (s *Server) handleWebAuthn(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	credentials, err := s.store.ListWebAuthnCredentials(r.Context(), user.ID)
	if err != nil {
		slog.Error("listing webauthn credentials failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list WebAuthn credentials")
		return
	}
	payload := make([]map[string]any, 0, len(credentials))
	for _, credential := range credentials {
		payload = append(payload, webAuthnCredentialPayload(credential))
	}
	note := webAuthnDisabledNote
	if s.webAuthnEnabled {
		note = webAuthnEnabledNote
	}
	writeOK(w, map[string]any{
		"available":           s.webAuthnEnabled,
		"enabled":             s.webAuthnEnabled,
		"supported":           s.webAuthnEnabled,
		"rp_id":               s.webAuthnRPIDFor(r),
		"rp_name":             s.webAuthnRPName,
		"algorithms":          webAuthnSupportedAlgorithms(),
		"attestation_formats": []string{webauthn.AttestationNone, webauthn.AttestationPacked},
		"challenge_ttl_seconds": int64(s.webAuthnChallengeTTL.Seconds()),
		"credentials":         payload,
		"note":                note,
	})
}

/* ----------------------------- registration ------------------------------ */

type webAuthnRegisterOptionsRequest struct {
	Name       string   `json:"name"`
	Transports []string `json:"transports"`
}

// handleWebAuthnRegisterOptions starts a registration ceremony for the
// authenticated account and returns PublicKeyCredentialCreationOptions.
func (s *Server) handleWebAuthnRegisterOptions(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if !s.webAuthnEnabledOrReject(w, r) {
		return
	}
	var request webAuthnRegisterOptionsRequest
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	s.webAuthnRegisterOptions(w, r, user, request)
}

// webAuthnRegisterOptions implements the options step for an authenticated
// user; it is shared by /register/options and the combined /register endpoint.
func (s *Server) webAuthnRegisterOptions(w http.ResponseWriter, r *http.Request, user store.User, request webAuthnRegisterOptionsRequest) {
	name := strings.TrimSpace(request.Name)
	if len([]rune(name)) > webAuthnMaxNameRunes {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"credential name must be at most 64 characters")
		return
	}
	now := s.nowTime()
	challenge, err := webauthn.RandomChallenge()
	if err != nil {
		slog.Error("webauthn challenge generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn registration")
		return
	}
	challengeHash, err := webauthn.ChallengeHash(challenge)
	if err != nil {
		slog.Error("webauthn challenge hashing failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn registration")
		return
	}
	expiresAt := now.Add(s.webAuthnChallengeTTL)
	if err := s.store.CreateWebAuthnChallenge(r.Context(), challengeHash, challenge,
		store.WebAuthnPurposeRegistration, user.ID, expiresAt); err != nil {
		slog.Error("storing webauthn challenge failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn registration")
		return
	}
	existing, err := s.store.ListWebAuthnCredentials(r.Context(), user.ID)
	if err != nil {
		slog.Error("listing webauthn credentials failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn registration")
		return
	}
	options := webauthn.RegistrationOptions{
		RPID:               s.webAuthnRPIDFor(r),
		RPName:             s.webAuthnRPName,
		Challenge:          challenge,
		UserID:             user.ID,
		UserName:           user.Name,
		UserDisplayName:    user.DisplayName,
		Timeout:            s.webAuthnChallengeTTL,
		ExcludeCredentials: credentialDescriptors(existing),
	}
	s.recordAudit(r.Context(), user.Name, "webauthn_challenge_issued", "user:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{
		"challenge":        challenge,
		"rp_id":            options.RPID,
		"rp_name":          options.RPName,
		"user":             map[string]any{"id": webauthn.EncodeBase64URL([]byte(user.ID)), "name": user.Name, "display_name": user.DisplayName},
		"timeout_ms":       int64(s.webAuthnChallengeTTL / time.Millisecond),
		"attestation":      webauthn.AttestationNone,
		"pub_key_cred_params": options.PublicKey()["pubKeyCredParams"],
		"authenticator_selection": options.PublicKey()["authenticatorSelection"],
		"exclude_credentials": options.ExcludeCredentials,
		"expires_at":       expiresAt.Format(time.RFC3339),
		"public_key":       options.PublicKey(),
		"name":             name,
		"transports":       sanitizeWebAuthnTransports(request.Transports),
	})
}

// webAuthnRegistrationRequest accepts both snake_case and browser camelCase
// field names so the console can submit the raw PublicKeyCredential.
type webAuthnRegistrationRequest struct {
	ID                    string   `json:"id"`
	RawID                 string   `json:"rawId"`
	CredentialID          string   `json:"credential_id"`
	ClientDataJSON        string   `json:"clientDataJSON"`
	ClientDataJSONSnake   string   `json:"client_data_json"`
	AttestationObject     string   `json:"attestationObject"`
	AttestationObjectSnake string  `json:"attestation_object"`
	Name                  string   `json:"name"`
	Transports            []string `json:"transports"`
}

func (req webAuthnRegistrationRequest) credentialID() string {
	for _, value := range []string{req.RawID, req.ID, req.CredentialID} {
		if trimmed := strings.TrimSpace(value); trimmed != "" {
			return trimmed
		}
	}
	return ""
}

func (req webAuthnRegistrationRequest) clientDataJSON() string {
	if trimmed := strings.TrimSpace(req.ClientDataJSON); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(req.ClientDataJSONSnake)
}

func (req webAuthnRegistrationRequest) attestationObject() string {
	if trimmed := strings.TrimSpace(req.AttestationObject); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(req.AttestationObjectSnake)
}

// handleWebAuthnRegisterVerify completes a registration ceremony: it consumes
// the one-time challenge, verifies the attestation (challenge, origin, RP id,
// flags, credential key and attestation statement) and stores the credential.
func (s *Server) handleWebAuthnRegisterVerify(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if !s.webAuthnEnabledOrReject(w, r) {
		return
	}
	var request webAuthnRegistrationRequest
	if !readJSONBody(w, r, 256*1024, &request) {
		return
	}
	s.webAuthnRegisterVerify(w, r, user, request)
}

// webAuthnRegisterVerify implements the verification step for an authenticated
// user; it is shared by /register/verify and the combined /register endpoint.
func (s *Server) webAuthnRegisterVerify(w http.ResponseWriter, r *http.Request, user store.User, request webAuthnRegistrationRequest) {
	clientDataRaw, clientData, err := decodeWebAuthnClientData(request.clientDataJSON())
	if err != nil {
		s.recordAudit(r.Context(), user.Name, "webauthn_registration_failed", "user:"+user.ID, clientIP(r))
		writeWebAuthnVerificationError(w, err)
		return
	}
	attestationRaw, err := webauthn.DecodeBase64URL(request.attestationObject())
	if err != nil {
		s.recordAudit(r.Context(), user.Name, "webauthn_registration_failed", "user:"+user.ID, clientIP(r))
		writeError(w, http.StatusBadRequest, webauthn.ErrCodeInvalidAttestation,
			"attestationObject is not valid base64url")
		return
	}
	now := s.nowTime()
	challenge, err := s.consumeWebAuthnChallenge(r.Context(), clientData, store.WebAuthnPurposeRegistration, user.ID, now)
	if err != nil {
		s.recordAudit(r.Context(), user.Name, "webauthn_registration_failed", "user:"+user.ID, clientIP(r))
		if webauthn.CodeOf(err) == "" {
			slog.Error("consuming webauthn challenge failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify WebAuthn registration")
			return
		}
		writeWebAuthnVerificationError(w, err)
		return
	}
	registered, err := webauthn.VerifyRegistration(webauthn.RegistrationInput{
		ClientDataJSON:    clientDataRaw,
		AttestationObject: attestationRaw,
		ExpectedChallenge: challenge.Challenge,
		ExpectedRPID:      s.webAuthnRPIDFor(r),
		ExpectedOrigin:    s.webAuthnOriginFor(r),
		AllowedOrigins:    s.webAuthnOrigins,
	})
	if err != nil {
		slog.Warn("webauthn registration verification failed", "user", user.Name, "error", err, "code", webauthn.CodeOf(err))
		s.recordAudit(r.Context(), user.Name, "webauthn_registration_failed", "user:"+user.ID, clientIP(r))
		writeWebAuthnVerificationError(w, err)
		return
	}
	name := strings.TrimSpace(request.Name)
	if name == "" {
		name = "Passkey (" + registered.AlgName + ")"
	}
	if len([]rune(name)) > webAuthnMaxNameRunes {
		name = string([]rune(name)[:webAuthnMaxNameRunes])
	}
	transports := sanitizeWebAuthnTransports(request.Transports)
	if len(transports) == 0 {
		transports = []string{"internal"}
	}
	credential, err := s.store.CreateWebAuthnCredential(r.Context(), store.WebAuthnCredentialInput{
		UserID:       user.ID,
		CredentialID: registered.CredentialIDBase64,
		PublicKey:    webauthn.EncodeBase64URL(registered.PublicKey),
		Alg:          registered.Alg,
		AAGUID:       registered.AAGUID,
		SignCount:    int64(registered.SignCount),
		Name:         name,
		Transports:   transports,
		Now:          now,
	})
	if err != nil {
		if errors.Is(err, store.ErrWebAuthnCredentialExists) {
			writeError(w, http.StatusConflict, "webauthn_credential_exists",
				"this authenticator is already registered; revoke the existing credential before registering it again")
			return
		}
		slog.Error("storing webauthn credential failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not store WebAuthn credential")
		return
	}
	s.recordAudit(r.Context(), user.Name, "webauthn_registered", "user:"+user.ID, clientIP(r))
	credentials, _ := s.store.ListWebAuthnCredentials(r.Context(), user.ID)
	payload := make([]map[string]any, 0, len(credentials))
	for _, item := range credentials {
		payload = append(payload, webAuthnCredentialPayload(item))
	}
	writeOK(w, map[string]any{
		"registered":              true,
		"credential":              webAuthnCredentialPayload(credential),
		"credentials":             payload,
		"attestation_format":      registered.AttestationFormat,
		"user_verified":           registered.UserVerified,
		"backup_eligible":         registered.BackupEligible,
		"backup_state":            registered.BackupState,
		"mfa_policy_required":     s.mfaPolicyApplies(user),
		"mfa_enrollment_required": false,
	})
}

// handleWebAuthnRegister is the combined registration endpoint: a request that
// carries attestation fields is verified; an empty/name-only request returns
// registration options. The explicit /register/options and /register/verify
// endpoints remain the preferred two-step interface.
func (s *Server) handleWebAuthnRegister(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if !s.webAuthnEnabledOrReject(w, r) {
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 256*1024)
	body, err := io.ReadAll(r.Body)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return
	}
	trimmed := bytes.TrimSpace(body)
	if len(trimmed) == 0 {
		s.webAuthnRegisterOptions(w, r, user, webAuthnRegisterOptionsRequest{})
		return
	}
	var probe struct {
		AttestationObject      string `json:"attestationObject"`
		AttestationObjectSnake string `json:"attestation_object"`
		ClientDataJSON         string `json:"clientDataJSON"`
		ClientDataJSONSnake    string `json:"client_data_json"`
	}
	if err := json.Unmarshal(trimmed, &probe); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return
	}
	if strings.TrimSpace(probe.AttestationObject) != "" || strings.TrimSpace(probe.AttestationObjectSnake) != "" ||
		strings.TrimSpace(probe.ClientDataJSON) != "" || strings.TrimSpace(probe.ClientDataJSONSnake) != "" {
		var request webAuthnRegistrationRequest
		if err := json.Unmarshal(trimmed, &request); err != nil {
			writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
			return
		}
		s.webAuthnRegisterVerify(w, r, user, request)
		return
	}
	var optionsRequest webAuthnRegisterOptionsRequest
	if err := json.Unmarshal(trimmed, &optionsRequest); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return
	}
	s.webAuthnRegisterOptions(w, r, user, optionsRequest)
}

/* ------------------------------- assertion ------------------------------- */

type webAuthnLoginOptionsRequest struct {
	Name     string `json:"name"`
	Username string `json:"username"`
}

// handleWebAuthnLoginOptions starts a login (assertion) ceremony. The endpoint
// is anonymous: when a known account name is supplied its credentials are
// listed in allowCredentials; otherwise the browser may use a discoverable
// credential (usernameless login). Unknown names receive the same empty list so
// the endpoint does not reveal whether an account exists.
func (s *Server) handleWebAuthnLoginOptions(w http.ResponseWriter, r *http.Request) {
	if !s.webAuthnEnabledOrReject(w, r) {
		return
	}
	var request webAuthnLoginOptionsRequest
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	name := strings.TrimSpace(request.Name)
	if name == "" {
		name = strings.TrimSpace(request.Username)
	}
	now := s.nowTime()
	challenge, err := webauthn.RandomChallenge()
	if err != nil {
		slog.Error("webauthn challenge generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn login")
		return
	}
	challengeHash, err := webauthn.ChallengeHash(challenge)
	if err != nil {
		slog.Error("webauthn challenge hashing failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn login")
		return
	}
	expiresAt := now.Add(s.webAuthnChallengeTTL)
	if err := s.store.CreateWebAuthnChallenge(r.Context(), challengeHash, challenge,
		store.WebAuthnPurposeLogin, "", expiresAt); err != nil {
		slog.Error("storing webauthn challenge failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start WebAuthn login")
		return
	}
	allow := []webauthn.CredentialDescriptor{}
	if name != "" {
		if user, findErr := s.store.FindUserByName(r.Context(), name); findErr == nil {
			if credentials, listErr := s.store.ListWebAuthnCredentials(r.Context(), user.ID); listErr == nil {
				allow = credentialDescriptors(credentials)
			} else {
				slog.Warn("listing webauthn credentials for login options failed", "error", listErr)
			}
		} else if !errors.Is(findErr, store.ErrUserNotFound) {
			slog.Warn("webauthn login options account lookup failed", "error", findErr)
		}
	}
	options := webauthn.AssertionOptions{
		RPID:             s.webAuthnRPIDFor(r),
		Challenge:        challenge,
		Timeout:          s.webAuthnChallengeTTL,
		AllowCredentials: allow,
		UserVerification: "preferred",
	}
	writeOK(w, map[string]any{
		"challenge":          challenge,
		"rp_id":              options.RPID,
		"rp_name":            s.webAuthnRPName,
		"timeout_ms":         int64(s.webAuthnChallengeTTL / time.Millisecond),
		"user_verification":  options.UserVerification,
		"allow_credentials":  allow,
		"expires_at":         expiresAt.Format(time.RFC3339),
		"public_key":         options.PublicKey(),
	})
}

type webAuthnAssertionRequest struct {
	ID                     string `json:"id"`
	RawID                  string `json:"rawId"`
	CredentialID           string `json:"credential_id"`
	ClientDataJSON         string `json:"clientDataJSON"`
	ClientDataJSONSnake    string `json:"client_data_json"`
	AuthenticatorData      string `json:"authenticatorData"`
	AuthenticatorDataSnake string `json:"authenticator_data"`
	Signature              string `json:"signature"`
	UserHandle             string `json:"userHandle"`
	UserHandleSnake        string `json:"user_handle"`
}

func (req webAuthnAssertionRequest) credentialID() string {
	for _, value := range []string{req.RawID, req.ID, req.CredentialID} {
		if trimmed := strings.TrimSpace(value); trimmed != "" {
			return trimmed
		}
	}
	return ""
}

func (req webAuthnAssertionRequest) clientDataJSON() string {
	if trimmed := strings.TrimSpace(req.ClientDataJSON); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(req.ClientDataJSONSnake)
}

func (req webAuthnAssertionRequest) authenticatorData() string {
	if trimmed := strings.TrimSpace(req.AuthenticatorData); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(req.AuthenticatorDataSnake)
}

func (req webAuthnAssertionRequest) userHandle() string {
	if trimmed := strings.TrimSpace(req.UserHandle); trimmed != "" {
		return trimmed
	}
	return strings.TrimSpace(req.UserHandleSnake)
}

// handleWebAuthnLoginVerify verifies a passkey assertion and creates a session.
// It validates the one-time challenge, credential lookup, origin/RP id,
// signature, signature counter (replay/rollback protection) and user handle,
// then runs the same session creation and audit path as a password login.
func (s *Server) handleWebAuthnLoginVerify(w http.ResponseWriter, r *http.Request) {
	if !s.webAuthnEnabledOrReject(w, r) {
		return
	}
	var request webAuthnAssertionRequest
	if !readJSONBody(w, r, 256*1024, &request) {
		return
	}
	now := s.nowTime()
	ip := clientIP(r)
	clientDataRaw, clientData, err := decodeWebAuthnClientData(request.clientDataJSON())
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		writeWebAuthnVerificationError(w, err)
		return
	}
	authenticatorDataRaw, err := webauthn.DecodeBase64URL(request.authenticatorData())
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		writeError(w, http.StatusBadRequest, webauthn.ErrCodeInvalidAssertion, "authenticatorData is not valid base64url")
		return
	}
	signatureRaw, err := webauthn.DecodeBase64URL(request.Signature)
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		writeError(w, http.StatusBadRequest, webauthn.ErrCodeSignatureInvalid, "signature is not valid base64url")
		return
	}
	credentialIDRaw, err := webauthn.DecodeBase64URL(request.credentialID())
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		writeError(w, http.StatusBadRequest, webauthn.ErrCodeInvalidAssertion, "credential id is not valid base64url")
		return
	}
	credentialID := webauthn.EncodeBase64URL(credentialIDRaw)
	userHandleRaw, _ := webauthn.DecodeBase64URL(request.userHandle())

	// The challenge is one-time and is consumed before signature verification;
	// a failed verification therefore burns the challenge and a replay of the
	// same response always fails with webauthn_challenge_invalid.
	challenge, err := s.consumeWebAuthnChallenge(r.Context(), clientData, store.WebAuthnPurposeLogin, "", now)
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		if webauthn.CodeOf(err) == "" {
			slog.Error("consuming webauthn challenge failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify WebAuthn login")
			return
		}
		writeWebAuthnVerificationError(w, err)
		return
	}
	credential, err := s.store.FindWebAuthnCredentialByCredentialID(r.Context(), credentialID)
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		if errors.Is(err, store.ErrWebAuthnCredentialNotFound) {
			writeError(w, http.StatusUnauthorized, "webauthn_credential_not_found",
				"the WebAuthn credential is unknown or has been revoked")
			return
		}
		slog.Error("webauthn credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify WebAuthn login")
		return
	}
	user, err := s.store.FindUserByID(r.Context(), credential.UserID)
	if err != nil {
		s.recordAudit(r.Context(), "webauthn", "webauthn_login_failed", "provider:webauthn", ip)
		writeError(w, http.StatusUnauthorized, "webauthn_credential_not_found",
			"the WebAuthn credential is unknown or has been revoked")
		return
	}
	lockKey := "webauthn:" + user.Name
	lock, lockErr := s.store.LoginLockStatus(r.Context(), lockKey, now)
	if lockErr != nil {
		slog.Error("webauthn login lock status failed", "error", lockErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
		return
	}
	if lock.Locked {
		s.recordAudit(r.Context(), user.Name, "login_locked", "provider:webauthn", ip)
		writeLoginLocked(w, lock.RetryAfter)
		return
	}
	storedPublicKey, err := webauthn.DecodeBase64URL(credential.PublicKey)
	if err != nil || len(storedPublicKey) == 0 {
		slog.Error("stored webauthn public key is invalid", "credential_id", credential.CredentialID)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify WebAuthn login")
		return
	}
	result, err := webauthn.VerifyAssertion(webauthn.AssertionInput{
		CredentialID:       credentialIDRaw,
		ClientDataJSON:     clientDataRaw,
		AuthenticatorData:  authenticatorDataRaw,
		Signature:          signatureRaw,
		UserHandle:         userHandleRaw,
		ExpectedChallenge:  challenge.Challenge,
		ExpectedRPID:       s.webAuthnRPIDFor(r),
		ExpectedOrigin:     s.webAuthnOriginFor(r),
		AllowedOrigins:     s.webAuthnOrigins,
		ExpectedUserHandle: []byte(user.ID),
		StoredPublicKey:    storedPublicKey,
		StoredSignCount:    storedSignCount(credential.SignCount),
	})
	if err != nil {
		slog.Warn("webauthn assertion verification failed", "user", user.Name, "error", err, "code", webauthn.CodeOf(err))
		failure, failureErr := s.store.RecordLoginFailure(r.Context(), lockKey, now,
			s.cfg.LoginMaxFailures, s.cfg.LoginLockDuration)
		s.recordAudit(r.Context(), user.Name, "webauthn_login_failed", "user:"+user.ID, ip)
		if failureErr != nil {
			slog.Warn("could not record webauthn login failure", "error", failureErr)
		}
		if failureErr == nil && failure.Locked {
			s.recordAudit(r.Context(), user.Name, "login_locked", "provider:webauthn", ip)
			writeLoginLocked(w, failure.RetryAfter)
			return
		}
		writeWebAuthnVerificationError(w, err)
		return
	}
	// Atomically advance the signature counter; a false result means a
	// concurrent request already consumed this counter (replay) or the
	// credential was revoked between lookup and update.
	updated, err := s.store.UpdateWebAuthnCredentialUsage(r.Context(), credential.CredentialID, int64(result.SignCount), now)
	if err != nil {
		slog.Error("updating webauthn credential usage failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete WebAuthn login")
		return
	}
	if !updated {
		s.recordAudit(r.Context(), user.Name, "webauthn_login_failed", "user:"+user.ID, ip)
		writeError(w, http.StatusUnauthorized, "webauthn_sign_count_regression",
			"the signature counter did not advance or the credential was revoked; the assertion was rejected")
		return
	}
	if err := s.store.ClearLoginFailures(r.Context(), lockKey); err != nil {
		slog.Warn("could not clear webauthn login failures", "error", err)
	}
	rawSession, sessionHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	expiresAt := now.Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(r.Context(), user.ID, sessionHash, expiresAt, ip, r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "webauthn_login_succeeded", "user:"+user.ID, ip)
	s.recordAudit(r.Context(), user.Name, "login_success", user.Name, ip)
	writeOK(w, map[string]any{
		"token":                   rawSession,
		"token_type":              "Bearer",
		"expires_at":              expiresAt.Format(time.RFC3339),
		"user":                    userPayload(user),
		"organization_id":         "",
		"provider":                "webauthn",
		"webauthn": map[string]any{
			"credential_id":  credential.CredentialID,
			"credential_name": credential.Name,
			"sign_count":     result.SignCount,
			"user_verified":  result.UserVerified,
			"user_present":   result.UserPresent,
			"backup_eligible": result.BackupEligible,
			"backup_state":   result.BackupState,
		},
		"mfa_enrollment_required": false,
		"mfa_policy_required":     s.mfaPolicyApplies(user),
	})
}

/* -------------------------------- revoke --------------------------------- */

type webAuthnRevokeRequest struct {
	ID           string `json:"id"`
	CredentialID string `json:"credential_id"`
	RawID        string `json:"rawId"`
}

// handleWebAuthnRevoke revokes one of the caller's credentials. It accepts the
// stored id (wa_...) or the base64url credential id. Revoked credentials can no
// longer be used for login and disappear from the credential list; the same
// authenticator may be registered again later.
func (s *Server) handleWebAuthnRevoke(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	var request webAuthnRevokeRequest
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	target := strings.TrimSpace(request.ID)
	if target == "" {
		target = strings.TrimSpace(request.CredentialID)
	}
	if target == "" {
		target = strings.TrimSpace(request.RawID)
	}
	if target == "" {
		target = strings.TrimSpace(r.PathValue("id"))
	}
	if target == "" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request", "id or credential_id is required")
		return
	}
	// Accept a padded/base64url credential id and normalise it to the stored
	// canonical form; stored ids (wa_...) are used verbatim.
	if !strings.HasPrefix(target, "wa_") {
		if raw, decodeErr := webauthn.DecodeBase64URL(target); decodeErr == nil {
			target = webauthn.EncodeBase64URL(raw)
		}
	}
	changed, err := s.store.RevokeWebAuthnCredential(r.Context(), user.ID, target, s.nowTime())
	if err != nil {
		slog.Error("revoking webauthn credential failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not revoke WebAuthn credential")
		return
	}
	if !changed {
		writeError(w, http.StatusNotFound, "not_found", "WebAuthn credential not found")
		return
	}
	s.recordAudit(r.Context(), user.Name, "webauthn_credential_revoked", "user:"+user.ID, clientIP(r))
	credentials, _ := s.store.ListWebAuthnCredentials(r.Context(), user.ID)
	payload := make([]map[string]any, 0, len(credentials))
	for _, item := range credentials {
		payload = append(payload, webAuthnCredentialPayload(item))
	}
	writeOK(w, map[string]any{
		"revoked":     true,
		"credentials": payload,
		"mfa_enrollment_required": s.mfaPolicyApplies(user) && !s.hasWebAuthnCredential(r.Context(), user.ID) && !s.totpEnabled(r.Context(), user.ID),
	})
}

// totpEnabled reports whether the account has TOTP MFA enabled (used only for
// informational response fields).
func (s *Server) totpEnabled(ctx context.Context, userID string) bool {
	credential, err := s.store.GetMFACredential(ctx, userID)
	return err == nil && credential.Enabled
}

func sanitizeWebAuthnTransports(transports []string) []string {
	if len(transports) == 0 {
		return nil
	}
	result := make([]string, 0, len(transports))
	seen := map[string]bool{}
	for _, transport := range transports {
		normalized := strings.ToLower(strings.TrimSpace(transport))
		if normalized == "" || seen[normalized] || !webAuthnAllowedTransports[normalized] {
			continue
		}
		seen[normalized] = true
		result = append(result, normalized)
		if len(result) >= 5 {
			break
		}
	}
	return result
}

// storedSignCount clamps a stored 64-bit signature counter into the uint32
// range used by the WebAuthn wire format.
func storedSignCount(value int64) uint32 {
	if value < 0 {
		return 0
	}
	if value > math.MaxUint32 {
		return math.MaxUint32
	}
	return uint32(value)
}
