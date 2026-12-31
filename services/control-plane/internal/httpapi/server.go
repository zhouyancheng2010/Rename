package httpapi

import (
	"context"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/license"
	"renamehub.local/control-plane/internal/oidc"
	"renamehub.local/control-plane/internal/store"
)

// Store is the persistence surface used by the HTTP API.
type Store interface {
	Ping(ctx context.Context) error
	FindUserByName(ctx context.Context, name string) (store.User, error)
	FindUserByID(ctx context.Context, userID string) (store.User, error)
	CreateUser(ctx context.Context, name, displayName, role, passwordHash string) (store.User, error)
	CreateUserLimited(ctx context.Context, name, displayName, role, passwordHash string, seatLimit int) (store.User, error)
	UpdateUserPassword(ctx context.Context, userID, passwordHash string) error
	DeleteUserSessions(ctx context.Context, userID string) error
	CreateSession(ctx context.Context, userID, tokenHash string, expiresAt time.Time, ip, userAgent string) error
	FindSessionUser(ctx context.Context, tokenHash string) (store.User, error)
	DeleteSession(ctx context.Context, tokenHash string) error
	TouchSession(ctx context.Context, tokenHash string) error
	ListUsers(ctx context.Context) ([]store.User, error)
	ListSessions(ctx context.Context) ([]store.SessionInfo, error)
	RecordAuditEvent(ctx context.Context, input store.AuditEventInput) (store.AuditEvent, error)
	ListAuditEvents(ctx context.Context, limit int) ([]store.AuditEvent, error)
	VerifyAuditChain(ctx context.Context) (store.AuditVerifyResult, error)
	LoginLockStatus(ctx context.Context, account string, now time.Time) (store.LoginLockStatus, error)
	RecordLoginFailure(ctx context.Context, account string, now time.Time, maxFailures int, lockDuration time.Duration) (store.LoginFailureResult, error)
	ClearLoginFailures(ctx context.Context, account string) error
	CreateAgent(ctx context.Context, name, description, createdBy, registrationCodeHash, registrationCodePrefix string, registrationExpiresAt time.Time) (store.Agent, error)
	FindAgentByName(ctx context.Context, name string) (store.Agent, error)
	ListAgents(ctx context.Context) ([]store.Agent, error)
	RegisterAgent(ctx context.Context, registrationCodeHash, tokenHash, tokenPrefix string, now time.Time) (store.Agent, error)
	FindAgentByTokenHash(ctx context.Context, tokenHash string) (store.Agent, error)
	TouchAgentLastSeen(ctx context.Context, agentID string, now time.Time) error
	RevokeAgent(ctx context.Context, agentID, revokedBy string, now time.Time) (store.Agent, bool, error)

	// Enterprise capabilities: organizations, path scopes, approvals,
	// licenses, rule/template catalog, task queue, backups, retention, MFA
	// and identity-provider configuration.
	CreateOrganization(ctx context.Context, name, slug, description, kind, parentID, createdBy string) (store.Organization, error)
	ListOrganizations(ctx context.Context, orgIDs []string, kind string) ([]store.Organization, error)
	FindOrganization(ctx context.Context, id string) (store.Organization, error)
	AddOrganizationMember(ctx context.Context, orgID, userID, orgRole, addedBy string, now time.Time) (store.OrganizationMember, error)
	FindOrganizationMember(ctx context.Context, orgID, userID string) (store.OrganizationMember, error)
	ListOrganizationMembers(ctx context.Context, orgID string) ([]store.OrganizationMember, error)
	RemoveOrganizationMember(ctx context.Context, orgID, userID string) (bool, error)
	ListUserOrganizationIDs(ctx context.Context, userID string) ([]string, error)
	GetUserPathScopes(ctx context.Context, userID string) ([]string, error)
	SetUserPathScopes(ctx context.Context, userID string, scopes []string, updatedBy string, now time.Time) error
	CreateApproval(ctx context.Context, input store.ApprovalInput) (store.Approval, error)
	ListApprovals(ctx context.Context, filter store.ApprovalFilter) ([]store.Approval, error)
	FindApproval(ctx context.Context, id string) (store.Approval, error)
	DecideApproval(ctx context.Context, id, decision, decidedBy, decidedByID, comment string, now time.Time) (store.Approval, error)
	ConsumeApproval(ctx context.Context, id, usedBy string, now time.Time) (bool, error)
	GetLicense(ctx context.Context) (store.StoredLicense, error)
	SaveLicense(ctx context.Context, licenseID string, document []byte, signatureValid bool, activatedBy string, now time.Time) (store.StoredLicense, error)
	CreateCatalogItem(ctx context.Context, input store.CatalogInput) (store.CatalogItem, error)
	ListCatalogItems(ctx context.Context, filter store.CatalogFilter) ([]store.CatalogItem, error)
	FindCatalogItem(ctx context.Context, kind, id string) (store.CatalogItem, error)
	UpdateCatalogItem(ctx context.Context, kind, id string, update store.CatalogUpdate, updatedBy string, now time.Time) (store.CatalogItem, error)
	DeleteCatalogItem(ctx context.Context, kind, id string) error
	ListCatalogVersions(ctx context.Context, kind, itemID string) ([]store.CatalogVersion, error)
	CreateTask(ctx context.Context, input store.TaskInput) (store.Task, bool, error)
	ListTasks(ctx context.Context, filter store.TaskFilter) ([]store.Task, error)
	FindTask(ctx context.Context, id string) (store.Task, error)
	ListQueuedTasksForAgent(ctx context.Context, agentID string, limit int) ([]store.Task, error)
	ClaimTask(ctx context.Context, taskID, agentID string, now time.Time) (store.Task, bool, error)
	FinishTask(ctx context.Context, taskID, agentID, status, output string, result []byte, errMsg string, now time.Time) (store.Task, error)
	RetryTask(ctx context.Context, id string, now time.Time) (store.Task, error)
	CancelTask(ctx context.Context, id, cancelledBy string, now time.Time) (store.Task, bool, error)
	CreateBackupRecord(ctx context.Context, record store.BackupRecord) error
	ListBackups(ctx context.Context) ([]store.BackupRecord, error)
	FindBackup(ctx context.Context, id string) (store.BackupRecord, error)
	SnapshotMetadata(ctx context.Context) ([]store.TableSnapshot, error)
	GetRetention(ctx context.Context) (store.RetentionSettings, error)
	SaveRetention(ctx context.Context, settings store.RetentionSettings, updatedBy string, now time.Time) (store.RetentionSettings, error)
	CleanupMetadata(ctx context.Context, settings store.RetentionSettings, now time.Time, dryRun bool) (store.CleanupCounts, []store.BackupRecord, error)
	GetMFACredential(ctx context.Context, userID string) (store.MFACredential, error)
	SaveMFASecret(ctx context.Context, userID, secret string, now time.Time) error
	EnableMFA(ctx context.Context, userID string, now time.Time) error
	DisableMFA(ctx context.Context, userID string) error
	TouchMFALastUsed(ctx context.Context, userID string, now time.Time) error
	CreateMFAChallenge(ctx context.Context, tokenHash, userID, organizationID string, expiresAt time.Time) error
	FindMFAChallenge(ctx context.Context, tokenHash string) (store.MFAChallenge, error)
	IncrementMFAChallengeAttempts(ctx context.Context, tokenHash string) error
	DeleteMFAChallenge(ctx context.Context, tokenHash string) error
	DeleteMFAChallengesForUser(ctx context.Context, userID string) error
	ListAuthProviders(ctx context.Context) ([]store.AuthProvider, error)
	FindAuthProvider(ctx context.Context, providerType string) (store.AuthProvider, error)
	SaveAuthProvider(ctx context.Context, providerType string, enabled bool, config []byte, updatedBy string, now time.Time) (store.AuthProvider, error)
	DeleteAuthProvider(ctx context.Context, providerType string) error
	CreateAgentWithOptions(ctx context.Context, input store.AgentCreateInput) (store.Agent, error)
	RegisterAgentWithRoots(ctx context.Context, registrationCodeHash, tokenHash, tokenPrefix string, roots []string, now time.Time) (store.Agent, error)
	FindAgentByID(ctx context.Context, agentID string) (store.Agent, error)
	FindAgentByRegistrationCodeHash(ctx context.Context, registrationCodeHash string) (store.Agent, error)
	SetSessionOrganization(ctx context.Context, tokenHash, organizationID string) error
	ListAuditEventsFor(ctx context.Context, filter store.AuditFilter) ([]store.AuditEvent, error)

	// Identity closeout: SSO login state/exchange codes, MFA recovery codes,
	// WebAuthn credential model, organization rename/delete, license usage
	// and metadata restore.
	CreateSSOState(ctx context.Context, state store.SSOState) error
	ConsumeSSOState(ctx context.Context, stateHash string, now time.Time) (store.SSOState, error)
	CreateSSOExchangeCode(ctx context.Context, code store.SSOExchangeCode) error
	ConsumeSSOExchangeCode(ctx context.Context, codeHash string, now time.Time) (store.SSOExchangeCode, error)
	ReplaceMFARecoveryCodes(ctx context.Context, userID string, hashes []string, now time.Time) error
	ListUnusedMFARecoveryCodeHashes(ctx context.Context, userID string) ([]string, error)
	ConsumeMFARecoveryCode(ctx context.Context, userID, codeHash string, now time.Time) (bool, error)
	CountMFARecoveryCodes(ctx context.Context, userID string) (int, int, error)
	DeleteMFARecoveryCodes(ctx context.Context, userID string) error
	ListWebAuthnCredentials(ctx context.Context, userID string) ([]store.WebAuthnCredential, error)
	CreateWebAuthnChallenge(ctx context.Context, challengeHash, challenge, purpose, userID string, expiresAt time.Time) error
	ConsumeWebAuthnChallenge(ctx context.Context, challengeHash, purpose, userID string, now time.Time) (store.WebAuthnChallenge, error)
	FindWebAuthnCredentialByCredentialID(ctx context.Context, credentialID string) (store.WebAuthnCredential, error)
	CreateWebAuthnCredential(ctx context.Context, input store.WebAuthnCredentialInput) (store.WebAuthnCredential, error)
	UpdateWebAuthnCredentialUsage(ctx context.Context, credentialID string, newSignCount int64, now time.Time) (bool, error)
	RevokeWebAuthnCredential(ctx context.Context, userID, idOrCredentialID string, now time.Time) (bool, error)
	RevokeAllWebAuthnCredentials(ctx context.Context, userID string, now time.Time) (int, error)
	BindAgentMTLS(ctx context.Context, agentID, fingerprint, subject string, sans []string, now time.Time) (store.Agent, error)
	ClearAgentMTLS(ctx context.Context, agentID string) (store.Agent, error)
	ListResumableTasksForAgent(ctx context.Context, agentID string, limit int) ([]store.Task, error)
	UpdateOrganization(ctx context.Context, id string, update store.OrganizationUpdate) (store.Organization, error)
	OrganizationUsage(ctx context.Context, orgID string, now time.Time) (store.OrganizationUsage, error)
	DeleteOrganization(ctx context.Context, orgID string, force bool, now time.Time) (store.OrganizationDeletion, error)
	LicenseUsage(ctx context.Context) (store.LicenseUsage, error)
	RestoreMetadata(ctx context.Context, tables map[string]json.RawMessage, preserveSessionTokenHash string, now time.Time) (store.RestoreResult, error)
}

