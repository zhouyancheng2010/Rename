package httpapi

import (
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/json"
	"encoding/pem"
	"math/big"
	"net/http"
	"net/http/httptest"
	"net/url"
	"regexp"
	"strings"
	"sync"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/ldapclient"
	"renamehub.local/control-plane/internal/saml"
)

/* ------------------------------- helpers ---------------------------------- */

func saveProviderAPI(t *testing.T, server *Server, adminToken, providerType string, config map[string]any, enabled bool) *httptest.ResponseRecorder {
	t.Helper()
	return performRequest(server, http.MethodPut, "/api/v1/auth/providers/"+providerType,
		mustJSON(t, map[string]any{"enabled": enabled, "config": config}), adminToken)
}

func performFormRequest(server *Server, method, path string, form url.Values) *httptest.ResponseRecorder {
	request := httptest.NewRequest(method, path, strings.NewReader(form.Encode()))
	request.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	recorder := httptest.NewRecorder()
	server.ServeHTTP(recorder, request)
	return recorder
}

func redirectLocation(t *testing.T, recorder *httptest.ResponseRecorder, wantStatus int) *url.URL {
	t.Helper()
	if recorder.Code != wantStatus {
		t.Fatalf("expected status %d, got %d; body=%s", wantStatus, recorder.Code, recorder.Body.String())
	}
	location := recorder.Header().Get("Location")
	if location == "" {
		t.Fatalf("missing Location header; body=%s", recorder.Body.String())
	}
	parsed, err := url.Parse(location)
	if err != nil {
		t.Fatalf("invalid Location %q: %v", location, err)
	}
	return parsed
}

func auditContainsEvent(backend *fakeStore, event string) bool {
	for _, stored := range backend.events {
		if stored.Event == event {
			return true
		}
	}
	return false
}

func writeTestJSON(w http.ResponseWriter, payload any) {
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(payload)
}

func exchangeSSOCode(t *testing.T, server *Server, rawCode string) map[string]any {
	t.Helper()
	response := performRequest(server, http.MethodPost, "/api/v1/auth/sso/exchange",
		mustJSON(t, map[string]any{"code": rawCode}), "")
	expectStatus(t, "sso exchange", response, http.StatusOK)
	return decodeData(t, response)
}

/* --------------------------------- OIDC ----------------------------------- */

type testOIDCIdP struct {
	server *httptest.Server
	key    *rsa.PrivateKey
	kid    string

	mu            sync.Mutex
	idToken       string
	tokenRequests []url.Values
}

func newTestOIDCIdP(t *testing.T) *testOIDCIdP {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate rsa key: %v", err)
	}
	idp := &testOIDCIdP{key: key, kid: "kid-1"}
	mux := http.NewServeMux()
	mux.HandleFunc("/.well-known/openid-configuration", func(w http.ResponseWriter, r *http.Request) {
		base := idp.server.URL
		writeTestJSON(w, map[string]any{
			"issuer":                 base,
			"authorization_endpoint": base + "/authorize",
			"token_endpoint":         base + "/token",
			"jwks_uri":               base + "/jwks",
		})
	})
	mux.HandleFunc("/jwks", func(w http.ResponseWriter, r *http.Request) {
		publicKey := idp.key.PublicKey
		writeTestJSON(w, map[string]any{"keys": []map[string]any{{
			"kty": "RSA", "kid": idp.kid, "use": "sig", "alg": "RS256",
			"n": base64.RawURLEncoding.EncodeToString(publicKey.N.Bytes()),
			"e": base64.RawURLEncoding.EncodeToString(big.NewInt(int64(publicKey.E)).Bytes()),
		}}})
	})
	mux.HandleFunc("/token", func(w http.ResponseWriter, r *http.Request) {
		_ = r.ParseForm()
		idp.mu.Lock()
		idp.tokenRequests = append(idp.tokenRequests, r.PostForm)
		token := idp.idToken
		idp.mu.Unlock()
		if r.PostForm.Get("code") != "good-code" || r.PostForm.Get("code_verifier") == "" {
			http.Error(w, "invalid_grant", http.StatusBadRequest)
			return
		}
		writeTestJSON(w, map[string]any{"access_token": "at", "id_token": token, "token_type": "Bearer", "expires_in": 300})
	})
	idp.server = httptest.NewServer(mux)
	t.Cleanup(idp.server.Close)
	return idp
}

func (idp *testOIDCIdP) setIDToken(token string) {
	idp.mu.Lock()
	defer idp.mu.Unlock()
	idp.idToken = token
}

func (idp *testOIDCIdP) signIDToken(t *testing.T, nonce string, extra map[string]any) string {
	t.Helper()
	claims := map[string]any{
		"iss":                idp.server.URL,
		"sub":                "subject-alice",
		"aud":                "renamehub",
		"exp":                time.Now().Add(10 * time.Minute).Unix(),
		"iat":                time.Now().Add(-time.Minute).Unix(),
		"nonce":              nonce,
		"email":              "alice@example.com",
		"email_verified":     true,
		"name":               "Alice Example",
		"preferred_username": "alice",
	}
	for key, value := range extra {
		claims[key] = value
	}
	headerJSON, _ := json.Marshal(map[string]any{"alg": "RS256", "typ": "JWT", "kid": idp.kid})
	payloadJSON, _ := json.Marshal(claims)
	signingInput := base64.RawURLEncoding.EncodeToString(headerJSON) + "." + base64.RawURLEncoding.EncodeToString(payloadJSON)
	digest := sha256.Sum256([]byte(signingInput))
	signature, err := rsa.SignPKCS1v15(rand.Reader, idp.key, crypto.SHA256, digest[:])
	if err != nil {
		t.Fatalf("sign id token: %v", err)
	}
	return signingInput + "." + base64.RawURLEncoding.EncodeToString(signature)
}

func oidcProviderConfig(issuer string, autoCreate bool) map[string]any {
	return map[string]any{
		"issuer":        issuer,
		"client_id":     "renamehub",
		"client_secret": "top-secret",
		"redirect_uri":  "http://127.0.0.1:18082/api/v1/auth/oidc/callback",
		"scopes":        []string{"openid", "profile", "email"},
		"auto_create":   autoCreate,
		"default_role":  "operator",
	}
}

// startOIDCLogin calls GET /auth/oidc/login and returns the authorization URL
// query parameters (state, nonce, code_challenge).
func startOIDCLogin(t *testing.T, server *Server) url.Values {
	t.Helper()
	response := performRequest(server, http.MethodGet, "/api/v1/auth/oidc/login", "", "")
	location := redirectLocation(t, response, http.StatusFound)
	query := location.Query()
	if query.Get("state") == "" || query.Get("nonce") == "" || query.Get("code_challenge") == "" {
		t.Fatalf("authorization redirect is missing PKCE/state parameters: %s", location.String())
	}
	if query.Get("code_challenge_method") != "S256" || query.Get("response_type") != "code" {
		t.Fatalf("unexpected authorization parameters: %v", query)
	}
	return query
}

