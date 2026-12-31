package httpapi

import (
	"encoding/base64"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/webauthn"
)

const (
	testWebAuthnRPID   = "localhost"
	testWebAuthnOrigin = "http://localhost:18084"
)

// webAuthnTestEnv bundles a server configured for WebAuthn plus its fake store
// and an injectable clock.
type webAuthnTestEnv struct {
	server     *Server
	backend    *fakeStore
	adminToken string
	clock      *testClock
}

func newWebAuthnEnv(t *testing.T, configure func(*Config, *fakeStore)) *webAuthnTestEnv {
	t.Helper()
	clock := &testClock{current: time.Now().UTC().Truncate(time.Second)}
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, backend *fakeStore) {
		cfg.WebAuthnEnabled = true
		cfg.WebAuthnRPID = testWebAuthnRPID
		cfg.WebAuthnRPName = "RenameHub Test"
		cfg.WebAuthnOrigins = []string{testWebAuthnOrigin}
		cfg.WebAuthnChallengeTTL = 5 * time.Minute
		cfg.Now = clock.Now
		backend.now = clock.Now
		if configure != nil {
			configure(cfg, backend)
		}
	})
	return &webAuthnTestEnv{server: server, backend: backend, adminToken: adminToken, clock: clock}
}

func newWebAuthnAuthenticator(t *testing.T, alg int64, userID string) *webauthn.SoftwareAuthenticator {
	t.Helper()
	authenticator, err := webauthn.NewSoftwareAuthenticator(alg, testWebAuthnRPID, testWebAuthnOrigin, userID)
	if err != nil {
		t.Fatalf("new software authenticator: %v", err)
	}
	return authenticator
}

func registerChallenge(t *testing.T, env *webAuthnTestEnv, token, name string) string {
	t.Helper()
	body := map[string]any{}
	if name != "" {
		body["name"] = name
	}
	response := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/options", mustJSON(t, body), token)
	expectStatus(t, "webauthn register options", response, http.StatusOK)
	data := decodeData(t, response)
	challenge, _ := data["challenge"].(string)
	if challenge == "" {
		t.Fatalf("register options did not return a challenge: %s", response.Body.String())
	}
	if data["rp_id"] != testWebAuthnRPID {
		t.Fatalf("register options rp_id = %v, want %s", data["rp_id"], testWebAuthnRPID)
	}
	params, _ := data["pub_key_cred_params"].([]any)
	if len(params) != 2 {
		t.Fatalf("expected ES256 and RS256 in pub_key_cred_params: %v", data["pub_key_cred_params"])
	}
	return challenge
}

func attestationBody(response webauthn.AttestationResponse, name string, transports []string) map[string]any {
	body := map[string]any{
		"id":                response.ID,
		"rawId":             response.RawID,
		"type":              response.Type,
		"clientDataJSON":    response.ClientDataJSON,
		"attestationObject": response.AttestationObject,
	}
	if name != "" {
		body["name"] = name
	}
	if len(transports) > 0 {
		body["transports"] = transports
	}
	return body
}

// registerPasskey performs a complete registration ceremony for the token's
// account and returns the authenticator and the stored credential id.
func registerPasskey(t *testing.T, env *webAuthnTestEnv, token, userID, name string, alg int64) (*webauthn.SoftwareAuthenticator, string) {
	t.Helper()
	authenticator := newWebAuthnAuthenticator(t, alg, userID)
	challenge := registerChallenge(t, env, token, name)
	response, err := authenticator.Create(webauthn.CreateOptions{Challenge: challenge})
	if err != nil {
		t.Fatalf("create attestation: %v", err)
	}
	verify := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify",
		mustJSON(t, attestationBody(response, name, response.Transports)), token)
	expectStatus(t, "webauthn register verify", verify, http.StatusOK)
	data := decodeData(t, verify)
	credential, _ := data["credential"].(map[string]any)
	if credential == nil || credential["credential_id"] == "" {
		t.Fatalf("register verify payload missing credential: %s", verify.Body.String())
	}
	if data["registered"] != true {
		t.Fatalf("register verify did not report registered=true: %v", data)
	}
	return authenticator, credential["credential_id"].(string)
}

func loginChallenge(t *testing.T, env *webAuthnTestEnv, name string) string {
	t.Helper()
	body := map[string]any{}
	if name != "" {
		body["name"] = name
	}
	response := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/options", mustJSON(t, body), "")
	expectStatus(t, "webauthn login options", response, http.StatusOK)
	data := decodeData(t, response)
	challenge, _ := data["challenge"].(string)
	if challenge == "" {
		t.Fatalf("login options did not return a challenge: %s", response.Body.String())
	}
	return challenge
}

