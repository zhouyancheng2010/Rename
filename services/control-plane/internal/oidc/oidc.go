// Package oidc implements the OpenID Connect authorization-code + PKCE flow
// used by the control plane's SSO login. It only depends on the Go standard
// library: discovery, token exchange, JWKS fetching and ID token validation
// (RS256 / ES256) are implemented locally so the control plane stays
// self-contained and can be built offline.
package oidc

import (
	"context"
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"time"
)

const (
	// DefaultScopes are requested when the provider config omits scopes.
	DefaultScopes = "openid profile email"
	// clockSkew tolerates small clock differences for iat/nbf/exp checks.
	clockSkew = 60 * time.Second
	// maxResponseBytes bounds discovery, JWKS and token responses.
	maxResponseBytes = 1 << 20
	// cacheTTL bounds how long discovery/JWKS documents are reused.
	cacheTTL = 10 * time.Minute
)

// Config is the OIDC provider configuration stored in auth_providers.
type Config struct {
	Issuer               string
	ClientID             string
	ClientSecret         string
	RedirectURI          string
	Scopes               []string
	AutoCreate           bool
	DefaultRole          string
	EmailClaim           string
	NameClaim            string
	UsernameClaim        string
	RequireVerifiedEmail bool
	// Endpoint overrides skip discovery when set (useful behind proxies or
	// for providers with non-standard discovery documents).
	AuthorizationEndpoint string
	TokenEndpoint         string
	JWKSURI               string
}

// Discovery is the subset of the OpenID Provider metadata we use.
type Discovery struct {
	Issuer                string `json:"issuer"`
	AuthorizationEndpoint string `json:"authorization_endpoint"`
	TokenEndpoint         string `json:"token_endpoint"`
	JWKSURI               string `json:"jwks_uri"`
}

// TokenResponse is the token endpoint response.
type TokenResponse struct {
	AccessToken string `json:"access_token"`
	IDToken     string `json:"id_token"`
	TokenType   string `json:"token_type"`
	ExpiresIn   int    `json:"expires_in"`
}

// Claims are the validated ID token claims we map onto local accounts.
type Claims struct {
	Subject           string
	Issuer            string
	Audience          []string
	ExpiresAt         time.Time
	IssuedAt          time.Time
	Nonce             string
	Email             string
	EmailVerified     *bool
	Name              string
	PreferredUsername string
	GivenName         string
	FamilyName        string
	Raw               map[string]any
}

// Account is the local account identity derived from OIDC claims.
type Account struct {
	Username    string
	DisplayName string
	Email       string
}

// Provider performs OIDC network calls with a small in-memory cache.
type Provider struct {
	HTTPClient *http.Client
	Now        func() time.Time

	mu        sync.Mutex
	discovery map[string]cachedDiscovery
	jwks      map[string]cachedJWKS
}

type cachedDiscovery struct {
	doc       Discovery
	fetchedAt time.Time
}

type cachedJWKS struct {
	keys      []jwk
	fetchedAt time.Time
}

// New returns a Provider using the given HTTP client (a 10s timeout client is
// used when client is nil).
func New(client *http.Client) *Provider {
	if client == nil {
		client = &http.Client{Timeout: 10 * time.Second}
	}
	return &Provider{
		HTTPClient: client,
		Now:        time.Now,
		discovery:  map[string]cachedDiscovery{},
		jwks:       map[string]cachedJWKS{},
	}
}

func (p *Provider) now() time.Time {
	if p.Now != nil {
		return p.Now().UTC()
	}
	return time.Now().UTC()
}

func normalizeIssuer(issuer string) string {
	return strings.TrimRight(strings.TrimSpace(issuer), "/")
}