// Config is the HTTP server configuration.
type Config struct {
	WebRoot               string
	Version               string
	BuildID               string
	SessionTTL            time.Duration
	LoginMaxFailures      int
	LoginLockDuration     time.Duration
	AgentRegistrationTTL  time.Duration
	AllowSelfRegistration bool
	// BackupDir is where consistency backups are written (RH_BACKUP_DIR).
	BackupDir string
	// LicenseHMACSecret and LicenseEd25519PublicKey configure offline license
	// signature verification. At least one must be set to activate licenses.
	LicenseHMACSecret       string
	LicenseEd25519PublicKey string
	// MFAIssuer is shown in authenticator apps (RH_MFA_ISSUER).
	MFAIssuer string
	// MFAChallengeTTL bounds the password->TOTP login challenge lifetime.
	MFAChallengeTTL time.Duration
	// MFAEncryptionKey enables AES-256-GCM encryption of TOTP secrets at rest
	// (RH_MFA_ENCRYPTION_KEY). Empty means plaintext storage with an explicit
	// warning in the API.
	MFAEncryptionKey string
	// MFARequiredRoles lists roles that must enroll MFA ("all" enforces it for
	// every account). Empty disables enforcement (default).
	MFARequiredRoles []string
	// SSOHTTPClient overrides outbound HTTP calls for OIDC discovery/token/
	// JWKS and SAML metadata. Tests inject a client; production uses a 10s
	// timeout client.
	SSOHTTPClient *http.Client
	// SSOExchangeTTL bounds the one-time code exchanged by the SPA after an
	// SSO callback. Defaults to 2 minutes.
	SSOExchangeTTL time.Duration
	// Now overrides the clock in tests. Production code leaves it nil.
	Now func() time.Time
	// --- WebAuthn / passkey (ENT-004) ---
	// WebAuthnEnabled turns on registration and assertion ceremonies
	// (RH_WEBAUTHN_ENABLED). Disabled by default.
	WebAuthnEnabled bool
	// WebAuthnRPID / WebAuthnRPName configure the relying party; an empty RP ID
	// is derived from the request host.
	WebAuthnRPID   string
	WebAuthnRPName string
	// WebAuthnOrigins is the allow-list of origins accepted in clientDataJSON.
	// Empty derives the origin from the request (scheme + host).
	WebAuthnOrigins []string
	// WebAuthnChallengeTTL bounds a ceremony challenge lifetime (default 5m).
	WebAuthnChallengeTTL time.Duration
	// --- Agent mTLS / clock skew / reconnect (ENT-008) ---
	// AgentMTLSRequired rejects agent API calls without a verified client
	// certificate bound to the agent (RH_AGENT_MTLS_REQUIRED).
	AgentMTLSRequired bool
	// AgentMTLSClientCAs verifies client certificates presented via the TLS
	// listener or a trusted reverse-proxy header. nil disables verification
	// (the TLS listener may still verify certificates via its own config).
	AgentMTLSClientCAs *x509.CertPool
	// AgentMTLSProxyHeader names the reverse-proxy header carrying the client
	// certificate (PEM or URL-encoded PEM). Empty disables header extraction.
	AgentMTLSProxyHeader string
	// AgentMTLSTrustedProxies restricts which peer IPs may supply the proxy
	// header. Empty accepts any peer.
	AgentMTLSTrustedProxies []string
	// AgentClockSkew is the tolerated difference between an agent timestamp and
	// the server clock. Negative disables validation; zero uses the 5m default.
	AgentClockSkew time.Duration
	// AgentHeartbeatInterval is the heartbeat cadence advertised to agents.
	AgentHeartbeatInterval time.Duration
}