func assertionBody(response webauthn.AssertionResponse) map[string]any {
	return map[string]any{
		"id":                response.ID,
		"rawId":             response.RawID,
		"type":              response.Type,
		"clientDataJSON":    response.ClientDataJSON,
		"authenticatorData": response.AuthenticatorData,
		"signature":         response.Signature,
		"userHandle":        response.UserHandle,
	}
}

// assertWithOptions requests a fresh login challenge and signs it.
func assertWithOptions(t *testing.T, env *webAuthnTestEnv, name string, authenticator *webauthn.SoftwareAuthenticator, options webauthn.AssertOptions) map[string]any {
	t.Helper()
	options.Challenge = loginChallenge(t, env, name)
	response, err := authenticator.Assert(options)
	if err != nil {
		t.Fatalf("assert: %v", err)
	}
	return assertionBody(response)
}

func hasAuditEvent(backend *fakeStore, event string) bool {
	for _, recorded := range backend.events {
		if recorded.Event == event {
			return true
		}
	}
	return false
}

func credentialFromData(t *testing.T, recorder *httptest.ResponseRecorder, index int) map[string]any {
	t.Helper()
	credentials, ok := decodeData(t, recorder)["credentials"].([]any)
	if !ok || len(credentials) <= index {
		t.Fatalf("response has no credential at index %d: %s", index, recorder.Body.String())
	}
	return credentials[index].(map[string]any)
}