// Discover fetches (and caches) the OpenID Provider metadata. Explicit
// endpoint overrides in Config take precedence over discovery.
func (p *Provider) Discover(ctx context.Context, cfg Config) (Discovery, error) {
	issuer := normalizeIssuer(cfg.Issuer)
	if issuer == "" {
		return Discovery{}, errors.New("oidc issuer is not configured")
	}
	if cfg.AuthorizationEndpoint != "" && cfg.TokenEndpoint != "" && cfg.JWKSURI != "" {
		return Discovery{
			Issuer:                issuer,
			AuthorizationEndpoint: cfg.AuthorizationEndpoint,
			TokenEndpoint:         cfg.TokenEndpoint,
			JWKSURI:               cfg.JWKSURI,
		}, nil
	}
	p.mu.Lock()
	cached, ok := p.discovery[issuer]
	p.mu.Unlock()
	if ok && p.now().Sub(cached.fetchedAt) < cacheTTL {
		return withOverrides(cached.doc, cfg), nil
	}
	documentURL := issuer + "/.well-known/openid-configuration"
	var doc Discovery
	if err := p.getJSON(ctx, documentURL, &doc); err != nil {
		return Discovery{}, fmt.Errorf("fetch openid configuration: %w", err)
	}
	if normalizeIssuer(doc.Issuer) != issuer {
		return Discovery{}, errors.New("openid configuration issuer does not match configured issuer")
	}
	if doc.AuthorizationEndpoint == "" || doc.TokenEndpoint == "" || doc.JWKSURI == "" {
		return Discovery{}, errors.New("openid configuration is missing required endpoints")
	}
	p.mu.Lock()
	p.discovery[issuer] = cachedDiscovery{doc: doc, fetchedAt: p.now()}
	p.mu.Unlock()
	return withOverrides(doc, cfg), nil
}

func withOverrides(doc Discovery, cfg Config) Discovery {
	if cfg.AuthorizationEndpoint != "" {
		doc.AuthorizationEndpoint = cfg.AuthorizationEndpoint
	}
	if cfg.TokenEndpoint != "" {
		doc.TokenEndpoint = cfg.TokenEndpoint
	}
	if cfg.JWKSURI != "" {
		doc.JWKSURI = cfg.JWKSURI
	}
	return doc
}

// NewState returns a random URL-safe state/nonce value.
func NewState() (string, error) {
	buffer := make([]byte, 24)
	if _, err := rand.Read(buffer); err != nil {
		return "", fmt.Errorf("generate oidc state: %w", err)
	}
	return base64.RawURLEncoding.EncodeToString(buffer), nil
}

// NewPKCE returns a code verifier and its S256 challenge.
func NewPKCE() (verifier, challenge string, err error) {
	buffer := make([]byte, 32)
	if _, err := rand.Read(buffer); err != nil {
		return "", "", fmt.Errorf("generate pkce verifier: %w", err)
	}
	verifier = base64.RawURLEncoding.EncodeToString(buffer)
	digest := sha256.Sum256([]byte(verifier))
	challenge = base64.RawURLEncoding.EncodeToString(digest[:])
	return verifier, challenge, nil
}

// EffectiveScopes returns the configured scopes or the defaults, always
// including "openid".
func EffectiveScopes(cfg Config) []string {
	scopes := make([]string, 0, len(cfg.Scopes)+1)
	seen := map[string]bool{}
	add := func(scope string) {
		scope = strings.TrimSpace(scope)
		if scope == "" || seen[scope] {
			return
		}
		seen[scope] = true
		scopes = append(scopes, scope)
	}
	add("openid")
	configured := cfg.Scopes
	if len(configured) == 0 {
		configured = strings.Fields(DefaultScopes)
	}
	for _, scope := range configured {
		add(scope)
	}
	return scopes
}

// AuthorizeURL builds the authorization endpoint redirect URL.
func (p *Provider) AuthorizeURL(ctx context.Context, cfg Config, state, nonce, codeChallenge string) (string, error) {
	doc, err := p.Discover(ctx, cfg)
	if err != nil {
		return "", err
	}
	parsed, err := url.Parse(doc.AuthorizationEndpoint)
	if err != nil || parsed.Host == "" {
		return "", errors.New("authorization endpoint is invalid")
	}
	query := parsed.Query()
	query.Set("response_type", "code")
	query.Set("client_id", cfg.ClientID)
	query.Set("redirect_uri", cfg.RedirectURI)
	query.Set("scope", strings.Join(EffectiveScopes(cfg), " "))
	query.Set("state", state)
	query.Set("nonce", nonce)
	query.Set("code_challenge", codeChallenge)
	query.Set("code_challenge_method", "S256")
	parsed.RawQuery = query.Encode()
	return parsed.String(), nil
}

