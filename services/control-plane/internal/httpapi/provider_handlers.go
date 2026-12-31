package httpapi

import (
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"net/url"
	"strings"

	"renamehub.local/control-plane/internal/store"
)

var providerTypes = []string{"oidc", "saml", "ldap"}

func validProviderType(providerType string) bool {
	for _, candidate := range providerTypes {
		if candidate == providerType {
			return true
		}
	}
	return false
}

func providerSecretKeys(providerType string) []string {
	switch providerType {
	case "oidc":
		return []string{"client_secret"}
	case "ldap":
		return []string{"bind_password"}
	default:
		return nil
	}
}

func decodeProviderConfig(raw []byte) map[string]any {
	config := map[string]any{}
	if len(raw) == 0 {
		return config
	}
	if err := json.Unmarshal(raw, &config); err != nil {
		return map[string]any{}
	}
	return config
}

func redactProviderConfig(providerType string, raw []byte) (map[string]any, bool) {
	config := decodeProviderConfig(raw)
	hasSecret := false
	for _, key := range providerSecretKeys(providerType) {
		if value, ok := config[key].(string); ok && value != "" {
			hasSecret = true
			config[key] = "***"
		}
	}
	return config, hasSecret
}

// providerLoginEnabled reports whether a stored provider is ready to serve
// SSO logins: it must be configured, enabled and carry the minimum fields
// required by its login flow.
func providerLoginEnabled(providerType string, provider store.AuthProvider, configured bool) bool {
	if !configured || !provider.Enabled {
		return false
	}
	config := decodeProviderConfig(provider.Config)
	str := func(key string) string {
		value, _ := config[key].(string)
		return strings.TrimSpace(value)
	}
	switch providerType {
	case "oidc":
		return str("issuer") != "" && str("client_id") != "" &&
			(str("redirect_uri") != "" || str("redirect_url") != "")
	case "saml":
		hasDirect := str("sso_url") != "" && str("certificate") != ""
		hasMetadata := str("idp_metadata") != "" || str("idp_metadata_url") != ""
		return str("entity_id") != "" && (hasDirect || hasMetadata)
	case "ldap":
		return str("url") != "" && str("base_dn") != ""
	}
	return false
}

func providerPayload(providerType string, provider store.AuthProvider, configured bool) map[string]any {
	config := map[string]any{}
	hasSecret := false
	if configured {
		config, hasSecret = redactProviderConfig(providerType, provider.Config)
	}
	return map[string]any{
		"type":          providerType,
		"enabled":       configured && provider.Enabled,
		"configured":    configured,
		"config":        config,
		"has_secret":    hasSecret,
		"updated_by":    provider.UpdatedBy,
		"updated_at":    optionalTime(&provider.UpdatedAt),
		"login_enabled": providerLoginEnabled(providerType, provider, configured),
	}
}

