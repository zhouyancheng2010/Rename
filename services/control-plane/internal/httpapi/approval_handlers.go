package httpapi

import (
	"bytes"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"regexp"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/approval"
	"renamehub.local/control-plane/internal/pathscope"
	"renamehub.local/control-plane/internal/store"
)

var approvalActionPattern = regexp.MustCompile(`^[a-z0-9][a-z0-9_.-]{0,79}$`)

func approvalView(record store.Approval, now time.Time) (status string, expired bool, consumed bool) {
	expired = !record.ExpiresAt.After(now)
	status = record.Status
	if status == approval.StatusPending && expired {
		status = approval.StatusExpired
	}
	consumed = record.UsedAt != nil
	return status, expired, consumed
}

func approvalPayload(record store.Approval, now time.Time) map[string]any {
	status, expired, consumed := approvalView(record, now)
	target := record.TargetPath
	if target == "" {
		target = record.TargetID
	}
	return map[string]any{
		"id":               record.ID,
		"action":           record.Action,
		"title":            record.Action,
		"type":             record.Action,
		"status":           status,
		"requested_by":     record.RequestedBy,
		"requester":        record.RequestedBy,
		"created_by":       record.RequestedBy,
		"requested_by_id":  record.RequestedByID,
		"target_path":      record.TargetPath,
		"target_id":        record.TargetID,
		"target":           target,
		"payload":          rawJSON(record.Payload),
		"organization_id":  record.OrganizationID,
		"reason":           record.Reason,
		"plan_hash":        record.PlanHash,
		"expires_at":       formatTime(record.ExpiresAt),
		"decided_by":       record.DecidedBy,
		"decided_by_id":    record.DecidedByID,
		"decided_at":       optionalTime(record.DecidedAt),
		"decision_comment": record.DecisionComment,
		"used_at":          optionalTime(record.UsedAt),
		"used_by_task_id":  record.UsedByTaskID,
		"created_at":       formatTime(record.CreatedAt),
		"expired":          expired,
		"consumed":         consumed,
	}
}

func (s *Server) handleApprovals(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	if r.Method == http.MethodPost {
		s.createApproval(w, r, actor)
		return
	}
	status := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("status")))
	switch status {
	case "", "all", "pending", "approved", "rejected", "expired":
	default:
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"status must be one of: pending, approved, rejected, expired, all")
		return
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	if orgFilter != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgFilter); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list approvals")
			return
		}
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list approvals")
		return
	}
	if orgFilter != "" && !s.requireOrgVisible(w, r, actor, orgIDs, orgFilter) {
		return
	}
	filter := store.ApprovalFilter{
		Status:         status,
		OrganizationID: orgFilter,
		All:            actor.Role == RoleAdmin,
		VisibleOrgIDs:  orgIDs,
		RequestedByID:  actor.ID,
		Limit:          queryLimit(r, 100, 500),
		Now:            s.nowTime(),
	}
	approvals, err := s.store.ListApprovals(r.Context(), filter)
	if err != nil {
		slog.Error("listing approvals failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list approvals")
		return
	}
	now := s.nowTime()
	payload := make([]map[string]any, 0, len(approvals))
	for _, record := range approvals {
		payload = append(payload, approvalPayload(record, now))
	}
	writeOK(w, map[string]any{"approvals": payload})
}

// handleApprovalItem implements GET /approvals/{id}. Visibility mirrors the
// list endpoint: administrators see every approval; operators see global
// approvals, approvals of organizations they belong to and their own
// requests; auditors see global and organization approvals. Anything else is
// reported as 404 to avoid leaking existence across tenants.
func (s *Server) handleApprovalItem(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	approvalID := pathID(r, "id")
	if approvalID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "approval id is required")
		return
	}
	record, err := s.store.FindApproval(r.Context(), approvalID)
	if err != nil {
		if errors.Is(err, store.ErrApprovalNotFound) {
			writeError(w, http.StatusNotFound, "approval_not_found", "approval not found")
			return
		}
		slog.Error("approval lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load approval")
		return
	}
	if actor.Role != RoleAdmin {
		visible := record.OrganizationID == ""
		if !visible && record.OrganizationID != "" {
			orgIDs, orgErr := s.userOrgIDs(r.Context(), actor)
			if orgErr != nil {
				slog.Error("listing user organizations failed", "error", orgErr)
				writeError(w, http.StatusInternalServerError, "internal_error", "could not load approval")
				return
			}
			visible = containsString(orgIDs, record.OrganizationID)
		}
		if !visible && actor.Role == RoleOperator {
			visible = (record.RequestedByID != "" && record.RequestedByID == actor.ID) ||
				(record.RequestedByID == "" && record.RequestedBy == actor.Name)
		}
		if !visible {
			writeError(w, http.StatusNotFound, "not_found", "approval not found")
			return
		}
	}
	writeOK(w, map[string]any{"approval": approvalPayload(record, s.nowTime())})
}