// Server implements the M0 control-plane HTTP API.
type Server struct {
	store     Store
	cfg       Config
	startedAt time.Time
	now       func() time.Time
	handler   http.Handler

	licenseVerifier license.Verifier
	backupDir       string
	mfaIssuer       string
	mfaChallengeTTL time.Duration
	mfaCipher       *auth.SecretCipher
	mfaRequiredAll  bool
	mfaRequiredRoles map[string]bool
	ssoHTTP         *http.Client
	oidcProvider    *oidc.Provider
	ssoExchangeTTL  time.Duration

	// WebAuthn configuration resolved at construction time.
	webAuthnEnabled      bool
	webAuthnRPID         string
	webAuthnRPName       string
	webAuthnOrigins      []string
	webAuthnChallengeTTL time.Duration

	// Agent mTLS / clock configuration resolved at construction time.
	agentMTLSRequired     bool
	agentMTLSCAs          *x509.CertPool
	agentMTLSProxyHeader  string
	agentMTLSTrustedNets  []*net.IPNet
	agentMTLSTrustAnyPeer bool
	agentClockSkew        time.Duration
	agentHeartbeat        time.Duration

	// Maintenance window state used during a backup restore: mutating requests
	// are rejected with 503 maintenance_mode while a restore is running.
	maintenanceMu        sync.RWMutex
	maintenanceActive    bool
	maintenanceReason    string
	maintenanceStartedAt time.Time
	restoreMu            sync.Mutex
	restoreInProgress    bool
}

// New builds the HTTP handler tree.
func New(backend Store, cfg Config) *Server {
	if cfg.SessionTTL <= 0 {
		cfg.SessionTTL = 168 * time.Hour
	}
	if cfg.LoginMaxFailures <= 0 {
		cfg.LoginMaxFailures = 5
	}
	if cfg.LoginLockDuration <= 0 {
		cfg.LoginLockDuration = 15 * time.Minute
	}
	if cfg.AgentRegistrationTTL <= 0 {
		cfg.AgentRegistrationTTL = 24 * time.Hour
	}
	if cfg.BackupDir == "" {
		cfg.BackupDir = "./backups"
	}
	if cfg.MFAIssuer == "" {
		cfg.MFAIssuer = "RenameHub"
	}
	if cfg.MFAChallengeTTL <= 0 {
		cfg.MFAChallengeTTL = 5 * time.Minute
	}
	if cfg.SSOExchangeTTL <= 0 {
		cfg.SSOExchangeTTL = 2 * time.Minute
	}
	if cfg.SSOHTTPClient == nil {
		cfg.SSOHTTPClient = &http.Client{Timeout: 10 * time.Second}
	}
	if cfg.WebAuthnRPName == "" {
		cfg.WebAuthnRPName = "RenameHub"
	}
	if cfg.WebAuthnChallengeTTL <= 0 {
		cfg.WebAuthnChallengeTTL = 5 * time.Minute
	}
	if cfg.AgentClockSkew == 0 {
		cfg.AgentClockSkew = 5 * time.Minute
	}
	if cfg.AgentClockSkew < 0 {
		cfg.AgentClockSkew = 0 // explicit "disabled" from RH_AGENT_CLOCK_SKEW_SECONDS=0
	}
	if cfg.AgentHeartbeatInterval <= 0 {
		cfg.AgentHeartbeatInterval = 30 * time.Second
	}
	now := cfg.Now
	if now == nil {
		now = time.Now
	}
	mfaCipher, cipherErr := auth.NewSecretCipher(cfg.MFAEncryptionKey)
	if cipherErr != nil {
		slog.Error("invalid MFA encryption key; MFA secrets will be stored in plaintext", "error", cipherErr)
		mfaCipher = nil
	}
	requiredAll, requiredRoles := parseMFARequiredRoles(cfg.MFARequiredRoles)
	server := &Server{
		store:           backend,
		cfg:             cfg,
		startedAt:       time.Now(),
		now:             now,
		backupDir:       cfg.BackupDir,
		mfaIssuer:       cfg.MFAIssuer,
		mfaChallengeTTL: cfg.MFAChallengeTTL,
		mfaCipher:       mfaCipher,
		mfaRequiredAll:  requiredAll,
		mfaRequiredRoles: requiredRoles,
		ssoHTTP:         cfg.SSOHTTPClient,
		oidcProvider:    oidc.New(cfg.SSOHTTPClient),
		ssoExchangeTTL:  cfg.SSOExchangeTTL,
		webAuthnEnabled:      cfg.WebAuthnEnabled,
		webAuthnRPID:         strings.TrimSpace(cfg.WebAuthnRPID),
		webAuthnRPName:       cfg.WebAuthnRPName,
		webAuthnOrigins:      append([]string(nil), cfg.WebAuthnOrigins...),
		webAuthnChallengeTTL: cfg.WebAuthnChallengeTTL,
		agentMTLSRequired:    cfg.AgentMTLSRequired,
		agentMTLSCAs:         cfg.AgentMTLSClientCAs,
		agentMTLSProxyHeader: strings.TrimSpace(cfg.AgentMTLSProxyHeader),
		agentClockSkew:       cfg.AgentClockSkew,
		agentHeartbeat:       cfg.AgentHeartbeatInterval,
	}
	server.agentMTLSTrustedNets, server.agentMTLSTrustAnyPeer = parseTrustedProxies(cfg.AgentMTLSTrustedProxies)
	server.licenseVerifier = license.Verifier{HMACSecret: cfg.LicenseHMACSecret}
	if strings.TrimSpace(cfg.LicenseEd25519PublicKey) != "" {
		publicKey, err := license.ParseEd25519PublicKey(cfg.LicenseEd25519PublicKey)
		if err != nil {
			slog.Error("invalid license Ed25519 public key; Ed25519 licenses cannot be verified", "error", err)
		} else {
			server.licenseVerifier.Ed25519PublicKey = publicKey
		}
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/health", server.handleHealth)
	mux.HandleFunc("POST /api/v1/auth/login", server.handleLogin)
	mux.HandleFunc("GET /api/v1/auth/me", server.handleMe)
	mux.HandleFunc("POST /api/v1/auth/logout", server.handleLogout)
	mux.HandleFunc("POST /api/v1/auth/register", server.handleRegister)
	mux.HandleFunc("GET /api/v1/users", server.handleUsers)
	mux.HandleFunc("POST /api/v1/users", server.handleCreateUser)
	mux.HandleFunc("POST /api/v1/users/{id}/password", server.handleResetPassword)
	mux.HandleFunc("GET /api/v1/sessions", server.handleSessions)
	mux.HandleFunc("DELETE /api/v1/sessions/{id}", server.handleRevokeSession)
	mux.HandleFunc("GET /api/v1/audit", server.handleAudit)
	mux.HandleFunc("GET /api/v1/audit/verify", server.handleAuditVerify)
	mux.HandleFunc("GET /api/v1/agents", server.handleAgents)
	mux.HandleFunc("POST /api/v1/agents", server.handleCreateAgent)
	mux.HandleFunc("POST /api/v1/agents/register", server.handleRegisterAgent)
	mux.HandleFunc("POST /api/v1/agents/heartbeat", server.handleAgentHeartbeat)
	mux.HandleFunc("POST /api/v1/agents/{id}/revoke", server.handleRevokeAgent)
	server.registerEnterpriseRoutes(mux)
	mux.HandleFunc("GET /api/", server.handleAPINotFound)
	mux.HandleFunc("POST /api/", server.handleAPINotFound)
	mux.HandleFunc("GET /", server.handleStatic)
	server.handler = recoveryMiddleware(securityHeaders(server.maintenanceMiddleware(mux)))
	return server
}

func (s *Server) nowTime() time.Time {
	return s.now().UTC()
}

// ServeHTTP implements http.Handler.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	s.handler.ServeHTTP(w, r)
}