func TestWebAuthnRegisterLoginAndManagement(t *testing.T) {
	env := newWebAuthnEnv(t, nil)

	// Status before any registration.
	response := performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", env.adminToken)
	expectStatus(t, "webauthn status", response, http.StatusOK)
	data := decodeData(t, response)
	if data["available"] != true || data["enabled"] != true || data["supported"] != true {
		t.Fatalf("WebAuthn must be reported as available when enabled: %v", data)
	}
	if data["rp_id"] != testWebAuthnRPID || data["rp_name"] != "RenameHub Test" {
		t.Fatalf("unexpected RP configuration: %v", data)
	}
	if credentials, ok := data["credentials"].([]any); !ok || len(credentials) != 0 {
		t.Fatalf("expected no credentials initially: %v", data["credentials"])
	}
	if formats, ok := data["attestation_formats"].([]any); !ok || len(formats) != 2 {
		t.Fatalf("unexpected attestation_formats: %v", data["attestation_formats"])
	}

	// Register one ES256 and one RS256 credential for the admin account.
	es256, es256ID := registerPasskey(t, env, env.adminToken, "user-1", "YubiKey 5", webauthn.AlgES256)
	rs256, rs256ID := registerPasskey(t, env, env.adminToken, "user-1", "Windows Hello", webauthn.AlgRS256)
	if es256ID == rs256ID {
		t.Fatal("distinct authenticators must receive distinct credential ids")
	}

	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", env.adminToken)
	expectStatus(t, "webauthn status after registration", response, http.StatusOK)
	credentials := decodeData(t, response)["credentials"].([]any)
	if len(credentials) != 2 {
		t.Fatalf("expected 2 credentials, got %d", len(credentials))
	}
	first := credentials[0].(map[string]any)
	if first["alg"].(float64) != float64(webauthn.AlgES256) || first["alg_name"] != "ES256" {
		t.Fatalf("unexpected ES256 credential payload: %v", first)
	}
	second := credentials[1].(map[string]any)
	if second["alg"].(float64) != float64(webauthn.AlgRS256) || second["alg_name"] != "RS256" {
		t.Fatalf("unexpected RS256 credential payload: %v", second)
	}
	if first["name"] != "YubiKey 5" || second["name"] != "Windows Hello" {
		t.Fatalf("credential names were not stored: %v / %v", first["name"], second["name"])
	}

	// Login with the ES256 passkey; the login options must list both credentials.
	optionsResponse := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/options",
		mustJSON(t, map[string]any{"name": "admin"}), "")
	expectStatus(t, "login options", optionsResponse, http.StatusOK)
	optionsData := decodeData(t, optionsResponse)
	allow, _ := optionsData["allow_credentials"].([]any)
	if len(allow) != 2 {
		t.Fatalf("expected 2 allow_credentials for admin, got %v", optionsData["allow_credentials"])
	}
	challenge := optionsData["challenge"].(string)
	assertion, err := es256.Assert(webauthn.AssertOptions{Challenge: challenge, SignCount: 1})
	if err != nil {
		t.Fatalf("ES256 assert: %v", err)
	}
	login := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, assertionBody(assertion)), "")
	expectStatus(t, "ES256 passkey login", login, http.StatusOK)
	loginData := decodeData(t, login)
	token, _ := loginData["token"].(string)
	if token == "" {
		t.Fatalf("passkey login did not return a session token: %s", login.Body.String())
	}
	if loginData["provider"] != "webauthn" {
		t.Fatalf("expected provider=webauthn: %v", loginData["provider"])
	}
	passkeyInfo := loginData["webauthn"].(map[string]any)
	if passkeyInfo["credential_id"] != es256ID || passkeyInfo["sign_count"].(float64) != 1 {
		t.Fatalf("unexpected webauthn login payload: %v", passkeyInfo)
	}
	// The session issued by the passkey login works on normal API endpoints.
	me := performRequest(env.server, http.MethodGet, "/api/v1/auth/me", "", token)
	expectStatus(t, "me with passkey session", me, http.StatusOK)
	if decodeData(t, me)["name"] != "admin" {
		t.Fatalf("passkey session belongs to the wrong user: %s", me.Body.String())
	}

	// Login with the RS256 passkey.
	rs256Assertion := assertWithOptions(t, env, "admin", rs256, webauthn.AssertOptions{SignCount: 2})
	login = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, rs256Assertion), "")
	expectStatus(t, "RS256 passkey login", login, http.StatusOK)

	// Signature counters and last-used timestamps were persisted.
	stored, err := env.backend.ListWebAuthnCredentials(t.Context(), "user-1")
	if err != nil {
		t.Fatalf("list stored credentials: %v", err)
	}
	counters := map[string]int64{}
	for _, credential := range stored {
		counters[credential.CredentialID] = credential.SignCount
		if credential.LastUsedAt == nil {
			t.Fatalf("credential %s has no last_used_at", credential.CredentialID)
		}
	}
	if counters[es256ID] != 1 || counters[rs256ID] != 2 {
		t.Fatalf("unexpected stored sign counts: %v", counters)
	}

	// Revoke the ES256 credential by stored id; the revoked credential can no
	// longer be used and disappears from the list.
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", env.adminToken)
	expectStatus(t, "list before revoke", response, http.StatusOK)
	es256Record := credentialFromData(t, response, 0)
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/revoke",
		mustJSON(t, map[string]any{"id": es256Record["id"]}), env.adminToken)
	expectStatus(t, "revoke ES256 credential", response, http.StatusOK)
	if remaining := decodeData(t, response)["credentials"].([]any); len(remaining) != 1 {
		t.Fatalf("expected 1 credential after revoke, got %d", len(remaining))
	}
	revokedAssertion := assertWithOptions(t, env, "admin", es256, webauthn.AssertOptions{SignCount: 5})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, revokedAssertion), "")
	expectStatus(t, "login with revoked credential", response, http.StatusUnauthorized)
	expectErrorCode(t, "login with revoked credential", response, "webauthn_credential_not_found")

	// Revoke the RS256 credential via the REST alias (no body).
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", env.adminToken)
	expectStatus(t, "list before REST revoke", response, http.StatusOK)
	rs256Record := credentialFromData(t, response, 0)
	response = performRequest(env.server, http.MethodDelete, "/api/v1/auth/webauthn/credentials/"+rs256Record["id"].(string), "", env.adminToken)
	expectStatus(t, "revoke RS256 credential via DELETE", response, http.StatusOK)
	if remaining := decodeData(t, response)["credentials"].([]any); len(remaining) != 0 {
		t.Fatalf("expected 0 credentials after revoke, got %d", len(remaining))
	}

	// Re-registering a revoked authenticator revives it (same credential id,
	// fresh key material and counter reset to zero).
	revivedID, _ := registerPasskeyWithAuthenticator(t, env, env.adminToken, es256, "YubiKey 5 again")
	if revivedID != es256ID {
		t.Fatalf("re-registering the same authenticator should keep the credential id: %s vs %s", revivedID, es256ID)
	}
	revivedAssertion := assertWithOptions(t, env, "admin", es256, webauthn.AssertOptions{SignCount: 1})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, revivedAssertion), "")
	expectStatus(t, "login after re-registration", response, http.StatusOK)

	// Audit trail: registration, login, revocation and the standard login event.
	for _, event := range []string{"webauthn_registered", "webauthn_login_succeeded", "login_success", "webauthn_credential_revoked"} {
		if !hasAuditEvent(env.backend, event) {
			t.Fatalf("expected audit event %q", event)
		}
	}
	response = performRequest(env.server, http.MethodGet, "/api/v1/audit/verify", "", env.adminToken)
	expectStatus(t, "audit verify after webauthn", response, http.StatusOK)
	if decodeData(t, response)["valid"] != true {
		t.Fatalf("audit chain must stay valid: %s", response.Body.String())
	}

	// Health reports the feature switch.
	response = performRequest(env.server, http.MethodGet, "/api/v1/health", "", "")
	expectStatus(t, "health", response, http.StatusOK)
	if decodeData(t, response)["webauthn_enabled"] != true {
		t.Fatalf("health must report webauthn_enabled=true: %s", response.Body.String())
	}
}

