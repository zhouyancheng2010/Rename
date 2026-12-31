package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/approval"
	"renamehub.local/control-plane/internal/pathscope"
	"renamehub.local/control-plane/internal/store"
)

func writePathError(w http.ResponseWriter, err error) {
	if errors.Is(err, pathscope.ErrTraversal) {
		writeError(w, http.StatusUnprocessableEntity, "path_traversal",
			"path must not contain '..' segments")
		return
	}
	writeError(w, http.StatusUnprocessableEntity, "invalid_path",
		"path must be an absolute path without traversal segments")
}

// collectTaskTargetPaths extracts every filesystem path a task would touch:
// the explicit target_path plus well-known payload fields (target_path, path,
// paths). Scope checks are applied to all of them.
func collectTaskTargetPaths(targetPath string, payload []byte) ([]string, error) {
	paths := make([]string, 0, 4)
	if trimmed := strings.TrimSpace(targetPath); trimmed != "" {
		paths = append(paths, trimmed)
	}
	trimmedPayload := bytes.TrimSpace(payload)
	if len(trimmedPayload) == 0 || bytes.Equal(trimmedPayload, []byte("null")) {
		return paths, nil
	}
	var decoded map[string]any
	if err := json.Unmarshal(trimmedPayload, &decoded); err != nil {
		return nil, pathscope.ErrInvalid
	}
	appendValue := func(value any) error {
		switch typed := value.(type) {
		case nil:
			return nil
		case string:
			if trimmed := strings.TrimSpace(typed); trimmed != "" {
				paths = append(paths, trimmed)
			}
			return nil
		default:
			return pathscope.ErrInvalid
		}
	}
	for _, key := range []string{"target_path", "path"} {
		if value, exists := decoded[key]; exists {
			if err := appendValue(value); err != nil {
				return nil, err
			}
		}
	}
	if value, exists := decoded["paths"]; exists && value != nil {
		list, ok := value.([]any)
		if !ok {
			return nil, pathscope.ErrInvalid
		}
		for _, item := range list {
			if err := appendValue(item); err != nil {
				return nil, err
			}
		}
	}
	return paths, nil
}

// agentScope is the effective path scope of an agent: explicit agent scopes
// (or the owner's user scopes when the agent has none) plus the roots the agent
// declared at registration.
type agentScope struct {
	allowed    []string
	registered []string
}

func (s *Server) resolveAgentScope(ctx context.Context, agent store.Agent) (agentScope, error) {
	scope := agentScope{
		allowed:    agent.PathScopes,
		registered: agent.RegisteredRoots,
	}
	if len(scope.allowed) == 0 && agent.OwnerUserID != "" {
		ownerScopes, err := s.store.GetUserPathScopes(ctx, agent.OwnerUserID)
		if err != nil {
			return scope, err
		}
		scope.allowed = ownerScopes
	}
	return scope, nil
}

// checkPathsForAgent validates paths against an agent scope. It returns the
// stable error code and HTTP status for the first violation, or "" when all
// paths are allowed.
func checkPathsForAgent(paths []string, scope agentScope) (code string, status int, message string, internalErr error) {
	for _, path := range paths {
		if _, err := pathscope.Normalize(path); err != nil {
			if errors.Is(err, pathscope.ErrTraversal) {
				return "path_traversal", http.StatusUnprocessableEntity, "path must not contain '..' segments", nil
			}
			return "invalid_path", http.StatusUnprocessableEntity, "path must be an absolute path", nil
		}
	}
	if len(scope.allowed) > 0 {
		denied, err := pathscope.CheckAll(paths, scope.allowed)
		if err != nil {
			return "invalid_path", http.StatusUnprocessableEntity, "path is invalid", nil
		}
		if denied != nil {
			return "path_scope_denied", http.StatusForbidden,
				"path is outside the allowed path scope: " + denied.Path, nil
		}
	}
	if len(scope.registered) > 0 {
		denied, err := pathscope.CheckAll(paths, scope.registered)
		if err != nil {
			return "invalid_path", http.StatusUnprocessableEntity, "path is invalid", nil
		}
		if denied != nil {
			return "agent_root_mismatch", http.StatusUnprocessableEntity,
				"path is outside the roots registered by this agent: " + denied.Path, nil
		}
	}
	return "", 0, "", nil
}