// Exchange swaps an authorization code for tokens at the token endpoint.
func (p *Provider) Exchange(ctx context.Context, cfg Config, code, codeVerifier string) (TokenResponse, error) {
	doc, err := p.Discover(ctx, cfg)
	if err != nil {
		return TokenResponse{}, err
	}
	form := url.Values{}
	form.Set("grant_type", "authorization_code")
	form.Set("code", code)
	form.Set("redirect_uri", cfg.RedirectURI)
	form.Set("client_id", cfg.ClientID)
	form.Set("code_verifier", codeVerifier)
	if cfg.ClientSecret != "" {
		form.Set("client_secret", cfg.ClientSecret)
	}
	request, err := http.NewRequestWithContext(ctx, http.MethodPost, doc.TokenEndpoint, strings.NewReader(form.Encode()))
	if err != nil {
		return TokenResponse{}, fmt.Errorf("build token request: %w", err)
	}
	request.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	request.Header.Set("Accept", "application/json")
	response, err := p.HTTPClient.Do(request)
	if err != nil {
		return TokenResponse{}, fmt.Errorf("token request: %w", err)
	}
	defer response.Body.Close()
	body, err := io.ReadAll(io.LimitReader(response.Body, maxResponseBytes))
	if err != nil {
		return TokenResponse{}, fmt.Errorf("read token response: %w", err)
	}
	if response.StatusCode != http.StatusOK {
		return TokenResponse{}, fmt.Errorf("token endpoint returned HTTP %d", response.StatusCode)
	}
	var tokenResponse TokenResponse
	if err := json.Unmarshal(body, &tokenResponse); err != nil {
		return TokenResponse{}, fmt.Errorf("decode token response: %w", err)
	}
	if tokenResponse.IDToken == "" {
		return TokenResponse{}, errors.New("token response did not include an id_token")
	}
	return tokenResponse, nil
}

type jwtHeader struct {
	Algorithm string `json:"alg"`
	KeyID     string `json:"kid"`
	Type      string `json:"typ"`
}

type jwk struct {
	Kty string `json:"kty"`
	Kid string `json:"kid"`
	Use string `json:"use"`
	Alg string `json:"alg"`
	N   string `json:"n"`
	E   string `json:"e"`
	Crv string `json:"crv"`
	X   string `json:"x"`
	Y   string `json:"y"`
}

type jwksDocument struct {
	Keys []jwk `json:"keys"`
}

// VerifyIDToken validates the ID token signature (RS256/ES256 against the
// provider JWKS) and its iss/aud/exp/nonce claims, returning the claims.
func (p *Provider) VerifyIDToken(ctx context.Context, cfg Config, rawIDToken, expectedNonce string) (Claims, error) {
	parts := strings.Split(rawIDToken, ".")
	if len(parts) != 3 {
		return Claims{}, errors.New("id_token is not a compact JWS")
	}
	headerBytes, err := base64.RawURLEncoding.DecodeString(parts[0])
	if err != nil {
		return Claims{}, errors.New("id_token header is not base64url")
	}
	var header jwtHeader
	if err := json.Unmarshal(headerBytes, &header); err != nil {
		return Claims{}, errors.New("id_token header is not valid JSON")
	}
	header.Algorithm = strings.ToUpper(strings.TrimSpace(header.Algorithm))
	switch header.Algorithm {
	case "RS256", "ES256":
	default:
		return Claims{}, fmt.Errorf("unsupported id_token algorithm %q", header.Algorithm)
	}
	signature, err := base64.RawURLEncoding.DecodeString(parts[2])
	if err != nil {
		return Claims{}, errors.New("id_token signature is not base64url")
	}
	payloadBytes, err := base64.RawURLEncoding.DecodeString(parts[1])
	if err != nil {
		return Claims{}, errors.New("id_token payload is not base64url")
	}
	doc, err := p.Discover(ctx, cfg)
	if err != nil {
		return Claims{}, err
	}
	keys, err := p.fetchJWKS(ctx, doc.JWKSURI)
	if err != nil {
		return Claims{}, err
	}
	if !verifyWithKeys(header, parts[0]+"."+parts[1], signature, keys) {
		// Keys may have rotated: refresh once and retry.
		keys, err = p.refreshJWKS(ctx, doc.JWKSURI)
		if err != nil {
			return Claims{}, err
		}
		if !verifyWithKeys(header, parts[0]+"."+parts[1], signature, keys) {
			return Claims{}, errors.New("id_token signature is invalid")
		}
	}
	claims, err := parseClaims(payloadBytes)
	if err != nil {
		return Claims{}, err
	}
	if err := p.validateClaims(cfg, claims, expectedNonce); err != nil {
		return Claims{}, err
	}
	return claims, nil
}

