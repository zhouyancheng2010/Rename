package httpapi

import (
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"path"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/pathscope"
	"renamehub.local/control-plane/internal/store"
)

func validAgentName(name string) bool {
	if len(name) < 2 || len(name) > 64 {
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

func optionalRFC3339(value *time.Time) any {
	if value == nil {
		return nil
	}
	return value.UTC().Format(time.RFC3339)
}

// agentPayload deliberately omits registration code and token digests; only
// display prefixes and lifecycle timestamps are exposed.
func agentPayload(agent store.Agent) map[string]any {
	return map[string]any{
		"id":                           agent.ID,
		"name":                         agent.Name,
		"description":                  agent.Description,
		"status":                       agent.Status,
		"registration_code_prefix":     agent.RegistrationCodePrefix,
		"registration_code_expires_at": agent.RegistrationCodeExpiresAt.UTC().Format(time.RFC3339),
		"registration_code_used_at":    optionalRFC3339(agent.RegistrationCodeUsedAt),
		"token_prefix":                 agent.TokenPrefix,
		"created_by":                   agent.CreatedBy,
		"owner_user_id":                agent.OwnerUserID,
		"path_scopes":                  nonNilStrings(agent.PathScopes),
		"registered_roots":             nonNilStrings(agent.RegisteredRoots),
		"created_at":                   agent.CreatedAt.UTC().Format(time.RFC3339),
		"registered_at":                optionalRFC3339(agent.RegisteredAt),
		"last_seen_at":                 optionalRFC3339(agent.LastSeenAt),
		"revoked_at":                   optionalRFC3339(agent.RevokedAt),
		"revoked_by":                   agent.RevokedBy,
		"mtls_bound":                   agent.MTLSFingerprint != "",
		"mtls_fingerprint":             agent.MTLSFingerprint,
		"mtls_subject":                 agent.MTLSSubject,
		"mtls_san":                     nonNilStrings(agent.MTLSSAN),
		"mtls_bound_at":                optionalRFC3339(agent.MTLSBoundAt),
	}
}

func nonNilStrings(values []string) []string {
	if values == nil {
		return []string{}
	}
	return values
}

// handleAgents lists registered agents without ever returning their secrets.
func (s *Server) handleAgents(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin); !ok {
		return
	}
	agents, err := s.store.ListAgents(r.Context())
	if err != nil {
		slog.Error("listing agents failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list agents")
		return
	}
	payload := make([]map[string]any, 0, len(agents))
	for _, agent := range agents {
		payload = append(payload, agentPayload(agent))
	}
	writeOK(w, map[string]any{"agents": payload})
}

type createAgentRequest struct {
	Name            string             `json:"name"`
	Description     string             `json:"description"`
	OwnerUserID     string             `json:"owner_user_id"`
	PathScopes      *[]json.RawMessage `json:"path_scopes"`
	MTLSFingerprint string             `json:"mtls_fingerprint"`
}

// handleCreateAgent issues a one-time registration code for a new agent. The
// raw code is returned exactly once; only its digest and prefix are stored.
func (s *Server) handleCreateAgent(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request createAgentRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	request.Description = strings.TrimSpace(request.Description)
	if !validAgentName(request.Name) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_name",
			"agent name must be 2-64 characters of letters, digits, dot, underscore or hyphen")
		return
	}
	if len([]rune(request.Description)) > 200 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_description",
			"description must be at most 200 characters")
		return
	}
	mtlsFingerprint, fingerprintErr := normalizeFingerprint(request.MTLSFingerprint)
	if fingerprintErr != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_mtls_fingerprint",
			"mtls_fingerprint must be a SHA-256 certificate fingerprint (64 hex characters, colons optional)")
		return
	}
	ownerID := strings.TrimSpace(request.OwnerUserID)
	if ownerID == "" {
		ownerID = actor.ID
	}
	owner, err := s.store.FindUserByID(r.Context(), ownerID)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusUnprocessableEntity, "invalid_owner",
				"owner_user_id does not reference an existing account")
			return
		}
		slog.Error("agent owner lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create agent")
		return
	}
	agentScopes := []string{}
	if request.PathScopes != nil {
		entries, parseErr := parsePathScopeEntries(*request.PathScopes)
		if parseErr != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
				"each path scope must be an absolute path string or {path, access} object")
			return
		}
		scopes, validateErr := pathscope.ValidateRoots(entries)
		if validateErr != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
				pathScopeErrorMessage(validateErr))
			return
		}
		if len(scopes) > 0 {
			ownerScopes, scopeErr := s.store.GetUserPathScopes(r.Context(), owner.ID)
			if scopeErr != nil {
				slog.Error("loading owner path scopes failed", "error", scopeErr)
				writeError(w, http.StatusInternalServerError, "internal_error", "could not create agent")
				return
			}
			if len(ownerScopes) > 0 {
				denied, checkErr := pathscope.CheckAll(scopes, ownerScopes)
				if checkErr != nil {
					writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
						pathScopeErrorMessage(checkErr))
					return
				}
				if denied != nil {
					writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
						"agent path scopes must be within the owner's path scopes: "+denied.Path)
					return
				}
			}
		}
		agentScopes = scopes
	}
	if _, err := s.store.FindAgentByName(r.Context(), request.Name); err == nil {
		writeError(w, http.StatusConflict, "agent_exists",
			"an agent with this name already exists")
		return
	} else if !errors.Is(err, store.ErrAgentNotFound) {
		slog.Error("agent lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create agent")
		return
	}
	if !s.enforceLicenseLimit(w, r, actor, "agents") {
		return
	}
	rawCode, codeHash, codePrefix, err := auth.NewAgentRegistrationCode()
	if err != nil {
		slog.Error("agent registration code generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create agent")
		return
	}
	now := s.nowTime()
	expiresAt := now.Add(s.cfg.AgentRegistrationTTL)
	agent, err := s.store.CreateAgentWithOptions(r.Context(), store.AgentCreateInput{
		Name:                   request.Name,
		Description:            request.Description,
		CreatedBy:              actor.Name,
		OwnerUserID:            owner.ID,
		PathScopes:             agentScopes,
		RegistrationCodeHash:   codeHash,
		RegistrationCodePrefix: codePrefix,
		RegistrationExpiresAt:  expiresAt,
		MTLSFingerprint:        mtlsFingerprint,
	})
	if err != nil {
		if errors.Is(err, store.ErrAgentNameExists) {
			writeError(w, http.StatusConflict, "agent_exists",
				"an agent with this name already exists")
			return
		}
		if errors.Is(err, store.ErrAgentMTLSFingerprintInUse) {
			writeError(w, http.StatusConflict, "agent_mtls_fingerprint_in_use",
				"this client certificate fingerprint is already bound to another active agent")
			return
		}
		slog.Error("agent creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create agent")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "agent_created", agent.ID, clientIP(r))
	slog.Info("agent created", "agent_id", agent.ID, "name", agent.Name, "created_by", actor.Name)
	writeOK(w, map[string]any{
		"agent":                        agentPayload(agent),
		"registration_code":            rawCode,
		"registration_code_prefix":     codePrefix,
		"registration_code_expires_at": expiresAt.Format(time.RFC3339),
		"mtls": map[string]any{
			"required":    s.agentMTLSRequired,
			"fingerprint": mtlsFingerprint,
			"bound":       mtlsFingerprint != "",
			"note":        "the agent may present a client certificate at registration to bind it; if mtls_fingerprint was supplied the presented certificate must match",
		},
		"notice":                       "registration code is shown once; exchange it via POST /api/v1/agents/register",
	})
}

