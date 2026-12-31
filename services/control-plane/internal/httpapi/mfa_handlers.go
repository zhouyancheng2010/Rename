package httpapi

import (
	"context"
	"errors"
	"log/slog"
	"net/http"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

const mfaMaxChallengeAttempts = 5

// decryptMFASecret opens a stored TOTP seed. Legacy plaintext seeds are
// returned unchanged; encrypted seeds require the configured key.
func (s *Server) decryptMFASecret(stored string) (string, error) {
	return s.mfaCipher.Decrypt(stored)
}

func (s *Server) writeMFASecretUnavailable(w http.ResponseWriter, err error) {
	slog.Error("could not decrypt stored MFA secret; check RH_MFA_ENCRYPTION_KEY", "error", err)
	writeError(w, http.StatusServiceUnavailable, "mfa_secret_unavailable",
		"the stored MFA secret cannot be decrypted with the configured key; ask an administrator to reset MFA or restore the key")
}

// consumeRecoveryCode matches a submitted recovery code against the user's
// unused salted hashes and marks it used. It returns whether the code matched
// and how many unused codes remain.
func (s *Server) consumeRecoveryCode(ctx context.Context, userID, code string, now time.Time) (bool, int, error) {
	hashes, err := s.store.ListUnusedMFARecoveryCodeHashes(ctx, userID)
	if err != nil {
		return false, 0, err
	}
	matched := ""
	for _, hash := range hashes {
		if auth.VerifyRecoveryCodeHash(hash, code) {
			matched = hash
		}
	}
	if matched == "" {
		return false, 0, nil
	}
	consumed, err := s.store.ConsumeMFARecoveryCode(ctx, userID, matched, now)
	if err != nil {
		return false, 0, err
	}
	if !consumed {
		return false, 0, nil
	}
	_, remaining, countErr := s.store.CountMFARecoveryCodes(ctx, userID)
	if countErr != nil {
		slog.Warn("could not count remaining recovery codes", "error", countErr)
	}
	return true, remaining, nil
}

func (s *Server) mfaStatusPayload(ctx context.Context, user store.User, credential store.MFACredential, enabled bool) map[string]any {
	enrollmentRequired := s.mfaPolicyApplies(user)
	total, remaining := 0, 0
	if countsErr := func() error {
		var err error
		total, remaining, err = s.store.CountMFARecoveryCodes(ctx, user.ID)
		return err
	}(); countsErr != nil {
		slog.Warn("could not count recovery codes", "error", countsErr)
	}
	return map[string]any{
		"enabled":                 enabled,
		"enabled_at":              optionalTime(credential.EnabledAt),
		"last_used_at":            optionalTime(credential.LastUsedAt),
		"recovery_codes_total":    total,
		"recovery_codes_remaining": remaining,
		"secret_encrypted":        auth.IsEncryptedSecret(credential.Secret),
		"encryption_configured":   s.mfaCipher.Configured(),
		"policy":                  s.mfaPolicyPayload(),
		// A registered passkey satisfies the enrollment policy just like TOTP,
		// so the enrollment prompt is only shown when neither factor is set up.
		"enrollment_required":     enrollmentRequired && !enabled && !s.hasWebAuthnCredential(ctx, user.ID),
		"webauthn_available":      s.webAuthnEnabled,
		"webauthn_credentials":    len(s.webAuthnCredentialsFor(ctx, user.ID)),
	}
}

// webAuthnCredentialsFor returns the user's active WebAuthn credentials, or an
// empty slice when they cannot be loaded (the count is informational only).
func (s *Server) webAuthnCredentialsFor(ctx context.Context, userID string) []store.WebAuthnCredential {
	credentials, err := s.store.ListWebAuthnCredentials(ctx, userID)
	if err != nil {
		slog.Warn("could not list webauthn credentials", "error", err)
		return nil
	}
	return credentials
}

func (s *Server) handleMFAGet(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeOK(w, s.mfaStatusPayload(r.Context(), user, store.MFACredential{}, false))
			return
		}
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load MFA state")
		return
	}
	writeOK(w, s.mfaStatusPayload(r.Context(), user, credential, credential.Enabled))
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
	storedSecret, encryptErr := s.mfaCipher.Encrypt(secret)
	if encryptErr != nil {
		slog.Error("encrypting mfa secret failed", "error", encryptErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not set up MFA")
		return
	}
	if err := s.store.SaveMFASecret(r.Context(), user.ID, storedSecret, s.nowTime()); err != nil {
		if errors.Is(err, store.ErrMFAAlreadyEnabled) {
			writeError(w, http.StatusConflict, "mfa_already_enabled", "MFA is already enabled")
			return
		}
		slog.Error("saving mfa secret failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not set up MFA")
		return
	}
	s.recordAudit(r.Context(), user.Name, "mfa_setup", "mfa:"+user.ID, clientIP(r))
	notice := "scan the otpauth URL or enter the secret in your authenticator app, then POST /api/v1/auth/mfa/enable with a code"
	if !s.mfaCipher.Configured() {
		notice += "; RH_MFA_ENCRYPTION_KEY is not configured, so the TOTP seed is stored unencrypted"
	}
	writeOK(w, map[string]any{
		"secret":                 secret,
		"otpauth_url":            auth.TOTPUri(s.mfaIssuer, user.Name, secret),
		"issuer":                 s.mfaIssuer,
		"account":                user.Name,
		"enabled":                false,
		"secret_encrypted":       s.mfaCipher.Configured(),
		"encryption_configured":  s.mfaCipher.Configured(),
		"notice":                 notice,
	})
}