func verifyWithKeys(header jwtHeader, signingInput string, signature []byte, keys []jwk) bool {
	digest := sha256.Sum256([]byte(signingInput))
	for _, key := range keys {
		if header.KeyID != "" && key.Kid != "" && key.Kid != header.KeyID {
			continue
		}
		if key.Use != "" && key.Use != "sig" {
			continue
		}
		switch header.Algorithm {
		case "RS256":
			if key.Kty != "RSA" {
				continue
			}
			publicKey, err := rsaPublicKey(key)
			if err != nil {
				continue
			}
			if rsa.VerifyPKCS1v15(publicKey, crypto.SHA256, digest[:], signature) == nil {
				return true
			}
		case "ES256":
			if key.Kty != "EC" || key.Crv != "P-256" {
				continue
			}
			publicKey, err := ecdsaPublicKey(key)
			if err != nil {
				continue
			}
			if len(signature) != 64 {
				continue
			}
			r := new(big.Int).SetBytes(signature[:32])
			s := new(big.Int).SetBytes(signature[32:])
			if ecdsa.Verify(publicKey, digest[:], r, s) {
				return true
			}
		}
	}
	return false
}

func rsaPublicKey(key jwk) (*rsa.PublicKey, error) {
	nBytes, err := base64.RawURLEncoding.DecodeString(strings.TrimRight(key.N, "="))
	if err != nil {
		return nil, err
	}
	eBytes, err := base64.RawURLEncoding.DecodeString(strings.TrimRight(key.E, "="))
	if err != nil {
		return nil, err
	}
	n := new(big.Int).SetBytes(nBytes)
	e := new(big.Int).SetBytes(eBytes)
	if !e.IsInt64() || e.Int64() < 3 || e.Int64() > 1<<31-1 {
		return nil, errors.New("invalid rsa exponent")
	}
	return &rsa.PublicKey{N: n, E: int(e.Int64())}, nil
}

func ecdsaPublicKey(key jwk) (*ecdsa.PublicKey, error) {
	xBytes, err := base64.RawURLEncoding.DecodeString(strings.TrimRight(key.X, "="))
	if err != nil {
		return nil, err
	}
	yBytes, err := base64.RawURLEncoding.DecodeString(strings.TrimRight(key.Y, "="))
	if err != nil {
		return nil, err
	}
	x := new(big.Int).SetBytes(xBytes)
	y := new(big.Int).SetBytes(yBytes)
	curve := elliptic.P256()
	if !curve.IsOnCurve(x, y) {
		return nil, errors.New("ec point is not on P-256")
	}
	return &ecdsa.PublicKey{Curve: curve, X: x, Y: y}, nil
}

func (p *Provider) fetchJWKS(ctx context.Context, jwksURI string) ([]jwk, error) {
	p.mu.Lock()
	cached, ok := p.jwks[jwksURI]
	p.mu.Unlock()
	if ok && p.now().Sub(cached.fetchedAt) < cacheTTL {
		return cached.keys, nil
	}
	return p.refreshJWKS(ctx, jwksURI)
}