func TestOIDCLoginAutoProvisionAndExchange(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	idp := newTestOIDCIdP(t)
	response := saveProviderAPI(t, server, adminToken, "oidc", oidcProviderConfig(idp.server.URL, true), true)
	expectStatus(t, "save oidc provider", response, http.StatusOK)

	// Login redirects to the authorization endpoint and persists one-time state.
	authorizeQuery := startOIDCLogin(t, server)
	if len(backend.ssoStates) != 1 {
		t.Fatalf("expected one pending SSO state, got %d", len(backend.ssoStates))
	}
	for _, state := range backend.ssoStates {
		if state.Provider != "oidc" || state.CodeVerifier == "" || state.Nonce != authorizeQuery.Get("nonce") {
			t.Fatalf("unexpected stored state: %+v", state)
		}
	}

	// Callback exchanges the code, verifies the ID token and redirects with a
	// one-time exchange code.
	idp.setIDToken(idp.signIDToken(t, authorizeQuery.Get("nonce"), nil))
	callback := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(authorizeQuery.Get("state"))+"&code=good-code", "", "")
	location := redirectLocation(t, callback, http.StatusFound)
	rawCode := location.Query().Get("sso_code")
	if location.Path != "/" || rawCode == "" || location.Query().Get("sso_error") != "" {
		t.Fatalf("unexpected callback redirect: %s", location.String())
	}
	if len(backend.ssoStates) != 0 {
		t.Fatalf("state was not consumed: %d left", len(backend.ssoStates))
	}
	// The token endpoint received the PKCE verifier and client secret.
	idp.mu.Lock()
	if len(idp.tokenRequests) != 1 || idp.tokenRequests[0].Get("client_secret") != "top-secret" ||
		idp.tokenRequests[0].Get("code_verifier") == "" {
		t.Fatalf("unexpected token requests: %+v", idp.tokenRequests)
	}
	idp.mu.Unlock()

	data := exchangeSSOCode(t, server, rawCode)
	token, _ := data["token"].(string)
	user, _ := data["user"].(map[string]any)
	if token == "" || data["provider"] != "oidc" || data["mfa_required"] != nil {
		t.Fatalf("unexpected exchange payload: %v", data)
	}
	if user["name"] != "alice" || user["role"] != RoleOperator || user["display_name"] != "Alice Example" {
		t.Fatalf("unexpected provisioned user: %v", user)
	}
	if _, ok := backend.users["alice"]; !ok {
		t.Fatal("user was not provisioned")
	}
	// The exchange code is one-time.
	replay := performRequest(server, http.MethodPost, "/api/v1/auth/sso/exchange",
		mustJSON(t, map[string]any{"code": rawCode}), "")
	expectStatus(t, "replay exchange code", replay, http.StatusUnauthorized)
	expectErrorCode(t, "replay exchange code", replay, "invalid_sso_code")

	// The issued token is a normal control-plane session.
	me := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", token)
	expectStatus(t, "sso session /auth/me", me, http.StatusOK)
	if decodeData(t, me)["name"] != "alice" {
		t.Fatalf("unexpected /auth/me: %s", me.Body.String())
	}
	for _, event := range []string{"user_sso_provisioned", "sso_login_succeeded", "login_success"} {
		if !auditContainsEvent(backend, event) {
			t.Fatalf("missing audit event %q", event)
		}
	}
	// Replay of the callback state is rejected without leaking details.
	replayedCallback := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(authorizeQuery.Get("state"))+"&code=good-code", "", "")
	replayLocation := redirectLocation(t, replayedCallback, http.StatusFound)
	if replayLocation.Query().Get("sso_error") != "sso_state_invalid" {
		t.Fatalf("replayed callback should redirect with sso_state_invalid: %s", replayLocation.String())
	}
}

func TestOIDCLoginExistingUserRejectedTokenAndAutoCreateSwitch(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	idp := newTestOIDCIdP(t)
	response := saveProviderAPI(t, server, adminToken, "oidc", oidcProviderConfig(idp.server.URL, true), true)
	expectStatus(t, "save oidc provider", response, http.StatusOK)

	// A tampered ID token is rejected with a generic error code.
	query := startOIDCLogin(t, server)
	validToken := idp.signIDToken(t, query.Get("nonce"), nil)
	idp.setIDToken(validToken[:len(validToken)-6] + "AAAAAA")
	callback := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location := redirectLocation(t, callback, http.StatusFound)
	if location.Query().Get("sso_error") != "sso_failed" {
		t.Fatalf("tampered token should produce sso_failed: %s", location.String())
	}
	if len(backend.users) != 1 {
		t.Fatalf("no user should be provisioned on a failed login: %v", backend.users)
	}
	if !auditContainsEvent(backend, "sso_login_failed") {
		t.Fatal("missing sso_login_failed audit event")
	}

	// IdP-reported errors map to a generic access denied code.
	query = startOIDCLogin(t, server)
	denied := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&error=access_denied", "", "")
	deniedLocation := redirectLocation(t, denied, http.StatusFound)
	if deniedLocation.Query().Get("sso_error") != "sso_access_denied" {
		t.Fatalf("idp error should map to sso_access_denied: %s", deniedLocation.String())
	}

	// auto_create=false refuses unknown accounts.
	config := oidcProviderConfig(idp.server.URL, false)
	response = saveProviderAPI(t, server, adminToken, "oidc", config, true)
	expectStatus(t, "save oidc provider without auto_create", response, http.StatusOK)
	query = startOIDCLogin(t, server)
	idp.setIDToken(idp.signIDToken(t, query.Get("nonce"), map[string]any{"email": "bob@example.com", "preferred_username": "bob", "name": "Bob"}))
	callback = performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location = redirectLocation(t, callback, http.StatusFound)
	if location.Query().Get("sso_error") != "sso_account_not_found" {
		t.Fatalf("unknown account with auto_create=false should redirect sso_account_not_found: %s", location.String())
	}
	if _, exists := backend.users["bob"]; exists {
		t.Fatal("bob must not be provisioned when auto_create=false")
	}

	// An existing local account is linked, not duplicated. default_role may
	// only be operator or auditor: requesting admin is rejected at config time,
	// so SSO can never mint administrators.
	config = oidcProviderConfig(idp.server.URL, true)
	config["default_role"] = "admin"
	response = saveProviderAPI(t, server, adminToken, "oidc", config, true)
	expectStatus(t, "save oidc provider default admin", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "save oidc provider default admin", response, "invalid_provider")
	config["default_role"] = "auditor"
	response = saveProviderAPI(t, server, adminToken, "oidc", config, true)
	expectStatus(t, "save oidc provider default auditor", response, http.StatusOK)
	query = startOIDCLogin(t, server)
	idp.setIDToken(idp.signIDToken(t, query.Get("nonce"), map[string]any{"email": "admin@example.com", "preferred_username": "admin", "name": "Admin via SSO"}))
	callback = performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location = redirectLocation(t, callback, http.StatusFound)
	rawCode := location.Query().Get("sso_code")
	if rawCode == "" {
		t.Fatalf("expected sso_code: %s", location.String())
	}
	data := exchangeSSOCode(t, server, rawCode)
	user := data["user"].(map[string]any)
	if user["name"] != "admin" || user["role"] != RoleAdmin {
		t.Fatalf("existing admin should keep its role: %v", user)
	}
	if len(backend.users) != 1 {
		t.Fatalf("existing account must not be duplicated: %d users", len(backend.users))
	}
	// An unknown account is provisioned with the configured default role
	// (auditor here), never admin.
	query = startOIDCLogin(t, server)
	idp.setIDToken(idp.signIDToken(t, query.Get("nonce"), map[string]any{"email": "carol@example.com", "preferred_username": "carol", "name": "Carol"}))
	callback = performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location = redirectLocation(t, callback, http.StatusFound)
	data = exchangeSSOCode(t, server, location.Query().Get("sso_code"))
	if data["user"].(map[string]any)["role"] != RoleAuditor {
		t.Fatalf("default_role=auditor should be applied to new accounts: %v", data["user"])
	}
}

