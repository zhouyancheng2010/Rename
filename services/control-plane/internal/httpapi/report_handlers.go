package httpapi

import (
	"encoding/csv"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"strconv"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/store"
)

type reportKindSpec struct {
	Kind    string
	Columns []string
}

var reportKinds = map[string]reportKindSpec{
	"users": {
		Kind:    "users",
		Columns: []string{"id", "name", "display_name", "role", "created_at"},
	},
	"sessions": {
		Kind: "sessions",
		Columns: []string{"public_id", "user_name", "display_name", "role", "ip", "user_agent",
			"organization_id", "created_at", "expires_at", "last_seen_at"},
	},
	"audit": {
		Kind:    "audit",
		Columns: []string{"id", "created_at", "user_name", "event", "target", "organization_id", "ip", "prev_hash", "hash"},
	},
	"agents": {
		Kind: "agents",
		Columns: []string{"id", "name", "description", "status", "owner_user_id", "created_by",
			"created_at", "registered_at", "last_seen_at", "revoked_at", "revoked_by"},
	},
	"tasks": {
		Kind: "tasks",
		Columns: []string{"id", "title", "type", "status", "priority", "agent_id", "organization_id",
			"requested_by", "retry_count", "max_retries", "target_path", "error", "created_at",
			"updated_at", "claimed_at", "completed_at"},
	},
	"approvals": {
		Kind: "approvals",
		Columns: []string{"id", "action", "status", "requested_by", "organization_id", "target_path",
			"decided_by", "decided_at", "decision_comment", "created_at", "expires_at", "used_at"},
	},
}

// handleReportExport implements GET /api/v1/reports/export. JSON returns an
// envelope with columns and rows; CSV returns a BOM-prefixed, CRLF, quoted CSV
// attachment. No password hashes, tokens or other secrets are exported.
func (s *Server) handleReportExport(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "reports") {
		return
	}
	kind := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("kind")))
	spec, known := reportKinds[kind]
	if !known {
		writeError(w, http.StatusUnprocessableEntity, "invalid_kind",
			"kind must be one of: users, sessions, audit, agents, tasks, approvals")
		return
	}
	format := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("format")))
	if format == "" {
		format = "json"
	}
	if format != "json" && format != "csv" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_format",
			"format must be json or csv")
		return
	}
	orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not export report")
		return
	}
	if orgFilter != "" {
		if _, err := s.store.FindOrganization(r.Context(), orgFilter); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not export report")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, orgFilter) {
			return
		}
	}
	limit := queryLimit(r, 1000, 10000)
	rows, err := s.reportRows(r, actor, orgIDs, orgFilter, kind, limit)
	if err != nil {
		slog.Error("building report rows failed", "error", err, "kind", kind)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not export report")
		return
	}
	now := s.nowTime()
	s.recordAuditOrg(r.Context(), actor.Name, "report_exported", "report:"+kind, orgFilter, clientIP(r))
	if format == "json" {
		writeOK(w, map[string]any{
			"kind":         kind,
			"format":       "json",
			"generated_at": formatTime(now),
			"columns":      spec.Columns,
			"rows":         rows,
			"count":        len(rows),
		})
		return
	}
	filename := fmt.Sprintf("renamehub-%s-%s.csv", kind, now.UTC().Format("20060102-150405"))
	w.Header().Set("Content-Type", "text/csv; charset=utf-8")
	w.Header().Set("Content-Disposition", `attachment; filename="`+filename+`"`)
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	// UTF-8 BOM so spreadsheet tools detect the encoding.
	_, _ = w.Write([]byte{0xEF, 0xBB, 0xBF})
	writer := csv.NewWriter(w)
	writer.UseCRLF = true
	_ = writer.Write(spec.Columns)
	for _, row := range rows {
		record := make([]string, 0, len(spec.Columns))
		for _, column := range spec.Columns {
			record = append(record, csvCell(row[column]))
		}
		_ = writer.Write(record)
	}
	writer.Flush()
}

func csvCell(value any) string {
	switch typed := value.(type) {
	case nil:
		return ""
	case string:
		return typed
	case bool:
		return strconv.FormatBool(typed)
	case int:
		return strconv.Itoa(typed)
	case int64:
		return strconv.FormatInt(typed, 10)
	case float64:
		return strconv.FormatFloat(typed, 'f', -1, 64)
	case json.Number:
		return typed.String()
	default:
		return fmt.Sprint(typed)
	}
}

