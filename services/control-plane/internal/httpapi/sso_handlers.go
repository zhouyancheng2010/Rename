package httpapi

import (
	"context"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/url"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/ldapclient"
	"renamehub.local/control-plane/internal/oidc"
	"renamehub.local/control-plane/internal/saml"
	"renamehub.local/control-plane/internal/store"
)

const (
	// ssoStateTTL bounds how long an OIDC/SAML login request stays valid.
	ssoStateTTL = 10 * time.Minute
	// ssoMaxMetadataBytes bounds fetched IdP metadata documents.
	ssoMaxMetadataBytes = 1 << 20
)

// Public error codes shown to the browser after an SSO failure. They are
// intentionally generic; detailed reasons are only written to the server log
// and the audit trail.
const (
	ssoErrFailed        = "sso_failed"
	ssoErrStateInvalid  = "sso_state_invalid"
	ssoErrAccessDenied  = "sso_access_denied"
	ssoErrAccountAbsent = "sso_account_not_found"
	ssoErrNotEnabled    = "sso_not_enabled"
	ssoErrLicenseLimit  = "sso_license_limit"
)

/* ------------------------------- helpers ---------------------------------- */

func configString(config map[string]any, key string) string {
	value, _ := config[key].(string)
	return strings.TrimSpace(value)
}

func configBool(config map[string]any, key string, fallback bool) bool {
	value, ok := config[key].(bool)
	if !ok {
		return fallback
	}
	return value
}

func configStringMap(config map[string]any, key string) map[string]string {
	result := map[string]string{}
	raw, ok := config[key].(map[string]any)
	if !ok {
		return result
	}
	for field, value := range raw {
		if text, isString := value.(string); isString && strings.TrimSpace(text) != "" {
			result[field] = strings.TrimSpace(text)
		}
	}
	return result
}

func configStringSlice(config map[string]any, key string) []string {
	raw, ok := config[key].([]any)
	if !ok {
		return nil
	}
	result := make([]string, 0, len(raw))
	for _, item := range raw {
		if text, isString := item.(string); isString && strings.TrimSpace(text) != "" {
			result = append(result, strings.TrimSpace(text))
		}
	}
	return result
}

// enabledProvider loads a provider configuration and reports whether its login
// flow is enabled. A missing, disabled or incomplete provider yields ok=false
// with a nil error.
func (s *Server) enabledProvider(ctx context.Context, providerType string) (store.AuthProvider, map[string]any, bool, error) {
	provider, err := s.store.FindAuthProvider(ctx, providerType)
	if errors.Is(err, store.ErrAuthProviderNotFound) {
		return store.AuthProvider{}, nil, false, nil
	}
	if err != nil {
		return store.AuthProvider{}, nil, false, err
	}
	config := decodeProviderConfig(provider.Config)
	if !providerLoginEnabled(providerType, provider, true) {
		return provider, config, false, nil
	}
	return provider, config, true, nil
}

func (s *Server) auditSSOFailure(r *http.Request, providerType, reason, username string) {
	if username == "" {
		username = "sso"
	}
	slog.Warn("sso login failed", "provider", providerType, "reason", reason)
	s.recordAudit(r.Context(), username, "sso_login_failed", "provider:"+providerType, clientIP(r))
}

func (s *Server) ssoRedirectError(w http.ResponseWriter, r *http.Request, publicCode string) {
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Location", "/?sso_error="+url.QueryEscape(publicCode))
	w.WriteHeader(http.StatusFound)
}

func (s *Server) ssoRedirectSuccess(w http.ResponseWriter, r *http.Request, rawCode string) {
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Location", "/?sso_code="+url.QueryEscape(rawCode))
	w.WriteHeader(http.StatusFound)
}

func requestOrigin(r *http.Request) string {
	scheme := "http"
	if r.TLS != nil {
		scheme = "https"
	}
	if forwarded := strings.TrimSpace(strings.Split(r.Header.Get("X-Forwarded-Proto"), ",")[0]); forwarded == "http" || forwarded == "https" {
		scheme = forwarded
	}
	host := strings.TrimSpace(strings.Split(r.Header.Get("X-Forwarded-Host"), ",")[0])
	if host == "" {
		host = strings.TrimSpace(r.Host)
	}
	if host == "" {
		host = "localhost"
	}
	return scheme + "://" + host
}

// ssoAccount is the local account identity derived from an external IdP.
type ssoAccount struct {
	Username    string
	DisplayName string
	Email       string
}

