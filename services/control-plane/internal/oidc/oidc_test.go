package oidc

import (
	"context"
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"math/big"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"
)

type mockIDP struct {
	server     *httptest.Server
	rsaKey     *rsa.PrivateKey
	ecKey      *ecdsa.PrivateKey
	rsaKeyID   string
	ecKeyID    string
	tokenCalls int
	lastForm   url.Values
}

func newMockIDP(t *testing.T) *mockIDP {
	t.Helper()
	rsaKey, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate rsa key: %v", err)
	}
	ecKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate ec key: %v", err)
	}
	idp := &mockIDP{rsaKey: rsaKey, ecKey: ecKey, rsaKeyID: "rsa-1", ecKeyID: "ec-1"}
	mux := http.NewServeMux()
	mux.HandleFunc("/.well-known/openid-configuration", func(w http.ResponseWriter, r *http.Request) {
		base := idp.server.URL
		writeJSONTest(w, map[string]any{
			"issuer":                 base,
			"authorization_endpoint": base + "/authorize",
			"token_endpoint":         base + "/token",
			"jwks_uri":               base + "/jwks",
		})
	})
	mux.HandleFunc("/jwks", func(w http.ResponseWriter, r *http.Request) {
		rsaPub := idp.rsaKey.PublicKey
		ecPub := idp.ecKey.PublicKey
		writeJSONTest(w, map[string]any{"keys": []map[string]any{
			{
				"kty": "RSA", "kid": idp.rsaKeyID, "use": "sig", "alg": "RS256",
				"n": base64.RawURLEncoding.EncodeToString(rsaPub.N.Bytes()),
				"e": base64.RawURLEncoding.EncodeToString(big.NewInt(int64(rsaPub.E)).Bytes()),
			},
			{
				"kty": "EC", "kid": idp.ecKeyID, "use": "sig", "alg": "ES256", "crv": "P-256",
				"x": base64.RawURLEncoding.EncodeToString(ecPub.X.FillBytes(make([]byte, 32))),
				"y": base64.RawURLEncoding.EncodeToString(ecPub.Y.FillBytes(make([]byte, 32))),
			},
		}})
	})
	mux.HandleFunc("/token", func(w http.ResponseWriter, r *http.Request) {
		if err := r.ParseForm(); err != nil {
			http.Error(w, "bad form", http.StatusBadRequest)
			return
		}
		idp.tokenCalls++
		idp.lastForm = r.PostForm
		if r.PostForm.Get("code") != "good-code" || r.PostForm.Get("code_verifier") != "good-verifier" {
			http.Error(w, "invalid grant", http.StatusBadRequest)
			return
		}
		writeJSONTest(w, map[string]any{"access_token": "at", "id_token": "placeholder", "token_type": "Bearer", "expires_in": 300})
	})
	idp.server = httptest.NewServer(mux)
	t.Cleanup(idp.server.Close)
	return idp
}

func writeJSONTest(w http.ResponseWriter, payload any) {
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(payload)
}

func signRS256(t *testing.T, key *rsa.PrivateKey, kid string, claims map[string]any) string {
	t.Helper()
	header := map[string]any{"alg": "RS256", "typ": "JWT", "kid": kid}
	headerJSON, _ := json.Marshal(header)
	payloadJSON, _ := json.Marshal(claims)
	signingInput := base64.RawURLEncoding.EncodeToString(headerJSON) + "." + base64.RawURLEncoding.EncodeToString(payloadJSON)
	digest := sha256.Sum256([]byte(signingInput))
	signature, err := rsa.SignPKCS1v15(rand.Reader, key, crypto.SHA256, digest[:])
	if err != nil {
		t.Fatalf("sign RS256: %v", err)
	}
	return signingInput + "." + base64.RawURLEncoding.EncodeToString(signature)
}

func signES256(t *testing.T, key *ecdsa.PrivateKey, kid string, claims map[string]any) string {
	t.Helper()
	header := map[string]any{"alg": "ES256", "typ": "JWT", "kid": kid}
	headerJSON, _ := json.Marshal(header)
	payloadJSON, _ := json.Marshal(claims)
	signingInput := base64.RawURLEncoding.EncodeToString(headerJSON) + "." + base64.RawURLEncoding.EncodeToString(payloadJSON)
	digest := sha256.Sum256([]byte(signingInput))
	r, s, err := ecdsa.Sign(rand.Reader, key, digest[:])
	if err != nil {
		t.Fatalf("sign ES256: %v", err)
	}
	signature := append(r.FillBytes(make([]byte, 32)), s.FillBytes(make([]byte, 32))...)
	return signingInput + "." + base64.RawURLEncoding.EncodeToString(signature)
}

func testOIDCConfig(issuer string) Config {
	return Config{
		Issuer:       issuer,
		ClientID:     "renamehub",
		ClientSecret: "top-secret",
		RedirectURI:  "http://127.0.0.1:18082/api/v1/auth/oidc/callback",
		Scopes:       []string{"profile", "email"},
		AutoCreate:   true,
		DefaultRole:  "operator",
	}
}