func TestWebAuthnRegistrationNegatives(t *testing.T) {
	env := newWebAuthnEnv(t, nil)
	authenticator := newWebAuthnAuthenticator(t, webauthn.AlgES256, "user-1")

	attempt := func(label string, createOptions webauthn.CreateOptions, mutate func(map[string]any), wantStatus int, wantCode string) *httptest.ResponseRecorder {
		t.Helper()
		challenge := registerChallenge(t, env, env.adminToken, "negative")
		createOptions.Challenge = challenge
		response, err := authenticator.Create(createOptions)
		if err != nil {
			t.Fatalf("%s: create: %v", label, err)
		}
		body := attestationBody(response, "negative", nil)
		if mutate != nil {
			mutate(body)
		}
		verify := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify", mustJSON(t, body), env.adminToken)
		expectStatus(t, label, verify, wantStatus)
		if wantCode != "" {
			expectErrorCode(t, label, verify, wantCode)
		}
		return verify
	}

	attempt("wrong origin", webauthn.CreateOptions{Origin: "https://evil.example.com"}, nil,
		http.StatusBadRequest, "webauthn_origin_mismatch")
	attempt("wrong rp id", webauthn.CreateOptions{RPID: "evil.example.com"}, nil,
		http.StatusBadRequest, "webauthn_rp_id_mismatch")
	attempt("wrong type", webauthn.CreateOptions{Type: "webauthn.get"}, nil,
		http.StatusBadRequest, "webauthn_type_mismatch")
	attempt("user not present", webauthn.CreateOptions{Flags: webauthn.FlagUserVerified}, nil,
		http.StatusBadRequest, "webauthn_user_not_present")
	attempt("unsupported attestation format", webauthn.CreateOptions{Format: "fido-u2f"}, nil,
		http.StatusBadRequest, "webauthn_attestation_unsupported")
	attempt("malformed attestation object", webauthn.CreateOptions{}, func(body map[string]any) {
		body["attestationObject"] = base64.RawURLEncoding.EncodeToString([]byte{0xff, 0xff})
	}, http.StatusBadRequest, "webauthn_invalid_attestation")
	attempt("malformed client data", webauthn.CreateOptions{}, func(body map[string]any) {
		body["clientDataJSON"] = base64.RawURLEncoding.EncodeToString([]byte(`{"type":"webauthn.create"}`))
	}, http.StatusBadRequest, "webauthn_invalid_client_data")
	attempt("malformed base64 client data", webauthn.CreateOptions{}, func(body map[string]any) {
		body["clientDataJSON"] = "!!!not-base64!!!"
	}, http.StatusBadRequest, "webauthn_invalid_client_data")
	attempt("short credential id", webauthn.CreateOptions{CredentialID: []byte{1, 2, 3}}, nil,
		http.StatusBadRequest, "webauthn_invalid_attestation")

	// A challenge issued for one ceremony cannot be reused.
	challenge := registerChallenge(t, env, env.adminToken, "replay")
	response, err := authenticator.Create(webauthn.CreateOptions{Challenge: challenge})
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	body := attestationBody(response, "replay", nil)
	verify := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify", mustJSON(t, body), env.adminToken)
	expectStatus(t, "first registration", verify, http.StatusOK)
	replay := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify", mustJSON(t, body), env.adminToken)
	expectStatus(t, "replayed registration", replay, http.StatusUnauthorized)
	expectErrorCode(t, "replayed registration", replay, "webauthn_challenge_invalid")

	// A challenge presented by the client that was never issued is rejected.
	otherChallenge, err := webauthn.RandomChallenge()
	if err != nil {
		t.Fatalf("random challenge: %v", err)
	}
	response, err = authenticator.Create(webauthn.CreateOptions{Challenge: otherChallenge, CredentialID: []byte("another-credential-id-0001")})
	if err != nil {
		t.Fatalf("create with foreign challenge: %v", err)
	}
	foreign := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify",
		mustJSON(t, attestationBody(response, "foreign", nil)), env.adminToken)
	expectStatus(t, "foreign challenge", foreign, http.StatusUnauthorized)
	expectErrorCode(t, "foreign challenge", foreign, "webauthn_challenge_invalid")

	// The same authenticator cannot be registered twice while active.
	duplicateAuthenticator := newWebAuthnAuthenticator(t, webauthn.AlgES256, "user-1")
	_, _ = registerPasskeyWithAuthenticator(t, env, env.adminToken, duplicateAuthenticator, "first")
	duplicateChallenge := registerChallenge(t, env, env.adminToken, "second")
	duplicateResponse, err := duplicateAuthenticator.Create(webauthn.CreateOptions{Challenge: duplicateChallenge})
	if err != nil {
		t.Fatalf("create duplicate: %v", err)
	}
	duplicate := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify",
		mustJSON(t, attestationBody(duplicateResponse, "second", nil)), env.adminToken)
	expectStatus(t, "duplicate credential", duplicate, http.StatusConflict)
	expectErrorCode(t, "duplicate credential", duplicate, "webauthn_credential_exists")

	// Expired challenges are rejected with a distinct code and stay unconsumed
	// (a later fresh challenge still works).
	expiredAuthenticator := newWebAuthnAuthenticator(t, webauthn.AlgES256, "user-1")
	expiredChallenge := registerChallenge(t, env, env.adminToken, "expired")
	env.clock.Advance(6 * time.Minute)
	expiredResponse, err := expiredAuthenticator.Create(webauthn.CreateOptions{Challenge: expiredChallenge})
	if err != nil {
		t.Fatalf("create expired: %v", err)
	}
	expired := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify",
		mustJSON(t, attestationBody(expiredResponse, "expired", nil)), env.adminToken)
	expectStatus(t, "expired challenge", expired, http.StatusUnauthorized)
	expectErrorCode(t, "expired challenge", expired, "webauthn_challenge_expired")

	// Unauthenticated and invalid-name requests.
	anonymous := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/options", "{}", "")
	expectStatus(t, "anonymous register options", anonymous, http.StatusUnauthorized)
	longName := strings.Repeat("x", 65)
	longNameResponse := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/options",
		mustJSON(t, map[string]any{"name": longName}), env.adminToken)
	expectStatus(t, "long credential name", longNameResponse, http.StatusUnprocessableEntity)

	if !hasAuditEvent(env.backend, "webauthn_registration_failed") {
		t.Fatal("failed registrations must be audited")
	}
}