func securityHeaders(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("X-Frame-Options", "DENY")
		w.Header().Set("Referrer-Policy", "no-referrer")
		w.Header().Set("Permissions-Policy", "camera=(), microphone=(), geolocation=()")
		w.Header().Set("Content-Security-Policy",
			"default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "+
				"img-src 'self' data: http://127.0.0.1:18420 http://localhost:18420; "+
				"font-src 'self' data:; "+
				"connect-src 'self' http://127.0.0.1:18420 http://localhost:18420; "+
				"frame-ancestors 'none'; base-uri 'self'; form-action 'self'")
		next.ServeHTTP(w, r)
	})
}

func recoveryMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			if recovered := recover(); recovered != nil {
				slog.Error("panic while handling request", "method", r.Method,
					"path", r.URL.Path, "panic", fmt.Sprint(recovered))
				writeError(w, http.StatusInternalServerError, "internal_error",
					"internal server error")
			}
		}()
		next.ServeHTTP(w, r)
	})
}

func writeJSON(w http.ResponseWriter, status int, payload any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(payload)
}

func writeOK(w http.ResponseWriter, data any) {
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "data": data})
}

func writeError(w http.ResponseWriter, status int, code, message string) {
	writeJSON(w, status, map[string]any{
		"ok":      false,
		"code":    code,
		"message": message,
	})
}

func userPayload(user store.User) map[string]any {
	return map[string]any{
		"id":           user.ID,
		"name":         user.Name,
		"display_name": user.DisplayName,
		"role":         user.Role,
	}
}

func (s *Server) handleHealth(w http.ResponseWriter, r *http.Request) {
	ctx, cancel := context.WithTimeout(r.Context(), 2*time.Second)
	defer cancel()
	if err := s.store.Ping(ctx); err != nil {
		slog.Error("health check database ping failed", "error", err)
		writeError(w, http.StatusServiceUnavailable, "db_unavailable",
			"database is not available")
		return
	}
	writeOK(w, map[string]any{
		"status":               "ok",
		"component":            "control-plane",
		"version":              s.cfg.Version,
		"build_id":             s.cfg.BuildID,
		"db":                   "ok",
		"uptime_s":             int64(time.Since(s.startedAt).Seconds()),
		"session_ttl_hours":    int64(s.cfg.SessionTTL.Hours()),
		"registration_enabled": s.cfg.AllowSelfRegistration,
		"maintenance":          s.maintenancePayload(),
		"webauthn_enabled":     s.webAuthnEnabled,
		"agent_mtls_required":  s.agentMTLSRequired,
		"agent_clock_skew_seconds": int64(s.agentClockSkew.Seconds()),
	})
}

// maintenancePayload reports the current maintenance window state for /health
// and restore responses.
func (s *Server) maintenancePayload() map[string]any {
	active, reason, startedAt := s.maintenanceSnapshot()
	payload := map[string]any{"active": active}
	if active {
		payload["reason"] = reason
		payload["started_at"] = startedAt.UTC().Format(time.RFC3339)
	}
	return payload
}

type loginRequest struct {
	Name           string `json:"name"`
	Pass           string `json:"pass"`
	OrganizationID string `json:"organization_id"`
}