type registerAgentRequest struct {
	Code        string   `json:"code"`
	Roots       []string `json:"roots"`
	PathRoots   []string `json:"path_roots"`
	Timestamp   string   `json:"timestamp"`
	ClientTime  string   `json:"client_time"`
	AgentTime   string   `json:"agent_time"`
}

// handleRegisterAgent exchanges a one-time registration code for an agent
// bearer token. The token is returned exactly once and stored only as a digest.
func (s *Server) handleRegisterAgent(w http.ResponseWriter, r *http.Request) {
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request registerAgentRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Code = strings.TrimSpace(request.Code)
	if request.Code == "" {
		writeError(w, http.StatusBadRequest, "invalid_request",
			"registration code is required")
		return
	}
	rawRoots := append(append([]string{}, request.Roots...), request.PathRoots...)
	roots, err := pathscope.ValidateRoots(rawRoots)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
			pathScopeErrorMessage(err))
		return
	}
	now := s.nowTime()
	codeHash := auth.HashToken(request.Code)
	pending, peekErr := s.store.FindAgentByRegistrationCodeHash(r.Context(), codeHash)
	if peekErr != nil {
		if errors.Is(peekErr, store.ErrRegistrationCodeInvalid) {
			writeError(w, http.StatusUnauthorized, "invalid_registration_code",
				"registration code is invalid, expired, or already used")
			return
		}
		slog.Error("agent registration code lookup failed", "error", peekErr)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not register agent")
		return
	}
	if pending.Status != store.AgentStatusPending || pending.RegistrationCodeUsedAt != nil ||
		pending.RevokedAt != nil || !pending.RegistrationCodeExpiresAt.After(now) {
		writeError(w, http.StatusUnauthorized, "invalid_registration_code",
			"registration code is invalid, expired, or already used")
		return
	}
	// --- client certificate binding (ENT-008) ---------------------------------
	// The certificate is verified before the one-time registration code is
	// consumed, so a rejected certificate never burns the code.
	presentedCert, certErr := s.presentedAgentCert(r)
	if certErr != nil {
		s.recordAudit(r.Context(), "agent:"+pending.Name, "agent_mtls_denied", "agent:"+pending.ID, clientIP(r))
		writeAgentMTLSError(w, certErr)
		return
	}
	preboundFingerprint := strings.ToLower(strings.TrimSpace(pending.MTLSFingerprint))
	if preboundFingerprint != "" {
		if presentedCert == nil {
			s.recordAudit(r.Context(), "agent:"+pending.Name, "agent_mtls_denied", "agent:"+pending.ID, clientIP(r))
			writeError(w, http.StatusForbidden, agentMTLSCodeRequired,
				"this agent is pre-bound to a client certificate; present the matching certificate at registration")
			return
		}
		if presentedCert.Fingerprint != preboundFingerprint {
			s.recordAudit(r.Context(), "agent:"+pending.Name, "agent_mtls_denied", "agent:"+pending.ID, clientIP(r))
			writeError(w, http.StatusForbidden, agentMTLSCodeMismatch,
				"the presented client certificate does not match the fingerprint pre-bound to this agent")
			return
		}
	} else if s.agentMTLSRequired && presentedCert == nil {
		s.recordAudit(r.Context(), "agent:"+pending.Name, "agent_mtls_denied", "agent:"+pending.ID, clientIP(r))
		writeError(w, http.StatusForbidden, agentMTLSCodeRequired,
			"client certificates are required for agents (RH_AGENT_MTLS_REQUIRED=1); present a client certificate at registration")
		return
	}
	// Enforce path scopes at registration: declared roots must fall inside the
	// agent's effective allowed roots (explicit agent scopes, else the owner's
	// user scopes; empty means unrestricted legacy mode).
	allowedRoots := pending.PathScopes
	if len(allowedRoots) == 0 && pending.OwnerUserID != "" {
		ownerScopes, ownerErr := s.store.GetUserPathScopes(r.Context(), pending.OwnerUserID)
		if ownerErr != nil {
			slog.Error("loading agent owner path scopes failed", "error", ownerErr)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not register agent")
			return
		}
		allowedRoots = ownerScopes
	}
	if len(roots) > 0 && len(allowedRoots) > 0 {
		denied, checkErr := pathscope.CheckAll(roots, allowedRoots)
		if checkErr != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
				pathScopeErrorMessage(checkErr))
			return
		}
		if denied != nil {
			s.recordAudit(r.Context(), "agent:"+pending.Name, "agent_registration_denied",
				"agent:"+pending.ID, clientIP(r))
			writeError(w, http.StatusUnprocessableEntity, "path_scope_denied",
				"registration root is outside the agent's allowed path scope: "+denied.Path)
			return
		}
	}
	// Registering an agent activates an endpoint; enforce the endpoint limit
	// before consuming the one-time registration code.
	if !s.enforceLicenseLimit(w, r, store.User{}, "endpoints") {
		return
	}
	rawToken, tokenHash, tokenPrefix, err := auth.NewAgentToken()
	if err != nil {
		slog.Error("agent token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not register agent")
		return
	}
	agent, err := s.store.RegisterAgentWithRoots(r.Context(), codeHash,
		tokenHash, tokenPrefix, roots, now)
	if err != nil {
		if errors.Is(err, store.ErrRegistrationCodeInvalid) {
			writeError(w, http.StatusUnauthorized, "invalid_registration_code",
				"registration code is invalid, expired, or already used")
			return
		}
		slog.Error("agent registration failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not register agent")
		return
	}
	// Bind the presented certificate to the agent. If binding fails (for
	// example the fingerprint is already bound to another active agent), the
	// freshly issued token is revoked so no unbound agent is left active.
	if presentedCert != nil {
		bound, bindErr := s.store.BindAgentMTLS(r.Context(), agent.ID,
			presentedCert.Fingerprint, presentedCert.Subject, presentedCert.SANs, now)
		if bindErr != nil {
			if _, _, revokeErr := s.store.RevokeAgent(r.Context(), agent.ID, "system:mtls_bind_failed", now); revokeErr != nil {
				slog.Error("could not revoke agent after mtls bind failure", "error", revokeErr, "agent_id", agent.ID)
			}
			if errors.Is(bindErr, store.ErrAgentMTLSFingerprintInUse) {
				writeError(w, http.StatusConflict, "agent_mtls_fingerprint_in_use",
					"this client certificate is already bound to another active agent")
				return
			}
			slog.Error("binding agent mtls certificate failed", "error", bindErr, "agent_id", agent.ID)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not bind the client certificate")
			return
		}
		agent = bound
		s.recordAudit(r.Context(), "agent:"+agent.Name, "agent_mtls_bound", "agent:"+agent.ID, clientIP(r))
	}
	s.recordAudit(r.Context(), "agent:"+agent.Name, "agent_registered", agent.ID, clientIP(r))
	writeOK(w, map[string]any{
		"agent":        agentPayload(agent),
		"token":        rawToken,
		"token_prefix": tokenPrefix,
		"token_type":   "Bearer",
		"mtls": map[string]any{
			"required":    s.agentMTLSRequired,
			"bound":       agent.MTLSFingerprint != "",
			"fingerprint": agent.MTLSFingerprint,
			"source":      presentedCertSource(presentedCert),
		},
		"notice":       "agent token is shown once; store it securely on the agent host",
	})
}