// registerPasskeyWithAuthenticator registers a specific authenticator instance.
func registerPasskeyWithAuthenticator(t *testing.T, env *webAuthnTestEnv, token string, authenticator *webauthn.SoftwareAuthenticator, name string) (string, *httptest.ResponseRecorder) {
	t.Helper()
	challenge := registerChallenge(t, env, token, name)
	response, err := authenticator.Create(webauthn.CreateOptions{Challenge: challenge})
	if err != nil {
		t.Fatalf("create attestation: %v", err)
	}
	verify := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/verify",
		mustJSON(t, attestationBody(response, name, nil)), token)
	expectStatus(t, "register "+name, verify, http.StatusOK)
	credential := decodeData(t, verify)["credential"].(map[string]any)
	return credential["credential_id"].(string), verify
}

func TestWebAuthnLoginNegatives(t *testing.T) {
	// Many negative assertions are exercised in one account; raise the lockout
	// threshold so the test is not dominated by the login lockout policy
	// (covered separately by TestWebAuthnLoginLockout).
	env := newWebAuthnEnv(t, func(cfg *Config, _ *fakeStore) {
		cfg.LoginMaxFailures = 100
	})
	passkey, passkeyID := registerPasskey(t, env, env.adminToken, "user-1", "Admin Passkey", webauthn.AlgES256)

	// Establish a non-zero counter first (stored 0 -> 5).
	first := assertWithOptions(t, env, "admin", passkey, webauthn.AssertOptions{SignCount: 5})
	response := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, first), "")
	expectStatus(t, "baseline passkey login", response, http.StatusOK)

	// Replaying the exact same assertion fails: the challenge is one-time.
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, first), "")
	expectStatus(t, "replayed assertion", response, http.StatusUnauthorized)
	expectErrorCode(t, "replayed assertion", response, "webauthn_challenge_invalid")

	loginAttempt := func(label string, name string, authenticator *webauthn.SoftwareAuthenticator, options webauthn.AssertOptions, mutate func(map[string]any), wantStatus int, wantCode string) *httptest.ResponseRecorder {
		t.Helper()
		body := assertWithOptions(t, env, name, authenticator, options)
		if mutate != nil {
			mutate(body)
		}
		verify := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, body), "")
		expectStatus(t, label, verify, wantStatus)
		if wantCode != "" {
			expectErrorCode(t, label, verify, wantCode)
		}
		return verify
	}

	// Signature counter rollback and replay: stored counter is 5.
	loginAttempt("sign count rollback", "admin", passkey, webauthn.AssertOptions{SignCount: 3},
		nil, http.StatusUnauthorized, "webauthn_sign_count_regression")
	loginAttempt("sign count equal", "admin", passkey, webauthn.AssertOptions{SignCount: 5},
		nil, http.StatusUnauthorized, "webauthn_sign_count_regression")
	loginAttempt("zero counter after non-zero", "admin", passkey, webauthn.AssertOptions{SignCount: 0, FixedCounter: true},
		nil, http.StatusUnauthorized, "webauthn_sign_count_regression")

	// Wrong origin / RP id / type.
	loginAttempt("wrong origin", "admin", passkey, webauthn.AssertOptions{Origin: "https://evil.example.com", SignCount: 6},
		nil, http.StatusBadRequest, "webauthn_origin_mismatch")
	loginAttempt("wrong rp id", "admin", passkey, webauthn.AssertOptions{RPID: "evil.example.com", SignCount: 6},
		nil, http.StatusBadRequest, "webauthn_rp_id_mismatch")
	loginAttempt("wrong type", "admin", passkey, webauthn.AssertOptions{Type: "webauthn.create", SignCount: 6},
		nil, http.StatusBadRequest, "webauthn_type_mismatch")

	// Tampered signature.
	loginAttempt("tampered signature", "admin", passkey, webauthn.AssertOptions{SignCount: 6}, func(body map[string]any) {
		raw, _ := webauthn.DecodeBase64URL(body["signature"].(string))
		raw[len(raw)-1] ^= 0xff
		body["signature"] = webauthn.EncodeBase64URL(raw)
	}, http.StatusBadRequest, "webauthn_signature_invalid")

	// Assertion signed by a different key.
	other := newWebAuthnAuthenticator(t, webauthn.AlgES256, "user-1")
	loginAttempt("foreign key", "admin", other, webauthn.AssertOptions{
		SignCount: 6, CredentialID: passkey.CredentialID, UserHandle: []byte("user-1"),
	}, nil, http.StatusBadRequest, "webauthn_signature_invalid")

	// User handle that does not belong to the credential owner.
	loginAttempt("wrong user handle", "admin", passkey, webauthn.AssertOptions{SignCount: 6, UserHandle: []byte("user-2")},
		nil, http.StatusBadRequest, "webauthn_user_handle_mismatch")

	// Unknown credential id (signed by an authenticator that was never registered).
	unknown := newWebAuthnAuthenticator(t, webauthn.AlgES256, "user-1")
	loginAttempt("unknown credential", "", unknown, webauthn.AssertOptions{SignCount: 6},
		nil, http.StatusUnauthorized, "webauthn_credential_not_found")

	// User presence flag missing.
	loginAttempt("user not present", "admin", passkey, webauthn.AssertOptions{SignCount: 6, Flags: webauthn.FlagUserVerified},
		nil, http.StatusBadRequest, "webauthn_user_not_present")

	// Malformed fields.
	loginAttempt("malformed authenticator data", "admin", passkey, webauthn.AssertOptions{SignCount: 6}, func(body map[string]any) {
		body["authenticatorData"] = base64.RawURLEncoding.EncodeToString([]byte{1, 2, 3})
	}, http.StatusBadRequest, "webauthn_invalid_assertion")
	loginAttempt("malformed signature base64", "admin", passkey, webauthn.AssertOptions{SignCount: 6}, func(body map[string]any) {
		body["signature"] = "!!!"
	}, http.StatusBadRequest, "webauthn_signature_invalid")

	// Expired challenge.
	challenge := loginChallenge(t, env, "admin")
	expiredAssertion, err := passkey.Assert(webauthn.AssertOptions{Challenge: challenge, SignCount: 6})
	if err != nil {
		t.Fatalf("assert expired: %v", err)
	}
	env.clock.Advance(6 * time.Minute)
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify",
		mustJSON(t, assertionBody(expiredAssertion)), "")
	expectStatus(t, "expired login challenge", response, http.StatusUnauthorized)
	expectErrorCode(t, "expired login challenge", response, "webauthn_challenge_expired")

	// The credential is still usable with a fresh challenge and a higher counter.
	fresh := assertWithOptions(t, env, "admin", passkey, webauthn.AssertOptions{SignCount: 6})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, fresh), "")
	expectStatus(t, "login after negative attempts", response, http.StatusOK)

	if !hasAuditEvent(env.backend, "webauthn_login_failed") {
		t.Fatal("failed passkey logins must be audited")
	}
	_ = passkeyID
}