func (s *Server) handleLogin(w http.ResponseWriter, r *http.Request) {
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request loginRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	ip := clientIP(r)
	now := s.nowTime()
	if request.Name == "" || request.Pass == "" {
		s.recordAudit(r.Context(), request.Name, "login_failed", request.Name, ip)
		writeError(w, http.StatusUnauthorized, "invalid_credentials",
			"invalid name or password")
		return
	}

	// Lockout state is checked before the account lookup and is keyed by the
	// submitted name, so unknown and known accounts behave identically.
	lock, err := s.store.LoginLockStatus(r.Context(), request.Name, now)
	if err != nil {
		slog.Error("login lock status failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not complete login")
		return
	}
	if lock.Locked {
		s.recordAudit(r.Context(), request.Name, "login_locked", request.Name, ip)
		writeLoginLocked(w, lock.RetryAfter)
		return
	}

	user, err := s.store.FindUserByName(r.Context(), request.Name)
	if err != nil {
		if !errors.Is(err, store.ErrUserNotFound) {
			slog.Error("login lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not complete login")
			return
		}
		// Burn a comparable amount of time for unknown accounts.
		_ = auth.VerifyPassword(auth.DummyPasswordHash(), request.Pass)
	}
	passwordOK := err == nil && auth.VerifyPassword(user.PasswordHash, request.Pass)
	if !passwordOK {
		failure, failureErr := s.store.RecordLoginFailure(r.Context(), request.Name, now,
			s.cfg.LoginMaxFailures, s.cfg.LoginLockDuration)
		if failureErr != nil {
			slog.Error("could not record login failure", "error", failureErr)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not complete login")
			return
		}
		actor := request.Name
		if err == nil {
			actor = user.Name
		}
		s.recordAudit(r.Context(), actor, "login_failed", request.Name, ip)
		if failure.Locked {
			s.recordAudit(r.Context(), actor, "login_locked", request.Name, ip)
			writeLoginLocked(w, failure.RetryAfter)
			return
		}
		writeError(w, http.StatusUnauthorized, "invalid_credentials",
			"invalid name or password")
		return
	}
	if err := s.store.ClearLoginFailures(r.Context(), request.Name); err != nil {
		slog.Warn("could not clear login failures", "error", err)
	}
	orgID := strings.TrimSpace(request.OrganizationID)
	if orgID != "" {
		allowed, orgErr := s.loginOrganizationAllowed(r.Context(), user, orgID)
		if orgErr != nil {
			slog.Error("login organization check failed", "error", orgErr)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not complete login")
			return
		}
		if !allowed {
			s.recordAudit(r.Context(), user.Name, "login_organization_denied", orgID, ip)
			writeError(w, http.StatusForbidden, "organization_forbidden",
				"account is not a member of the requested organization")
			return
		}
	}
	// Accounts with MFA enabled do not receive a session until the TOTP code
	// is verified through POST /api/v1/auth/mfa/verify.
	credential, mfaErr := s.store.GetMFACredential(r.Context(), user.ID)
	if mfaErr != nil && !errors.Is(mfaErr, store.ErrMFANotFound) {
		slog.Error("mfa credential lookup failed", "error", mfaErr)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not complete login")
		return
	}
	if mfaErr == nil && credential.Enabled {
		rawChallenge, challengeHash, tokenErr := auth.NewSessionToken()
		if tokenErr != nil {
			slog.Error("mfa challenge generation failed", "error", tokenErr)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not complete login")
			return
		}
		challengeExpiresAt := now.Add(s.mfaChallengeTTL)
		if err := s.store.CreateMFAChallenge(r.Context(), challengeHash, user.ID, orgID,
			challengeExpiresAt); err != nil {
			slog.Error("mfa challenge creation failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not complete login")
			return
		}
		s.recordAuditOrg(r.Context(), user.Name, "mfa_challenge_issued", user.Name, orgID, ip)
		writeOK(w, map[string]any{
			"mfa_required":             true,
			"mfa_token":                rawChallenge,
			"expires_at":               challengeExpiresAt.Format(time.RFC3339),
			"user":                     userPayload(user),
			"mfa_enrollment_required":  false,
			"mfa_policy_required":      s.mfaPolicyApplies(user),
		})
		return
	}
	enrollmentRequired := s.mfaPolicyApplies(user)
	if enrollmentRequired {
		s.recordAuditOrg(r.Context(), user.Name, "mfa_enrollment_required", "mfa:"+user.ID, orgID, ip)
	}
	rawToken, tokenHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create session")
		return
	}
	expiresAt := now.Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(r.Context(), user.ID, tokenHash, expiresAt, ip, r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create session")
		return
	}
	if orgID != "" {
		if err := s.store.SetSessionOrganization(r.Context(), tokenHash, orgID); err != nil {
			slog.Error("session organization association failed", "error", err)
			_ = s.store.DeleteSession(r.Context(), tokenHash)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create session")
			return
		}
	}
	s.recordAuditOrg(r.Context(), user.Name, "login_success", user.Name, orgID, ip)
	writeOK(w, map[string]any{
		"token":                    rawToken,
		"token_type":               "Bearer",
		"expires_at":               expiresAt.Format(time.RFC3339),
		"user":                     userPayload(user),
		"organization_id":          orgID,
		"mfa_enrollment_required":  enrollmentRequired,
		"mfa_policy_required":      s.mfaPolicyApplies(user),
	})
}

// writeLoginLocked returns a clear lockout error without revealing whether the
// submitted account exists. Both known and unknown accounts receive the same
// status, code and message once the failure threshold is reached.
func writeLoginLocked(w http.ResponseWriter, retryAfter time.Duration) {
	seconds := int64(retryAfter.Seconds())
	if seconds < 1 {
		seconds = 1
	}
	w.Header().Set("Retry-After", strconv.FormatInt(seconds, 10))
	writeJSON(w, http.StatusTooManyRequests, map[string]any{
		"ok":                  false,
		"code":                "login_locked",
		"message":             "too many failed login attempts; account temporarily locked",
		"retry_after_seconds": seconds,
	})
}

func (s *Server) authenticate(w http.ResponseWriter, r *http.Request) (store.User, string, bool) {
	header := r.Header.Get("Authorization")
	if !strings.HasPrefix(header, "Bearer ") {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid bearer token")
		return store.User{}, "", false
	}
	rawToken := strings.TrimSpace(strings.TrimPrefix(header, "Bearer "))
	if rawToken == "" {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid bearer token")
		return store.User{}, "", false
	}
	tokenHash := auth.HashToken(rawToken)
	user, err := s.store.FindSessionUser(r.Context(), tokenHash)
	if err != nil {
		if errors.Is(err, store.ErrSessionNotFound) {
			writeError(w, http.StatusUnauthorized, "unauthorized",
				"session is invalid or expired")
			return store.User{}, "", false
		}
		slog.Error("session lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not verify session")
		return store.User{}, "", false
	}
	if err := s.store.TouchSession(r.Context(), tokenHash); err != nil {
		slog.Warn("could not refresh session activity", "error", err)
	}
	if !mfaEnrollmentExemptPath(r.URL.Path) {
		required, policyErr := s.mfaEnrollmentRequired(r.Context(), user)
		if policyErr != nil {
			slog.Error("mfa policy evaluation failed", "error", policyErr)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not evaluate MFA policy")
			return store.User{}, "", false
		}
		if required {
			writeError(w, http.StatusForbidden, "mfa_enrollment_required",
				"multi-factor authentication enrollment is required for your role; call POST /api/v1/auth/mfa/setup and POST /api/v1/auth/mfa/enable first")
			return store.User{}, "", false
		}
	}
	return user, tokenHash, true
}