func presentedCertSource(cert *presentedAgentCert) string {
	if cert == nil {
		return ""
	}
	return cert.Source
}

// authenticateAgent resolves an agent bearer token. Revoked or unknown tokens
// receive the same generic 401 response.
func (s *Server) authenticateAgent(w http.ResponseWriter, r *http.Request) (store.Agent, bool) {
	header := r.Header.Get("Authorization")
	if !strings.HasPrefix(header, "Bearer ") {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid agent token")
		return store.Agent{}, false
	}
	rawToken := strings.TrimSpace(strings.TrimPrefix(header, "Bearer "))
	if rawToken == "" {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid agent token")
		return store.Agent{}, false
	}
	agent, err := s.store.FindAgentByTokenHash(r.Context(), auth.HashToken(rawToken))
	if err != nil {
		if errors.Is(err, store.ErrAgentNotFound) {
			writeError(w, http.StatusUnauthorized, "unauthorized",
				"missing or invalid agent token")
			return store.Agent{}, false
		}
		slog.Error("agent token lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not verify agent token")
		return store.Agent{}, false
	}
	if agent.Status != store.AgentStatusActive || agent.RevokedAt != nil {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid agent token")
		return store.Agent{}, false
	}
	// Enforce the client-certificate binding before any agent operation runs.
	if _, mtlsErr := s.verifyAgentRequestMTLS(r, agent); mtlsErr != nil {
		s.recordAudit(r.Context(), "agent:"+agent.Name, "agent_mtls_denied", "agent:"+agent.ID, clientIP(r))
		writeAgentMTLSError(w, mtlsErr)
		return store.Agent{}, false
	}
	return agent, true
}