// enforceTaskPaths validates task paths against the requester's user scope and
// (when assigned) the target agent's scope. It writes the error response and
// returns false on violation.
func (s *Server) enforceTaskPaths(w http.ResponseWriter, r *http.Request, actor store.User, agent *store.Agent, targetPath string, payload []byte, orgID string) bool {
	paths, err := collectTaskTargetPaths(targetPath, payload)
	if err != nil {
		writePathError(w, err)
		return false
	}
	if len(paths) == 0 {
		return true
	}
	for _, path := range paths {
		if _, err := pathscope.Normalize(path); err != nil {
			writePathError(w, err)
			return false
		}
	}
	scopes, err := s.store.GetUserPathScopes(r.Context(), actor.ID)
	if err != nil {
		slog.Error("loading user path scopes failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify path scope")
		return false
	}
	if len(scopes) > 0 {
		denied, checkErr := pathscope.CheckAll(paths, scopes)
		if checkErr != nil {
			writePathError(w, checkErr)
			return false
		}
		if denied != nil {
			s.recordAuditOrg(r.Context(), actor.Name, "path_scope_denied", "task:create", orgID, clientIP(r))
			writeError(w, http.StatusForbidden, "path_scope_denied",
				"path is outside your path scope: "+denied.Path)
			return false
		}
	}
	if agent != nil {
		scope, err := s.resolveAgentScope(r.Context(), *agent)
		if err != nil {
			slog.Error("loading agent path scope failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify path scope")
			return false
		}
		code, status, message, _ := checkPathsForAgent(paths, scope)
		if code != "" {
			s.recordAuditOrg(r.Context(), actor.Name, "path_scope_denied", "task:create", orgID, clientIP(r))
			writeError(w, status, code, message)
			return false
		}
	}
	return true
}

func taskPayload(task store.Task, agentName string) map[string]any {
	attempts := task.RetryCount + 1
	return map[string]any{
		"id":              task.ID,
		"title":           task.Title,
		"name":            task.Title,
		"type":            task.Type,
		"payload":         rawJSON(task.Payload),
		"priority":        task.Priority,
		"status":          task.Status,
		"agent_id":        task.AgentID,
		"agent_name":      agentName,
		"organization_id": task.OrganizationID,
		"target_path":     task.TargetPath,
		"rule_id":         task.RuleID,
		"rule_version":    task.RuleVersion,
		"rule_snapshot":   rawJSON(task.RuleSnapshot),
		"requested_by":    task.RequestedBy,
		"requested_by_id": task.RequestedByID,
		"approval_id":     task.ApprovalID,
		"retry_count":     task.RetryCount,
		"attempts":        attempts,
		"max_retries":     task.MaxRetries,
		"error":           task.Error,
		"result":          rawJSON(task.Result),
		"output":          task.Output,
		"idempotency_key": task.IdempotencyKey,
		"created_at":      formatTime(task.CreatedAt),
		"updated_at":      formatTime(task.UpdatedAt),
		"claimed_at":      optionalTime(task.ClaimedAt),
		"started_at":      optionalTime(task.StartedAt),
		"completed_at":    optionalTime(task.CompletedAt),
		"cancelled_at":    optionalTime(task.CancelledAt),
		"cancelled_by":    task.CancelledBy,
	}
}

// agentNameMap returns agent id -> name for display in task payloads.
func (s *Server) agentNameMap(r *http.Request) map[string]string {
	agents, err := s.store.ListAgents(r.Context())
	if err != nil {
		slog.Warn("could not list agents for task display", "error", err)
		return map[string]string{}
	}
	names := make(map[string]string, len(agents))
	for _, agent := range agents {
		names[agent.ID] = agent.Name
	}
	return names
}

func validTaskStatus(status string) bool {
	switch status {
	case "", "queued", "claimed", "running", "completed", "failed", "cancelled":
		return true
	}
	return false
}