// parseMFARequiredRoles normalises the configured MFA enforcement policy. An
// empty list (or "none"/"off") disables enforcement; "all"/"*" enforces it for
// every account; otherwise only the listed roles must enroll MFA.
func parseMFARequiredRoles(roles []string) (bool, map[string]bool) {
	required := map[string]bool{}
	for _, raw := range roles {
		for _, item := range strings.Split(raw, ",") {
			role := strings.ToLower(strings.TrimSpace(item))
			switch role {
			case "", "none", "off", "disabled":
				continue
			case "all", "*":
				return true, required
			case RoleAdmin, RoleOperator, RoleAuditor:
				required[role] = true
			}
		}
	}
	return false, required
}

// mfaPolicyApplies reports whether the account's role must have MFA enrolled.
func (s *Server) mfaPolicyApplies(user store.User) bool {
	if s.mfaRequiredAll {
		return true
	}
	return s.mfaRequiredRoles[strings.ToLower(user.Role)]
}

// mfaEnrollmentRequired reports whether a role-based MFA policy applies to the
// account while MFA is not yet enabled. Policy disabled (default) short-circuits
// without a database lookup.
func (s *Server) mfaEnrollmentRequired(ctx context.Context, user store.User) (bool, error) {
	if !s.mfaPolicyApplies(user) {
		return false, nil
	}
	credential, err := s.store.GetMFACredential(ctx, user.ID)
	if errors.Is(err, store.ErrMFANotFound) {
		// A registered passkey satisfies the MFA enrollment policy as well:
		// WebAuthn is a possession factor and can be used as the second factor
		// or as a passwordless login.
		return !s.hasWebAuthnCredential(ctx, user.ID), nil
	}
	if err != nil {
		return false, err
	}
	if credential.Enabled {
		return false, nil
	}
	return !s.hasWebAuthnCredential(ctx, user.ID), nil
}

// hasWebAuthnCredential reports whether the account has at least one active
// WebAuthn credential. Store errors are logged and treated as "no credential"
// so a transient lookup failure never bypasses the MFA policy.
func (s *Server) hasWebAuthnCredential(ctx context.Context, userID string) bool {
	credentials, err := s.store.ListWebAuthnCredentials(ctx, userID)
	if err != nil {
		slog.Warn("could not list webauthn credentials for MFA policy", "error", err)
		return false
	}
	return len(credentials) > 0
}

// mfaEnrollmentExemptPath lists the endpoints a policy-required account may
// still call before enrolling MFA: profile, logout, and the MFA management
// endpoints needed to enroll.
func mfaEnrollmentExemptPath(path string) bool {
	switch path {
	case "/api/v1/auth/me", "/api/v1/auth/logout", "/api/v1/auth/mfa",
		"/api/v1/auth/mfa/setup", "/api/v1/auth/mfa/enable",
		"/api/v1/auth/mfa/disable", "/api/v1/auth/mfa/recovery-codes",
		"/api/v1/auth/webauthn", "/api/v1/auth/webauthn/register",
		"/api/v1/auth/webauthn/register/options", "/api/v1/auth/webauthn/register/verify",
		"/api/v1/auth/webauthn/revoke":
		return true
	}
	return false
}

type registerRequest struct {
	Name        string `json:"name"`
	DisplayName string `json:"display_name"`
	Password    string `json:"password"`
}

// handleRegister implements opt-in self-registration. The endpoint is only
// enabled with RH_ALLOW_SELF_REGISTRATION=1; new accounts always receive the
// operator role, so self-registration cannot create administrators.
func (s *Server) handleRegister(w http.ResponseWriter, r *http.Request) {
	if !s.cfg.AllowSelfRegistration {
		writeError(w, http.StatusForbidden, "registration_disabled",
			"self-registration is disabled; ask an administrator to create the account")
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request registerRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	request.DisplayName = strings.TrimSpace(request.DisplayName)
	if !validUserName(request.Name) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_name",
			"account name must be 2-32 characters of letters, digits, dot, underscore or hyphen")
		return
	}
	if request.DisplayName == "" {
		request.DisplayName = request.Name
	}
	if len([]rune(request.DisplayName)) > 40 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_display_name",
			"display name must be at most 40 characters")
		return
	}
	hash, err := auth.HashPassword(request.Password)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "weak_password",
			"password must be 6-72 characters")
		return
	}
	seatLimit, seatErr := s.licenseSeatLimit(r.Context())
	if seatErr != nil {
		slog.Error("license state lookup failed", "error", seatErr)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not evaluate license limits")
		return
	}
	if !s.enforceLicenseLimit(w, r, store.User{}, "seats") {
		return
	}
	if _, err := s.store.FindUserByName(r.Context(), request.Name); err == nil {
		writeError(w, http.StatusConflict, "user_exists",
			"an account with this name already exists")
		return
	} else if !errors.Is(err, store.ErrUserNotFound) {
		slog.Error("registration lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create account")
		return
	}
	user, err := s.store.CreateUserLimited(r.Context(), request.Name, request.DisplayName,
		RoleOperator, hash, seatLimit)
	if err != nil {
		if errors.Is(err, store.ErrSeatLimitExceeded) {
			s.writeLicenseSeatExceeded(w, r, store.User{})
			return
		}
		slog.Error("self-registration failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create account")
		return
	}
	s.recordAudit(r.Context(), user.Name, "user_registered", user.Name, clientIP(r))
	writeOK(w, map[string]any{
		"id":           user.ID,
		"name":         user.Name,
		"display_name": user.DisplayName,
		"role":         user.Role,
		"created_at":   user.CreatedAt.Format(time.RFC3339),
	})
}

func (s *Server) handleMe(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	writeOK(w, userPayload(user))
}