// handleAgentHeartbeat lets an active agent report liveness and refresh its
// last_seen_at timestamp.
func (s *Server) handleAgentHeartbeat(w http.ResponseWriter, r *http.Request) {
	agent, ok := s.authenticateAgent(w, r)
	if !ok {
		return
	}
	var request struct {
		Timestamp  string `json:"timestamp"`
		ClientTime string `json:"client_time"`
		AgentTime  string `json:"agent_time"`
		Status     string `json:"status"`
		Version    string `json:"version"`
	}
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	timestamp := request.Timestamp
	if timestamp == "" {
		timestamp = request.ClientTime
	}
	if timestamp == "" {
		timestamp = request.AgentTime
	}
	if clockErr := s.checkAgentClock(r, agent, timestamp); clockErr != nil {
		s.writeAgentClockError(w, clockErr)
		return
	}
	now := s.nowTime()
	if err := s.store.TouchAgentLastSeen(r.Context(), agent.ID, now); err != nil {
		if errors.Is(err, store.ErrAgentNotFound) {
			writeError(w, http.StatusUnauthorized, "unauthorized",
				"missing or invalid agent token")
			return
		}
		slog.Error("agent heartbeat update failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not record agent heartbeat")
		return
	}
	writeOK(w, map[string]any{
		"agent_id":                    agent.ID,
		"name":                        agent.Name,
		"status":                      store.AgentStatusActive,
		"server_time":                 now.Format(time.RFC3339),
		"clock_skew_tolerance_seconds": int64(s.agentClockSkew.Seconds()),
		"next_heartbeat_seconds":      int64(s.agentHeartbeat.Seconds()),
		"mtls_bound":                  agent.MTLSFingerprint != "",
		"mtls_required":               s.agentMTLSRequired,
	})
}