func (s *Server) handleTasks(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	if r.Method == http.MethodPost {
		s.createTask(w, r, actor)
		return
	}
	status := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("status")))
	if !validTaskStatus(status) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"status must be one of: queued, claimed, running, completed, failed, cancelled")
		return
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list tasks")
		return
	}
	if orgFilter != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgFilter); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not list tasks")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, orgFilter) {
			return
		}
	}
	filter := store.TaskFilter{
		Status:         status,
		AgentID:        strings.TrimSpace(r.URL.Query().Get("agent_id")),
		OrganizationID: orgFilter,
		All:            actor.Role == RoleAdmin,
		VisibleOrgIDs:  orgIDs,
		RequestedByID:  actor.ID,
		Limit:          queryLimit(r, 200, 1000),
	}
	if rawPriority := strings.TrimSpace(r.URL.Query().Get("priority")); rawPriority != "" {
		var priority int
		if err := json.Unmarshal([]byte(rawPriority), &priority); err != nil || priority < 0 || priority > 100 {
			writeError(w, http.StatusUnprocessableEntity, "invalid_priority",
				"priority must be an integer between 0 and 100")
			return
		}
		filter.Priority = &priority
	}
	tasks, err := s.store.ListTasks(r.Context(), filter)
	if err != nil {
		slog.Error("listing tasks failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list tasks")
		return
	}
	names := s.agentNameMap(r)
	payload := make([]map[string]any, 0, len(tasks))
	for _, task := range tasks {
		payload = append(payload, taskPayload(task, names[task.AgentID]))
	}
	writeOK(w, map[string]any{"tasks": payload})
}

type createTaskRequest struct {
	Title            string          `json:"title"`
	Name             string          `json:"name"`
	Type             string          `json:"type"`
	Payload          json.RawMessage `json:"payload"`
	Priority         *int            `json:"priority"`
	AgentID          string          `json:"agent_id"`
	OrganizationID   string          `json:"organization_id"`
	TargetPath       string          `json:"target_path"`
	RuleID           string          `json:"rule_id"`
	RuleVersion      *int            `json:"rule_version"`
	MaxRetries       *int            `json:"max_retries"`
	IdempotencyKey   string          `json:"idempotency_key"`
	ApprovalID       string          `json:"approval_id"`
	RiskLevel        string          `json:"risk_level"`
	RequiresApproval bool            `json:"requires_approval"`
}