func (s *Server) handleLogout(w http.ResponseWriter, r *http.Request) {
	user, tokenHash, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if err := s.store.DeleteSession(r.Context(), tokenHash); err != nil {
		slog.Error("session deletion failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not close session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "logout", user.Name, clientIP(r))
	writeOK(w, map[string]any{"revoked": true})
}

func clientIP(r *http.Request) string {
	if forwarded := strings.TrimSpace(r.Header.Get("X-Forwarded-For")); forwarded != "" {
		if comma := strings.IndexByte(forwarded, ','); comma >= 0 {
			forwarded = strings.TrimSpace(forwarded[:comma])
		}
		if forwarded != "" {
			return forwarded
		}
	}
	host := r.RemoteAddr
	if colon := strings.LastIndexByte(host, ':'); colon > 0 {
		host = host[:colon]
	}
	return host
}

func (s *Server) recordAudit(ctx context.Context, userName, event, target, ip string) {
	s.recordAuditOrg(ctx, userName, event, target, "", ip)
}

// recordAuditOrg appends an audit event associated with an organization. The
// organization id is stored as metadata and is deliberately not part of the
// hash material, so the legacy hash chain remains verifiable.
func (s *Server) recordAuditOrg(ctx context.Context, userName, event, target, organizationID, ip string) {
	if _, err := s.store.RecordAuditEvent(ctx, store.AuditEventInput{
		UserName:       userName,
		Event:          event,
		Target:         target,
		IP:             ip,
		OrganizationID: organizationID,
	}); err != nil {
		slog.Warn("could not record audit event", "event", event, "error", err)
	}
}

func (s *Server) handleUsers(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin); !ok {
		return
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	var memberIDs map[string]struct{}
	if orgFilter != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgFilter); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list users")
			return
		}
		members, err := s.store.ListOrganizationMembers(r.Context(), orgFilter)
		if err != nil {
			slog.Error("listing organization members failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list users")
			return
		}
		memberIDs = make(map[string]struct{}, len(members))
		for _, member := range members {
			memberIDs[member.UserID] = struct{}{}
		}
	}
	users, err := s.store.ListUsers(r.Context())
	if err != nil {
		slog.Error("listing users failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list users")
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list sessions")
		return
	}
	active := make(map[string]int, len(users))
	for _, session := range sessions {
		active[session.UserName]++
	}
	payload := make([]map[string]any, 0, len(users))
	for _, user := range users {
		if memberIDs != nil {
			if _, isMember := memberIDs[user.ID]; !isMember {
				continue
			}
		}
		payload = append(payload, map[string]any{
			"id":              user.ID,
			"name":            user.Name,
			"display_name":    user.DisplayName,
			"role":            user.Role,
			"created_at":      user.CreatedAt.Format(time.RFC3339),
			"active_sessions": active[user.Name],
		})
	}
	writeOK(w, map[string]any{"users": payload})
}

type createUserRequest struct {
	Name        string `json:"name"`
	DisplayName string `json:"display_name"`
	Role        string `json:"role"`
	Password    string `json:"password"`
}

func validUserName(name string) bool {
	if len(name) < 2 || len(name) > 32 {
		return false
	}
	for _, character := range name {
		switch {
		case character >= 'a' && character <= 'z',
			character >= 'A' && character <= 'Z',
			character >= '0' && character <= '9',
			character == '.', character == '_', character == '-':
		default:
			return false
		}
	}
	return true
}

func (s *Server) handleCreateUser(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request createUserRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	request.DisplayName = strings.TrimSpace(request.DisplayName)
	request.Role = strings.TrimSpace(request.Role)
	if !validUserName(request.Name) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_name",
			"account name must be 2-32 characters of letters, digits, dot, underscore or hyphen")
		return
	}
	if request.DisplayName == "" {
		request.DisplayName = request.Name
	}
	if len([]rune(request.DisplayName)) > 40 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_display_name",
			"display name must be at most 40 characters")
		return
	}
	if request.Role == "" {
		request.Role = RoleOperator
	}
	request.Role = strings.ToLower(request.Role)
	if !validRole(request.Role) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_role",
			"role must be one of: admin, operator, auditor")
		return
	}
	if _, err := s.store.FindUserByName(r.Context(), request.Name); err == nil {
		writeError(w, http.StatusConflict, "user_exists",
			"an account with this name already exists")
		return
	} else if !errors.Is(err, store.ErrUserNotFound) {
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create user")
		return
	}
	hash, err := auth.HashPassword(request.Password)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "weak_password",
			"password must be 6-72 characters")
		return
	}
	seatLimit, seatErr := s.licenseSeatLimit(r.Context())
	if seatErr != nil {
		slog.Error("license state lookup failed", "error", seatErr)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not evaluate license limits")
		return
	}
	if !s.enforceLicenseLimit(w, r, actor, "seats") {
		return
	}
	user, err := s.store.CreateUserLimited(r.Context(), request.Name, request.DisplayName, request.Role, hash, seatLimit)
	if err != nil {
		if errors.Is(err, store.ErrSeatLimitExceeded) {
			s.writeLicenseSeatExceeded(w, r, actor)
			return
		}
		slog.Error("user creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create user")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "user_created", user.Name, clientIP(r))
	writeOK(w, map[string]any{
		"id":           user.ID,
		"name":         user.Name,
		"display_name": user.DisplayName,
		"role":         user.Role,
		"created_at":   user.CreatedAt.Format(time.RFC3339),
	})
}

func (s *Server) handleResetPassword(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	userID := path.Base(r.PathValue("id"))
	if userID == "" || userID == "." || userID == "/" {
		writeError(w, http.StatusBadRequest, "invalid_request", "user id is required")
		return
	}
	target, err := s.store.FindUserByID(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "user not found")
			return
		}
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not reset password")
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request struct {
		Password string `json:"password"`
	}
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	hash, err := auth.HashPassword(request.Password)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "weak_password",
			"password must be 6-72 characters")
		return
	}
	if err := s.store.UpdateUserPassword(r.Context(), target.ID, hash); err != nil {
		slog.Error("password reset failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not reset password")
		return
	}
	if err := s.store.ClearLoginFailures(r.Context(), target.Name); err != nil {
		slog.Warn("could not clear login failures after password reset", "error", err)
	}
	if err := s.store.DeleteUserSessions(r.Context(), target.ID); err != nil {
		slog.Warn("could not revoke sessions after password reset", "error", err)
	}
	s.recordAudit(r.Context(), actor.Name, "password_reset", target.Name, clientIP(r))
	writeOK(w, map[string]any{"reset": true, "user": target.Name})
}

