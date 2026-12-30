package httpapi

import (
	"errors"
	"log/slog"
	"net/http"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

const mfaMaxChallengeAttempts = 5

func (s *Server) handleMFAGet(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeOK(w, map[string]any{"enabled": false, "enabled_at": nil, "last_used_at": nil})
			return
		}
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load MFA state")
		return
	}
	writeOK(w, map[string]any{
		"enabled":      credential.Enabled,
		"enabled_at":   optionalTime(credential.EnabledAt),
		"last_used_at": optionalTime(credential.LastUsedAt),
	})
}

func (s *Server) handleMFASetup(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err == nil && credential.Enabled {
		writeError(w, http.StatusConflict, "mfa_already_enabled",
			"MFA is already enabled; disable it before enrolling a new device")
		return
	}
	if err != nil && !errors.Is(err, store.ErrMFANotFound) {
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not set up MFA")
		return
	}
	secret, err := auth.NewTOTPSecret()
	if err != nil {
		slog.Error("totp secret generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not set up MFA")
		return
	}
	if err := s.store.SaveMFASecret(r.Context(), user.ID, secret, s.nowTime()); err != nil {
		if errors.Is(err, store.ErrMFAAlreadyEnabled) {
			writeError(w, http.StatusConflict, "mfa_already_enabled", "MFA is already enabled")
			return
		}
		slog.Error("saving mfa secret failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not set up MFA")
		return
	}
	s.recordAudit(r.Context(), user.Name, "mfa_setup", "mfa:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{
		"secret":      secret,
		"otpauth_url": auth.TOTPUri(s.mfaIssuer, user.Name, secret),
		"issuer":      s.mfaIssuer,
		"account":     user.Name,
		"enabled":     false,
		"notice":      "scan the otpauth URL or enter the secret in your authenticator app, then POST /api/v1/auth/mfa/enable with a code",
	})
}

func (s *Server) handleMFAEnable(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	var request struct {
		Code string `json:"code"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeError(w, http.StatusConflict, "mfa_not_setup", "call /api/v1/auth/mfa/setup first")
			return
		}
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not enable MFA")
		return
	}
	if credential.Enabled {
		writeError(w, http.StatusConflict, "mfa_already_enabled", "MFA is already enabled")
		return
	}
	now := s.nowTime()
	if !auth.VerifyTOTP(credential.Secret, request.Code, now) {
		s.recordAudit(r.Context(), user.Name, "mfa_verify_failed", "mfa:"+user.ID, clientIP(r))
		writeError(w, http.StatusUnauthorized, "invalid_mfa_code", "the verification code is invalid")
		return
	}
	if err := s.store.EnableMFA(r.Context(), user.ID, now); err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeError(w, http.StatusConflict, "mfa_not_setup", "call /api/v1/auth/mfa/setup first")
			return
		}
		slog.Error("enabling mfa failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not enable MFA")
		return
	}
	s.recordAudit(r.Context(), user.Name, "mfa_enabled", "mfa:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{"enabled": true, "enabled_at": formatTime(now)})
}

func (s *Server) handleMFADisable(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	var request struct {
		Code     string `json:"code"`
		Password string `json:"password"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil {
		if errors.Is(err, store.ErrMFANotFound) || (err == nil && !credential.Enabled) {
			writeError(w, http.StatusConflict, "mfa_not_enabled", "MFA is not enabled for this account")
			return
		}
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not disable MFA")
		return
	}
	if !credential.Enabled {
		writeError(w, http.StatusConflict, "mfa_not_enabled", "MFA is not enabled for this account")
		return
	}
	now := s.nowTime()
	switch {
	case strings.TrimSpace(request.Code) != "":
		if !auth.VerifyTOTP(credential.Secret, request.Code, now) {
			s.recordAudit(r.Context(), user.Name, "mfa_verify_failed", "mfa:"+user.ID, clientIP(r))
			writeError(w, http.StatusUnauthorized, "invalid_mfa_code", "the verification code is invalid")
			return
		}
	case request.Password != "":
		if !auth.VerifyPassword(user.PasswordHash, request.Password) {
			writeError(w, http.StatusUnauthorized, "invalid_credentials", "invalid password")
			return
		}
	default:
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"provide a current TOTP code or the account password")
		return
	}
	if err := s.store.DisableMFA(r.Context(), user.ID); err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeError(w, http.StatusConflict, "mfa_not_enabled", "MFA is not enabled for this account")
			return
		}
		slog.Error("disabling mfa failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not disable MFA")
		return
	}
	if err := s.store.DeleteMFAChallengesForUser(r.Context(), user.ID); err != nil {
		slog.Warn("could not clear mfa challenges", "error", err)
	}
	s.recordAudit(r.Context(), user.Name, "mfa_disabled", "mfa:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{"enabled": false})
}