func validateProviderConfig(providerType string, config map[string]any) error {
	requireString := func(key string) (string, error) {
		value, ok := config[key].(string)
		if !ok || strings.TrimSpace(value) == "" {
			return "", fmt.Errorf("%s is required", key)
		}
		return strings.TrimSpace(value), nil
	}
	validateHTTPURL := func(key, value string, allowLocalHTTP bool) error {
		parsed, err := url.Parse(value)
		if err != nil || parsed.Host == "" {
			return fmt.Errorf("%s must be a valid URL", key)
		}
		switch parsed.Scheme {
		case "https":
			return nil
		case "http":
			if allowLocalHTTP {
				host := strings.ToLower(parsed.Hostname())
				if host == "localhost" || host == "127.0.0.1" || host == "::1" {
					return nil
				}
			}
			return fmt.Errorf("%s must use https (http is only allowed for localhost)", key)
		default:
			return fmt.Errorf("%s must be an http(s) URL", key)
		}
	}
	optionalString := func(key string) (string, error) {
		value, exists := config[key]
		if !exists || value == nil {
			return "", nil
		}
		text, isString := value.(string)
		if !isString {
			return "", fmt.Errorf("%s must be a string", key)
		}
		return strings.TrimSpace(text), nil
	}
	optionalBool := func(key string) (bool, error) {
		value, exists := config[key]
		if !exists || value == nil {
			return false, nil
		}
		flag, isBool := value.(bool)
		if !isBool {
			return false, fmt.Errorf("%s must be a boolean", key)
		}
		return flag, nil
	}
	validateRole := func(key string) error {
		role, err := optionalString(key)
		if err != nil {
			return err
		}
		if role == "" {
			return nil
		}
		switch strings.ToLower(role) {
		case "operator", "auditor":
			return nil
		default:
			return fmt.Errorf("%s must be operator or auditor", key)
		}
	}
	validateMapping := func(key string) error {
		mapping, ok := config[key]
		if !ok || mapping == nil {
			return nil
		}
		object, isMap := mapping.(map[string]any)
		if !isMap {
			return fmt.Errorf("%s must be an object", key)
		}
		for field, value := range object {
			text, isString := value.(string)
			if !isString || strings.TrimSpace(text) == "" {
				return fmt.Errorf("%s.%s must be a non-empty string", key, field)
			}
		}
		return nil
	}
	switch providerType {
	case "oidc":
		issuer, err := requireString("issuer")
		if err != nil {
			return err
		}
		if err := validateHTTPURL("issuer", issuer, true); err != nil {
			return err
		}
		if _, err := requireString("client_id"); err != nil {
			return err
		}
		redirectURI, _ := optionalString("redirect_uri")
		redirectURL, _ := optionalString("redirect_url")
		if redirectURI == "" && redirectURL == "" {
			return errors.New("redirect_uri is required")
		}
		if redirectURI == "" {
			redirectURI = redirectURL
		}
		if err := validateHTTPURL("redirect_uri", redirectURI, true); err != nil {
			return err
		}
		if secret, ok := config["client_secret"]; ok {
			if _, isString := secret.(string); !isString {
				return errors.New("client_secret must be a string")
			}
		}
		if scopes, ok := config["scopes"]; ok && scopes != nil {
			list, isList := scopes.([]any)
			if !isList {
				return errors.New("scopes must be an array of strings")
			}
			for _, item := range list {
				if _, isString := item.(string); !isString {
					return errors.New("scopes must be an array of strings")
				}
			}
		}
		for _, key := range []string{"authorization_endpoint", "token_endpoint", "jwks_uri"} {
			value, err := optionalString(key)
			if err != nil {
				return err
			}
			if value != "" {
				if err := validateHTTPURL(key, value, true); err != nil {
					return err
				}
			}
		}
		for _, key := range []string{"auto_create", "require_verified_email"} {
			if _, err := optionalBool(key); err != nil {
				return err
			}
		}
		if err := validateRole("default_role"); err != nil {
			return err
		}
		for _, key := range []string{"email_claim", "name_claim", "username_claim"} {
			if _, err := optionalString(key); err != nil {
				return err
			}
		}
	case "saml":
		if _, err := requireString("entity_id"); err != nil {
			return err
		}
		ssoURL, _ := optionalString("sso_url")
		certificate, _ := optionalString("certificate")
		metadataInline, _ := optionalString("idp_metadata")
		metadataURL, _ := optionalString("idp_metadata_url")
		if ssoURL == "" && certificate == "" && metadataInline == "" && metadataURL == "" {
			return errors.New("sso_url and certificate (or idp_metadata / idp_metadata_url) are required")
		}
		if ssoURL != "" {
			if err := validateHTTPURL("sso_url", ssoURL, true); err != nil {
				return err
			}
		}
		if metadataURL != "" {
			if err := validateHTTPURL("idp_metadata_url", metadataURL, true); err != nil {
				return err
			}
		}
		if ssoURL == "" && metadataInline == "" && metadataURL == "" {
			return errors.New("sso_url is required when no IdP metadata is configured")
		}
		if certificate == "" && metadataInline == "" && metadataURL == "" {
			return errors.New("certificate is required when no IdP metadata is configured")
		}
		if metadataInline != "" && !strings.Contains(metadataInline, "<") {
			return errors.New("idp_metadata must be a SAML metadata XML document")
		}
		for _, key := range []string{"sp_entity_id", "acs_url", "name_id_format"} {
			value, err := optionalString(key)
			if err != nil {
				return err
			}
			if value != "" && (key == "acs_url") {
				if err := validateHTTPURL(key, value, true); err != nil {
					return err
				}
			}
		}
		if err := validateMapping("attribute_mapping"); err != nil {
			return err
		}
		if _, err := optionalBool("auto_create"); err != nil {
			return err
		}
		if err := validateRole("default_role"); err != nil {
			return err
		}
	case "ldap":
		ldapURL, err := requireString("url")
		if err != nil {
			return err
		}
		parsed, parseErr := url.Parse(ldapURL)
		if parseErr != nil || parsed.Host == "" ||
			(parsed.Scheme != "ldap" && parsed.Scheme != "ldaps") {
			return errors.New("url must be an ldap:// or ldaps:// URL")
		}
		if _, err := requireString("base_dn"); err != nil {
			return err
		}
		bindDN, _ := optionalString("bind_dn")
		bindPassword, _ := optionalString("bind_password")
		if bindPassword != "" && bindDN == "" {
			return errors.New("bind_dn is required when bind_password is set")
		}
		if password, ok := config["bind_password"]; ok {
			if _, isString := password.(string); !isString {
				return errors.New("bind_password must be a string")
			}
		}
		if filter, ok := config["user_filter"]; ok && filter != nil {
			if _, isString := filter.(string); !isString {
				return errors.New("user_filter must be a string")
			}
		}
		if err := validateMapping("attribute_mapping"); err != nil {
			return err
		}
		for _, key := range []string{"start_tls", "tls_skip_verify", "auto_create"} {
			if _, err := optionalBool(key); err != nil {
				return err
			}
		}
		if raw, ok := config["timeout_seconds"]; ok && raw != nil {
			number, isNumber := raw.(float64)
			if !isNumber || number < 1 || number > 30 || number != float64(int(number)) {
				return errors.New("timeout_seconds must be an integer between 1 and 30")
			}
		}
		if err := validateRole("default_role"); err != nil {
			return err
		}
	default:
		return errors.New("unsupported provider type")
	}
	return nil
}