func (p *Provider) refreshJWKS(ctx context.Context, jwksURI string) ([]jwk, error) {
	var document jwksDocument
	if err := p.getJSON(ctx, jwksURI, &document); err != nil {
		return nil, fmt.Errorf("fetch jwks: %w", err)
	}
	if len(document.Keys) == 0 {
		return nil, errors.New("jwks document contains no keys")
	}
	p.mu.Lock()
	p.jwks[jwksURI] = cachedJWKS{keys: document.Keys, fetchedAt: p.now()}
	p.mu.Unlock()
	return document.Keys, nil
}

func (p *Provider) getJSON(ctx context.Context, target string, dst any) error {
	request, err := http.NewRequestWithContext(ctx, http.MethodGet, target, nil)
	if err != nil {
		return fmt.Errorf("build request: %w", err)
	}
	request.Header.Set("Accept", "application/json")
	response, err := p.HTTPClient.Do(request)
	if err != nil {
		return err
	}
	defer response.Body.Close()
	body, err := io.ReadAll(io.LimitReader(response.Body, maxResponseBytes))
	if err != nil {
		return err
	}
	if response.StatusCode != http.StatusOK {
		return fmt.Errorf("endpoint returned HTTP %d", response.StatusCode)
	}
	if err := json.Unmarshal(body, dst); err != nil {
		return fmt.Errorf("decode JSON: %w", err)
	}
	return nil
}

func parseClaims(payload []byte) (Claims, error) {
	var raw map[string]any
	if err := json.Unmarshal(payload, &raw); err != nil {
		return Claims{}, errors.New("id_token payload is not valid JSON")
	}
	claims := Claims{Raw: raw}
	claims.Subject = stringClaim(raw, "sub")
	claims.Issuer = stringClaim(raw, "iss")
	claims.Nonce = stringClaim(raw, "nonce")
	claims.Email = stringClaim(raw, "email")
	claims.Name = stringClaim(raw, "name")
	claims.PreferredUsername = stringClaim(raw, "preferred_username")
	claims.GivenName = stringClaim(raw, "given_name")
	claims.FamilyName = stringClaim(raw, "family_name")
	if verified, ok := raw["email_verified"].(bool); ok {
		claims.EmailVerified = &verified
	}
	claims.Audience = audienceClaim(raw["aud"])
	if exp, ok := numericClaim(raw, "exp"); ok {
		claims.ExpiresAt = time.Unix(exp, 0).UTC()
	}
	if iat, ok := numericClaim(raw, "iat"); ok {
		claims.IssuedAt = time.Unix(iat, 0).UTC()
	}
	if claims.Subject == "" {
		return Claims{}, errors.New("id_token is missing the sub claim")
	}
	return claims, nil
}

func (p *Provider) validateClaims(cfg Config, claims Claims, expectedNonce string) error {
	now := p.now()
	if normalizeIssuer(claims.Issuer) != normalizeIssuer(cfg.Issuer) {
		return errors.New("id_token issuer does not match")
	}
	if len(claims.Audience) == 0 {
		return errors.New("id_token audience is missing")
	}
	audienceMatch := false
	for _, audience := range claims.Audience {
		if audience == cfg.ClientID {
			audienceMatch = true
			break
		}
	}
	if !audienceMatch {
		return errors.New("id_token audience does not include the client id")
	}
	if azp := stringClaim(claims.Raw, "azp"); azp != "" && len(claims.Audience) > 1 && azp != cfg.ClientID {
		return errors.New("id_token authorized party does not match")
	}
	if claims.ExpiresAt.IsZero() || !now.Before(claims.ExpiresAt.Add(clockSkew)) {
		return errors.New("id_token has expired")
	}
	if !claims.IssuedAt.IsZero() && claims.IssuedAt.After(now.Add(clockSkew)) {
		return errors.New("id_token was issued in the future")
	}
	if nbf, ok := numericClaim(claims.Raw, "nbf"); ok {
		if now.Add(clockSkew).Before(time.Unix(nbf, 0)) {
			return errors.New("id_token is not yet valid")
		}
	}
	if expectedNonce == "" || subtle.ConstantTimeCompare([]byte(claims.Nonce), []byte(expectedNonce)) != 1 {
		return errors.New("id_token nonce does not match the login request")
	}
	if cfg.RequireVerifiedEmail && claims.EmailVerified != nil && !*claims.EmailVerified {
		return errors.New("id_token email is not verified")
	}
	return nil
}

