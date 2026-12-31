package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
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

// licenseLimitNames maps the license limit keys to the stable error codes and
// resource labels used by enforcement.
var licenseLimitNames = []struct {
	key      string
	code     string
	resource string
}{
	{"seats", "license_seat_limit_exceeded", "user account"},
	{"agents", "license_agent_limit_exceeded", "agent"},
	{"endpoints", "license_endpoint_limit_exceeded", "agent endpoint"},
}

func licenseLimits(state *licenseState) map[string]int {
	if state == nil || !state.Present {
		return map[string]int{"seats": 0, "agents": 0, "endpoints": 0}
	}
	return map[string]int{
		"seats":     state.Doc.Limits.Seats,
		"agents":    state.Doc.Limits.Agents,
		"endpoints": state.Doc.Limits.Endpoints,
	}
}

func licenseUsageValues(usage store.LicenseUsage) map[string]int {
	return map[string]int{"seats": usage.Seats, "agents": usage.Agents, "endpoints": usage.Endpoints}
}

// enrichLicensePayload adds current usage and per-limit enforcement details to
// the license payload. Limits are only enforced while the license is valid
// (signature valid and not expired): an expired license restricts new tasks
// only, never seats/agents/endpoints. A limit of 0 means unlimited.
func (s *Server) enrichLicensePayload(ctx context.Context, state *licenseState) map[string]any {
	payload := licensePayload(state)
	usage, err := s.store.LicenseUsage(ctx)
	if err != nil {
		slog.Warn("could not compute license usage", "error", err)
		return payload
	}
	payload["usage"] = usage
	limits := licenseLimits(state)
	used := licenseUsageValues(usage)
	exceeded := make([]string, 0, len(licenseLimitNames))
	enforcementLimits := make(map[string]any, len(licenseLimitNames))
	for _, entry := range licenseLimitNames {
		limit := limits[entry.key]
		enforced := state.Present && state.Valid && limit > 0
		reached := enforced && used[entry.key] >= limit
		if reached {
			exceeded = append(exceeded, entry.key)
		}
		enforcementLimits[entry.key] = map[string]any{
			"limit":    limit,
			"used":     used[entry.key],
			"enforced": enforced,
			"exceeded": reached,
		}
	}
	payload["limits_exceeded"] = exceeded
	if enforcement, ok := payload["enforcement"].(map[string]any); ok {
		enforcement["limits"] = enforcementLimits
	}
	return payload
}

// enforceLicenseLimit checks a seat/agent/endpoint limit before a resource is
// created. It returns true when the operation may proceed. Expired or
// unlicensed deployments are not limited here (expiry only blocks new tasks).
func (s *Server) enforceLicenseLimit(w http.ResponseWriter, r *http.Request, actor store.User, key string) bool {
	state, err := s.loadLicenseState(r.Context())
	if err != nil {
		slog.Error("license state lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not evaluate license limits")
		return false
	}
	if !state.Present || !state.Valid {
		return true
	}
	limits := licenseLimits(state)
	limit := limits[key]
	if limit <= 0 {
		return true
	}
	usage, err := s.store.LicenseUsage(r.Context())
	if err != nil {
		slog.Error("license usage lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not evaluate license limits")
		return false
	}
	used := licenseUsageValues(usage)[key]
	if used < limit {
		return true
	}
	s.writeLicenseLimitDenied(w, r, actor, state, key, used)
	return false
}

// licenseSeatLimit returns the effective seat limit for atomic account
// creation: 0 when seat limits are not enforced (no license installed, an
// invalid or expired license, or a limit of 0 meaning unlimited). It is used
// together with store.CreateUserLimited so every account-creation path
// (POST /users, self-registration, OIDC/SAML/LDAP auto-provisioning) enforces
// the same limit atomically and cannot overshoot it under concurrent requests.
func (s *Server) licenseSeatLimit(ctx context.Context) (int, error) {
	state, err := s.loadLicenseState(ctx)
	if err != nil {
		return 0, err
	}
	if !state.Present || !state.Valid {
		return 0, nil
	}
	limit := licenseLimits(state)["seats"]
	if limit <= 0 {
		return 0, nil
	}
	return limit, nil
}

// writeLicenseSeatExceeded reports a seat-limit rejection that was detected
// atomically by CreateUserLimited (for example a concurrent provisioning race).
// It emits the same error code, message and audit event as enforceLicenseLimit.
func (s *Server) writeLicenseSeatExceeded(w http.ResponseWriter, r *http.Request, actor store.User) {
	state, err := s.loadLicenseState(r.Context())
	if err != nil {
		slog.Error("license state lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not evaluate license limits")
		return
	}
	used := 0
	if usage, usageErr := s.store.LicenseUsage(r.Context()); usageErr == nil {
		used = usage.Seats
	}
	s.writeLicenseLimitDenied(w, r, actor, state, "seats", used)
}

// writeLicenseLimitDenied writes the stable 403 error and audit event for a
// license limit rejection.
func (s *Server) writeLicenseLimitDenied(w http.ResponseWriter, r *http.Request, actor store.User, state *licenseState, key string, used int) {
	limit := licenseLimits(state)[key]
	code := "license_limit_exceeded"
	resource := key
	for _, entry := range licenseLimitNames {
		if entry.key == key {
			code = entry.code
			resource = entry.resource
			break
		}
	}
	actorName := ""
	if actor.Name != "" {
		actorName = actor.Name
	}
	s.recordAuditOrg(r.Context(), actorName, "license_limit_denied", "license:"+state.Doc.LicenseID,
		"", clientIP(r))
	writeError(w, http.StatusForbidden, code,
		fmt.Sprintf("the license %s limit has been reached (%d/%d); increase the license or remove unused resources",
			resource, used, limit))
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
	writeOK(w, s.enrichLicensePayload(r.Context(), state))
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
	payload := s.enrichLicensePayload(r.Context(), state)
	if exceeded, ok := payload["limits_exceeded"].([]string); ok && len(exceeded) > 0 {
		s.recordAudit(r.Context(), actor.Name, "license_limits_exceeded", "license:"+doc.LicenseID, clientIP(r))
	}
	writeOK(w, payload)
}