func (s *Server) handleMFAEnable(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	var request struct {
		Code                  string `json:"code"`
		GenerateRecoveryCodes *bool  `json:"generate_recovery_codes"`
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
	secret, decryptErr := s.decryptMFASecret(credential.Secret)
	if decryptErr != nil {
		s.writeMFASecretUnavailable(w, decryptErr)
		return
	}
	now := s.nowTime()
	if !auth.VerifyTOTP(secret, request.Code, now) {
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
	response := map[string]any{
		"enabled":                true,
		"enabled_at":             formatTime(now),
		"secret_encrypted":       auth.IsEncryptedSecret(credential.Secret),
		"encryption_configured":  s.mfaCipher.Configured(),
	}
	generate := true
	if request.GenerateRecoveryCodes != nil {
		generate = *request.GenerateRecoveryCodes
	}
	if generate {
		codes, codeErr := s.generateRecoveryCodes(r.Context(), user, now)
		if codeErr != nil {
			slog.Warn("could not generate recovery codes after enabling MFA", "error", codeErr)
		} else {
			response["recovery_codes"] = codes
			response["recovery_codes_count"] = len(codes)
			response["recovery_codes_notice"] = "store these one-time recovery codes now; they are shown only once"
		}
	}
	writeOK(w, response)
}

// generateRecoveryCodes replaces the user's recovery codes with a fresh batch
// and returns the raw codes exactly once.
func (s *Server) generateRecoveryCodes(ctx context.Context, user store.User, now time.Time) ([]string, error) {
	codes, err := auth.NewRecoveryCodes(auth.RecoveryCodeCount)
	if err != nil {
		return nil, err
	}
	hashes := make([]string, 0, len(codes))
	for _, code := range codes {
		hash, hashErr := auth.HashRecoveryCode(code)
		if hashErr != nil {
			return nil, hashErr
		}
		hashes = append(hashes, hash)
	}
	if err := s.store.ReplaceMFARecoveryCodes(ctx, user.ID, hashes, now); err != nil {
		return nil, err
	}
	return codes, nil
}

func (s *Server) handleMFARecoveryCodes(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	var request struct {
		Code     string `json:"code"`
		Password string `json:"password"`
	}
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	credential, err := s.store.GetMFACredential(r.Context(), user.ID)
	if err != nil {
		if errors.Is(err, store.ErrMFANotFound) {
			writeError(w, http.StatusConflict, "mfa_not_enabled", "MFA is not enabled for this account")
			return
		}
		slog.Error("mfa credential lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not generate recovery codes")
		return
	}
	if !credential.Enabled {
		writeError(w, http.StatusConflict, "mfa_not_enabled", "MFA is not enabled for this account")
		return
	}
	now := s.nowTime()
	code := strings.TrimSpace(request.Code)
	switch {
	case auth.IsRecoveryCodeFormat(code):
		matched, _, matchErr := s.consumeRecoveryCode(r.Context(), user.ID, code, now)
		if matchErr != nil {
			slog.Error("recovery code verification failed", "error", matchErr)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not generate recovery codes")
			return
		}
		if !matched {
			s.recordAudit(r.Context(), user.Name, "mfa_verify_failed", "mfa:"+user.ID, clientIP(r))
			writeError(w, http.StatusUnauthorized, "invalid_mfa_code", "the recovery code is invalid or already used")
			return
		}
	case code != "":
		secret, decryptErr := s.decryptMFASecret(credential.Secret)
		if decryptErr != nil {
			s.writeMFASecretUnavailable(w, decryptErr)
			return
		}
		if !auth.VerifyTOTP(secret, code, now) {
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
			"provide a current TOTP code, a recovery code or the account password")
		return
	}
	codes, err := s.generateRecoveryCodes(r.Context(), user, now)
	if err != nil {
		slog.Error("generating recovery codes failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not generate recovery codes")
		return
	}
	s.recordAudit(r.Context(), user.Name, "mfa_recovery_codes_generated", "mfa:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{
		"recovery_codes":        codes,
		"count":                 len(codes),
		"generated_at":          formatTime(now),
		"previous_invalidated":  true,
		"notice":                "store these one-time recovery codes now; previous codes are no longer valid and this list is shown only once",
	})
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
		if errors.Is(err, store.ErrMFANotFound) {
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
	code := strings.TrimSpace(request.Code)
	switch {
	case auth.IsRecoveryCodeFormat(code):
		matched, _, matchErr := s.consumeRecoveryCode(r.Context(), user.ID, code, now)
		if matchErr != nil {
			slog.Error("recovery code verification failed", "error", matchErr)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not disable MFA")
			return
		}
		if !matched {
			s.recordAudit(r.Context(), user.Name, "mfa_verify_failed", "mfa:"+user.ID, clientIP(r))
			writeError(w, http.StatusUnauthorized, "invalid_mfa_code", "the recovery code is invalid or already used")
			return
		}
	case code != "":
		secret, decryptErr := s.decryptMFASecret(credential.Secret)
		if decryptErr != nil {
			s.writeMFASecretUnavailable(w, decryptErr)
			return
		}
		if !auth.VerifyTOTP(secret, code, now) {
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
			"provide a current TOTP code, a recovery code or the account password")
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
	if err := s.store.DeleteMFARecoveryCodes(r.Context(), user.ID); err != nil {
		slog.Warn("could not clear mfa recovery codes", "error", err)
	}
	s.recordAudit(r.Context(), user.Name, "mfa_disabled", "mfa:"+user.ID, clientIP(r))
	writeOK(w, map[string]any{"enabled": false, "recovery_codes_remaining": 0})
}

// handleMFAVerify completes the second login step: it exchanges a one-time
// challenge token plus either a TOTP code or a one-time recovery code for a
// session token.
func (s *Server) handleMFAVerify(w http.ResponseWriter, r *http.Request) {
	var request struct {
		MFAToken string `json:"mfa_token"`
		Code     string `json:"code"`
	}
	if !readJSONBody(w, r, 16*1024, &request) {
		return
	}
	rawToken := strings.TrimSpace(request.MFAToken)
	submittedCode := strings.TrimSpace(request.Code)
	if rawToken == "" || submittedCode == "" {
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
	usedRecoveryCode := false
	recoveryRemaining := 0
	verified := false
	if auth.IsRecoveryCodeFormat(submittedCode) {
		matched, remaining, matchErr := s.consumeRecoveryCode(r.Context(), user.ID, submittedCode, now)
		if matchErr != nil {
			slog.Error("recovery code verification failed", "error", matchErr)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify MFA")
			return
		}
		verified = matched
		usedRecoveryCode = matched
		recoveryRemaining = remaining
	} else {
		secret, decryptErr := s.decryptMFASecret(credential.Secret)
		if decryptErr != nil {
			s.writeMFASecretUnavailable(w, decryptErr)
			return
		}
		verified = auth.VerifyTOTP(secret, submittedCode, now)
	}
	if !verified {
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
	if usedRecoveryCode {
		s.recordAuditOrg(r.Context(), user.Name, "mfa_recovery_code_used", "mfa:"+user.ID,
			challenge.OrganizationID, clientIP(r))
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
		"token":                    rawSession,
		"token_type":               "Bearer",
		"expires_at":               expiresAt.Format(time.RFC3339),
		"user":                     userPayload(user),
		"organization_id":          challenge.OrganizationID,
		"used_recovery_code":       usedRecoveryCode,
		"recovery_codes_remaining": recoveryRemaining,
		"mfa_enrollment_required":  false,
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
	if err := s.store.DeleteMFARecoveryCodes(r.Context(), target.ID); err != nil {
		slog.Warn("could not clear mfa recovery codes", "error", err)
	}
	revokedCredentials, revokeErr := s.store.RevokeAllWebAuthnCredentials(r.Context(), target.ID, s.nowTime())
	if revokeErr != nil {
		slog.Warn("could not revoke webauthn credentials during MFA reset", "error", revokeErr)
	}
	s.recordAudit(r.Context(), actor.Name, "mfa_reset", "mfa:"+target.ID, clientIP(r))
	if revokedCredentials > 0 {
		s.recordAudit(r.Context(), actor.Name, "webauthn_credentials_revoked", "user:"+target.ID, clientIP(r))
	}
	writeOK(w, map[string]any{"reset": true, "user": target.Name, "webauthn_credentials_revoked": revokedCredentials})
}