func TestOIDCAuthorizeExchangeAndVerifyRS256(t *testing.T) {
	idp := newMockIDP(t)
	provider := New(nil)
	ctx := context.Background()
	cfg := testOIDCConfig(idp.server.URL)

	state, err := NewState()
	if err != nil {
		t.Fatalf("NewState: %v", err)
	}
	nonce, err := NewState()
	if err != nil {
		t.Fatalf("NewState: %v", err)
	}
	verifier, challenge, err := NewPKCE()
	if err != nil {
		t.Fatalf("NewPKCE: %v", err)
	}
	if len(verifier) < 43 || len(challenge) != 43 {
		t.Fatalf("unexpected PKCE values: verifier=%d challenge=%d", len(verifier), len(challenge))
	}
	authorizeURL, err := provider.AuthorizeURL(ctx, cfg, state, nonce, challenge)
	if err != nil {
		t.Fatalf("AuthorizeURL: %v", err)
	}
	parsed, err := url.Parse(authorizeURL)
	if err != nil {
		t.Fatalf("parse authorize url: %v", err)
	}
	query := parsed.Query()
	if parsed.Path != "/authorize" || query.Get("response_type") != "code" ||
		query.Get("client_id") != "renamehub" || query.Get("state") != state ||
		query.Get("nonce") != nonce || query.Get("code_challenge") != challenge ||
		query.Get("code_challenge_method") != "S256" {
		t.Fatalf("unexpected authorize URL: %s", authorizeURL)
	}
	if query.Get("scope") != "openid profile email" {
		t.Fatalf("unexpected scope: %q", query.Get("scope"))
	}
	if query.Get("redirect_uri") != cfg.RedirectURI {
		t.Fatalf("unexpected redirect_uri: %q", query.Get("redirect_uri"))
	}

	tokens, err := provider.Exchange(ctx, cfg, "good-code", "good-verifier")
	if err != nil {
		t.Fatalf("Exchange: %v", err)
	}
	if tokens.IDToken != "placeholder" || idp.tokenCalls != 1 {
		t.Fatalf("unexpected token exchange: %+v calls=%d", tokens, idp.tokenCalls)
	}
	if idp.lastForm.Get("client_secret") != "top-secret" || idp.lastForm.Get("grant_type") != "authorization_code" {
		t.Fatalf("unexpected token form: %v", idp.lastForm)
	}
	if _, err := provider.Exchange(ctx, cfg, "bad-code", "good-verifier"); err == nil {
		t.Fatal("bad code should fail token exchange")
	}

	claims := map[string]any{
		"iss":                idp.server.URL,
		"sub":                "user-123",
		"aud":                "renamehub",
		"exp":                time.Now().Add(10 * time.Minute).Unix(),
		"iat":                time.Now().Add(-time.Minute).Unix(),
		"nonce":              nonce,
		"email":              "alice@example.com",
		"email_verified":     true,
		"name":               "Alice Example",
		"preferred_username": "alice",
	}
	idToken := signRS256(t, idp.rsaKey, idp.rsaKeyID, claims)
	verified, err := provider.VerifyIDToken(ctx, cfg, idToken, nonce)
	if err != nil {
		t.Fatalf("VerifyIDToken RS256: %v", err)
	}
	if verified.Subject != "user-123" || verified.Email != "alice@example.com" ||
		verified.Name != "Alice Example" || verified.Nonce != nonce {
		t.Fatalf("unexpected claims: %+v", verified)
	}
	account := MapAccount(cfg, verified)
	if account.Username != "alice" || account.DisplayName != "Alice Example" || account.Email != "alice@example.com" {
		t.Fatalf("unexpected mapped account: %+v", account)
	}

	// ES256 tokens are accepted as well.
	ecToken := signES256(t, idp.ecKey, idp.ecKeyID, claims)
	if _, err := provider.VerifyIDToken(ctx, cfg, ecToken, nonce); err != nil {
		t.Fatalf("VerifyIDToken ES256: %v", err)
	}
}

