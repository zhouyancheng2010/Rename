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
		"login_enabled": false,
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
		redirectURI, err := requireString("redirect_uri")
		if err != nil {
			return err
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
	case "saml":
		if _, err := requireString("entity_id"); err != nil {
			return err
		}
		ssoURL, err := requireString("sso_url")
		if err != nil {
			return err
		}
		if err := validateHTTPURL("sso_url", ssoURL, true); err != nil {
			return err
		}
		if _, err := requireString("certificate"); err != nil {
			return err
		}
		if mapping, ok := config["attribute_mapping"]; ok && mapping != nil {
			if _, isMap := mapping.(map[string]any); !isMap {
				return errors.New("attribute_mapping must be an object")
			}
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
		if _, err := requireString("bind_dn"); err != nil {
			return err
		}
		if _, err := requireString("base_dn"); err != nil {
			return err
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
		if mapping, ok := config["attribute_mapping"]; ok && mapping != nil {
			if _, isMap := mapping.(map[string]any); !isMap {
				return errors.New("attribute_mapping must be an object")
			}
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

func (s *Server) handleSSOStatus(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor); !ok {
		return
	}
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
	for _, providerType := range providerTypes {
		provider, configured := byType[providerType]
		providers[providerType] = map[string]any{
			"configured":    configured,
			"enabled":       configured && provider.Enabled,
			"login_enabled": false,
		}
	}
	writeOK(w, map[string]any{
		"providers":     providers,
		"login_enabled": false,
		"note":          "OIDC/SAML/LDAP login flows are not implemented in this release; configuration is stored and audited for a future round.",
	})
}