func (s *Server) reportRows(r *http.Request, actor store.User, orgIDs []string, orgFilter, kind string, limit int) ([]map[string]any, error) {
	ctx := r.Context()
	now := s.nowTime()
	all := actor.Role == RoleAdmin
	switch kind {
	case "users":
		users, err := s.store.ListUsers(ctx)
		if err != nil {
			return nil, err
		}
		var memberIDs map[string]struct{}
		if orgFilter != "" {
			members, err := s.store.ListOrganizationMembers(ctx, orgFilter)
			if err != nil {
				return nil, err
			}
			memberIDs = make(map[string]struct{}, len(members))
			for _, member := range members {
				memberIDs[member.UserID] = struct{}{}
			}
		}
		rows := make([]map[string]any, 0, len(users))
		for _, user := range users {
			if memberIDs != nil {
				if _, ok := memberIDs[user.ID]; !ok {
					continue
				}
			}
			rows = append(rows, map[string]any{
				"id":           user.ID,
				"name":         user.Name,
				"display_name": user.DisplayName,
				"role":         user.Role,
				"created_at":   formatTime(user.CreatedAt),
			})
			if len(rows) >= limit {
				break
			}
		}
		return rows, nil
	case "sessions":
		sessions, err := s.store.ListSessions(ctx)
		if err != nil {
			return nil, err
		}
		rows := make([]map[string]any, 0, len(sessions))
		for _, session := range sessions {
			if orgFilter != "" && session.OrganizationID != orgFilter {
				continue
			}
			if !all && orgFilter == "" && session.OrganizationID != "" &&
				!containsString(orgIDs, session.OrganizationID) {
				continue
			}
			rows = append(rows, map[string]any{
				"public_id":       session.PublicID,
				"user_name":       session.UserName,
				"display_name":    session.DisplayName,
				"role":            session.Role,
				"ip":              session.IP,
				"user_agent":      session.UserAgent,
				"organization_id": session.OrganizationID,
				"created_at":      formatTime(session.CreatedAt),
				"expires_at":      formatTime(session.ExpiresAt),
				"last_seen_at":    formatTime(session.LastSeenAt),
			})
			if len(rows) >= limit {
				break
			}
		}
		return rows, nil
	case "audit":
		events, err := s.store.ListAuditEventsFor(ctx, store.AuditFilter{
			Limit:          limit,
			OrganizationID: orgFilter,
			All:            all,
			VisibleOrgIDs:  orgIDs,
		})
		if err != nil {
			return nil, err
		}
		rows := make([]map[string]any, 0, len(events))
		for _, event := range events {
			rows = append(rows, map[string]any{
				"id":              event.ID,
				"created_at":      formatTime(event.CreatedAt),
				"user_name":       event.UserName,
				"event":           event.Event,
				"target":          event.Target,
				"organization_id": event.OrganizationID,
				"ip":              event.IP,
				"prev_hash":       event.PrevHash,
				"hash":            event.Hash,
			})
		}
		return rows, nil
	case "agents":
		agents, err := s.store.ListAgents(ctx)
		if err != nil {
			return nil, err
		}
		rows := make([]map[string]any, 0, len(agents))
		for _, agent := range agents {
			rows = append(rows, map[string]any{
				"id":             agent.ID,
				"name":           agent.Name,
				"description":    agent.Description,
				"status":         agent.Status,
				"owner_user_id":  agent.OwnerUserID,
				"created_by":     agent.CreatedBy,
				"created_at":     formatTime(agent.CreatedAt),
				"registered_at":  optionalTime(agent.RegisteredAt),
				"last_seen_at":   optionalTime(agent.LastSeenAt),
				"revoked_at":     optionalTime(agent.RevokedAt),
				"revoked_by":     agent.RevokedBy,
			})
			if len(rows) >= limit {
				break
			}
		}
		return rows, nil
	case "tasks":
		tasks, err := s.store.ListTasks(ctx, store.TaskFilter{
			OrganizationID: orgFilter,
			All:            all,
			VisibleOrgIDs:  orgIDs,
			Limit:          limit,
		})
		if err != nil {
			return nil, err
		}
		rows := make([]map[string]any, 0, len(tasks))
		for _, task := range tasks {
			rows = append(rows, map[string]any{
				"id":              task.ID,
				"title":           task.Title,
				"type":            task.Type,
				"status":          task.Status,
				"priority":        task.Priority,
				"agent_id":        task.AgentID,
				"organization_id": task.OrganizationID,
				"requested_by":    task.RequestedBy,
				"retry_count":     task.RetryCount,
				"max_retries":     task.MaxRetries,
				"target_path":     task.TargetPath,
				"error":           task.Error,
				"created_at":      formatTime(task.CreatedAt),
				"updated_at":      formatTime(task.UpdatedAt),
				"claimed_at":      optionalTime(task.ClaimedAt),
				"completed_at":    optionalTime(task.CompletedAt),
			})
		}
		return rows, nil
	case "approvals":
		approvals, err := s.store.ListApprovals(ctx, store.ApprovalFilter{
			OrganizationID: orgFilter,
			All:            all,
			VisibleOrgIDs:  orgIDs,
			Limit:          limit,
			Now:            now,
		})
		if err != nil {
			return nil, err
		}
		rows := make([]map[string]any, 0, len(approvals))
		for _, record := range approvals {
			status, _, _ := approvalView(record, now)
			rows = append(rows, map[string]any{
				"id":               record.ID,
				"action":           record.Action,
				"status":           status,
				"requested_by":     record.RequestedBy,
				"organization_id":  record.OrganizationID,
				"target_path":      record.TargetPath,
				"decided_by":       record.DecidedBy,
				"decided_at":       optionalTime(record.DecidedAt),
				"decision_comment": record.DecisionComment,
				"created_at":       formatTime(record.CreatedAt),
				"expires_at":       formatTime(record.ExpiresAt),
				"used_at":          optionalTime(record.UsedAt),
			})
		}
		return rows, nil
	}
	return nil, fmt.Errorf("unsupported report kind %q", kind)
}

// Ensure the generated CSV timestamp helper is referenced for deterministic
// formatting in tests.
var _ = time.RFC3339