// handleMFAVerify completes the second login step: it exchanges a one-time
// challenge token plus a TOTP code for a session token.
func (s *Server) handleMFAVerify(w http.ResponseWriter, r *http.Request) {
	var request struct {
		MFAToken string `json:"mfa_token"`
		Code     string `json:"code"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	rawToken := strings.TrimSpace(request.MFAToken)
	if rawToken == "" || strings.TrimSpace(request.Code) == "" {
		writeError(w, http.StatusUnauthorized, "invalid_mfa_token",
			"mfa_token and code are required")
		return
	}
	now := s.nowTime()
	tokenHash := auth.HashToken(rawToken)
	challenge, err := s.store.FindMFAChallenge(r.Context(), tokenHash)
	if err != nil {
		if errors.Is(err, store.ErrMFAChallengeNotFound) {
			writeError(w, http.StatusUnauthorized, "invalid_mfa_token",
				"the MFA challenge is invalid, expired or already used")
			return
		}
		slog.Error("mfa challenge lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify MFA")
		return
	}
	if !challenge.ExpiresAt.After(now) || challenge.Attempts >= mfaMaxChallengeAttempts {
		_ = s.store.DeleteMFAChallenge(r.Context(), tokenHash)
		writeError(w, http.StatusUnauthorized, "invalid_mfa_token",
			"the MFA challenge is invalid, expired or already used")
		return
	}
	user, err := s.store.FindUserByID(r.Context(), challenge.UserID)
	if err != nil {
		_ = s.store.DeleteMFAChallenge(r.Context(), tokenHash)
		writeError(w, http.StatusUnauthorized, "invalid_mfa_token",
			"the MFA challenge is invalid, expired or already used")
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil || !credential.Enabled {
		_ = s.store.DeleteMFAChallenge(r.Context(), tokenHash)
		writeError(w, http.StatusUnauthorized, "invalid_mfa_token",
			"the MFA challenge is invalid, expired or already used")
		return
	}
	if !auth.VerifyTOTP(credential.Secret, request.Code, now) {
		if incErr := s.store.IncrementMFAChallengeAttempts(r.Context(), tokenHash); incErr != nil {
			slog.Warn("could not increment mfa challenge attempts", "error", incErr)
		}
		if challenge.Attempts+1 >= mfaMaxChallengeAttempts {
			_ = s.store.DeleteMFAChallenge(r.Context(), tokenHash)
		}
		s.recordAuditOrg(r.Context(), user.Name, "mfa_verify_failed", "mfa:"+user.ID,
			challenge.OrganizationID, clientIP(r))
		writeError(w, http.StatusUnauthorized, "invalid_mfa_code", "the verification code is invalid")
		return
	}
	if err := s.store.DeleteMFAChallenge(r.Context(), tokenHash); err != nil {
		slog.Warn("could not delete consumed mfa challenge", "error", err)
	}
	if err := s.store.TouchMFALastUsed(r.Context(), user.ID, now); err != nil {
		slog.Warn("could not record mfa last used", "error", err)
	}
	rawSession, sessionHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	expiresAt := now.Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(r.Context(), user.ID, sessionHash, expiresAt,
		clientIP(r), r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
		return
	}
	if challenge.OrganizationID != "" {
		if err := s.store.SetSessionOrganization(r.Context(), sessionHash, challenge.OrganizationID); err != nil {
			slog.Error("session organization association failed", "error", err)
			_ = s.store.DeleteSession(r.Context(), sessionHash)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create session")
			return
		}
	}
	s.recordAuditOrg(r.Context(), user.Name, "mfa_verified", user.Name, challenge.OrganizationID, clientIP(r))
	s.recordAuditOrg(r.Context(), user.Name, "login_success", user.Name, challenge.OrganizationID, clientIP(r))
	writeOK(w, map[string]any{
		"token":           rawSession,
		"token_type":      "Bearer",
		"expires_at":      expiresAt.Format(time.RFC3339),
		"user":            userPayload(user),
		"organization_id": challenge.OrganizationID,
	})
}

func (s *Server) handleMFAReset(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	userID := pathID(r, "id")
	if userID == "" {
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
		writeError(w, http.StatusInternalServerError, "internal_error", "could not reset MFA")
		return
	}
	if err := s.store.DisableMFA(r.Context(), target.ID); err != nil && !errors.Is(err, store.ErrMFANotFound) {
		slog.Error("disabling mfa failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not reset MFA")
		return
	}
	if err := s.store.DeleteMFAChallengesForUser(r.Context(), target.ID); err != nil {
		slog.Warn("could not clear mfa challenges", "error", err)
	}
	s.recordAudit(r.Context(), actor.Name, "mfa_reset", "mfa:"+target.ID, clientIP(r))
	writeOK(w, map[string]any{"reset": true, "user": target.Name})
}