type createApprovalRequest struct {
	Action          string          `json:"action"`
	Title           string          `json:"title"`
	Type            string          `json:"type"`
	Target          string          `json:"target"`
	TargetPath      string          `json:"target_path"`
	TargetID        string          `json:"target_id"`
	Payload         json.RawMessage `json:"payload"`
	OrganizationID  string          `json:"organization_id"`
	Reason          string          `json:"reason"`
	ExpiresInHours  *int            `json:"expires_in_hours"`
	ExpiresAt       string          `json:"expires_at"`
}

func (s *Server) createApproval(w http.ResponseWriter, r *http.Request, actor store.User) {
	if actor.Role != RoleAdmin && actor.Role != RoleOperator {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden", "insufficient permissions for this action")
		return
	}
	var request createApprovalRequest
	if !readJSONBody(w, r, 256*1024, &request) {
		return
	}
	action := strings.ToLower(strings.TrimSpace(request.Action))
	if action == "" {
		action = strings.ToLower(strings.TrimSpace(request.Type))
	}
	if action == "" {
		action = strings.ToLower(strings.TrimSpace(request.Title))
	}
	if action == "" || !approvalActionPattern.MatchString(action) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
			"action is required and must be 1-80 characters of lowercase letters, digits, dot, underscore or hyphen")
		return
	}
	targetPath := strings.TrimSpace(request.TargetPath)
	targetID := strings.TrimSpace(request.TargetID)
	target := strings.TrimSpace(request.Target)
	if targetPath == "" && target != "" && targetID == "" {
		if _, err := pathscope.Normalize(target); err == nil {
			targetPath = target
		} else {
			targetID = target
		}
	}
	if targetPath != "" {
		if _, err := pathscope.Normalize(targetPath); err != nil {
			writePathError(w, err)
			return
		}
	}
	payload := bytes.TrimSpace(request.Payload)
	if len(payload) > 0 && !bytes.Equal(payload, []byte("null")) {
		var decoded map[string]any
		if err := json.Unmarshal(payload, &decoded); err != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
				"payload must be a JSON object")
			return
		}
	} else {
		payload = nil
	}
	reason := strings.TrimSpace(request.Reason)
	if len([]rune(reason)) > 500 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
			"reason must be at most 500 characters")
		return
	}
	orgID := strings.TrimSpace(request.OrganizationID)
	if orgID != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create approval")
			return
		}
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create approval")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, orgID) {
			return
		}
	}
	// A requester may only ask approval for paths inside their own scope.
	if targetPath != "" {
		scopes, err := s.store.GetUserPathScopes(r.Context(), actor.ID)
		if err != nil {
			slog.Error("loading user path scopes failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create approval")
			return
		}
		if len(scopes) > 0 {
			check, checkErr := pathscope.Check(targetPath, scopes)
			if checkErr != nil {
				writePathError(w, checkErr)
				return
			}
			if !check.Allowed {
				s.recordAuditOrg(r.Context(), actor.Name, "path_scope_denied",
					"approval:create", orgID, clientIP(r))
				writeError(w, http.StatusForbidden, "path_scope_denied",
					"target path is outside your path scope")
				return
			}
		}
	}
	now := s.nowTime()
	expiresAt := now.Add(24 * time.Hour)
	if strings.TrimSpace(request.ExpiresAt) != "" {
		parsed, err := time.Parse(time.RFC3339, strings.TrimSpace(request.ExpiresAt))
		if err != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
				"expires_at must be RFC3339")
			return
		}
		if !parsed.After(now) || parsed.After(now.Add(30*24*time.Hour)) {
			writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
				"expires_at must be in the future and at most 30 days away")
			return
		}
		expiresAt = parsed.UTC()
	} else if request.ExpiresInHours != nil {
		hours := *request.ExpiresInHours
		if hours < 1 || hours > 720 {
			writeError(w, http.StatusUnprocessableEntity, "invalid_approval",
				"expires_in_hours must be between 1 and 720")
			return
		}
		expiresAt = now.Add(time.Duration(hours) * time.Hour)
	}
	planHash := approval.ComputePlanHash(action, targetPath, payload)

	// Reject duplicate pending requests for the same plan by the same user.
	pending, err := s.store.ListApprovals(r.Context(), store.ApprovalFilter{
		Status: "pending",
		All:    true,
		Limit:  500,
		Now:    now,
	})
	if err != nil {
		slog.Error("listing pending approvals failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create approval")
		return
	}
	for _, existing := range pending {
		if existing.RequestedByID == actor.ID && existing.Action == action &&
			existing.PlanHash == planHash && existing.OrganizationID == orgID {
			writeError(w, http.StatusConflict, "approval_duplicate",
				"a pending approval for the same plan already exists: "+existing.ID)
			return
		}
	}
	record, err := s.store.CreateApproval(r.Context(), store.ApprovalInput{
		Action:         action,
		TargetID:       targetID,
		TargetPath:     targetPath,
		Payload:        payload,
		OrganizationID: orgID,
		Reason:         reason,
		PlanHash:       planHash,
		RequestedBy:    actor.Name,
		RequestedByID:  actor.ID,
		ExpiresAt:      expiresAt,
		Now:            now,
	})
	if err != nil {
		slog.Error("approval creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create approval")
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "approval_requested", "approval:"+record.ID,
		orgID, clientIP(r))
	writeOK(w, map[string]any{"approval": approvalPayload(record, now)})
}

