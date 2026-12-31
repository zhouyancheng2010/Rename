package httpapi

import (
	"net/http"

	"renamehub.local/control-plane/internal/store"
)

// registerEnterpriseRoutes wires the round-1 enterprise endpoints. Routes are
// grouped here so server.go stays focused on the core M0 API.
func (s *Server) registerEnterpriseRoutes(mux *http.ServeMux) {
	// Organizations and members (ENT-002).
	mux.HandleFunc("GET /api/v1/organizations", s.handleOrganizations)
	mux.HandleFunc("POST /api/v1/organizations", s.handleOrganizations)
	mux.HandleFunc("GET /api/v1/organizations/{id}", s.handleOrganization)
	mux.HandleFunc("PUT /api/v1/organizations/{id}", s.handleOrganization)
	mux.HandleFunc("DELETE /api/v1/organizations/{id}", s.handleOrganization)
	mux.HandleFunc("GET /api/v1/organizations/{id}/members", s.handleOrganizationMembers)
	mux.HandleFunc("POST /api/v1/organizations/{id}/members", s.handleOrganizationMembers)
	mux.HandleFunc("DELETE /api/v1/organizations/{id}/members/{userId}", s.handleRemoveOrganizationMember)

	// Path scopes (ENT-003).
	mux.HandleFunc("GET /api/v1/users/{id}/scopes", s.handleUserScopes)
	mux.HandleFunc("PUT /api/v1/users/{id}/scopes", s.handleUserScopes)

	// Approvals / four-eyes (ENT-005).
	mux.HandleFunc("GET /api/v1/approvals", s.handleApprovals)
	mux.HandleFunc("POST /api/v1/approvals", s.handleApprovals)
	mux.HandleFunc("GET /api/v1/approvals/{id}", s.handleApprovalItem)
	mux.HandleFunc("POST /api/v1/approvals/{id}/decide", s.handleDecideApproval)

	// License (ENT-007).
	mux.HandleFunc("GET /api/v1/license", s.handleLicense)
	mux.HandleFunc("POST /api/v1/license/activate", s.handleActivateLicense)

	// Rules and templates catalog (ENT-009).
	mux.HandleFunc("GET /api/v1/rules", s.handleCatalogList(store.CatalogKindRule))
	mux.HandleFunc("POST /api/v1/rules", s.handleCatalogCreate(store.CatalogKindRule))
	mux.HandleFunc("GET /api/v1/rules/{id}", s.handleCatalogItem(store.CatalogKindRule))
	mux.HandleFunc("PUT /api/v1/rules/{id}", s.handleCatalogItem(store.CatalogKindRule))
	mux.HandleFunc("DELETE /api/v1/rules/{id}", s.handleCatalogItem(store.CatalogKindRule))
	mux.HandleFunc("GET /api/v1/rules/{id}/versions", s.handleCatalogVersions(store.CatalogKindRule))
	mux.HandleFunc("GET /api/v1/templates", s.handleCatalogList(store.CatalogKindTemplate))
	mux.HandleFunc("POST /api/v1/templates", s.handleCatalogCreate(store.CatalogKindTemplate))
	mux.HandleFunc("GET /api/v1/templates/{id}", s.handleCatalogItem(store.CatalogKindTemplate))
	mux.HandleFunc("PUT /api/v1/templates/{id}", s.handleCatalogItem(store.CatalogKindTemplate))
	mux.HandleFunc("DELETE /api/v1/templates/{id}", s.handleCatalogItem(store.CatalogKindTemplate))
	mux.HandleFunc("GET /api/v1/templates/{id}/versions", s.handleCatalogVersions(store.CatalogKindTemplate))

	// Reports and exports (ENT-010).
	mux.HandleFunc("GET /api/v1/reports/export", s.handleReportExport)

	// Backups, restore-readiness and retention (ENT-011).
	mux.HandleFunc("GET /api/v1/backups", s.handleBackups)
	mux.HandleFunc("POST /api/v1/backups", s.handleBackups)
	mux.HandleFunc("GET /api/v1/backups/{id}", s.handleBackupItem)
	mux.HandleFunc("GET /api/v1/backups/{id}/verify", s.handleBackupVerify)
	mux.HandleFunc("GET /api/v1/backups/{id}/download", s.handleBackupDownload)
	mux.HandleFunc("POST /api/v1/backups/{id}/restore", s.handleBackupRestore)
	mux.HandleFunc("GET /api/v1/retention", s.handleRetention)
	mux.HandleFunc("PUT /api/v1/retention", s.handleRetention)
	mux.HandleFunc("POST /api/v1/retention/cleanup", s.handleRetentionCleanup)

	// Task queue, priority/retry and agent dispatch (ENT-012 / AUTO-005).
	mux.HandleFunc("GET /api/v1/tasks", s.handleTasks)
	mux.HandleFunc("POST /api/v1/tasks", s.handleTasks)
	mux.HandleFunc("GET /api/v1/tasks/{id}", s.handleTaskItem)
	mux.HandleFunc("POST /api/v1/tasks/{id}/retry", s.handleTaskRetry)
	mux.HandleFunc("POST /api/v1/tasks/{id}/cancel", s.handleTaskCancel)
	mux.HandleFunc("POST /api/v1/agent/tasks/claim", s.handleAgentTasksClaim)
	mux.HandleFunc("POST /api/v1/agent/tasks/{id}/result", s.handleAgentTaskResult)
	mux.HandleFunc("POST /api/v1/agent/fs/check", s.handleAgentFSCheck)
	mux.HandleFunc("POST /api/v1/agents/{id}/mtls", s.handleAgentMTLS)
	mux.HandleFunc("POST /api/v1/paths/check", s.handlePathsCheck)

	// MFA (ENT-004, TOTP).
	mux.HandleFunc("GET /api/v1/auth/mfa", s.handleMFAGet)
	mux.HandleFunc("POST /api/v1/auth/mfa/setup", s.handleMFASetup)
	mux.HandleFunc("POST /api/v1/auth/mfa/enable", s.handleMFAEnable)
	mux.HandleFunc("POST /api/v1/auth/mfa/disable", s.handleMFADisable)
	mux.HandleFunc("POST /api/v1/auth/mfa/verify", s.handleMFAVerify)
	mux.HandleFunc("POST /api/v1/auth/mfa/recovery-codes", s.handleMFARecoveryCodes)
	mux.HandleFunc("POST /api/v1/users/{id}/mfa/reset", s.handleMFAReset)

	// WebAuthn / passkey registration, login assertions and credential
	// management (ENT-004). Disabled by default (RH_WEBAUTHN_ENABLED=1).
	mux.HandleFunc("GET /api/v1/auth/webauthn", s.handleWebAuthn)
	mux.HandleFunc("POST /api/v1/auth/webauthn/register", s.handleWebAuthnRegister)
	mux.HandleFunc("POST /api/v1/auth/webauthn/register/options", s.handleWebAuthnRegisterOptions)
	mux.HandleFunc("POST /api/v1/auth/webauthn/register/verify", s.handleWebAuthnRegisterVerify)
	mux.HandleFunc("POST /api/v1/auth/webauthn/revoke", s.handleWebAuthnRevoke)
	mux.HandleFunc("DELETE /api/v1/auth/webauthn/credentials/{id}", s.handleWebAuthnRevoke)
	mux.HandleFunc("POST /api/v1/auth/webauthn/login/options", s.handleWebAuthnLoginOptions)
	mux.HandleFunc("POST /api/v1/auth/webauthn/login/verify", s.handleWebAuthnLoginVerify)

	// Identity provider configuration and SSO login flows (ENT-004).
	mux.HandleFunc("GET /api/v1/auth/providers", s.handleAuthProviders)
	mux.HandleFunc("PUT /api/v1/auth/providers/{type}", s.handleAuthProviderItem)
	mux.HandleFunc("DELETE /api/v1/auth/providers/{type}", s.handleAuthProviderItem)
	mux.HandleFunc("GET /api/v1/auth/sso/status", s.handleSSOStatus)
	mux.HandleFunc("POST /api/v1/auth/sso/exchange", s.handleSSOExchange)
	mux.HandleFunc("GET /api/v1/auth/oidc/login", s.handleOIDCLogin)
	mux.HandleFunc("GET /api/v1/auth/oidc/callback", s.handleOIDCCallback)
	mux.HandleFunc("GET /api/v1/auth/saml/login", s.handleSAMLLogin)
	mux.HandleFunc("POST /api/v1/auth/saml/callback", s.handleSAMLCallback)
	mux.HandleFunc("GET /api/v1/auth/saml/metadata", s.handleSAMLMetadata)
	mux.HandleFunc("POST /api/v1/auth/ldap/login", s.handleLDAPLogin)
}