func (s *Server) handleAuthProviders(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin); !ok {
		return
	}
	stored, err := s.store.ListAuthProviders(r.Context())
	if err != nil {
		slog.Error("listing auth providers failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list identity providers")
		return
	}
	byType := make(map[string]store.AuthProvider, len(stored))
	for _, provider := range stored {
		byType[provider.Type] = provider
	}
	payload := make([]map[string]any, 0, len(providerTypes))
	for _, providerType := range providerTypes {
		provider, configured := byType[providerType]
		payload = append(payload, providerPayload(providerType, provider, configured))
	}
	writeOK(w, map[string]any{"providers": payload})
}

type saveProviderRequest struct {
	Enabled *bool           `json:"enabled"`
	Config  json.RawMessage `json:"config"`
}

func (s *Server) handleAuthProviderItem(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	providerType := strings.ToLower(strings.TrimSpace(r.PathValue("type")))
	if !validProviderType(providerType) {
		writeError(w, http.StatusNotFound, "not_found", "identity provider not found")
		return
	}
	if r.Method == http.MethodDelete {
		if err := s.store.DeleteAuthProvider(r.Context(), providerType); err != nil {
			if errors.Is(err, store.ErrAuthProviderNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "identity provider not found")
				return
			}
			slog.Error("deleting auth provider failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not delete identity provider")
			return
		}
		s.recordAudit(r.Context(), actor.Name, "auth_provider_deleted", "provider:"+providerType, clientIP(r))
		writeOK(w, map[string]any{"deleted": true, "type": providerType})
		return
	}
	var request saveProviderRequest
	if !readJSONBody(w, r, 256*1024, &request) {
		return
	}
	existing, existingErr := s.store.FindAuthProvider(r.Context(), providerType)
	existingConfig := map[string]any{}
	if existingErr == nil {
		existingConfig = decodeProviderConfig(existing.Config)
	} else if !errors.Is(existingErr, store.ErrAuthProviderNotFound) {
		slog.Error("auth provider lookup failed", "error", existingErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not save identity provider")
		return
	}
	config := map[string]any{}
	if len(request.Config) > 0 && string(request.Config) != "null" {
		if err := json.Unmarshal(request.Config, &config); err != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_provider",
				"config must be a JSON object")
			return
		}
	} else {
		config = existingConfig
	}
	// Preserve secrets when the UI submits the redacted placeholder.
	for _, key := range providerSecretKeys(providerType) {
		incoming, hasIncoming := config[key]
		if !hasIncoming || incoming == "***" {
			if previous, ok := existingConfig[key]; ok {
				config[key] = previous
			} else {
				delete(config, key)
			}
		}
	}
	// Accept redirect_url as an alias for redirect_uri so either field works.
	if providerType == "oidc" {
		if _, hasRedirect := config["redirect_uri"]; !hasRedirect {
			if alias, ok := config["redirect_url"]; ok {
				config["redirect_uri"] = alias
			}
		}
	}
	if err := validateProviderConfig(providerType, config); err != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_provider", err.Error())
		return
	}
	enabled := true
	if request.Enabled != nil {
		enabled = *request.Enabled
	} else if existingErr == nil {
		enabled = existing.Enabled
	}
	encoded, err := json.Marshal(config)
	if err != nil {
		slog.Error("encoding auth provider config failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not save identity provider")
		return
	}
	saved, err := s.store.SaveAuthProvider(r.Context(), providerType, enabled, encoded,
		actor.Name, s.nowTime())
	if err != nil {
		slog.Error("saving auth provider failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not save identity provider")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "auth_provider_updated", "provider:"+providerType, clientIP(r))
	writeOK(w, map[string]any{"provider": providerPayload(providerType, saved, true)})
}