type decideApprovalRequest struct {
	Decision string `json:"decision"`
	Comment  string `json:"comment"`
}

func (s *Server) handleDecideApproval(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	approvalID := pathID(r, "id")
	if approvalID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "approval id is required")
		return
	}
	record, err := s.store.FindApproval(r.Context(), approvalID)
	if err != nil {
		if errors.Is(err, store.ErrApprovalNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "approval not found")
			return
		}
		slog.Error("approval lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not decide approval")
		return
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not decide approval")
		return
	}
	if !canAccessOrg(actor, orgIDs, record.OrganizationID) &&
		!(record.RequestedByID != "" && record.RequestedByID == actor.ID) {
		writeError(w, http.StatusNotFound, "not_found", "approval not found")
		return
	}
	now := s.nowTime()
	if record.Status != approval.StatusPending {
		writeError(w, http.StatusConflict, "approval_already_decided",
			"approval has already been decided")
		return
	}
	if !record.ExpiresAt.After(now) {
		writeError(w, http.StatusConflict, "approval_expired",
			"approval has expired; request a new approval")
		return
	}
	selfApproval := (record.RequestedByID != "" && record.RequestedByID == actor.ID) ||
		(record.RequestedByID == "" && record.RequestedBy == actor.Name)
	if selfApproval {
		s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
			r.Method+" "+r.URL.Path, record.OrganizationID, clientIP(r))
		writeError(w, http.StatusForbidden, "self_approval_forbidden",
			"the requester cannot approve their own request")
		return
	}
	var request decideApprovalRequest
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	decision := strings.ToLower(strings.TrimSpace(request.Decision))
	switch decision {
	case "approved", "approve":
		decision = approval.StatusApproved
	case "rejected", "reject":
		decision = approval.StatusRejected
	default:
		writeError(w, http.StatusUnprocessableEntity, "invalid_decision",
			"decision must be approved or rejected")
		return
	}
	comment := strings.TrimSpace(request.Comment)
	if len([]rune(comment)) > 500 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"comment must be at most 500 characters")
		return
	}
	updated, err := s.store.DecideApproval(r.Context(), record.ID, decision,
		actor.Name, actor.ID, comment, now)
	if err != nil {
		switch {
		case errors.Is(err, store.ErrApprovalNotFound):
			writeError(w, http.StatusNotFound, "not_found", "approval not found")
		case errors.Is(err, store.ErrApprovalAlreadyDecided):
			writeError(w, http.StatusConflict, "approval_already_decided",
				"approval has already been decided")
		default:
			slog.Error("deciding approval failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not decide approval")
		}
		return
	}
	event := "approval_approved"
	if decision == approval.StatusRejected {
		event = "approval_rejected"
	}
	s.recordAuditOrg(r.Context(), actor.Name, event, "approval:"+updated.ID,
		updated.OrganizationID, clientIP(r))
	writeOK(w, map[string]any{"approval": approvalPayload(updated, now)})
}