func (s *Server) createTask(w http.ResponseWriter, r *http.Request, actor store.User) {
	if actor.Role != RoleAdmin && actor.Role != RoleOperator {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden", "insufficient permissions for this action")
		return
	}
	var request createTaskRequest
	if !readJSONBody(w, r, 512*1024, &request) {
		return
	}
	title := strings.TrimSpace(request.Title)
	if title == "" {
		title = strings.TrimSpace(request.Name)
	}
	if title == "" || len([]rune(title)) > 200 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_task",
			"title is required and must be at most 200 characters")
		return
	}
	taskType := strings.ToLower(strings.TrimSpace(request.Type))
	if taskType == "" {
		taskType = "general"
	}
	if len(taskType) > 40 || !approvalActionPattern.MatchString(taskType) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_task",
			"type must be 1-40 characters of lowercase letters, digits, dot, underscore or hyphen")
		return
	}
	payload := bytes.TrimSpace(request.Payload)
	if len(payload) == 0 || bytes.Equal(payload, []byte("null")) {
		payload = []byte("{}")
	}
	var payloadObject map[string]any
	if err := json.Unmarshal(payload, &payloadObject); err != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_task", "payload must be a JSON object")
		return
	}
	priority := 50
	if request.Priority != nil {
		priority = *request.Priority
	}
	if priority < 0 || priority > 100 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_priority",
			"priority must be an integer between 0 and 100")
		return
	}
	maxRetries := 3
	if request.MaxRetries != nil {
		maxRetries = *request.MaxRetries
	}
	if maxRetries < 0 || maxRetries > 10 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_task",
			"max_retries must be between 0 and 10")
		return
	}
	targetPath := strings.TrimSpace(request.TargetPath)
	if targetPath != "" {
		if _, err := pathscope.Normalize(targetPath); err != nil {
			writePathError(w, err)
			return
		}
	}
	orgID := strings.TrimSpace(request.OrganizationID)
	if orgID != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
			return
		}
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, orgID) {
			return
		}
	}
	// Optional rule reference: snapshot the selected version so the task stays
	// reproducible even after the rule is edited or deleted.
	ruleID := strings.TrimSpace(request.RuleID)
	ruleVersion := 0
	var ruleSnapshot []byte
	if ruleID != "" {
		rule, err := s.store.FindCatalogItem(r.Context(), store.CatalogKindRule, ruleID)
		if err != nil {
			if errors.Is(err, store.ErrCatalogNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "rule not found")
				return
			}
			slog.Error("rule lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
			return
		}
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, rule.OrganizationID) {
			return
		}
		if !rule.Enabled {
			writeError(w, http.StatusUnprocessableEntity, "rule_disabled",
				"the rule is disabled and cannot be used for new tasks")
			return
		}
		if orgID == "" && rule.OrganizationID != "" {
			orgID = rule.OrganizationID
		}
		if rule.OrganizationID != "" && orgID != rule.OrganizationID {
			writeError(w, http.StatusUnprocessableEntity, "invalid_task",
				"rule belongs to a different organization than the task")
			return
		}
		ruleVersion = rule.Version
		ruleSnapshot = rule.Content
		if request.RuleVersion != nil && *request.RuleVersion > 0 && *request.RuleVersion != rule.Version {
			versions, err := s.store.ListCatalogVersions(r.Context(), store.CatalogKindRule, rule.ID)
			if err != nil {
				slog.Error("listing rule versions failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
				return
			}
			found := false
			for _, version := range versions {
				if version.Version == *request.RuleVersion {
					ruleVersion = version.Version
					ruleSnapshot = version.Content
					found = true
					break
				}
			}
			if !found {
				writeError(w, http.StatusUnprocessableEntity, "invalid_rule_version",
					"the requested rule version does not exist")
				return
			}
		}
	}
	// Target agent (optional) and path scope enforcement.
	agentID := strings.TrimSpace(request.AgentID)
	var agent *store.Agent
	if agentID != "" {
		found, err := s.store.FindAgentByID(r.Context(), agentID)
		if err != nil {
			if errors.Is(err, store.ErrAgentNotFound) {
				writeError(w, http.StatusUnprocessableEntity, "agent_not_found", "agent not found")
				return
			}
			slog.Error("agent lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
			return
		}
		if found.Status != store.AgentStatusActive || found.RevokedAt != nil {
			writeError(w, http.StatusUnprocessableEntity, "agent_inactive",
				"agent is not active and cannot receive tasks")
			return
		}
		agent = &found
	}
	if !s.enforceTaskPaths(w, r, actor, agent, targetPath, payload, orgID) {
		return
	}
	// License expiry blocks new tasks only; history and in-flight work remain.
	allowed, reason, err := s.newTaskLicenseAllowed(r.Context())
	if err != nil {
		slog.Error("license evaluation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
		return
	}
	if !allowed {
		s.recordAuditOrg(r.Context(), actor.Name, "task_denied", "task:create", orgID, clientIP(r))
		writeError(w, http.StatusForbidden, "license_expired",
			"the license has expired; new tasks are blocked (reason: "+reason+")")
		return
	}
	// Four-eyes approval for high-risk plans.
	highRisk := approval.IsHighRisk(request.RiskLevel, request.RequiresApproval, payload)
	approvalID := strings.TrimSpace(request.ApprovalID)
	if highRisk && approvalID == "" {
		s.recordAuditOrg(r.Context(), actor.Name, "task_denied", "task:create", orgID, clientIP(r))
		writeError(w, http.StatusForbidden, "approval_required",
			"high-risk tasks require an approved approval_id")
		return
	}
	planHash := approval.ComputePlanHash(approval.ActionHighRiskTask, targetPath, payload)
	task, idempotent, err := s.store.CreateTask(r.Context(), store.TaskInput{
		Title:          title,
		Type:           taskType,
		Payload:        payload,
		Priority:       priority,
		AgentID:        agentID,
		OrganizationID: orgID,
		TargetPath:     targetPath,
		RuleID:         ruleID,
		RuleVersion:    ruleVersion,
		RuleSnapshot:   ruleSnapshot,
		RequestedBy:    actor.Name,
		RequestedByID:  actor.ID,
		ApprovalID:     approvalID,
		ApprovalAction: approval.ActionHighRiskTask,
		PlanHash:       planHash,
		MaxRetries:     maxRetries,
		IdempotencyKey: strings.TrimSpace(request.IdempotencyKey),
		Now:            s.nowTime(),
	})
	if err != nil {
		switch {
		case errors.Is(err, store.ErrApprovalNotFound):
			writeError(w, http.StatusNotFound, "approval_not_found", "approval not found")
		case errors.Is(err, store.ErrApprovalNotApproved):
			writeError(w, http.StatusConflict, "approval_not_approved", "approval has not been approved")
		case errors.Is(err, store.ErrApprovalAlreadyUsed):
			writeError(w, http.StatusConflict, "approval_already_used",
				"approval has already been used by another task")
		case errors.Is(err, store.ErrApprovalExpired):
			writeError(w, http.StatusConflict, "approval_expired", "approval has expired")
		case errors.Is(err, store.ErrApprovalActionMismatch):
			writeError(w, http.StatusConflict, "approval_action_mismatch",
				"approval action does not match this task")
		case errors.Is(err, store.ErrApprovalNotOwned):
			writeError(w, http.StatusForbidden, "approval_not_owned",
				"approval belongs to another requester")
		case errors.Is(err, store.ErrApprovalPlanMismatch):
			writeError(w, http.StatusConflict, "approval_plan_mismatch",
				"the task plan differs from the approved plan; request a new approval")
		default:
			slog.Error("task creation failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not create task")
		}
		return
	}
	if idempotent {
		names := s.agentNameMap(r)
		writeOK(w, map[string]any{
			"task":       taskPayload(task, names[task.AgentID]),
			"idempotent": true,
		})
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "task_created", "task:"+task.ID, task.OrganizationID, clientIP(r))
	if approvalID != "" {
		s.recordAuditOrg(r.Context(), actor.Name, "approval_used", "approval:"+approvalID, task.OrganizationID, clientIP(r))
	}
	names := s.agentNameMap(r)
	writeOK(w, map[string]any{
		"task":       taskPayload(task, names[task.AgentID]),
		"idempotent": false,
	})
}

// loadVisibleTask finds a task and enforces org/requester visibility. It writes
// a 404 for tasks the caller may not see, so cross-tenant existence is never
// disclosed.
func (s *Server) loadVisibleTask(w http.ResponseWriter, r *http.Request, actor store.User) (store.Task, bool) {
	taskID := pathID(r, "id")
	if taskID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "task id is required")
		return store.Task{}, false
	}
	task, err := s.store.FindTask(r.Context(), taskID)
	if err != nil {
		if errors.Is(err, store.ErrTaskNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "task not found")
			return store.Task{}, false
		}
		slog.Error("task lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load task")
		return store.Task{}, false
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load task")
		return store.Task{}, false
	}
	visible := canAccessOrg(actor, orgIDs, task.OrganizationID) ||
		(task.RequestedByID != "" && task.RequestedByID == actor.ID) ||
		(task.RequestedByID == "" && task.RequestedBy == actor.Name)
	if !visible {
		writeError(w, http.StatusNotFound, "not_found", "task not found")
		return store.Task{}, false
	}
	return task, true
}