func (s *Server) handleSessions(w http.ResponseWriter, r *http.Request) {
	actor, tokenHash, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list sessions")
		return
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	var visibleOrgs []string
	if actor.Role != RoleAdmin {
		visibleOrgs, err = s.store.ListUserOrganizationIDs(r.Context(), actor.ID)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list sessions")
			return
		}
	}
	if orgFilter != "" && actor.Role != RoleAdmin {
		if !containsString(visibleOrgs, orgFilter) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
	}
	currentID := auth.SessionPublicID(tokenHash)
	payload := make([]map[string]any, 0, len(sessions))
	current := make(map[string]any)
	for _, session := range sessions {
		if orgFilter != "" && session.OrganizationID != orgFilter {
			continue
		}
		if orgFilter == "" && actor.Role != RoleAdmin && session.OrganizationID != "" &&
			!containsString(visibleOrgs, session.OrganizationID) {
			continue
		}
		entry := map[string]any{
			"id":           session.PublicID,
			"user_name":    session.UserName,
			"display_name": session.DisplayName,
			"role":         session.Role,
			"ip":           session.IP,
			"user_agent":   session.UserAgent,
			"organization_id": session.OrganizationID,
			"created_at":   session.CreatedAt.Format(time.RFC3339),
			"expires_at":   session.ExpiresAt.Format(time.RFC3339),
			"last_seen_at": session.LastSeenAt.Format(time.RFC3339),
			"current":      session.PublicID == currentID,
		}
		if session.PublicID == currentID {
			current = entry
		} else {
			payload = append(payload, entry)
		}
	}
	if len(current) > 0 {
		payload = append([]map[string]any{current}, payload...)
	}
	writeOK(w, map[string]any{"sessions": payload})
}

func (s *Server) handleRevokeSession(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	publicID := path.Base(r.PathValue("id"))
	if publicID == "" || publicID == "." || publicID == "/" {
		writeError(w, http.StatusBadRequest, "invalid_request", "session id is required")
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not revoke session")
		return
	}
	target := ""
	targetUserName := ""
	for _, session := range sessions {
		if session.PublicID == publicID {
			target = session.TokenHash
			targetUserName = session.UserName
			break
		}
	}
	if target == "" {
		writeError(w, http.StatusNotFound, "not_found", "session not found")
		return
	}
	if err := s.store.DeleteSession(r.Context(), target); err != nil {
		slog.Error("session revoke failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not revoke session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "session_revoked", targetUserName, clientIP(r))
	writeOK(w, map[string]any{"revoked": true, "id": publicID})
}

func (s *Server) handleAudit(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor)
	if !ok {
		return
	}
	limit := 50
	if raw := strings.TrimSpace(r.URL.Query().Get("limit")); raw != "" {
		if parsed, err := strconv.Atoi(raw); err == nil {
			limit = parsed
		}
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	filter := store.AuditFilter{
		Limit:          limit,
		OrganizationID: orgFilter,
		All:            actor.Role == RoleAdmin,
	}
	if actor.Role != RoleAdmin {
		visibleOrgs, orgErr := s.store.ListUserOrganizationIDs(r.Context(), actor.ID)
		if orgErr != nil {
			slog.Error("listing user organizations failed", "error", orgErr)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list audit events")
			return
		}
		if orgFilter != "" && !containsString(visibleOrgs, orgFilter) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
		filter.VisibleOrgIDs = visibleOrgs
	}
	events, err := s.store.ListAuditEventsFor(r.Context(), filter)
	if err != nil {
		slog.Error("listing audit events failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list audit events")
		return
	}
	payload := make([]map[string]any, 0, len(events))
	for _, event := range events {
		payload = append(payload, map[string]any{
			"id":         event.ID,
			"user_name":  event.UserName,
			"event":      event.Event,
			"target":     event.Target,
			"ip":         event.IP,
			"organization_id": event.OrganizationID,
			"prev_hash":  event.PrevHash,
			"hash":       event.Hash,
			"created_at": event.CreatedAt.Format(time.RFC3339),
		})
	}
	writeOK(w, map[string]any{"events": payload})
}

func (s *Server) handleAPINotFound(w http.ResponseWriter, r *http.Request) {
	writeError(w, http.StatusNotFound, "not_found", "API endpoint not found")
}

func (s *Server) handleStatic(w http.ResponseWriter, r *http.Request) {
	if strings.HasPrefix(r.URL.Path, "/assets/") {
		s.serveAsset(w, r)
		return
	}
	if r.URL.Path == "/" || r.URL.Path == "/index.html" ||
		!strings.Contains(path.Base(r.URL.Path), ".") {
		s.serveIndex(w, r)
		return
	}
	s.serveRootFileOrIndex(w, r)
}

func (s *Server) serveIndex(w http.ResponseWriter, _ *http.Request) {
	indexPath := filepath.Join(s.cfg.WebRoot, "index.html")
	content, err := os.ReadFile(indexPath)
	if err != nil {
		writeError(w, http.StatusNotFound, "web_not_found",
			"web/index.html is not available")
		return
	}
	// Static asset URLs are not content-hashed, so stamp the build id onto the
	// CSS/JS links. Browsers that cached an older deployment then fetch the new
	// bundle instead of pairing stale CSS/JS with fresh HTML.
	version := url.QueryEscape(s.cfg.BuildID)
	if version == "" {
		version = url.QueryEscape(s.cfg.Version)
	}
	if version != "" {
		html := string(content)
		html = strings.ReplaceAll(html, `"/assets/app.css"`, `"/assets/app.css?v=`+version+`"`)
		html = strings.ReplaceAll(html, `"/assets/app.js"`, `"/assets/app.js?v=`+version+`"`)
		content = []byte(html)
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(content)
}

func (s *Server) serveAsset(w http.ResponseWriter, r *http.Request) {
	relative := strings.TrimPrefix(r.URL.Path, "/assets/")
	if relative == "" || strings.Contains(relative, "..") ||
		strings.Contains(relative, "\\") || strings.HasPrefix(relative, "/") {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	clean := path.Clean(relative)
	if clean == "." || clean == ".." || strings.HasPrefix(clean, "../") {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	fullPath := filepath.Join(s.cfg.WebRoot, "assets", filepath.FromSlash(clean))
	info, err := os.Stat(fullPath)
	if err != nil || !info.Mode().IsRegular() {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	http.ServeFile(w, r, fullPath)
}

func (s *Server) serveRootFileOrIndex(w http.ResponseWriter, r *http.Request) {
	relative := strings.TrimPrefix(r.URL.Path, "/")
	if relative == "" || strings.Contains(relative, "..") ||
		strings.Contains(relative, "\\") || strings.HasPrefix(relative, "/") {
		writeError(w, http.StatusNotFound, "not_found", "file not found")
		return
	}
	fullPath := filepath.Join(s.cfg.WebRoot, filepath.FromSlash(relative))
	info, err := os.Stat(fullPath)
	if err == nil && info.Mode().IsRegular() {
		w.Header().Set("Cache-Control", "no-store")
		http.ServeFile(w, r, fullPath)
		return
	}
	s.serveIndex(w, r)
}