func TestOIDCLoginNotEnabledAndMFA(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	// Not configured: login endpoint reports sso_not_enabled and status is off.
	response := performRequest(server, http.MethodGet, "/api/v1/auth/oidc/login", "", "")
	expectStatus(t, "oidc login without provider", response, http.StatusConflict)
	expectErrorCode(t, "oidc login without provider", response, "sso_not_enabled")

	idp := newTestOIDCIdP(t)
	response = saveProviderAPI(t, server, adminToken, "oidc", oidcProviderConfig(idp.server.URL, true), true)
	expectStatus(t, "save oidc provider", response, http.StatusOK)

	// First login provisions alice.
	query := startOIDCLogin(t, server)
	idp.setIDToken(idp.signIDToken(t, query.Get("nonce"), nil))
	callback := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location := redirectLocation(t, callback, http.StatusFound)
	data := exchangeSSOCode(t, server, location.Query().Get("sso_code"))
	aliceToken := data["token"].(string)

	// Enroll MFA for alice.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", "", aliceToken)
	expectStatus(t, "alice mfa setup", response, http.StatusOK)
	secret := decodeData(t, response)["secret"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), aliceToken)
	expectStatus(t, "alice mfa enable", response, http.StatusOK)

	// A second SSO login must still require the second factor.
	query = startOIDCLogin(t, server)
	idp.setIDToken(idp.signIDToken(t, query.Get("nonce"), nil))
	callback = performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	location = redirectLocation(t, callback, http.StatusFound)
	data = exchangeSSOCode(t, server, location.Query().Get("sso_code"))
	if data["mfa_required"] != true {
		t.Fatalf("MFA-enabled account must get an MFA challenge after SSO: %v", data)
	}
	mfaToken := data["mfa_token"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": mfaToken, "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "sso mfa verify", response, http.StatusOK)
	if decodeData(t, response)["token"] == "" {
		t.Fatal("mfa verify did not return a session token")
	}
	if !auditContainsEvent(backend, "mfa_verified") {
		t.Fatal("missing mfa_verified audit event")
	}
}

/* --------------------------------- SAML ----------------------------------- */

type testSAMLIdP struct {
	cert    *x509.Certificate
	key     *rsa.PrivateKey
	certPEM string
}

func newTestSAMLIdP(t *testing.T) *testSAMLIdP {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate rsa key: %v", err)
	}
	now := time.Now().UTC()
	template := &x509.Certificate{
		SerialNumber:          big.NewInt(7),
		Subject:               pkix.Name{CommonName: "RenameHub Test SAML IdP"},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create cert: %v", err)
	}
	certificate, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse cert: %v", err)
	}
	return &testSAMLIdP{
		cert:    certificate,
		key:     key,
		certPEM: string(pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})),
	}
}

type testSAMLResponseOptions struct {
	ResponseID   string
	AssertionID  string
	IdPEntity    string
	SPEntity     string
	ACSURL       string
	InResponseTo string
	NameID       string
	Attributes   map[string]string
	Now          time.Time
	StatusCode   string
	SignAssertion bool
	SignResponse  bool
	Tamper        func(string) string
}

func buildTestSAMLResponse(t *testing.T, idp *testSAMLIdP, options testSAMLResponseOptions) string {
	t.Helper()
	now := options.Now
	if now.IsZero() {
		now = time.Now().UTC()
	}
	if options.StatusCode == "" {
		options.StatusCode = saml.StatusSuccess
	}
	notBefore := now.Add(-time.Minute).UTC().Format(time.RFC3339)
	notOnOrAfter := now.Add(5 * time.Minute).UTC().Format(time.RFC3339)
	issueInstant := now.UTC().Format(time.RFC3339)
	names := make([]string, 0, len(options.Attributes))
	for name := range options.Attributes {
		names = append(names, name)
	}
	// Deterministic attribute order.
	for i := 0; i < len(names); i++ {
		for j := i + 1; j < len(names); j++ {
			if names[j] < names[i] {
				names[i], names[j] = names[j], names[i]
			}
		}
	}
	var attributesXML strings.Builder
	if len(names) > 0 {
		attributesXML.WriteString("<saml:AttributeStatement>")
		for _, name := range names {
			attributesXML.WriteString(`<saml:Attribute Name="` + name + `"><saml:AttributeValue>` + options.Attributes[name] + `</saml:AttributeValue></saml:Attribute>`)
		}
		attributesXML.WriteString("</saml:AttributeStatement>")
	}
	assertion := `<saml:Assertion xmlns:saml="` + saml.NSAssertion + `" ID="` + options.AssertionID + `" Version="2.0" IssueInstant="` + issueInstant + `">` +
		`<saml:Issuer>` + options.IdPEntity + `</saml:Issuer>` +
		`<saml:Subject><saml:NameID Format="` + saml.NameIDFormatEmail + `">` + options.NameID + `</saml:NameID>` +
		`<saml:SubjectConfirmation Method="urn:oasis:names:tc:SAML:2.0:cm:bearer">` +
		`<saml:SubjectConfirmationData InResponseTo="` + options.InResponseTo + `" Recipient="` + options.ACSURL + `" NotOnOrAfter="` + notOnOrAfter + `"/>` +
		`</saml:SubjectConfirmation></saml:Subject>` +
		`<saml:Conditions NotBefore="` + notBefore + `" NotOnOrAfter="` + notOnOrAfter + `">` +
		`<saml:AudienceRestriction><saml:Audience>` + options.SPEntity + `</saml:Audience></saml:AudienceRestriction></saml:Conditions>` +
		`<saml:AuthnStatement AuthnInstant="` + issueInstant + `" SessionIndex="_session1"/>` +
		attributesXML.String() +
		`</saml:Assertion>`
	responseXML := `<samlp:Response xmlns:samlp="` + saml.NSProtocol + `" xmlns:saml="` + saml.NSAssertion + `" ID="` + options.ResponseID + `" Version="2.0" IssueInstant="` + issueInstant + `" Destination="` + options.ACSURL + `" InResponseTo="` + options.InResponseTo + `">` +
		`<saml:Issuer>` + options.IdPEntity + `</saml:Issuer>` +
		`<samlp:Status><samlp:StatusCode Value="` + options.StatusCode + `"/></samlp:Status>` +
		assertion +
		`</samlp:Response>`
	if options.SignAssertion {
		position := strings.LastIndex(responseXML, "</saml:Assertion>")
		responseXML = testSignSAML(t, idp, responseXML, options.AssertionID, position)
	}
	if options.SignResponse {
		openEnd := strings.IndexByte(responseXML, '>')
		responseXML = testSignSAML(t, idp, responseXML, options.ResponseID, openEnd+1)
	}
	if options.Tamper != nil {
		responseXML = options.Tamper(responseXML)
	}
	return responseXML
}