// resolveSSOUser maps an external identity to a local account, optionally
// provisioning it with the configured default role (operator unless auditor is
// configured; admin is never auto-provisioned). The returned string is a
// public SSO error code, empty on success.
func (s *Server) resolveSSOUser(ctx context.Context, r *http.Request, providerType string, account ssoAccount, autoCreate bool, defaultRole string) (store.User, string) {
	username := strings.TrimSpace(account.Username)
	if !validUserName(username) {
		username = oidc.SanitizeUsername(username)
	}
	if !validUserName(username) {
		username = oidc.SanitizeUsername(providerType + "-user")
	}
	displayName := strings.TrimSpace(account.DisplayName)
	if displayName == "" {
		displayName = username
	}
	displayName = oidc.TruncateRunes(displayName, 40)
	user, err := s.store.FindUserByName(ctx, username)
	if err == nil {
		return user, ""
	}
	if !errors.Is(err, store.ErrUserNotFound) {
		slog.Error("sso account lookup failed", "provider", providerType, "error", err)
		return store.User{}, ssoErrFailed
	}
	if !autoCreate {
		slog.Warn("sso account not provisioned", "provider", providerType, "username", username)
		return store.User{}, ssoErrAccountAbsent
	}
	// Enforce the seat limit before auto-provisioning a new account. The
	// pre-check gives an early, audited rejection; CreateUserLimited below
	// re-checks atomically inside the insert transaction so concurrent OIDC,
	// SAML, LDAP and local provisioning cannot overshoot the seat limit.
	seatLimit, licenseErr := s.licenseSeatLimit(ctx)
	if licenseErr != nil {
		slog.Error("license state lookup failed during sso provisioning", "error", licenseErr)
		return store.User{}, ssoErrFailed
	}
	if seatLimit > 0 {
		usage, usageErr := s.store.LicenseUsage(ctx)
		if usageErr != nil {
			slog.Error("license usage lookup failed during sso provisioning", "error", usageErr)
			return store.User{}, ssoErrFailed
		}
		if usage.Seats >= seatLimit {
			s.recordLicenseSeatDenied(ctx, r, providerType)
			return store.User{}, ssoErrLicenseLimit
		}
	}
	role := strings.ToLower(strings.TrimSpace(defaultRole))
	if role != RoleOperator && role != RoleAuditor {
		role = RoleOperator
	}
	// SSO-provisioned accounts have no usable local password: store a bcrypt
	// hash of an unguessable random secret so password login cannot succeed.
	randomSecret, randomErr := auth.NewID()
	if randomErr != nil {
		slog.Error("sso password seed generation failed", "error", randomErr)
		return store.User{}, ssoErrFailed
	}
	passwordHash, hashErr := auth.HashPassword("sso-" + randomSecret + "-" + randomSecret)
	if hashErr != nil {
		slog.Error("sso password hash failed", "error", hashErr)
		return store.User{}, ssoErrFailed
	}
	created, createErr := s.store.CreateUserLimited(ctx, username, displayName, role, passwordHash, seatLimit)
	if createErr != nil {
		if errors.Is(createErr, store.ErrSeatLimitExceeded) {
			s.recordLicenseSeatDenied(ctx, r, providerType)
			return store.User{}, ssoErrLicenseLimit
		}
		// A concurrent login may have provisioned the same account.
		if existing, findErr := s.store.FindUserByName(ctx, username); findErr == nil {
			return existing, ""
		}
		slog.Error("sso account provisioning failed", "provider", providerType, "error", createErr)
		return store.User{}, ssoErrFailed
	}
	s.recordAudit(ctx, "sso", "user_sso_provisioned", "user:"+created.ID, clientIP(r))
	s.recordAudit(ctx, created.Name, "sso_account_linked", "provider:"+providerType, clientIP(r))
	return created, ""
}

// recordLicenseSeatDenied writes the same audit event for every account
// provisioning path that is rejected by the license seat limit.
func (s *Server) recordLicenseSeatDenied(ctx context.Context, r *http.Request, providerType string) {
	state, err := s.loadLicenseState(ctx)
	licenseID := ""
	if err == nil && state != nil && state.Present {
		licenseID = state.Doc.LicenseID
	}
	actor := "sso"
	if providerType != "" {
		actor = providerType
	}
	s.recordAuditOrg(ctx, actor, "license_limit_denied", "license:"+licenseID, "", clientIP(r))
}

func (s *Server) issueSSOExchangeCode(ctx context.Context, r *http.Request, providerType string, user store.User) (string, error) {
	raw, digest, err := auth.NewSSOExchangeCode()
	if err != nil {
		return "", err
	}
	now := s.nowTime()
	if err := s.store.CreateSSOExchangeCode(ctx, store.SSOExchangeCode{
		CodeHash:  digest,
		UserID:    user.ID,
		Provider:  providerType,
		ExpiresAt: now.Add(s.ssoExchangeTTL),
		CreatedAt: now,
	}); err != nil {
		return "", err
	}
	return raw, nil
}

/* --------------------------------- OIDC ----------------------------------- */

func oidcConfigFromMap(config map[string]any) oidc.Config {
	redirectURI := configString(config, "redirect_uri")
	if redirectURI == "" {
		redirectURI = configString(config, "redirect_url")
	}
	return oidc.Config{
		Issuer:                configString(config, "issuer"),
		ClientID:              configString(config, "client_id"),
		ClientSecret:          configString(config, "client_secret"),
		RedirectURI:           redirectURI,
		Scopes:                configStringSlice(config, "scopes"),
		AutoCreate:            configBool(config, "auto_create", false),
		DefaultRole:           configString(config, "default_role"),
		EmailClaim:            configString(config, "email_claim"),
		NameClaim:             configString(config, "name_claim"),
		UsernameClaim:         configString(config, "username_claim"),
		RequireVerifiedEmail:  configBool(config, "require_verified_email", false),
		AuthorizationEndpoint: configString(config, "authorization_endpoint"),
		TokenEndpoint:         configString(config, "token_endpoint"),
		JWKSURI:               configString(config, "jwks_uri"),
	}
}