// handleSSOStatus is intentionally public: the login page calls it before a
// session exists to decide which SSO entry points to show. It only exposes
// booleans (configured / enabled / login_enabled), never configuration or
// secrets.
func (s *Server) handleSSOStatus(w http.ResponseWriter, r *http.Request) {
	stored, err := s.store.ListAuthProviders(r.Context())
	if err != nil {
		slog.Error("listing auth providers failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load SSO status")
		return
	}
	byType := make(map[string]store.AuthProvider, len(stored))
	for _, provider := range stored {
		byType[provider.Type] = provider
	}
	providers := make(map[string]any, len(providerTypes))
	methods := make([]string, 0, len(providerTypes))
	for _, providerType := range providerTypes {
		provider, configured := byType[providerType]
		loginEnabled := providerLoginEnabled(providerType, provider, configured)
		providers[providerType] = map[string]any{
			"configured":    configured,
			"enabled":       configured && provider.Enabled,
			"login_enabled": loginEnabled,
		}
		if loginEnabled {
			methods = append(methods, providerType)
		}
	}
	writeOK(w, map[string]any{
		"providers":            providers,
		"login_enabled":        len(methods) > 0,
		"methods":              methods,
		"local_login_enabled":  true,
		"webauthn_available":   s.webAuthnEnabled,
		"mfa_policy":           s.mfaPolicyPayload(),
		"note":                 "OIDC, SAML and LDAP login are enabled when a provider is configured and enabled; local administrator login always remains available.",
	})
}

// mfaPolicyPayload describes the configured MFA enforcement policy without
// exposing any user state.
func (s *Server) mfaPolicyPayload() map[string]any {
	roles := make([]string, 0, len(s.mfaRequiredRoles))
	for _, role := range []string{RoleAdmin, RoleOperator, RoleAuditor} {
		if s.mfaRequiredRoles[role] {
			roles = append(roles, role)
		}
	}
	enforced := s.mfaRequiredAll || len(roles) > 0
	note := "MFA enrollment is optional for all accounts."
	if s.mfaRequiredAll {
		note = "MFA enrollment is required for all accounts."
	} else if enforced {
		note = "MFA enrollment is required for the configured roles."
	}
	return map[string]any{
		"enforced":       enforced,
		"required_roles": roles,
		"enforced_for_all": s.mfaRequiredAll,
		"default_off":    !enforced,
		"note":           note,
	}
}