func testSignSAML(t *testing.T, idp *testSAMLIdP, xmlDocument, referenceID string, insertAt int) string {
	t.Helper()
	const (
		excC14N       = "http://www.w3.org/2001/10/xml-exc-c14n#"
		rsaSHA256     = "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256"
		sha256URI     = "http://www.w3.org/2001/04/xmlenc#sha256"
		envelopedURI  = "http://www.w3.org/2000/09/xmldsig#enveloped-signature"
	)
	doc, err := saml.ParseDocument([]byte(xmlDocument))
	if err != nil {
		t.Fatalf("parse saml doc for signing: %v", err)
	}
	target := saml.FindByID(doc.Root, referenceID)
	if target == nil {
		t.Fatalf("saml reference target %q not found", referenceID)
	}
	digest := sha256.Sum256(saml.Canonicalize(target, saml.ExcC14N))
	signedInfoInner := `<ds:CanonicalizationMethod Algorithm="` + excC14N + `"/>` +
		`<ds:SignatureMethod Algorithm="` + rsaSHA256 + `"/>` +
		`<ds:Reference URI="#` + referenceID + `">` +
		`<ds:Transforms><ds:Transform Algorithm="` + envelopedURI + `"/><ds:Transform Algorithm="` + excC14N + `"/></ds:Transforms>` +
		`<ds:DigestMethod Algorithm="` + sha256URI + `"/>` +
		`<ds:DigestValue>` + base64.StdEncoding.EncodeToString(digest[:]) + `</ds:DigestValue>` +
		`</ds:Reference>`
	signedInfoXML := `<ds:SignedInfo xmlns:ds="` + saml.NSDSig + `">` + signedInfoInner + `</ds:SignedInfo>`
	signedInfoDoc, err := saml.ParseDocument([]byte(signedInfoXML))
	if err != nil {
		t.Fatalf("parse signed info: %v", err)
	}
	hashed := sha256.Sum256(saml.Canonicalize(signedInfoDoc.Root, saml.ExcC14N))
	signature, err := rsa.SignPKCS1v15(rand.Reader, idp.key, crypto.SHA256, hashed[:])
	if err != nil {
		t.Fatalf("sign signed info: %v", err)
	}
	signatureXML := `<ds:Signature xmlns:ds="` + saml.NSDSig + `">` + signedInfoXML +
		`<ds:SignatureValue>` + base64.StdEncoding.EncodeToString(signature) + `</ds:SignatureValue></ds:Signature>`
	return xmlDocument[:insertAt] + signatureXML + xmlDocument[insertAt:]
}

const (
	testSAMLIdPEntity = "https://idp.example.com/entity"
	testSAMLSPEntity  = "https://cp.example.com/sp"
	testSAMLACSURL    = "http://127.0.0.1:18082/api/v1/auth/saml/callback"
)

func samlProviderConfig(idp *testSAMLIdP, autoCreate bool) map[string]any {
	return map[string]any{
		"entity_id":         testSAMLIdPEntity,
		"sso_url":           "https://idp.example.com/sso",
		"certificate":       idp.certPEM,
		"sp_entity_id":      testSAMLSPEntity,
		"acs_url":           testSAMLACSURL,
		"attribute_mapping": map[string]any{"email": "mail", "name": "displayName", "username": "uid"},
		"auto_create":       autoCreate,
		"default_role":      "operator",
	}
}

// startSAMLLogin calls GET /auth/saml/login and returns the decoded request id
// and RelayState.
func startSAMLLogin(t *testing.T, server *Server) (requestID, relayState, authnRequestXML string) {
	t.Helper()
	response := performRequest(server, http.MethodGet, "/api/v1/auth/saml/login", "", "")
	location := redirectLocation(t, response, http.StatusFound)
	query := location.Query()
	relayState = query.Get("RelayState")
	encodedRequest := query.Get("SAMLRequest")
	if relayState == "" || encodedRequest == "" {
		t.Fatalf("SAML redirect missing RelayState/SAMLRequest: %s", location.String())
	}
	authnRequestXML, err := saml.DecodeAuthnRequest(encodedRequest)
	if err != nil {
		t.Fatalf("decode AuthnRequest: %v", err)
	}
	match := regexp.MustCompile(`ID="([^"]+)"`).FindStringSubmatch(authnRequestXML)
	if len(match) != 2 {
		t.Fatalf("AuthnRequest missing ID: %s", authnRequestXML)
	}
	return match[1], relayState, authnRequestXML
}

func postSAMLResponse(server *Server, samlResponse, relayState string) *httptest.ResponseRecorder {
	form := url.Values{}
	form.Set("SAMLResponse", base64.StdEncoding.EncodeToString([]byte(samlResponse)))
	form.Set("RelayState", relayState)
	return performFormRequest(server, http.MethodPost, "/api/v1/auth/saml/callback", form)
}