// handleOIDCLogin starts the authorization-code + PKCE flow: it creates a
// one-time state/nonce/PKCE verifier, persists it and redirects to the IdP.
func (s *Server) handleOIDCLogin(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	_, config, ok, err := s.enabledProvider(ctx, "oidc")
	if err != nil {
		slog.Error("oidc provider lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start OIDC login")
		return
	}
	if !ok {
		writeError(w, http.StatusConflict, "sso_not_enabled",
			"OIDC login is not configured or not enabled")
		return
	}
	cfg := oidcConfigFromMap(config)
	state, err := oidc.NewState()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start OIDC login")
		return
	}
	nonce, err := oidc.NewState()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start OIDC login")
		return
	}
	verifier, challenge, err := oidc.NewPKCE()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start OIDC login")
		return
	}
	authorizeURL, err := s.oidcProvider.AuthorizeURL(ctx, cfg, state, nonce, challenge)
	if err != nil {
		slog.Warn("oidc discovery failed", "error", err)
		s.auditSSOFailure(r, "oidc", "discovery_failed: "+err.Error(), "")
		writeError(w, http.StatusBadGateway, "sso_unavailable",
			"could not reach the OIDC provider; check the issuer configuration")
		return
	}
	now := s.nowTime()
	if err := s.store.CreateSSOState(ctx, store.SSOState{
		StateHash:    auth.HashToken(state),
		Provider:     "oidc",
		Nonce:        nonce,
		CodeVerifier: verifier,
		RedirectURI:  cfg.RedirectURI,
		ExpiresAt:    now.Add(ssoStateTTL),
		CreatedAt:    now,
	}); err != nil {
		slog.Error("storing oidc login state failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start OIDC login")
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Location", authorizeURL)
	w.WriteHeader(http.StatusFound)
}