func stringClaim(raw map[string]any, key string) string {
	value, ok := raw[key].(string)
	if !ok {
		return ""
	}
	return strings.TrimSpace(value)
}

func numericClaim(raw map[string]any, key string) (int64, bool) {
	switch value := raw[key].(type) {
	case float64:
		return int64(value), true
	case json.Number:
		parsed, err := value.Int64()
		if err != nil {
			return 0, false
		}
		return parsed, true
	default:
		return 0, false
	}
}

func audienceClaim(value any) []string {
	switch typed := value.(type) {
	case string:
		if typed == "" {
			return nil
		}
		return []string{typed}
	case []any:
		audiences := make([]string, 0, len(typed))
		for _, item := range typed {
			if audience, ok := item.(string); ok && audience != "" {
				audiences = append(audiences, audience)
			}
		}
		return audiences
	default:
		return nil
	}
}

// MapAccount derives a local username, display name and email from the claims
// following the configured claim names. The username is sanitised into the
// control plane's account name format (2-32 chars of letters, digits, dot,
// underscore or hyphen).
func MapAccount(cfg Config, claims Claims) Account {
	emailClaim := cfg.EmailClaim
	if emailClaim == "" {
		emailClaim = "email"
	}
	nameClaim := cfg.NameClaim
	if nameClaim == "" {
		nameClaim = "name"
	}
	usernameClaim := cfg.UsernameClaim
	if usernameClaim == "" {
		usernameClaim = "preferred_username"
	}
	email := stringClaim(claims.Raw, emailClaim)
	if email == "" {
		email = claims.Email
	}
	displayName := stringClaim(claims.Raw, nameClaim)
	if displayName == "" {
		displayName = claims.Name
	}
	if displayName == "" {
		displayName = claims.PreferredUsername
	}
	if displayName == "" {
		displayName = email
	}
	rawUsername := stringClaim(claims.Raw, usernameClaim)
	if rawUsername == "" {
		rawUsername = claims.PreferredUsername
	}
	if rawUsername == "" {
		rawUsername = email
	}
	if rawUsername == "" {
		rawUsername = claims.Subject
	}
	username := SanitizeUsername(rawUsername)
	if username == "" {
		username = SanitizeUsername(claims.Subject)
	}
	if username == "" {
		username = "sso-user"
	}
	if displayName == "" {
		displayName = username
	}
	return Account{Username: username, DisplayName: TruncateRunes(displayName, 40), Email: email}
}

// SanitizeUsername converts an arbitrary identity claim into a valid control
// plane account name. Email addresses are reduced to their local part;
// unsupported characters become dots; overlong values are truncated and
// short values receive an "sso-" prefix.
func SanitizeUsername(raw string) string {
	trimmed := strings.TrimSpace(raw)
	if at := strings.IndexByte(trimmed, '@'); at > 0 {
		trimmed = trimmed[:at]
	}
	var builder strings.Builder
	for _, character := range trimmed {
		switch {
		case character >= 'a' && character <= 'z',
			character >= 'A' && character <= 'Z',
			character >= '0' && character <= '9',
			character == '.', character == '_', character == '-':
			builder.WriteRune(character)
		case character == ' ' || character == '+':
			builder.WriteByte('.')
		}
	}
	sanitized := strings.Trim(builder.String(), "._-")
	if runes := []rune(sanitized); len(runes) > 32 {
		sanitized = strings.Trim(string(runes[:32]), "._-")
	}
	if sanitized == "" {
		digest := sha256.Sum256([]byte(raw))
		sanitized = "sso-" + hex.EncodeToString(digest[:4])
	}
	if len(sanitized) < 2 {
		sanitized = "sso-" + sanitized
	}
	return sanitized
}

// TruncateRunes truncates a string to at most limit runes.
func TruncateRunes(value string, limit int) string {
	runes := []rune(strings.TrimSpace(value))
	if len(runes) <= limit {
		return string(runes)
	}
	return string(runes[:limit])
}