func TestSAMLLoginAssertionSignedAndExchange(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	idp := newTestSAMLIdP(t)
	response := saveProviderAPI(t, server, adminToken, "saml", samlProviderConfig(idp, true), true)
	expectStatus(t, "save saml provider", response, http.StatusOK)

	requestID, relayState, authnRequestXML := startSAMLLogin(t, server)
	if !strings.Contains(authnRequestXML, `AssertionConsumerServiceURL="`+testSAMLACSURL+`"`) ||
		!strings.Contains(authnRequestXML, `<saml:Issuer>`+testSAMLSPEntity+`</saml:Issuer>`) {
		t.Fatalf("unexpected AuthnRequest: %s", authnRequestXML)
	}
	if len(backend.ssoStates) != 1 {
		t.Fatalf("expected one pending SAML state, got %d", len(backend.ssoStates))
	}

	samlResponse := buildTestSAMLResponse(t, idp, testSAMLResponseOptions{
		ResponseID:   "_resp1",
		AssertionID:  "_assert1",
		IdPEntity:    testSAMLIdPEntity,
		SPEntity:     testSAMLSPEntity,
		ACSURL:       testSAMLACSURL,
		InResponseTo: requestID,
		NameID:       "alice@example.com",
		Attributes:   map[string]string{"mail": "alice@example.com", "displayName": "Alice Example", "uid": "alice"},
		SignAssertion: true,
	})
	callback := postSAMLResponse(server, samlResponse, relayState)
	location := redirectLocation(t, callback, http.StatusFound)
	rawCode := location.Query().Get("sso_code")
	if rawCode == "" {
		t.Fatalf("unexpected SAML callback redirect: %s", location.String())
	}
	data := exchangeSSOCode(t, server, rawCode)
	user := data["user"].(map[string]any)
	if user["name"] != "alice" || user["role"] != RoleOperator || data["provider"] != "saml" {
		t.Fatalf("unexpected SAML login payload: %v", data)
	}
	if _, ok := backend.users["alice"]; !ok {
		t.Fatal("SAML user was not provisioned")
	}
	if !auditContainsEvent(backend, "sso_login_succeeded") || !auditContainsEvent(backend, "login_success") {
		t.Fatal("missing SSO audit events")
	}
	// The exchange code is one-time.
	replay := performRequest(server, http.MethodPost, "/api/v1/auth/sso/exchange",
		mustJSON(t, map[string]any{"code": rawCode}), "")
	expectStatus(t, "replay saml exchange code", replay, http.StatusUnauthorized)
}

func TestSAMLLoginResponseSignedAndMetadata(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	idp := newTestSAMLIdP(t)
	// Configure SAML through inline IdP metadata instead of explicit sso_url +
	// certificate, and with response-level signing.
	metadataXML := `<md:EntityDescriptor xmlns:md="` + saml.NSMetadata + `" xmlns:ds="` + saml.NSDSig + `" entityID="` + testSAMLIdPEntity + `">` +
		`<md:IDPSSODescriptor protocolSupportEnumeration="urn:oasis:names:tc:SAML:2.0:protocol">` +
		`<md:KeyDescriptor use="signing"><ds:KeyInfo><ds:X509Data><ds:X509Certificate>` + base64.StdEncoding.EncodeToString(idp.cert.Raw) + `</ds:X509Certificate></ds:X509Data></ds:KeyInfo></md:KeyDescriptor>` +
		`<md:SingleSignOnService Binding="` + saml.BindingHTTPRedirect + `" Location="https://idp.example.com/sso"/>` +
		`</md:IDPSSODescriptor></md:EntityDescriptor>`
	config := map[string]any{
		"entity_id":         testSAMLIdPEntity,
		"idp_metadata":      metadataXML,
		"sp_entity_id":      testSAMLSPEntity,
		"acs_url":           testSAMLACSURL,
		"attribute_mapping": map[string]any{"email": "mail", "name": "displayName", "username": "uid"},
		"auto_create":       true,
	}
	response := saveProviderAPI(t, server, adminToken, "saml", config, true)
	expectStatus(t, "save saml provider with metadata", response, http.StatusOK)

	// SP metadata endpoint is public and reflects the configured SP values.
	spMetadata := performRequest(server, http.MethodGet, "/api/v1/auth/saml/metadata", "", "")
	expectStatus(t, "sp metadata", spMetadata, http.StatusOK)
	if !strings.Contains(spMetadata.Body.String(), `entityID="`+testSAMLSPEntity+`"`) ||
		!strings.Contains(spMetadata.Body.String(), testSAMLACSURL) {
		t.Fatalf("unexpected SP metadata: %s", spMetadata.Body.String())
	}

	requestID, relayState, _ := startSAMLLogin(t, server)
	samlResponse := buildTestSAMLResponse(t, idp, testSAMLResponseOptions{
		ResponseID:   "_resp2",
		AssertionID:  "_assert2",
		IdPEntity:    testSAMLIdPEntity,
		SPEntity:     testSAMLSPEntity,
		ACSURL:       testSAMLACSURL,
		InResponseTo: requestID,
		NameID:       "bob@example.com",
		Attributes:   map[string]string{"mail": "bob@example.com", "displayName": "Bob Example", "uid": "bob"},
		SignResponse: true,
	})
	callback := postSAMLResponse(server, samlResponse, relayState)
	location := redirectLocation(t, callback, http.StatusFound)
	data := exchangeSSOCode(t, server, location.Query().Get("sso_code"))
	if data["user"].(map[string]any)["name"] != "bob" {
		t.Fatalf("unexpected SAML metadata-login user: %v", data)
	}
	if _, ok := backend.users["bob"]; !ok {
		t.Fatal("bob was not provisioned")
	}
}

