package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"math"
	"net/http"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/license"
	"renamehub.local/control-plane/internal/store"
)

// licenseState is the effective license status at request time.
type licenseState struct {
	Present         bool
	Doc             license.Document
	SignatureValid  bool
	ActivatedAt     time.Time
	ActivatedBy     string
	Status          string
	Valid           bool
	Expired         bool
	GraceUntil      time.Time
	NewTasksAllowed bool
	DaysRemaining   int
	Features        map[string]bool
	ParseError      error
}

// loadLicenseState reads and evaluates the active license. A missing license
// yields a non-error "missing" state (unlicensed mode).
func (s *Server) loadLicenseState(ctx context.Context) (*licenseState, error) {
	now := s.nowTime()
	stored, err := s.store.GetLicense(ctx)
	if err != nil {
		if errors.Is(err, store.ErrLicenseNotFound) {
			return &licenseState{
				Present:         false,
				Status:          "missing",
				NewTasksAllowed: true,
				Features:        map[string]bool{},
			}, nil
		}
		return nil, err
	}
	state := &licenseState{
		Present:        true,
		SignatureValid: stored.SignatureValid,
		ActivatedAt:    stored.ActivatedAt,
		ActivatedBy:    stored.ActivatedBy,
		Features:       map[string]bool{},
	}
	doc, parseErr := license.ParseDocument(stored.Document)
	if parseErr != nil {
		state.Status = "invalid"
		state.ParseError = parseErr
		state.NewTasksAllowed = false
		return state, nil
	}
	state.Doc = doc
	expiresAt, timeErr := time.Parse(time.RFC3339, doc.ExpiresAt)
	if timeErr != nil {
		state.Status = "invalid"
		state.ParseError = timeErr
		state.NewTasksAllowed = false
		return state, nil
	}
	state.Expired = !now.Before(expiresAt)
	state.GraceUntil = expiresAt.Add(time.Duration(doc.GraceDays) * 24 * time.Hour)
	state.NewTasksAllowed = now.Before(state.GraceUntil)
	if state.Expired {
		state.Status = "expired"
	} else {
		state.Status = "active"
	}
	state.Valid = stored.SignatureValid && !state.Expired
	for _, feature := range doc.Features {
		state.Features[strings.ToLower(feature)] = true
	}
	if remaining := expiresAt.Sub(now); remaining > 0 {
		state.DaysRemaining = int(math.Ceil(remaining.Hours() / 24))
	}
	return state, nil
}

func licensePayload(state *licenseState) map[string]any {
	features := []string{}
	limits := map[string]any{"seats": 0, "agents": 0, "endpoints": 0}
	licenseID := ""
	tenant := ""
	alg := ""
	issuedAt := any(nil)
	expiresAt := any(nil)
	graceUntil := any(nil)
	graceDays := 0
	activatedAt := any(nil)
	activatedBy := ""
	note := ""
	if state.Present {
		features = state.Doc.Features
		if features == nil {
			features = []string{}
		}
		limits = map[string]any{
			"seats":     state.Doc.Limits.Seats,
			"agents":    state.Doc.Limits.Agents,
			"endpoints": state.Doc.Limits.Endpoints,
		}
		licenseID = state.Doc.LicenseID
		tenant = state.Doc.Tenant
		alg = state.Doc.Alg
		issuedAt = state.Doc.IssuedAt
		expiresAt = state.Doc.ExpiresAt
		graceDays = state.Doc.GraceDays
		if !state.GraceUntil.IsZero() {
			graceUntil = formatTime(state.GraceUntil)
		}
		if !state.ActivatedAt.IsZero() {
			activatedAt = formatTime(state.ActivatedAt)
		}
		activatedBy = state.ActivatedBy
	}
	reason := ""
	switch {
	case !state.Present:
		reason = "no_license_installed"
		note = "No license installed; running in unlicensed mode. Activate a signed offline license to enforce entitlements."
	case state.Status == "invalid":
		reason = "license_invalid"
		note = "The stored license document is invalid; new tasks are blocked."
	case !state.NewTasksAllowed:
		reason = "license_expired"
		note = "The license has expired; new tasks are blocked while historical data and running tasks remain available."
	case state.Expired:
		reason = "license_grace_period"
		note = "The license has expired but is within its grace period; new tasks are still accepted."
	default:
		note = "License active."
	}
	return map[string]any{
		"status":            state.Status,
		"valid":             state.Valid,
		"expired":           state.Expired,
		"signature_valid":   state.SignatureValid,
		"activated":         state.Present,
		"license_id":        licenseID,
		"tenant":            tenant,
		"seats":             state.Doc.Limits.Seats,
		"features":          features,
		"limits":            limits,
		"issued_at":         issuedAt,
		"expires_at":        expiresAt,
		"grace_days":        graceDays,
		"grace_until":       graceUntil,
		"alg":               alg,
		"activated_at":      activatedAt,
		"activated_by":      activatedBy,
		"days_remaining":    state.DaysRemaining,
		"new_tasks_allowed": state.NewTasksAllowed,
		"enforcement": map[string]any{
			"new_tasks_allowed": state.NewTasksAllowed,
			"reason":            reason,
		},
		"note": note,
	}
}