type agentMTLSUpdateRequest struct {
	Fingerprint string   `json:"fingerprint"`
	Subject     string   `json:"subject"`
	SANs        []string `json:"sans"`
	Clear       bool     `json:"clear"`
}

// handleAgentMTLS lets an administrator bind, rebind or clear the client
// certificate fingerprint of an agent. Binding a certificate here pre-binds it
// for the next registration or rotates the certificate of an active agent
// (the agent must then present the new certificate on its next request).
func (s *Server) handleAgentMTLS(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	agentID := pathID(r, "id")
	if agentID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "agent id is required")
		return
	}
	if _, err := s.store.FindAgentByID(r.Context(), agentID); err != nil {
		if errors.Is(err, store.ErrAgentNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "agent not found")
			return
		}
		slog.Error("agent lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not update agent mTLS binding")
		return
	}
	var request agentMTLSUpdateRequest
	if !readJSONBody(w, r, 32*1024, &request) {
		return
	}
	if request.Clear {
		updated, err := s.store.ClearAgentMTLS(r.Context(), agentID)
		if err != nil {
			if errors.Is(err, store.ErrAgentNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "agent not found")
				return
			}
			slog.Error("clearing agent mtls binding failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not update agent mTLS binding")
			return
		}
		s.recordAudit(r.Context(), actor.Name, "agent_mtls_cleared", "agent:"+updated.ID, clientIP(r))
		writeOK(w, map[string]any{"agent": agentPayload(updated), "cleared": true})
		return
	}
	fingerprint, fingerprintErr := normalizeFingerprint(request.Fingerprint)
	if fingerprintErr != nil || fingerprint == "" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_mtls_fingerprint",
			"fingerprint must be a SHA-256 certificate fingerprint (64 hex characters, colons optional)")
		return
	}
	sans := make([]string, 0, len(request.SANs))
	for _, item := range request.SANs {
		if trimmed := strings.TrimSpace(item); trimmed != "" && len(sans) < 32 {
			sans = append(sans, trimmed)
		}
	}
	subject := strings.TrimSpace(request.Subject)
	if len(subject) > 256 {
		subject = subject[:256]
	}
	updated, err := s.store.BindAgentMTLS(r.Context(), agentID, fingerprint, subject, sans, s.nowTime())
	if err != nil {
		switch {
		case errors.Is(err, store.ErrAgentNotFound):
			writeError(w, http.StatusNotFound, "not_found", "agent not found")
		case errors.Is(err, store.ErrAgentMTLSFingerprintInUse):
			writeError(w, http.StatusConflict, "agent_mtls_fingerprint_in_use",
				"this client certificate fingerprint is already bound to another active agent")
		default:
			slog.Error("binding agent mtls fingerprint failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not update agent mTLS binding")
		}
		return
	}
	s.recordAudit(r.Context(), actor.Name, "agent_mtls_bound", "agent:"+updated.ID, clientIP(r))
	writeOK(w, map[string]any{"agent": agentPayload(updated), "bound": true})
}

// handleRevokeAgent revokes an agent and invalidates its token and unused
// registration code immediately.
func (s *Server) handleRevokeAgent(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	agentID := path.Base(r.PathValue("id"))
	if agentID == "" || agentID == "." || agentID == "/" {
		writeError(w, http.StatusBadRequest, "invalid_request", "agent id is required")
		return
	}
	agent, changed, err := s.store.RevokeAgent(r.Context(), agentID, actor.Name, s.nowTime())
	if err != nil {
		if errors.Is(err, store.ErrAgentNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "agent not found")
			return
		}
		slog.Error("agent revoke failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not revoke agent")
		return
	}
	if changed {
		s.recordAudit(r.Context(), actor.Name, "agent_revoked", agent.ID, clientIP(r))
		slog.Info("agent revoked", "agent_id", agent.ID, "name", agent.Name, "revoked_by", actor.Name)
	}
	writeOK(w, map[string]any{
		"revoked":         true,
		"already_revoked": !changed,
		"agent":           agentPayload(agent),
	})
}