func (s *Server) handleTaskItem(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	task, ok := s.loadVisibleTask(w, r, actor)
	if !ok {
		return
	}
	names := s.agentNameMap(r)
	writeOK(w, map[string]any{"task": taskPayload(task, names[task.AgentID])})
}

func (s *Server) handleTaskRetry(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	task, ok := s.loadVisibleTask(w, r, actor)
	if !ok {
		return
	}
	updated, err := s.store.RetryTask(r.Context(), task.ID, s.nowTime())
	if err != nil {
		switch {
		case errors.Is(err, store.ErrTaskNotFound):
			writeError(w, http.StatusNotFound, "not_found", "task not found")
		case errors.Is(err, store.ErrTaskNotRetryable):
			writeError(w, http.StatusConflict, "task_not_retryable",
				"only failed tasks can be retried")
		case errors.Is(err, store.ErrMaxRetriesExceeded):
			writeError(w, http.StatusConflict, "max_retries_exceeded",
				"task has reached its maximum retry count")
		default:
			slog.Error("task retry failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not retry task")
		}
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "task_retried", "task:"+updated.ID, updated.OrganizationID, clientIP(r))
	names := s.agentNameMap(r)
	writeOK(w, map[string]any{"task": taskPayload(updated, names[updated.AgentID])})
}