func TestSAMLLoginRejectsInvalidResponses(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	idp := newTestSAMLIdP(t)
	response := saveProviderAPI(t, server, adminToken, "saml", samlProviderConfig(idp, true), true)
	expectStatus(t, "save saml provider", response, http.StatusOK)

	validOptions := func(requestID string) testSAMLResponseOptions {
		return testSAMLResponseOptions{
			ResponseID:   "_resp3",
			AssertionID:  "_assert3",
			IdPEntity:    testSAMLIdPEntity,
			SPEntity:     testSAMLSPEntity,
			ACSURL:       testSAMLACSURL,
			InResponseTo: requestID,
			NameID:       "alice@example.com",
			Attributes:   map[string]string{"mail": "alice@example.com", "uid": "alice"},
			SignAssertion: true,
		}
	}

	cases := []struct {
		name      string
		build     func(requestID string) string
		wantError string
	}{
		{
			name: "tampered assertion",
			build: func(requestID string) string {
				options := validOptions(requestID)
				options.Tamper = func(document string) string {
					return strings.Replace(document, "alice@example.com", "mallory@example.com", 1)
				}
				return buildTestSAMLResponse(t, idp, options)
			},
			wantError: "sso_failed",
		},
		{
			name: "unsigned response",
			build: func(requestID string) string {
				options := validOptions(requestID)
				options.SignAssertion = false
				return buildTestSAMLResponse(t, idp, options)
			},
			wantError: "sso_failed",
		},
		{
			name: "idp error status",
			build: func(requestID string) string {
				options := validOptions(requestID)
				options.StatusCode = "urn:oasis:names:tc:SAML:2.0:status:Responder"
				return buildTestSAMLResponse(t, idp, options)
			},
			wantError: "sso_access_denied",
		},
		{
			name: "wrong audience",
			build: func(requestID string) string {
				options := validOptions(requestID)
				options.SPEntity = "https://other-sp.example.com"
				return buildTestSAMLResponse(t, idp, options)
			},
			wantError: "sso_failed",
		},
		{
			name: "wrong request correlation",
			build: func(requestID string) string {
				options := validOptions(requestID)
				options.InResponseTo = "_other-request"
				return buildTestSAMLResponse(t, idp, options)
			},
			wantError: "sso_failed",
		},
		{
			name: "wrong certificate",
			build: func(requestID string) string {
				other := newTestSAMLIdP(t)
				options := validOptions(requestID)
				options.SignAssertion = false
				options.SignResponse = true
				// Signed by another IdP key; the configured certificate must reject it.
				document := buildTestSAMLResponse(t, other, options)
				return document
			},
			wantError: "sso_failed",
		},
	}
	for _, testCase := range cases {
		t.Run(testCase.name, func(t *testing.T) {
			requestID, relayState, _ := startSAMLLogin(t, server)
			callback := postSAMLResponse(server, testCase.build(requestID), relayState)
			location := redirectLocation(t, callback, http.StatusFound)
			if got := location.Query().Get("sso_error"); got != testCase.wantError {
				t.Fatalf("%s: expected sso_error=%q, got %q (%s)", testCase.name, testCase.wantError, got, location.String())
			}
		})
	}

	// Wrong RelayState / replayed state is rejected.
	requestID, relayState, _ := startSAMLLogin(t, server)
	validResponse := buildTestSAMLResponse(t, idp, validOptions(requestID))
	wrongRelay := postSAMLResponse(server, validResponse, "not-the-relay-state")
	location := redirectLocation(t, wrongRelay, http.StatusFound)
	if location.Query().Get("sso_error") != "sso_state_invalid" {
		t.Fatalf("wrong relay state should be sso_state_invalid: %s", location.String())
	}
	// The valid RelayState is still usable once; replaying it afterwards fails.
	first := postSAMLResponse(server, validResponse, relayState)
	firstLocation := redirectLocation(t, first, http.StatusFound)
	if firstLocation.Query().Get("sso_code") == "" {
		t.Fatalf("expected a successful SAML callback: %s", firstLocation.String())
	}
	replay := postSAMLResponse(server, validResponse, relayState)
	replayLocation := redirectLocation(t, replay, http.StatusFound)
	if replayLocation.Query().Get("sso_error") != "sso_state_invalid" {
		t.Fatalf("replayed relay state should be sso_state_invalid: %s", replayLocation.String())
	}
	if len(backend.users) != 2 {
		t.Fatalf("expected admin + alice, got %d users", len(backend.users))
	}
	if !auditContainsEvent(backend, "sso_login_failed") {
		t.Fatal("missing sso_login_failed audit event")
	}
}

/* --------------------------------- LDAP ----------------------------------- */

func newTestLDAPServer(t *testing.T) *ldapclient.MockServer {
	t.Helper()
	server, err := ldapclient.NewMockServer(nil)
	if err != nil {
		t.Fatalf("start mock ldap: %v", err)
	}
	t.Cleanup(server.Close)
	server.ServiceDN = "cn=svc,dc=test"
	server.ServicePass = "svc-secret"
	server.Users["uid=alice,ou=people,dc=test"] = "alice-pass"
	server.Users["uid=bob,ou=people,dc=test"] = "bob-pass"
	server.Entries = []ldapclient.MockEntry{
		{
			DN: "uid=alice,ou=people,dc=test",
			Attributes: map[string][]string{
				"uid": {"alice"}, "mail": {"alice@example.com"}, "displayName": {"Alice Example"},
			},
		},
		{
			DN: "uid=bob,ou=people,dc=test",
			Attributes: map[string][]string{
				"uid": {"bob"}, "mail": {"bob@example.com"}, "displayName": {"Bob Example"},
			},
		},
	}
	return server
}

func ldapProviderConfig(server *ldapclient.MockServer, autoCreate bool, defaultRole string) map[string]any {
	return map[string]any{
		"url":               server.URL(false),
		"bind_dn":           "cn=svc,dc=test",
		"bind_password":     "svc-secret",
		"base_dn":           "ou=people,dc=test",
		"user_filter":       "(uid={username})",
		"attribute_mapping": map[string]any{"username": "uid", "email": "mail", "display_name": "displayName"},
		"auto_create":       autoCreate,
		"default_role":      defaultRole,
		"timeout_seconds":   5,
	}
}

func TestLDAPLoginFlow(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	directory := newTestLDAPServer(t)
	response := saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "operator"), true)
	expectStatus(t, "save ldap provider", response, http.StatusOK)
	if provider := decodeData(t, response)["provider"].(map[string]any); provider["login_enabled"] != true {
		t.Fatalf("ldap provider should be login-enabled: %v", provider)
	}

	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "alice-pass"}), "")
	expectStatus(t, "ldap login", response, http.StatusOK)
	data := decodeData(t, response)
	token, _ := data["token"].(string)
	user, _ := data["user"].(map[string]any)
	if token == "" || data["provider"] != "ldap" || user["name"] != "alice" || user["role"] != RoleOperator {
		t.Fatalf("unexpected ldap login payload: %v", data)
	}
	if user["display_name"] != "Alice Example" {
		t.Fatalf("display name mapping failed: %v", user)
	}
	me := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", token)
	expectStatus(t, "ldap session /auth/me", me, http.StatusOK)
	if !auditContainsEvent(backend, "login_success") || !auditContainsEvent(backend, "sso_login_succeeded") {
		t.Fatal("missing LDAP login audit events")
	}

	// Wrong password and unknown users get the same generic 401.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "wrong"}), "")
	expectStatus(t, "ldap wrong password", response, http.StatusUnauthorized)
	expectErrorCode(t, "ldap wrong password", response, "invalid_credentials")
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "nobody", "password": "whatever"}), "")
	expectStatus(t, "ldap unknown user", response, http.StatusUnauthorized)
	expectErrorCode(t, "ldap unknown user", response, "invalid_credentials")
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": ""}), "")
	expectStatus(t, "ldap empty password", response, http.StatusUnauthorized)

	// A second user is provisioned with the configured default role.
	response = saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "auditor"), true)
	expectStatus(t, "save ldap provider auditor default", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"name": "bob", "pass": "bob-pass"}), "")
	expectStatus(t, "ldap bob login", response, http.StatusOK)
	if user := decodeData(t, response)["user"].(map[string]any); user["name"] != "bob" || user["role"] != RoleAuditor {
		t.Fatalf("unexpected bob: %v", user)
	}

	// auto_create=false rejects unprovisioned directory users.
	response = saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, false, "operator"), true)
	expectStatus(t, "save ldap provider no auto_create", response, http.StatusOK)
	directory.Users["uid=carol,ou=people,dc=test"] = "carol-pass"
	directory.Entries = append(directory.Entries, ldapclient.MockEntry{
		DN: "uid=carol,ou=people,dc=test",
		Attributes: map[string][]string{"uid": {"carol"}, "mail": {"carol@example.com"}, "displayName": {"Carol"}},
	})
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "carol", "password": "carol-pass"}), "")
	expectStatus(t, "ldap unprovisioned user", response, http.StatusForbidden)
	expectErrorCode(t, "ldap unprovisioned user", response, "ldap_account_not_provisioned")
}