// requireFeature enforces a licensed feature. When no license is installed the
// server runs in unlicensed mode and every feature is allowed; once a license
// is installed, optional features must be listed in its features array.
func (s *Server) requireFeature(w http.ResponseWriter, r *http.Request, actor store.User, feature string) bool {
	state, err := s.loadLicenseState(r.Context())
	if err != nil {
		slog.Error("license state lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not evaluate license")
		return false
	}
	if !state.Present {
		return true
	}
	if state.Features[strings.ToLower(feature)] {
		return true
	}
	s.recordAuditOrg(r.Context(), actor.Name, "license_feature_denied", "feature:"+feature,
		"", clientIP(r))
	writeError(w, http.StatusForbidden, "license_feature_denied",
		"the active license does not include the "+feature+" feature")
	return false
}

// newTaskLicenseAllowed reports whether the current license permits creating
// new tasks. Expiry (past grace) blocks only new tasks; history is untouched.
func (s *Server) newTaskLicenseAllowed(ctx context.Context) (bool, string, error) {
	state, err := s.loadLicenseState(ctx)
	if err != nil {
		return false, "", err
	}
	if !state.Present {
		return true, "", nil
	}
	if !state.NewTasksAllowed {
		return false, "license_expired", nil
	}
	return true, "", nil
}

func (s *Server) handleLicense(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor); !ok {
		return
	}
	state, err := s.loadLicenseState(r.Context())
	if err != nil {
		slog.Error("license state lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load license")
		return
	}
	writeOK(w, licensePayload(state))
}

type activateLicenseRequest struct {
	License       json.RawMessage `json:"license"`
	SignedLicense json.RawMessage `json:"signed_license"`
}

func (s *Server) handleActivateLicense(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	var request activateLicenseRequest
	if !readJSONBody(w, r, 256*1024, &request) {
		return
	}
	raw := bytes.TrimSpace(request.License)
	if len(raw) == 0 {
		raw = bytes.TrimSpace(request.SignedLicense)
	}
	if len(raw) == 0 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_license",
			"license is required (JSON document or pasted text)")
		return
	}
	document := raw
	if raw[0] == '"' {
		var text string
		if err := json.Unmarshal(raw, &text); err != nil {
			writeError(w, http.StatusBadRequest, "invalid_license",
				"license text must be a valid JSON string")
			return
		}
		document = []byte(strings.TrimSpace(text))
	}
	if !json.Valid(document) {
		s.recordAudit(r.Context(), actor.Name, "license_activation_failed", "license:activate", clientIP(r))
		writeError(w, http.StatusBadRequest, "invalid_license",
			"license document must be valid JSON")
		return
	}
	doc, err := license.ParseDocument(document)
	if err != nil {
		s.recordAudit(r.Context(), actor.Name, "license_activation_failed", "license:activate", clientIP(r))
		writeError(w, http.StatusUnprocessableEntity, "license_invalid",
			"license document is invalid: "+err.Error())
		return
	}
	if err := s.licenseVerifier.Verify(doc); err != nil {
		s.recordAudit(r.Context(), actor.Name, "license_activation_failed", "license:activate", clientIP(r))
		if errors.Is(err, license.ErrMissingKey) {
			writeError(w, http.StatusServiceUnavailable, "license_verification_unconfigured",
				"no license verification key is configured (set RH_LICENSE_HMAC_SECRET or RH_LICENSE_ED25519_PUBLIC_KEY)")
			return
		}
		writeError(w, http.StatusUnprocessableEntity, "license_invalid",
			"license signature verification failed")
		return
	}
	normalized, err := json.Marshal(doc)
	if err != nil {
		slog.Error("encoding license document failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not activate license")
		return
	}
	if _, err := s.store.SaveLicense(r.Context(), doc.LicenseID, normalized, true,
		actor.Name, s.nowTime()); err != nil {
		slog.Error("saving license failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not activate license")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "license_activated", "license:"+doc.LicenseID, clientIP(r))
	state, err := s.loadLicenseState(r.Context())
	if err != nil {
		slog.Error("license state lookup after activation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load license")
		return
	}
	writeOK(w, licensePayload(state))
}