func TestOIDCVerifyRejectsInvalidTokens(t *testing.T) {
	idp := newMockIDP(t)
	provider := New(nil)
	ctx := context.Background()
	cfg := testOIDCConfig(idp.server.URL)
	now := time.Now()
	base := func() map[string]any {
		return map[string]any{
			"iss": idp.server.URL,
			"sub": "user-123",
			"aud": "renamehub",
			"exp": now.Add(10 * time.Minute).Unix(),
			"iat": now.Add(-time.Minute).Unix(),
			"nonce": "expected-nonce",
			"email": "alice@example.com",
		}
	}

	valid := signRS256(t, idp.rsaKey, idp.rsaKeyID, base())
	if _, err := provider.VerifyIDToken(ctx, cfg, valid, "expected-nonce"); err != nil {
		t.Fatalf("valid token rejected: %v", err)
	}

	cases := []struct {
		name  string
		token string
		nonce string
	}{
		{"wrong nonce", valid, "other-nonce"},
		{"empty nonce", valid, ""},
		{"tampered signature", valid[:len(valid)-4] + "AAAA", "expected-nonce"},
		{"wrong issuer", signRS256(t, idp.rsaKey, idp.rsaKeyID, func() map[string]any {
			c := base()
			c["iss"] = "https://evil.example.com"
			return c
		}()), "expected-nonce"},
		{"wrong audience", signRS256(t, idp.rsaKey, idp.rsaKeyID, func() map[string]any {
			c := base()
			c["aud"] = "other-client"
			return c
		}()), "expected-nonce"},
		{"expired", signRS256(t, idp.rsaKey, idp.rsaKeyID, func() map[string]any {
			c := base()
			c["exp"] = now.Add(-10 * time.Minute).Unix()
			return c
		}()), "expected-nonce"},
		{"future nbf", signRS256(t, idp.rsaKey, idp.rsaKeyID, func() map[string]any {
			c := base()
			c["nbf"] = now.Add(10 * time.Minute).Unix()
			return c
		}()), "expected-nonce"},
		{"unknown kid", signRS256(t, idp.rsaKey, "other-kid", base()), "expected-nonce"},
	}
	for _, testCase := range cases {
		t.Run(testCase.name, func(t *testing.T) {
			if _, err := provider.VerifyIDToken(ctx, cfg, testCase.token, testCase.nonce); err == nil {
				t.Fatalf("%s: expected verification failure", testCase.name)
			}
		})
	}

	// "none" and symmetric algorithms are rejected outright.
	headerJSON, _ := json.Marshal(map[string]any{"alg": "none", "typ": "JWT"})
	payloadJSON, _ := json.Marshal(base())
	noneToken := base64.RawURLEncoding.EncodeToString(headerJSON) + "." + base64.RawURLEncoding.EncodeToString(payloadJSON) + "."
	if _, err := provider.VerifyIDToken(ctx, cfg, noneToken, "expected-nonce"); err == nil {
		t.Fatal("alg=none token must be rejected")
	}
	hsHeader, _ := json.Marshal(map[string]any{"alg": "HS256", "typ": "JWT"})
	hsToken := base64.RawURLEncoding.EncodeToString(hsHeader) + "." + base64.RawURLEncoding.EncodeToString(payloadJSON) + ".AAAA"
	if _, err := provider.VerifyIDToken(ctx, cfg, hsToken, "expected-nonce"); err == nil {
		t.Fatal("HS256 token must be rejected")
	}

	// Multiple audiences including the client id are accepted when azp matches.
	multi := base()
	multi["aud"] = []string{"other", "renamehub"}
	multi["azp"] = "renamehub"
	if _, err := provider.VerifyIDToken(ctx, cfg, signRS256(t, idp.rsaKey, idp.rsaKeyID, multi), "expected-nonce"); err != nil {
		t.Fatalf("multi-audience token rejected: %v", err)
	}
	multi["azp"] = "other"
	if _, err := provider.VerifyIDToken(ctx, cfg, signRS256(t, idp.rsaKey, idp.rsaKeyID, multi), "expected-nonce"); err == nil {
		t.Fatal("mismatched azp must be rejected")
	}
}

func TestMapAccountSanitization(t *testing.T) {
	cases := []struct {
		raw      string
		expected string
	}{
		{"alice", "alice"},
		{"Alice.Smith@example.com", "Alice.Smith"},
		{"weird user+tag@example.com", "weird.user.tag"},
		{"张三", "sso-"},
		{"a", "sso-a"},
		{"x", "sso-x"},
	}
	for _, testCase := range cases {
		got := SanitizeUsername(testCase.raw)
		if testCase.expected == "sso-" {
			if !strings.HasPrefix(got, "sso-") || len(got) <= 4 {
				t.Fatalf("SanitizeUsername(%q) = %q, want sso-<hash>", testCase.raw, got)
			}
			continue
		}
		if got != testCase.expected {
			t.Fatalf("SanitizeUsername(%q) = %q, want %q", testCase.raw, got, testCase.expected)
		}
	}
	long := strings.Repeat("a", 40)
	if got := SanitizeUsername(long); len(got) != 32 {
		t.Fatalf("long username not truncated: %d", len(got))
	}
	claims := Claims{Raw: map[string]any{
		"sub":                "sub-1",
		"email":              "bob@example.com",
		"name":               "Bob",
		"preferred_username": "",
	}}
	account := MapAccount(Config{}, claims)
	if account.Username != "bob" || account.DisplayName != "Bob" || account.Email != "bob@example.com" {
		t.Fatalf("unexpected fallback mapping: %+v", account)
	}
	if got := EffectiveScopes(Config{}); strings.Join(got, " ") != "openid profile email" {
		t.Fatalf("unexpected default scopes: %v", got)
	}
	if got := EffectiveScopes(Config{Scopes: []string{"openid", "email"}}); strings.Join(got, " ") != "openid email" {
		t.Fatalf("unexpected scopes: %v", got)
	}
}