func TestWebAuthnLoginLockout(t *testing.T) {
	env := newWebAuthnEnv(t, func(cfg *Config, _ *fakeStore) {
		cfg.LoginMaxFailures = 3
		cfg.LoginLockDuration = 10 * time.Minute
	})
	passkey, _ := registerPasskey(t, env, env.adminToken, "user-1", "Admin Passkey", webauthn.AlgES256)

	// Three failed assertions (bad signature) trip the account lockout.
	for attempt := 0; attempt < 3; attempt++ {
		body := assertWithOptions(t, env, "admin", passkey, webauthn.AssertOptions{SignCount: 5})
		raw, _ := webauthn.DecodeBase64URL(body["signature"].(string))
		raw[len(raw)-1] ^= 0xff
		body["signature"] = webauthn.EncodeBase64URL(raw)
		response := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, body), "")
		if attempt < 2 {
			expectStatus(t, "failed assertion before lock", response, http.StatusBadRequest)
		} else {
			expectStatus(t, "failed assertion triggering lock", response, http.StatusTooManyRequests)
			expectErrorCode(t, "failed assertion triggering lock", response, "login_locked")
		}
	}
	// Even a valid assertion is rejected while the account is locked.
	lockedBody := assertWithOptions(t, env, "admin", passkey, webauthn.AssertOptions{SignCount: 5})
	response := performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, lockedBody), "")
	expectStatus(t, "valid assertion while locked", response, http.StatusTooManyRequests)
	expectErrorCode(t, "valid assertion while locked", response, "login_locked")
	if !hasAuditEvent(env.backend, "login_locked") {
		t.Fatal("lockout must be audited")
	}
}