func (s *Server) handleTaskCancel(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	task, ok := s.loadVisibleTask(w, r, actor)
	if !ok {
		return
	}
	updated, changed, err := s.store.CancelTask(r.Context(), task.ID, actor.Name, s.nowTime())
	if err != nil {
		switch {
		case errors.Is(err, store.ErrTaskNotFound):
			writeError(w, http.StatusNotFound, "not_found", "task not found")
		case errors.Is(err, store.ErrTaskNotCancellable):
			writeError(w, http.StatusConflict, "task_not_cancellable",
				"completed or failed tasks cannot be cancelled")
		default:
			slog.Error("task cancel failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not cancel task")
		}
		return
	}
	if changed {
		s.recordAuditOrg(r.Context(), actor.Name, "task_cancelled", "task:"+updated.ID, updated.OrganizationID, clientIP(r))
	}
	names := s.agentNameMap(r)
	writeOK(w, map[string]any{
		"task":             taskPayload(updated, names[updated.AgentID]),
		"cancelled":        true,
		"already_cancelled": !changed,
	})
}

// handleAgentTasksClaim lets an active agent claim queued tasks inside its
// path scope. Tasks outside the agent's scope are skipped, never claimed.
func (s *Server) handleAgentTasksClaim(w http.ResponseWriter, r *http.Request) {
	agent, ok := s.authenticateAgent(w, r)
	if !ok {
		return
	}
	var request struct {
		Limit      *int   `json:"limit"`
		Reconnect  bool   `json:"reconnect"`
		Resume     bool   `json:"resume"`
		Timestamp  string `json:"timestamp"`
		ClientTime string `json:"client_time"`
		AgentTime  string `json:"agent_time"`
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
	reconnect := request.Reconnect || request.Resume
	limit := 1
	if request.Limit != nil {
		limit = *request.Limit
	}
	if limit < 1 || limit > 10 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request", "limit must be between 1 and 10")
		return
	}
	scope, err := s.resolveAgentScope(r.Context(), agent)
	if err != nil {
		slog.Error("loading agent path scope failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not resolve agent scope")
		return
	}
	candidates, err := s.store.ListQueuedTasksForAgent(r.Context(), agent.ID, 100)
	if err != nil {
		slog.Error("listing queued tasks failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not claim tasks")
		return
	}
	now := s.nowTime()
	claimed := make([]map[string]any, 0, limit)
	claimedIDs := map[string]bool{}
	skipped := 0
	for _, candidate := range candidates {
		if len(claimed) >= limit {
			break
		}
		paths, pathErr := collectTaskTargetPaths(candidate.TargetPath, candidate.Payload)
		if pathErr != nil {
			skipped++
			continue
		}
		code, _, _, _ := checkPathsForAgent(paths, scope)
		if code != "" {
			skipped++
			continue
		}
		task, ok, claimErr := s.store.ClaimTask(r.Context(), candidate.ID, agent.ID, now)
		if claimErr != nil {
			slog.Error("claiming task failed", "error", claimErr, "task_id", candidate.ID)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not claim tasks")
			return
		}
		if !ok {
			continue
		}
		s.recordAuditOrg(r.Context(), "agent:"+agent.Name, "task_claimed", "task:"+task.ID,
			task.OrganizationID, clientIP(r))
		claimed = append(claimed, taskPayload(task, agent.Name))
		claimedIDs[task.ID] = true
	}
	// Reconnect support: an agent that lost connectivity can ask for the tasks
	// it already claimed (claimed/running) in addition to new queued work, so
	// in-flight jobs are resumed instead of being abandoned.
	resumed := 0
	if reconnect && len(claimed) < limit {
		resumable, resumeErr := s.store.ListResumableTasksForAgent(r.Context(), agent.ID, 100)
		if resumeErr != nil {
			slog.Error("listing resumable tasks failed", "error", resumeErr)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not list resumable tasks")
			return
		}
		for _, task := range resumable {
			if len(claimed) >= limit {
				break
			}
			if claimedIDs[task.ID] {
				continue
			}
			claimed = append(claimed, taskPayload(task, agent.Name))
			claimedIDs[task.ID] = true
			resumed++
		}
	}
	if len(claimed) > 0 {
		if err := s.store.TouchAgentLastSeen(r.Context(), agent.ID, now); err != nil {
			slog.Warn("could not touch agent last seen after claim", "error", err)
		}
	}
	writeOK(w, map[string]any{
		"tasks": claimed,
		"count": len(claimed),
		"skipped_scope": skipped,
		"reconnect": reconnect,
		"resumed": resumed,
		"server_time": now.Format(time.RFC3339),
		"clock_skew_tolerance_seconds": int64(s.agentClockSkew.Seconds()),
		"scope": map[string]any{
			"agent_id":         agent.ID,
			"allowed_roots":    scope.allowed,
			"registered_roots": scope.registered,
			"checked":          true,
		},
	})
}