// handleOIDCCallback completes the OIDC flow: it consumes the one-time state,
// exchanges the code, verifies the ID token (signature, iss/aud/exp/nonce),
// maps/provisions the account and redirects with a one-time exchange code.
func (s *Server) handleOIDCCallback(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	query := r.URL.Query()
	if idpError := strings.TrimSpace(query.Get("error")); idpError != "" {
		s.auditSSOFailure(r, "oidc", "idp_error: "+idpError, "")
		s.ssoRedirectError(w, r, ssoErrAccessDenied)
		return
	}
	state := strings.TrimSpace(query.Get("state"))
	code := strings.TrimSpace(query.Get("code"))
	if state == "" || code == "" {
		s.auditSSOFailure(r, "oidc", "missing state or code", "")
		s.ssoRedirectError(w, r, ssoErrStateInvalid)
		return
	}
	now := s.nowTime()
	stored, err := s.store.ConsumeSSOState(ctx, auth.HashToken(state), now)
	if err != nil {
		if errors.Is(err, store.ErrSSOStateNotFound) {
			s.auditSSOFailure(r, "oidc", "state unknown, expired or already used", "")
			s.ssoRedirectError(w, r, ssoErrStateInvalid)
			return
		}
		slog.Error("consuming oidc login state failed", "error", err)
		s.auditSSOFailure(r, "oidc", "state storage error", "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	if stored.Provider != "oidc" {
		s.auditSSOFailure(r, "oidc", "state provider mismatch", "")
		s.ssoRedirectError(w, r, ssoErrStateInvalid)
		return
	}
	_, config, ok, err := s.enabledProvider(ctx, "oidc")
	if err != nil || !ok {
		s.auditSSOFailure(r, "oidc", "provider no longer enabled", "")
		s.ssoRedirectError(w, r, ssoErrNotEnabled)
		return
	}
	cfg := oidcConfigFromMap(config)
	tokens, err := s.oidcProvider.Exchange(ctx, cfg, code, stored.CodeVerifier)
	if err != nil {
		s.auditSSOFailure(r, "oidc", "token exchange failed: "+err.Error(), "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	claims, err := s.oidcProvider.VerifyIDToken(ctx, cfg, tokens.IDToken, stored.Nonce)
	if err != nil {
		s.auditSSOFailure(r, "oidc", "id_token validation failed: "+err.Error(), "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	account := oidc.MapAccount(cfg, claims)
	user, publicErr := s.resolveSSOUser(ctx, r, "oidc", ssoAccount{
		Username:    account.Username,
		DisplayName: account.DisplayName,
		Email:       account.Email,
	}, cfg.AutoCreate, cfg.DefaultRole)
	if publicErr != "" {
		s.auditSSOFailure(r, "oidc", "account mapping failed: "+publicErr, account.Username)
		s.ssoRedirectError(w, r, publicErr)
		return
	}
	rawCode, err := s.issueSSOExchangeCode(ctx, r, "oidc", user)
	if err != nil {
		slog.Error("issuing oidc exchange code failed", "error", err)
		s.auditSSOFailure(r, "oidc", "exchange code storage error", user.Name)
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	s.recordAuditOrg(ctx, user.Name, "sso_login_succeeded", "provider:oidc", "", clientIP(r))
	slog.Info("oidc login succeeded", "user", user.Name, "subject", claims.Subject)
	s.ssoRedirectSuccess(w, r, rawCode)
}

/* --------------------------------- SAML ----------------------------------- */

// samlRuntimeConfig is the resolved SAML configuration after applying IdP
// metadata (if configured) and defaulting the SP entity id / ACS URL.
type samlRuntimeConfig struct {
	IdPEntityID      string
	SSOURL           string
	Certificate      string
	SPEntityID       string
	ACSURL           string
	NameIDFormat     string
	AutoCreate       bool
	DefaultRole      string
	AttributeMapping map[string]string
}

func (s *Server) resolveSAMLConfig(ctx context.Context, r *http.Request, config map[string]any) (samlRuntimeConfig, error) {
	resolved := samlRuntimeConfig{
		IdPEntityID:      configString(config, "entity_id"),
		SSOURL:           configString(config, "sso_url"),
		Certificate:      configString(config, "certificate"),
		SPEntityID:       configString(config, "sp_entity_id"),
		ACSURL:           configString(config, "acs_url"),
		NameIDFormat:     configString(config, "name_id_format"),
		AutoCreate:       configBool(config, "auto_create", false),
		DefaultRole:      configString(config, "default_role"),
		AttributeMapping: configStringMap(config, "attribute_mapping"),
	}
	metadataInline := configString(config, "idp_metadata")
	metadataURL := configString(config, "idp_metadata_url")
	if metadataInline != "" || metadataURL != "" {
		var metadataBytes []byte
		if metadataInline != "" {
			metadataBytes = []byte(metadataInline)
		} else {
			request, err := http.NewRequestWithContext(ctx, http.MethodGet, metadataURL, nil)
			if err != nil {
				return samlRuntimeConfig{}, fmt.Errorf("build metadata request: %w", err)
			}
			request.Header.Set("Accept", "application/samlmetadata+xml, application/xml")
			response, err := s.ssoHTTP.Do(request)
			if err != nil {
				return samlRuntimeConfig{}, fmt.Errorf("fetch idp metadata: %w", err)
			}
			defer response.Body.Close()
			if response.StatusCode != http.StatusOK {
				return samlRuntimeConfig{}, fmt.Errorf("idp metadata endpoint returned HTTP %d", response.StatusCode)
			}
			metadataBytes, err = io.ReadAll(io.LimitReader(response.Body, ssoMaxMetadataBytes))
			if err != nil {
				return samlRuntimeConfig{}, fmt.Errorf("read idp metadata: %w", err)
			}
		}
		metadata, err := saml.ParseMetadata(metadataBytes)
		if err != nil {
			return samlRuntimeConfig{}, fmt.Errorf("parse idp metadata: %w", err)
		}
		if resolved.IdPEntityID == "" {
			resolved.IdPEntityID = metadata.EntityID
		}
		if resolved.SSOURL == "" {
			resolved.SSOURL = metadata.SSOURL
		}
		if resolved.Certificate == "" {
			resolved.Certificate = metadata.Certificate
		}
	}
	origin := requestOrigin(r)
	if resolved.ACSURL == "" {
		resolved.ACSURL = origin + "/api/v1/auth/saml/callback"
	}
	if resolved.SPEntityID == "" {
		if parsed, err := url.Parse(resolved.ACSURL); err == nil && parsed.Scheme != "" && parsed.Host != "" {
			resolved.SPEntityID = parsed.Scheme + "://" + parsed.Host
		} else {
			resolved.SPEntityID = "renamehub-control-plane"
		}
	}
	if resolved.IdPEntityID == "" || resolved.SSOURL == "" || resolved.Certificate == "" {
		return samlRuntimeConfig{}, errors.New("saml configuration is incomplete (entity_id, sso_url and certificate are required)")
	}
	return resolved, nil
}

// handleSAMLLogin starts SP-initiated SSO: it builds an AuthnRequest, stores a
// one-time request id / RelayState binding and redirects via HTTP-Redirect.
func (s *Server) handleSAMLLogin(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	_, config, ok, err := s.enabledProvider(ctx, "saml")
	if err != nil {
		slog.Error("saml provider lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start SAML login")
		return
	}
	if !ok {
		writeError(w, http.StatusConflict, "sso_not_enabled",
			"SAML login is not configured or not enabled")
		return
	}
	resolved, err := s.resolveSAMLConfig(ctx, r, config)
	if err != nil {
		slog.Warn("saml configuration resolution failed", "error", err)
		s.auditSSOFailure(r, "saml", "configuration: "+err.Error(), "")
		writeError(w, http.StatusBadGateway, "sso_unavailable",
			"the SAML provider configuration is incomplete or its metadata is unreachable")
		return
	}
	now := s.nowTime()
	requestID, requestXML, err := saml.BuildAuthnRequest(saml.AuthnRequestOptions{
		SPEntityID:   resolved.SPEntityID,
		ACSURL:       resolved.ACSURL,
		Destination:  resolved.SSOURL,
		NameIDFormat: resolved.NameIDFormat,
		Now:          now,
	})
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start SAML login")
		return
	}
	encodedRequest, err := saml.EncodeAuthnRequest(requestXML)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start SAML login")
		return
	}
	relayState, err := oidc.NewState()
	if err != nil {
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start SAML login")
		return
	}
	if err := s.store.CreateSSOState(ctx, store.SSOState{
		StateHash:   auth.HashToken(relayState),
		Provider:    "saml",
		RequestID:   requestID,
		RelayState:  relayState,
		RedirectURI: resolved.ACSURL,
		ExpiresAt:   now.Add(ssoStateTTL),
		CreatedAt:   now,
	}); err != nil {
		slog.Error("storing saml login state failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not start SAML login")
		return
	}
	parsedSSO, err := url.Parse(resolved.SSOURL)
	if err != nil {
		writeError(w, http.StatusBadGateway, "sso_unavailable", "the SAML SSO URL is invalid")
		return
	}
	query := parsedSSO.Query()
	query.Set("SAMLRequest", encodedRequest)
	query.Set("RelayState", relayState)
	parsedSSO.RawQuery = query.Encode()
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Location", parsedSSO.String())
	w.WriteHeader(http.StatusFound)
}

// handleSAMLCallback validates the IdP's POST response (XML signature,
// issuer, request correlation, destination, audience and validity window),
// maps/provisions the account and redirects with a one-time exchange code.
func (s *Server) handleSAMLCallback(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	r.Body = http.MaxBytesReader(w, r.Body, 2*1024*1024)
	if err := r.ParseForm(); err != nil {
		s.auditSSOFailure(r, "saml", "form parse failed", "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	samlResponse := strings.TrimSpace(r.PostForm.Get("SAMLResponse"))
	relayState := strings.TrimSpace(r.PostForm.Get("RelayState"))
	if samlResponse == "" || relayState == "" {
		s.auditSSOFailure(r, "saml", "missing SAMLResponse or RelayState", "")
		s.ssoRedirectError(w, r, ssoErrStateInvalid)
		return
	}
	now := s.nowTime()
	stored, err := s.store.ConsumeSSOState(ctx, auth.HashToken(relayState), now)
	if err != nil {
		if errors.Is(err, store.ErrSSOStateNotFound) {
			s.auditSSOFailure(r, "saml", "relay state unknown, expired or already used", "")
			s.ssoRedirectError(w, r, ssoErrStateInvalid)
			return
		}
		slog.Error("consuming saml login state failed", "error", err)
		s.auditSSOFailure(r, "saml", "state storage error", "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	if stored.Provider != "saml" {
		s.auditSSOFailure(r, "saml", "state provider mismatch", "")
		s.ssoRedirectError(w, r, ssoErrStateInvalid)
		return
	}
	_, config, ok, err := s.enabledProvider(ctx, "saml")
	if err != nil || !ok {
		s.auditSSOFailure(r, "saml", "provider no longer enabled", "")
		s.ssoRedirectError(w, r, ssoErrNotEnabled)
		return
	}
	resolved, err := s.resolveSAMLConfig(ctx, r, config)
	if err != nil {
		s.auditSSOFailure(r, "saml", "configuration: "+err.Error(), "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	certificate, err := saml.ParseCertificate(resolved.Certificate)
	if err != nil {
		s.auditSSOFailure(r, "saml", "certificate: "+err.Error(), "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	decoded, err := saml.DecodeSAMLResponse(samlResponse)
	if err != nil {
		s.auditSSOFailure(r, "saml", "response decode: "+err.Error(), "")
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	response, signatures, err := saml.ValidateResponseXML(decoded, certificate, saml.ValidateOptions{
		IdPEntityID:  resolved.IdPEntityID,
		SPEntityID:   resolved.SPEntityID,
		ACSURL:       resolved.ACSURL,
		InResponseTo: stored.RequestID,
		Now:          now,
		ClockSkew:    120 * time.Second,
		MaxIssueAge:  15 * time.Minute,
	})
	if err != nil {
		s.auditSSOFailure(r, "saml", "response validation: "+err.Error(), "")
		if strings.Contains(err.Error(), "status is not success") {
			s.ssoRedirectError(w, r, ssoErrAccessDenied)
			return
		}
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	account := samlAccount(resolved, response.Assertion)
	user, publicErr := s.resolveSSOUser(ctx, r, "saml", account, resolved.AutoCreate, resolved.DefaultRole)
	if publicErr != "" {
		s.auditSSOFailure(r, "saml", "account mapping failed: "+publicErr, account.Username)
		s.ssoRedirectError(w, r, publicErr)
		return
	}
	rawCode, err := s.issueSSOExchangeCode(ctx, r, "saml", user)
	if err != nil {
		slog.Error("issuing saml exchange code failed", "error", err)
		s.auditSSOFailure(r, "saml", "exchange code storage error", user.Name)
		s.ssoRedirectError(w, r, ssoErrFailed)
		return
	}
	s.recordAuditOrg(ctx, user.Name, "sso_login_succeeded", "provider:saml", "", clientIP(r))
	slog.Info("saml login succeeded", "user", user.Name, "name_id", response.Assertion.NameID,
		"signatures", len(signatures))
	s.ssoRedirectSuccess(w, r, rawCode)
}

func samlAccount(resolved samlRuntimeConfig, assertion *saml.Assertion) ssoAccount {
	if assertion == nil {
		return ssoAccount{}
	}
	mapped := func(field string, defaults ...string) string {
		if name := strings.TrimSpace(resolved.AttributeMapping[field]); name != "" {
			if values := assertion.AttributeValues(name); len(values) > 0 && strings.TrimSpace(values[0]) != "" {
				return strings.TrimSpace(values[0])
			}
		}
		for _, name := range defaults {
			if values := assertion.AttributeValues(name); len(values) > 0 && strings.TrimSpace(values[0]) != "" {
				return strings.TrimSpace(values[0])
			}
		}
		return ""
	}
	nameID := strings.TrimSpace(assertion.NameID)
	email := mapped("email", "email", "mail", "emailAddress", "http://schemas.xmlsoap.org/ws/2005/05/identity/claims/emailaddress")
	if email == "" && strings.Contains(nameID, "@") {
		email = nameID
	}
	displayName := mapped("name", "name", "displayName", "cn", "givenName")
	if displayName == "" {
		displayName = mapped("display_name", "displayName", "name", "cn")
	}
	usernameRaw := mapped("username", "uid", "sAMAccountName", "preferred_username", "username", "userPrincipalName")
	if usernameRaw == "" {
		if email != "" {
			usernameRaw = email
		} else {
			usernameRaw = nameID
		}
	}
	username := oidc.SanitizeUsername(usernameRaw)
	if displayName == "" {
		if email != "" {
			displayName = email
		} else {
			displayName = username
		}
	}
	return ssoAccount{Username: username, DisplayName: oidc.TruncateRunes(displayName, 40), Email: email}
}

// handleSAMLMetadata publishes SP metadata so an IdP administrator can
// configure the service provider (entity id, ACS URL, requested NameID format).
func (s *Server) handleSAMLMetadata(w http.ResponseWriter, r *http.Request) {
	_, config, ok, err := s.enabledProvider(r.Context(), "saml")
	if err != nil {
		slog.Error("saml provider lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not build SP metadata")
		return
	}
	if !ok {
		writeError(w, http.StatusNotFound, "not_found", "SAML login is not enabled")
		return
	}
	resolved, err := s.resolveSAMLConfig(r.Context(), r, config)
	if err != nil {
		writeError(w, http.StatusBadGateway, "sso_unavailable", "the SAML provider configuration is incomplete")
		return
	}
	nameIDFormat := resolved.NameIDFormat
	if nameIDFormat == "" {
		nameIDFormat = saml.DefaultNameIDFormat
	}
	document := `<md:EntityDescriptor xmlns:md="` + saml.NSMetadata + `" entityID="` + xmlEscape(resolved.SPEntityID) + `">` +
		`<md:SPSSODescriptor AuthnRequestsSigned="false" WantAssertionsSigned="true" protocolSupportEnumeration="urn:oasis:names:tc:SAML:2.0:protocol">` +
		`<md:NameIDFormat>` + xmlEscape(nameIDFormat) + `</md:NameIDFormat>` +
		`<md:AssertionConsumerService Binding="` + saml.BindingHTTPPost + `" Location="` + xmlEscape(resolved.ACSURL) + `" index="0" isDefault="true"/>` +
		`</md:SPSSODescriptor></md:EntityDescriptor>`
	w.Header().Set("Content-Type", "application/samlmetadata+xml; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write([]byte(document))
}

func xmlEscape(value string) string {
	replacer := strings.NewReplacer("&", "&amp;", "<", "&lt;", ">", "&gt;", `"`, "&quot;", "'", "&apos;")
	return replacer.Replace(value)
}

/* --------------------------------- LDAP ----------------------------------- */

func ldapConfigFromMap(config map[string]any) ldapclient.Config {
	timeout := 5 * time.Second
	if raw, ok := config["timeout_seconds"].(float64); ok && raw >= 1 && raw <= 30 {
		timeout = time.Duration(raw) * time.Second
	}
	return ldapclient.Config{
		URL:                   configString(config, "url"),
		BindDN:                configString(config, "bind_dn"),
		BindPassword:          configString(config, "bind_password"),
		BaseDN:                configString(config, "base_dn"),
		UserFilter:            configString(config, "user_filter"),
		AttributeMapping:      configStringMap(config, "attribute_mapping"),
		StartTLS:              configBool(config, "start_tls", false),
		TLSInsecureSkipVerify: configBool(config, "tls_skip_verify", false),
		Timeout:               timeout,
	}
}

func ldapAccount(cfg ldapclient.Config, entry ldapclient.Entry) ssoAccount {
	mapped := func(field string, defaults ...string) string {
		if name := strings.TrimSpace(cfg.AttributeMapping[field]); name != "" {
			if value := strings.TrimSpace(entry.First(name)); value != "" {
				return value
			}
		}
		return strings.TrimSpace(entry.First(defaults...))
	}
	usernameRaw := mapped("username", "uid", "sAMAccountName", "userPrincipalName", "cn")
	email := mapped("email", "mail", "userPrincipalName")
	displayName := mapped("display_name", "displayName", "cn", "name")
	if displayName == "" {
		displayName = mapped("name", "displayName", "cn")
	}
	if usernameRaw == "" {
		usernameRaw = email
	}
	if usernameRaw == "" {
		usernameRaw = entry.DN
	}
	username := oidc.SanitizeUsername(usernameRaw)
	if displayName == "" {
		if email != "" {
			displayName = email
		} else {
			displayName = username
		}
	}
	return ssoAccount{Username: username, DisplayName: oidc.TruncateRunes(displayName, 40), Email: email}
}

// handleLDAPLogin authenticates a username/password against the directory:
// service bind, user search, user bind. Failures are rate limited with the
// same lockout policy as local logins and never reveal whether the account
// exists in the directory.
func (s *Server) handleLDAPLogin(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	var request struct {
		Username string `json:"username"`
		Name     string `json:"name"`
		User     string `json:"user"`
		Password string `json:"password"`
		Pass     string `json:"pass"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	username := strings.TrimSpace(request.Username)
	if username == "" {
		username = strings.TrimSpace(request.Name)
	}
	if username == "" {
		username = strings.TrimSpace(request.User)
	}
	password := request.Password
	if password == "" {
		password = request.Pass
	}
	ip := clientIP(r)
	if username == "" || password == "" {
		s.recordAudit(ctx, username, "login_failed", "provider:ldap", ip)
		writeError(w, http.StatusUnauthorized, "invalid_credentials", "invalid username or password")
		return
	}
	now := s.nowTime()
	lockKey := "ldap:" + username
	lock, err := s.store.LoginLockStatus(ctx, lockKey, now)
	if err != nil {
		slog.Error("ldap login lock status failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
		return
	}
	if lock.Locked {
		s.recordAudit(ctx, username, "login_locked", "provider:ldap", ip)
		writeLoginLocked(w, lock.RetryAfter)
		return
	}
	_, config, ok, err := s.enabledProvider(ctx, "ldap")
	if err != nil {
		slog.Error("ldap provider lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
		return
	}
	if !ok {
		writeError(w, http.StatusConflict, "sso_not_enabled",
			"LDAP login is not configured or not enabled")
		return
	}
	cfg := ldapConfigFromMap(config)
	entry, authErr := ldapclient.Authenticate(ctx, cfg, username, password)
	if authErr != nil {
		switch {
		case errors.Is(authErr, ldapclient.ErrInvalidCredentials),
			errors.Is(authErr, ldapclient.ErrUserNotFound),
			errors.Is(authErr, ldapclient.ErrAmbiguousUser):
			failure, failureErr := s.store.RecordLoginFailure(ctx, lockKey, now,
				s.cfg.LoginMaxFailures, s.cfg.LoginLockDuration)
			s.recordAudit(ctx, username, "login_failed", "provider:ldap", ip)
			if failureErr != nil {
				slog.Error("could not record ldap login failure", "error", failureErr)
				writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
				return
			}
			if failure.Locked {
				s.recordAudit(ctx, username, "login_locked", "provider:ldap", ip)
				writeLoginLocked(w, failure.RetryAfter)
				return
			}
			writeError(w, http.StatusUnauthorized, "invalid_credentials", "invalid username or password")
			return
		default:
			slog.Warn("ldap directory unavailable", "error", authErr)
			s.recordAudit(ctx, username, "sso_login_failed", "provider:ldap", ip)
			writeError(w, http.StatusServiceUnavailable, "ldap_unavailable",
				"the directory service is unavailable; contact an administrator")
			return
		}
	}
	if err := s.store.ClearLoginFailures(ctx, lockKey); err != nil {
		slog.Warn("could not clear ldap login failures", "error", err)
	}
	// LDAP auto-provisions accounts by default (operators unless configured
	// otherwise); set auto_create=false to require pre-provisioned accounts.
	autoCreate := configBool(config, "auto_create", true)
	defaultRole := configString(config, "default_role")
	account := ldapAccount(cfg, entry)
	user, publicErr := s.resolveSSOUser(ctx, r, "ldap", account, autoCreate, defaultRole)
	if publicErr != "" {
		s.auditSSOFailure(r, "ldap", "account mapping failed: "+publicErr, username)
		switch publicErr {
		case ssoErrLicenseLimit:
			writeError(w, http.StatusForbidden, "license_seat_limit_exceeded",
				"the license seat limit has been reached; ask an administrator to increase the license")
		case ssoErrAccountAbsent:
			writeError(w, http.StatusForbidden, "ldap_account_not_provisioned",
				"the directory account is not linked to a local RenameHub account")
		default:
			writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
		}
		return
	}
	s.recordAudit(ctx, user.Name, "sso_login_succeeded", "provider:ldap", ip)
	// Accounts with MFA enabled must still complete the TOTP/recovery step.
	credential, mfaErr := s.store.GetMFACredential(ctx, user.ID)
	if mfaErr != nil && !errors.Is(mfaErr, store.ErrMFANotFound) {
		slog.Error("mfa credential lookup failed", "error", mfaErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
		return
	}
	if mfaErr == nil && credential.Enabled {
		rawChallenge, challengeHash, tokenErr := auth.NewSessionToken()
		if tokenErr != nil {
			writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
			return
		}
		challengeExpiresAt := now.Add(s.mfaChallengeTTL)
		if err := s.store.CreateMFAChallenge(ctx, challengeHash, user.ID, "", challengeExpiresAt); err != nil {
			slog.Error("mfa challenge creation failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not complete login")
			return
		}
		s.recordAudit(ctx, user.Name, "mfa_challenge_issued", user.Name, ip)
		writeOK(w, map[string]any{
			"mfa_required":            true,
			"mfa_token":               rawChallenge,
			"expires_at":              challengeExpiresAt.Format(time.RFC3339),
			"user":                    userPayload(user),
			"provider":                "ldap",
			"mfa_enrollment_required": false,
			"mfa_policy_required":     s.mfaPolicyApplies(user),
		})
		return
	}
	rawSession, sessionHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	expiresAt := now.Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(ctx, user.ID, sessionHash, expiresAt, ip, r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	enrollmentRequired := s.mfaPolicyApplies(user)
	if enrollmentRequired {
		s.recordAudit(ctx, user.Name, "mfa_enrollment_required", "mfa:"+user.ID, ip)
	}
	s.recordAudit(ctx, user.Name, "login_success", user.Name, ip)
	writeOK(w, map[string]any{
		"token":                   rawSession,
		"token_type":              "Bearer",
		"expires_at":              expiresAt.Format(time.RFC3339),
		"user":                    userPayload(user),
		"organization_id":         "",
		"provider":                "ldap",
		"mfa_enrollment_required": enrollmentRequired,
		"mfa_policy_required":     s.mfaPolicyApplies(user),
	})
}

/* --------------------------- SSO code exchange ----------------------------- */

// handleSSOExchange exchanges the one-time code issued after an OIDC/SAML
// callback for a session token (or an MFA challenge when the account has MFA
// enabled). It reuses the exact same session and audit path as local login.
func (s *Server) handleSSOExchange(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	var request struct {
		Code string `json:"code"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	rawCode := strings.TrimSpace(request.Code)
	if rawCode == "" {
		writeError(w, http.StatusUnauthorized, "invalid_sso_code",
			"the SSO exchange code is invalid, expired or already used")
		return
	}
	now := s.nowTime()
	exchange, err := s.store.ConsumeSSOExchangeCode(ctx, auth.HashToken(rawCode), now)
	if err != nil {
		if errors.Is(err, store.ErrSSOExchangeNotFound) {
			writeError(w, http.StatusUnauthorized, "invalid_sso_code",
				"the SSO exchange code is invalid, expired or already used")
			return
		}
		slog.Error("consuming sso exchange code failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete SSO login")
		return
	}
	user, err := s.store.FindUserByID(ctx, exchange.UserID)
	if err != nil {
		writeError(w, http.StatusUnauthorized, "invalid_sso_code",
			"the SSO exchange code is invalid, expired or already used")
		return
	}
	ip := clientIP(r)
	credential, mfaErr := s.store.GetMFACredential(ctx, user.ID)
	if mfaErr != nil && !errors.Is(mfaErr, store.ErrMFANotFound) {
		slog.Error("mfa credential lookup failed", "error", mfaErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not complete SSO login")
		return
	}
	if mfaErr == nil && credential.Enabled {
		rawChallenge, challengeHash, tokenErr := auth.NewSessionToken()
		if tokenErr != nil {
			writeError(w, http.StatusInternalServerError, "internal_error", "could not complete SSO login")
			return
		}
		challengeExpiresAt := now.Add(s.mfaChallengeTTL)
		if err := s.store.CreateMFAChallenge(ctx, challengeHash, user.ID, exchange.OrganizationID, challengeExpiresAt); err != nil {
			slog.Error("mfa challenge creation failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not complete SSO login")
			return
		}
		s.recordAuditOrg(ctx, user.Name, "mfa_challenge_issued", user.Name, exchange.OrganizationID, ip)
		writeOK(w, map[string]any{
			"mfa_required":            true,
			"mfa_token":               rawChallenge,
			"expires_at":              challengeExpiresAt.Format(time.RFC3339),
			"user":                    userPayload(user),
			"provider":                exchange.Provider,
			"organization_id":         exchange.OrganizationID,
			"mfa_enrollment_required": false,
			"mfa_policy_required":     s.mfaPolicyApplies(user),
		})
		return
	}
	rawSession, sessionHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	expiresAt := now.Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(ctx, user.ID, sessionHash, expiresAt, ip, r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	if exchange.OrganizationID != "" {
		if err := s.store.SetSessionOrganization(ctx, sessionHash, exchange.OrganizationID); err != nil {
			slog.Warn("could not associate session organization", "error", err)
		}
	}
	enrollmentRequired := s.mfaPolicyApplies(user)
	if enrollmentRequired {
		s.recordAuditOrg(ctx, user.Name, "mfa_enrollment_required", "mfa:"+user.ID, exchange.OrganizationID, ip)
	}
	s.recordAuditOrg(ctx, user.Name, "login_success", user.Name, exchange.OrganizationID, ip)
	writeOK(w, map[string]any{
		"token":                   rawSession,
		"token_type":              "Bearer",
		"expires_at":              expiresAt.Format(time.RFC3339),
		"user":                    userPayload(user),
		"organization_id":         exchange.OrganizationID,
		"provider":                exchange.Provider,
		"mfa_enrollment_required": enrollmentRequired,
		"mfa_policy_required":     s.mfaPolicyApplies(user),
	})
}