func TestWebAuthnMFAIntegration(t *testing.T) {
	env := newWebAuthnEnv(t, func(cfg *Config, _ *fakeStore) {
		cfg.MFARequiredRoles = []string{"admin"}
	})

	// The admin is subject to the MFA policy: password login returns a session
	// flagged with enrollment_required and business endpoints are blocked.
	adminLogin := performRequest(env.server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	expectStatus(t, "admin password login", adminLogin, http.StatusOK)
	adminData := decodeData(t, adminLogin)
	if adminData["mfa_enrollment_required"] != true {
		t.Fatalf("expected mfa_enrollment_required=true: %v", adminData)
	}
	blockedToken := adminData["token"].(string)
	response := performRequest(env.server, http.MethodGet, "/api/v1/users", "", blockedToken)
	expectStatus(t, "policy-blocked endpoint", response, http.StatusForbidden)
	expectErrorCode(t, "policy-blocked endpoint", response, "mfa_enrollment_required")

	// Registering a passkey is an exempt path and satisfies the policy.
	passkey, _ := registerPasskey(t, env, blockedToken, "user-1", "Admin Passkey", webauthn.AlgES256)
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/me", "", blockedToken)
	expectStatus(t, "me after passkey registration", response, http.StatusOK)
	response = performRequest(env.server, http.MethodGet, "/api/v1/users", "", blockedToken)
	expectStatus(t, "policy satisfied by passkey", response, http.StatusOK)

	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/mfa", "", blockedToken)
	expectStatus(t, "mfa status", response, http.StatusOK)
	mfaData := decodeData(t, response)
	if mfaData["webauthn_available"] != true || mfaData["webauthn_credentials"].(float64) != 1 || mfaData["enrollment_required"] != false {
		t.Fatalf("unexpected MFA status with passkey: %v", mfaData)
	}
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/sso/status", "", "")
	expectStatus(t, "sso status", response, http.StatusOK)
	if decodeData(t, response)["webauthn_available"] != true {
		t.Fatalf("sso status must report webauthn_available=true: %s", response.Body.String())
	}

	// Revoking the only passkey re-applies the enrollment policy.
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", blockedToken)
	expectStatus(t, "list credentials", response, http.StatusOK)
	credentialID := credentialFromData(t, response, 0)["credential_id"].(string)
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/revoke",
		mustJSON(t, map[string]any{"credential_id": credentialID}), blockedToken)
	expectStatus(t, "revoke only passkey", response, http.StatusOK)
	if decodeData(t, response)["mfa_enrollment_required"] != true {
		t.Fatalf("revoking the only passkey must re-require enrollment: %s", response.Body.String())
	}
	// /auth/me stays exempt so the console can render the enrollment banner,
	// while business endpoints are blocked again.
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/me", "", blockedToken)
	expectStatus(t, "me after revoking only passkey", response, http.StatusOK)
	response = performRequest(env.server, http.MethodGet, "/api/v1/users", "", blockedToken)
	expectStatus(t, "users after revoking only passkey", response, http.StatusForbidden)
	expectErrorCode(t, "users after revoking only passkey", response, "mfa_enrollment_required")

	// Re-register the passkey so the admin is compliant again.
	passkey, _ = registerPasskey(t, env, blockedToken, "user-1", "Admin Passkey 2", webauthn.AlgES256)

	// An operator with a passkey and TOTP enabled: passkey login remains a
	// complete login (possession + user verification), TOTP still works for
	// password logins.
	operator, operatorToken := addUserAndLogin(t, env.server, env.backend, "passkeyop", RoleOperator)
	setup := performRequest(env.server, http.MethodPost, "/api/v1/auth/mfa/setup", "", operatorToken)
	expectStatus(t, "operator mfa setup", setup, http.StatusOK)
	secret := decodeData(t, setup)["secret"].(string)
	enable := performRequest(env.server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret), "generate_recovery_codes": false}), operatorToken)
	expectStatus(t, "operator mfa enable", enable, http.StatusOK)

	operatorPasskey, _ := registerPasskey(t, env, operatorToken, operator.ID, "Operator Passkey", webauthn.AlgRS256)
	operatorLogin := assertWithOptions(t, env, "passkeyop", operatorPasskey, webauthn.AssertOptions{SignCount: 1})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, operatorLogin), "")
	expectStatus(t, "passkey login for TOTP-enabled account", response, http.StatusOK)
	if decodeData(t, response)["provider"] != "webauthn" {
		t.Fatalf("unexpected provider: %s", response.Body.String())
	}
	// Password login still requires TOTP for the same account.
	passwordLogin := performRequest(env.server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "passkeyop", "pass": "test-password"}), "")
	expectStatus(t, "password login for TOTP-enabled account", passwordLogin, http.StatusOK)
	if decodeData(t, passwordLogin)["mfa_required"] != true {
		t.Fatalf("password login must still require TOTP: %s", passwordLogin.Body.String())
	}

	// Administrator MFA reset revokes the operator's passkey as well.
	response = performRequest(env.server, http.MethodPost, "/api/v1/users/"+operator.ID+"/mfa/reset", "{}", env.adminToken)
	expectStatus(t, "admin mfa reset", response, http.StatusOK)
	if decodeData(t, response)["webauthn_credentials_revoked"].(float64) != 1 {
		t.Fatalf("mfa reset must revoke passkeys: %s", response.Body.String())
	}
	afterReset := assertWithOptions(t, env, "passkeyop", operatorPasskey, webauthn.AssertOptions{SignCount: 2})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, afterReset), "")
	expectStatus(t, "login after mfa reset", response, http.StatusUnauthorized)
	expectErrorCode(t, "login after mfa reset", response, "webauthn_credential_not_found")
	if !hasAuditEvent(env.backend, "webauthn_credentials_revoked") {
		t.Fatal("mfa reset must audit revoked passkeys")
	}
	_ = passkey
}