func TestLDAPLoginUnavailableAndLockout(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.LoginMaxFailures = 2
		cfg.LoginLockDuration = time.Minute
	})
	directory := newTestLDAPServer(t)
	response := saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "operator"), true)
	expectStatus(t, "save ldap provider", response, http.StatusOK)

	// Wrong service credentials make the directory unavailable (503), not a
	// credential failure.
	broken := ldapProviderConfig(directory, true, "operator")
	broken["bind_password"] = "wrong-service-secret"
	response = saveProviderAPI(t, server, adminToken, "ldap", broken, true)
	expectStatus(t, "save broken ldap provider", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "alice-pass"}), "")
	expectStatus(t, "ldap unavailable", response, http.StatusServiceUnavailable)
	expectErrorCode(t, "ldap unavailable", response, "ldap_unavailable")

	// Restore working config and verify the lockout after repeated failures.
	response = saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "operator"), true)
	expectStatus(t, "restore ldap provider", response, http.StatusOK)
	first := performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "bad"}), "")
	expectStatus(t, "ldap first failure", first, http.StatusUnauthorized)
	second := performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "bad"}), "")
	expectStatus(t, "ldap second failure locks", second, http.StatusTooManyRequests)
	expectErrorCode(t, "ldap second failure locks", second, "login_locked")
	// Even the correct password is rejected while locked.
	locked := performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "alice-pass"}), "")
	expectStatus(t, "ldap locked correct password", locked, http.StatusTooManyRequests)
	if !auditContainsEvent(backend, "login_locked") {
		t.Fatal("missing login_locked audit event")
	}
}

func TestLDAPLoginWithMFA(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	directory := newTestLDAPServer(t)
	response := saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "operator"), true)
	expectStatus(t, "save ldap provider", response, http.StatusOK)

	// First login provisions alice.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "alice-pass"}), "")
	expectStatus(t, "ldap first login", response, http.StatusOK)
	token := decodeData(t, response)["token"].(string)
	// Enroll MFA.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", "", token)
	expectStatus(t, "ldap user mfa setup", response, http.StatusOK)
	secret := decodeData(t, response)["secret"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), token)
	expectStatus(t, "ldap user mfa enable", response, http.StatusOK)

	// Next LDAP login returns an MFA challenge instead of a session.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
		mustJSON(t, map[string]any{"username": "alice", "password": "alice-pass"}), "")
	expectStatus(t, "ldap login with mfa", response, http.StatusOK)
	data := decodeData(t, response)
	if data["mfa_required"] != true || data["mfa_token"] == "" || data["token"] != nil {
		t.Fatalf("expected MFA challenge, got %v", data)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": data["mfa_token"], "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "ldap mfa verify", response, http.StatusOK)
	if decodeData(t, response)["token"] == "" {
		t.Fatal("mfa verify did not return a token")
	}
	if !auditContainsEvent(backend, "mfa_verified") {
		t.Fatal("missing mfa_verified audit event")
	}
}

/* --------------------------- MFA encryption / recovery -------------------- */

func TestMFAEncryptionRecoveryCodesAndEnforcement(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.MFAEncryptionKey = "0123456789abcdef0123456789abcdef"
		cfg.MFARequiredRoles = []string{"admin"}
	})
	// Login reports that enrollment is required for the admin role.
	loginResponse := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	expectStatus(t, "admin login with policy", loginResponse, http.StatusOK)
	loginData := decodeData(t, loginResponse)
	if loginData["mfa_enrollment_required"] != true || loginData["mfa_policy_required"] != true {
		t.Fatalf("expected mfa_enrollment_required on login: %v", loginData)
	}
	adminToken = loginData["token"].(string)
	// Business endpoints are blocked until MFA is enrolled.
	blocked := performRequest(server, http.MethodGet, "/api/v1/users", "", adminToken)
	expectStatus(t, "users blocked before enrollment", blocked, http.StatusForbidden)
	expectErrorCode(t, "users blocked before enrollment", blocked, "mfa_enrollment_required")
	me := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", adminToken)
	expectStatus(t, "me exempt from enrollment", me, http.StatusOK)

	statusResponse := performRequest(server, http.MethodGet, "/api/v1/auth/mfa", "", adminToken)
	expectStatus(t, "mfa status", statusResponse, http.StatusOK)
	statusData := decodeData(t, statusResponse)
	if statusData["enrollment_required"] != true || statusData["encryption_configured"] != true ||
		statusData["policy"].(map[string]any)["enforced"] != true {
		t.Fatalf("unexpected mfa status: %v", statusData)
	}
	// Public SSO status also advertises the policy (no secrets).
	ssoStatus := performRequest(server, http.MethodGet, "/api/v1/auth/sso/status", "", "")
	expectStatus(t, "sso status with mfa policy", ssoStatus, http.StatusOK)
	if policy := decodeData(t, ssoStatus)["mfa_policy"].(map[string]any); policy["enforced"] != true {
		t.Fatalf("sso status should expose mfa policy: %v", policy)
	}

	// Setup stores the TOTP seed encrypted at rest.
	response := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", "", adminToken)
	expectStatus(t, "mfa setup", response, http.StatusOK)
	setupData := decodeData(t, response)
	secret := setupData["secret"].(string)
	if setupData["secret_encrypted"] != true {
		t.Fatalf("setup should report encrypted storage: %v", setupData)
	}
	stored := backend.mfa["user-1"].Secret
	if !strings.HasPrefix(stored, "enc:v1:") || strings.Contains(stored, secret) {
		t.Fatalf("stored MFA secret is not encrypted: %q", stored)
	}

	// Enable with a TOTP code; recovery codes are generated once.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), adminToken)
	expectStatus(t, "mfa enable", response, http.StatusOK)
	enableData := decodeData(t, response)
	recoveryCodes, _ := enableData["recovery_codes"].([]any)
	if len(recoveryCodes) != 10 {
		t.Fatalf("expected 10 recovery codes, got %v", enableData["recovery_codes"])
	}
	if len(backend.recoveryCodes["user-1"]) != 10 {
		t.Fatalf("expected 10 stored recovery hashes, got %d", len(backend.recoveryCodes["user-1"]))
	}
	for _, item := range backend.recoveryCodes["user-1"] {
		if strings.Contains(item.hash, "admin") || len(item.hash) < 32 {
			t.Fatalf("recovery codes must be stored as salted hashes: %q", item.hash)
		}
	}
	// Enrollment satisfied: business endpoints work again.
	expectStatus(t, "users after enrollment", performRequest(server, http.MethodGet, "/api/v1/users", "", adminToken), http.StatusOK)

	// Logout and log in again: the second step accepts a recovery code.
	expectStatus(t, "logout", performRequest(server, http.MethodPost, "/api/v1/auth/logout", "{}", adminToken), http.StatusOK)
	loginResponse = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	expectStatus(t, "admin login with mfa", loginResponse, http.StatusOK)
	loginData = decodeData(t, loginResponse)
	if loginData["mfa_required"] != true {
		t.Fatalf("expected MFA challenge: %v", loginData)
	}
	firstCode := recoveryCodes[0].(string)
	verifyResponse := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": loginData["mfa_token"], "code": firstCode}), "")
	expectStatus(t, "recovery code verify", verifyResponse, http.StatusOK)
	verifyData := decodeData(t, verifyResponse)
	if verifyData["used_recovery_code"] != true || verifyData["recovery_codes_remaining"].(float64) != 9 {
		t.Fatalf("unexpected recovery verify payload: %v", verifyData)
	}
	recoveryToken := verifyData["token"].(string)
	expectStatus(t, "recovery session /auth/me", performRequest(server, http.MethodGet, "/api/v1/auth/me", "", recoveryToken), http.StatusOK)
	if !auditContainsEvent(backend, "mfa_recovery_code_used") {
		t.Fatal("missing mfa_recovery_code_used audit event")
	}

	// Reusing the same recovery code fails.
	loginResponse = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	loginData = decodeData(t, loginResponse)
	reused := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": loginData["mfa_token"], "code": firstCode}), "")
	expectStatus(t, "reused recovery code", reused, http.StatusUnauthorized)
	expectErrorCode(t, "reused recovery code", reused, "invalid_mfa_code")
	// TOTP still works for the same (still valid) challenge? The failed attempt
	// incremented attempts but the challenge remains usable.
	totpVerify := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": loginData["mfa_token"], "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "totp verify after recovery failure", totpVerify, http.StatusOK)
	adminToken = decodeData(t, totpVerify)["token"].(string)

	// Regenerate recovery codes with a TOTP code; old codes are invalidated.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/recovery-codes",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), adminToken)
	expectStatus(t, "regenerate recovery codes", response, http.StatusOK)
	regenerated := decodeData(t, response)["recovery_codes"].([]any)
	if len(regenerated) != 10 {
		t.Fatalf("expected 10 regenerated codes: %v", regenerated)
	}
	oldSecondCode := recoveryCodes[1].(string)
	loginResponse = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	loginData = decodeData(t, loginResponse)
	oldCodeVerify := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": loginData["mfa_token"], "code": oldSecondCode}), "")
	expectStatus(t, "old recovery code invalidated", oldCodeVerify, http.StatusUnauthorized)
	newCodeVerify := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": loginData["mfa_token"], "code": regenerated[0].(string)}), "")
	expectStatus(t, "new recovery code works", newCodeVerify, http.StatusOK)
	adminToken = decodeData(t, newCodeVerify)["token"].(string)

	// Disabling MFA with a recovery code clears recovery codes and re-arms the
	// enrollment requirement.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/disable",
		mustJSON(t, map[string]any{"code": regenerated[1].(string)}), adminToken)
	expectStatus(t, "disable mfa with recovery code", response, http.StatusOK)
	if _, exists := backend.mfa["user-1"]; exists {
		t.Fatal("mfa credential should be removed on disable")
	}
	if len(backend.recoveryCodes["user-1"]) != 0 {
		t.Fatal("recovery codes should be cleared on disable")
	}
	expectStatus(t, "users blocked again after disable", performRequest(server, http.MethodGet, "/api/v1/users", "", adminToken), http.StatusForbidden)
	if !auditContainsEvent(backend, "mfa_disabled") || !auditContainsEvent(backend, "mfa_recovery_codes_generated") {
		t.Fatal("missing MFA audit events")
	}
}