// handleAgentTaskResult lets an agent report completion or failure for a task
// it claimed.
func (s *Server) handleAgentTaskResult(w http.ResponseWriter, r *http.Request) {
	agent, ok := s.authenticateAgent(w, r)
	if !ok {
		return
	}
	taskID := pathID(r, "id")
	if taskID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "task id is required")
		return
	}
	var request struct {
		Status     string          `json:"status"`
		Output     string          `json:"output"`
		Result     json.RawMessage `json:"result"`
		Error      string          `json:"error"`
		Timestamp  string          `json:"timestamp"`
		ClientTime string          `json:"client_time"`
		AgentTime  string          `json:"agent_time"`
	}
	if !readJSONBody(w, r, 1024*1024, &request) {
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
	status := strings.ToLower(strings.TrimSpace(request.Status))
	if status != store.TaskStatusCompleted && status != store.TaskStatusFailed {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"status must be completed or failed")
		return
	}
	if len(request.Output) > 512*1024 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"output must be at most 512 KB")
		return
	}
	var result []byte
	if trimmed := bytes.TrimSpace(request.Result); len(trimmed) > 0 && !bytes.Equal(trimmed, []byte("null")) {
		var decoded any
		if err := json.Unmarshal(trimmed, &decoded); err != nil {
			writeError(w, http.StatusUnprocessableEntity, "invalid_request", "result must be valid JSON")
			return
		}
		result = trimmed
	}
	errMsg := strings.TrimSpace(request.Error)
	if status == store.TaskStatusFailed && errMsg == "" {
		errMsg = "agent reported failure"
	}
	if len([]rune(errMsg)) > 2000 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"error must be at most 2000 characters")
		return
	}
	// Idempotent result submission: an agent that lost the response after a
	// successful report can safely resubmit the same terminal status and gets
	// the stored task back instead of a 409. A conflicting status is still
	// rejected.
	if existing, findErr := s.store.FindTask(r.Context(), taskID); findErr == nil {
		if existing.AgentID != agent.ID {
			writeError(w, http.StatusNotFound, "not_found", "task not found")
			return
		}
		if existing.Status == store.TaskStatusCompleted || existing.Status == store.TaskStatusFailed {
			if existing.Status == status {
				writeOK(w, map[string]any{
					"task":       taskPayload(existing, agent.Name),
					"idempotent": true,
				})
				return
			}
			writeError(w, http.StatusConflict, "task_not_claimable",
				"task has already finished with a different status")
			return
		}
	} else if !errors.Is(findErr, store.ErrTaskNotFound) {
		slog.Error("task lookup before result failed", "error", findErr)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not record task result")
		return
	}
	task, err := s.store.FinishTask(r.Context(), taskID, agent.ID, status, request.Output, result, errMsg, s.nowTime())
	if err != nil {
		switch {
		case errors.Is(err, store.ErrTaskNotFound):
			writeError(w, http.StatusNotFound, "not_found", "task not found")
		case errors.Is(err, store.ErrTaskNotOwned):
			writeError(w, http.StatusNotFound, "not_found", "task not found")
		case errors.Is(err, store.ErrTaskInvalidState):
			// A concurrent request may have finished the task between the
			// lookup above and FinishTask; re-check for an idempotent retry.
			if existing, findErr := s.store.FindTask(r.Context(), taskID); findErr == nil &&
				existing.AgentID == agent.ID &&
				(existing.Status == store.TaskStatusCompleted || existing.Status == store.TaskStatusFailed) &&
				existing.Status == status {
				writeOK(w, map[string]any{
					"task":       taskPayload(existing, agent.Name),
					"idempotent": true,
				})
				return
			}
			writeError(w, http.StatusConflict, "task_not_claimable",
				"task is not claimed by this agent or has already finished")
		default:
			slog.Error("recording agent task result failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not record task result")
		}
		return
	}
	event := "task_completed"
	if status == store.TaskStatusFailed {
		event = "task_failed"
	}
	s.recordAuditOrg(r.Context(), "agent:"+agent.Name, event, "task:"+task.ID,
		task.OrganizationID, clientIP(r))
	writeOK(w, map[string]any{"task": taskPayload(task, agent.Name), "idempotent": false})
}