func TestWebAuthnCredentialIsolation(t *testing.T) {
	env := newWebAuthnEnv(t, nil)
	// Admin registers a passkey.
	adminPasskey, _ := registerPasskey(t, env, env.adminToken, "user-1", "Admin Passkey", webauthn.AlgES256)
	// Operator registers a passkey.
	operator, operatorToken := addUserAndLogin(t, env.server, env.backend, "passkeyuser", RoleOperator)
	operatorPasskey, operatorCredentialID := registerPasskey(t, env, operatorToken, operator.ID, "Operator Passkey", webauthn.AlgES256)

	// Each account only sees its own credentials.
	response := performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", operatorToken)
	expectStatus(t, "operator credential list", response, http.StatusOK)
	if credentials := decodeData(t, response)["credentials"].([]any); len(credentials) != 1 {
		t.Fatalf("operator must see exactly own credential: %v", credentials)
	}
	response = performRequest(env.server, http.MethodGet, "/api/v1/auth/webauthn", "", env.adminToken)
	expectStatus(t, "admin credential list", response, http.StatusOK)
	if credentials := decodeData(t, response)["credentials"].([]any); len(credentials) != 1 {
		t.Fatalf("admin must see exactly own credential: %v", credentials)
	}

	// Admin cannot revoke another account's credential (and the credential is
	// not disclosed): both stored id and credential id yield 404.
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/revoke",
		mustJSON(t, map[string]any{"credential_id": operatorCredentialID}), env.adminToken)
	expectStatus(t, "cross-account revoke by credential id", response, http.StatusNotFound)
	expectErrorCode(t, "cross-account revoke by credential id", response, "not_found")
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/revoke",
		mustJSON(t, map[string]any{"id": "wa_0002"}), env.adminToken)
	expectStatus(t, "cross-account revoke by stored id", response, http.StatusNotFound)

	// The operator's credential is still active and usable.
	operatorLogin := assertWithOptions(t, env, "passkeyuser", operatorPasskey, webauthn.AssertOptions{SignCount: 1})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, operatorLogin), "")
	expectStatus(t, "operator passkey login", response, http.StatusOK)
	if decodeData(t, response)["user"].(map[string]any)["name"] != "passkeyuser" {
		t.Fatalf("passkey login resolved the wrong account: %s", response.Body.String())
	}

	// An operator's authenticator cannot sign for the admin's credential.
	forged := assertWithOptions(t, env, "admin", operatorPasskey, webauthn.AssertOptions{
		SignCount: 9, CredentialID: adminPasskey.CredentialID, UserHandle: []byte("user-1"),
	})
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/login/verify", mustJSON(t, forged), "")
	expectStatus(t, "forged admin assertion", response, http.StatusBadRequest)
	expectErrorCode(t, "forged admin assertion", response, "webauthn_signature_invalid")

	// Unauthenticated management endpoints are rejected.
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/revoke",
		mustJSON(t, map[string]any{"credential_id": operatorCredentialID}), "")
	expectStatus(t, "anonymous revoke", response, http.StatusUnauthorized)
	response = performRequest(env.server, http.MethodPost, "/api/v1/auth/webauthn/register/options", "{}", "")
	expectStatus(t, "anonymous register options", response, http.StatusUnauthorized)
}