func TestMFAPlaintextWithoutKeyAndWrongKey(t *testing.T) {
	// No encryption key: the seed is stored in plaintext and the API says so.
	server, backend, adminToken := enterpriseServer(t, nil)
	response := performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", "", adminToken)
	expectStatus(t, "mfa setup without key", response, http.StatusOK)
	setupData := decodeData(t, response)
	secret := setupData["secret"].(string)
	if setupData["secret_encrypted"] != false || setupData["encryption_configured"] != false {
		t.Fatalf("plaintext storage must be reported explicitly: %v", setupData)
	}
	if stored := backend.mfa["user-1"].Secret; stored != secret {
		t.Fatalf("expected plaintext secret without key, got %q", stored)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), adminToken)
	expectStatus(t, "mfa enable without key", response, http.StatusOK)

	// With a key the seed is encrypted; a server with a different key cannot
	// decrypt it and returns a clear 503 instead of silently failing.
	encryptedServer, encryptedBackend, encryptedAdminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.MFAEncryptionKey = "0123456789abcdef0123456789abcdef"
	})
	response = performRequest(encryptedServer, http.MethodPost, "/api/v1/auth/mfa/setup", "", encryptedAdminToken)
	expectStatus(t, "encrypted mfa setup", response, http.StatusOK)
	encryptedSecret := decodeData(t, response)["secret"].(string)
	response = performRequest(encryptedServer, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, encryptedSecret)}), encryptedAdminToken)
	expectStatus(t, "encrypted mfa enable", response, http.StatusOK)
	if !strings.HasPrefix(encryptedBackend.mfa["user-1"].Secret, "enc:v1:") {
		t.Fatalf("expected encrypted secret, got %q", encryptedBackend.mfa["user-1"].Secret)
	}
	wrongKeyServer, wrongKeyBackend := newTestServerWith(t, func(cfg *Config, _ *fakeStore) {
		cfg.MFAEncryptionKey = "ffffffffffffffffffffffffffffffff"
	})
	wrongKeyBackend.mfa = encryptedBackend.mfa
	wrongKeyBackend.users = encryptedBackend.users
	login := performRequest(wrongKeyServer, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	expectStatus(t, "login on wrong-key server", login, http.StatusOK)
	challenge := decodeData(t, login)["mfa_token"].(string)
	verify := performRequest(wrongKeyServer, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": challenge, "code": currentTOTP(t, encryptedSecret)}), "")
	expectStatus(t, "verify with wrong key", verify, http.StatusServiceUnavailable)
	expectErrorCode(t, "verify with wrong key", verify, "mfa_secret_unavailable")
}

func TestMFAEnforcementDisabledByDefault(t *testing.T) {
	server, _, adminToken := enterpriseServer(t, nil)
	login := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), "")
	expectStatus(t, "default login", login, http.StatusOK)
	data := decodeData(t, login)
	if data["mfa_enrollment_required"] != false || data["mfa_policy_required"] != false {
		t.Fatalf("MFA enforcement must default to off: %v", data)
	}
	expectStatus(t, "users allowed by default", performRequest(server, http.MethodGet, "/api/v1/users", "", adminToken), http.StatusOK)
	status := performRequest(server, http.MethodGet, "/api/v1/auth/mfa", "", adminToken)
	expectStatus(t, "mfa status default", status, http.StatusOK)
	if decodeData(t, status)["policy"].(map[string]any)["default_off"] != true {
		t.Fatalf("expected default_off policy: %s", status.Body.String())
	}
}