// handleAgentFSCheck is the agent-facing directory/path authorization endpoint:
// an agent asks whether it may operate on a path before touching the filesystem.
func (s *Server) handleAgentFSCheck(w http.ResponseWriter, r *http.Request) {
	agent, ok := s.authenticateAgent(w, r)
	if !ok {
		return
	}
	var request struct {
		Path       string `json:"path"`
		Operation  string `json:"operation"`
		Timestamp  string `json:"timestamp"`
		ClientTime string `json:"client_time"`
		AgentTime  string `json:"agent_time"`
	}
	if !readJSONBody(w, r, 64*1024, &request) {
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
	path := strings.TrimSpace(request.Path)
	if path == "" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_path", "path is required")
		return
	}
	normalized, err := pathscope.Normalize(path)
	if err != nil {
		writePathError(w, err)
		return
	}
	scope, err := s.resolveAgentScope(r.Context(), agent)
	if err != nil {
		slog.Error("loading agent path scope failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not resolve agent scope")
		return
	}
	code, status, message, _ := checkPathsForAgent([]string{path}, scope)
	if code != "" {
		s.recordAuditOrg(r.Context(), "agent:"+agent.Name, "path_scope_denied",
			"fs:"+path, "", clientIP(r))
		writeError(w, status, code, message)
		return
	}
	writeOK(w, map[string]any{
		"allowed":          true,
		"path":             path,
		"normalized_path":  normalized,
		"operation":        strings.TrimSpace(request.Operation),
		"agent_id":         agent.ID,
		"allowed_roots":    scope.allowed,
		"registered_roots": scope.registered,
	})
}

// handlePathsCheck lets a staff user pre-check whether a path is inside their
// scope and (optionally) a target agent's scope.
func (s *Server) handlePathsCheck(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	var request struct {
		Path    string `json:"path"`
		AgentID string `json:"agent_id"`
	}
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	path := strings.TrimSpace(request.Path)
	if path == "" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_path", "path is required")
		return
	}
	normalized, err := pathscope.Normalize(path)
	if err != nil {
		writePathError(w, err)
		return
	}
	scopes, err := s.store.GetUserPathScopes(r.Context(), actor.ID)
	if err != nil {
		slog.Error("loading user path scopes failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify path scope")
		return
	}
	if len(scopes) > 0 {
		check, checkErr := pathscope.Check(path, scopes)
		if checkErr != nil {
			writePathError(w, checkErr)
			return
		}
		if !check.Allowed {
			s.recordAuditOrg(r.Context(), actor.Name, "path_scope_denied", "path:"+path, "", clientIP(r))
			writeError(w, http.StatusForbidden, "path_scope_denied",
				"path is outside your path scope")
			return
		}
	}
	agentID := strings.TrimSpace(request.AgentID)
	allowedRoots := scopes
	registeredRoots := []string{}
	if agentID != "" {
		agent, err := s.store.FindAgentByID(r.Context(), agentID)
		if err != nil {
			if errors.Is(err, store.ErrAgentNotFound) {
				writeError(w, http.StatusUnprocessableEntity, "agent_not_found", "agent not found")
				return
			}
			slog.Error("agent lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify path scope")
			return
		}
		scope, err := s.resolveAgentScope(r.Context(), agent)
		if err != nil {
			slog.Error("loading agent path scope failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not verify path scope")
			return
		}
		code, status, message, _ := checkPathsForAgent([]string{path}, scope)
		if code != "" {
			writeError(w, status, code, message)
			return
		}
		allowedRoots = scope.allowed
		registeredRoots = scope.registered
	}
	writeOK(w, map[string]any{
		"allowed":          true,
		"path":             path,
		"normalized_path":  normalized,
		"agent_id":         agentID,
		"allowed_roots":    allowedRoots,
		"registered_roots": registeredRoots,
	})
}
