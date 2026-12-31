package httpapi

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/approval"
	"renamehub.local/control-plane/internal/store"
)

// backupAllowedTables is the set of table names a backup document may contain.
// login_events is accepted (older backups include it) but never restored: the
// audit hash chain is append-only and must survive any restore.
var backupAllowedTables = map[string]bool{
	"users":                 true,
	"sessions":              true,
	"agents":                true,
	"organizations":         true,
	"organization_members":  true,
	"user_path_scopes":      true,
	"login_events":          true,
	"approvals":             true,
	"catalog_items":         true,
	"catalog_versions":      true,
	"tasks":                 true,
	"license_state":         true,
	"retention_settings":    true,
	"mfa_credentials":       true,
	"mfa_recovery_codes":    true,
	"webauthn_credentials":  true,
	"auth_providers":        true,
}

// restoreTableOrder mirrors the store's restore insert order; only these
// tables are handed to the restore transaction.
var restoreTableOrder = []string{
	"users",
	"agents",
	"organizations",
	"organization_members",
	"user_path_scopes",
	"sessions",
	"mfa_credentials",
	"mfa_recovery_codes",
	"webauthn_credentials",
	"auth_providers",
	"license_state",
	"retention_settings",
	"catalog_items",
	"catalog_versions",
	"tasks",
	"approvals",
}

type restoreRequest struct {
	ApprovalID     string `json:"approval_id"`
	Confirm        *bool  `json:"confirm"`
	ConfirmSHA256  string `json:"confirm_sha256"`
	ConfirmBackupID string `json:"confirm_backup_id"`
}

// validateRestoreDocument checks the backup document structure and returns the
// tables to restore. It enforces the format version, known table names, JSON
// array shapes, table_counts consistency and the presence of at least one
// administrator account.
func validateRestoreDocument(document *backupDocument) (map[string]json.RawMessage, error) {
	if document.FormatVersion != 1 {
		return nil, fmt.Errorf("unsupported backup format_version %d", document.FormatVersion)
	}
	if len(document.Tables) == 0 {
		return nil, errors.New("backup contains no tables")
	}
	for name := range document.Tables {
		if !backupAllowedTables[name] {
			return nil, fmt.Errorf("backup contains unknown table %q", name)
		}
	}
	restoreTables := make(map[string]json.RawMessage, len(restoreTableOrder))
	for _, name := range restoreTableOrder {
		raw, present := document.Tables[name]
		if !present {
			continue
		}
		trimmed := bytes.TrimSpace(raw)
		if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
			restoreTables[name] = json.RawMessage("[]")
			continue
		}
		var rows []map[string]any
		if err := json.Unmarshal(trimmed, &rows); err != nil {
			return nil, fmt.Errorf("table %q is not a JSON array of objects", name)
		}
		if len(document.TableCounts) > 0 {
			if expected, ok := document.TableCounts[name]; ok && expected != len(rows) {
				return nil, fmt.Errorf("table %q row count %d does not match table_counts %d", name, len(rows), expected)
			}
		}
		restoreTables[name] = trimmed
	}
	usersRaw, ok := restoreTables["users"]
	if !ok {
		return nil, errors.New("backup does not contain the users table")
	}
	var users []map[string]any
	if err := json.Unmarshal(usersRaw, &users); err != nil {
		return nil, errors.New("backup users table is malformed")
	}
	if len(users) == 0 {
		return nil, errors.New("backup contains no user accounts")
	}
	adminCount := 0
	for _, user := range users {
		name, _ := user["name"].(string)
		role, _ := user["role"].(string)
		if strings.TrimSpace(name) == "" {
			return nil, errors.New("backup contains a user without a name")
		}
		if role == RoleAdmin {
			adminCount++
		}
	}
	if adminCount == 0 {
		return nil, errors.New("backup does not contain an administrator account")
	}
	return restoreTables, nil
}

// handleBackupRestore implements POST /backups/{id}/restore. A restore requires
// either a four-eyes approval (action=backup_restore, target_path=<backup id>)
// or explicit admin confirmation (confirm=true plus confirm_sha256 equal to the
// backup checksum). Before touching metadata it verifies the backup file
// checksum, size and structure, and creates an automatic safety backup. Only
// metadata tables are restored; login_events (the audit chain) is never
// modified, and the current admin session is preserved.
func (s *Server) handleBackupRestore(w http.ResponseWriter, r *http.Request) {
	actor, tokenHash, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	backupID := pathID(r, "id")
	if backupID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "backup id is required")
		return
	}
	var request restoreRequest
	if !readOptionalJSONBody(w, r, 64*1024, &request) {
		return
	}
	record, err := s.store.FindBackup(r.Context(), backupID)
	if err != nil {
		if errors.Is(err, store.ErrBackupNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "backup not found")
			return
		}
		slog.Error("backup lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load backup")
		return
	}
	ip := clientIP(r)
	approvalID := strings.TrimSpace(request.ApprovalID)
	mode := "admin_confirmation"
	if approvalID != "" {
		mode = "approval"
	} else {
		confirmed := request.Confirm != nil && *request.Confirm
		confirmSHA := strings.ToLower(strings.TrimSpace(request.ConfirmSHA256))
		if !confirmed || confirmSHA == "" {
			s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, ip)
			writeError(w, http.StatusUnprocessableEntity, "confirmation_required",
				"restoring a backup requires an approved approval_id, or confirm=true together with confirm_sha256 matching the backup checksum")
			return
		}
		if confirmBackupID := strings.TrimSpace(request.ConfirmBackupID); confirmBackupID != "" && confirmBackupID != record.ID {
			writeError(w, http.StatusUnprocessableEntity, "confirmation_mismatch",
				"confirm_backup_id does not match the backup being restored")
			return
		}
		if confirmSHA != strings.ToLower(record.SHA256) {
			writeError(w, http.StatusUnprocessableEntity, "confirmation_mismatch",
				"confirm_sha256 does not match the backup checksum")
			return
		}
	}

	// --- verify the backup file before doing anything destructive ----------
	path, pathErr := s.backupPath(record)
	if pathErr != nil {
		writeError(w, http.StatusInternalServerError, "backup_unavailable", "invalid backup filename")
		return
	}
	content, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			writeError(w, http.StatusConflict, "backup_unavailable", "the backup file is missing from disk")
			return
		}
		slog.Error("reading backup file for restore failed", "error", err)
		writeError(w, http.StatusInternalServerError, "backup_unavailable", "could not read the backup file")
		return
	}
	digest := sha256.Sum256(content)
	actualSHA := hex.EncodeToString(digest[:])
	if actualSHA != strings.ToLower(record.SHA256) || int64(len(content)) != record.SizeBytes {
		s.recordAudit(r.Context(), actor.Name, "backup_restore_failed", "backup:"+record.ID, ip)
		writeError(w, http.StatusUnprocessableEntity, "backup_checksum_mismatch",
			"the backup file does not match its recorded sha256/size; refusing to restore")
		return
	}
	var document backupDocument
	if err := json.Unmarshal(content, &document); err != nil {
		s.recordAudit(r.Context(), actor.Name, "backup_restore_failed", "backup:"+record.ID, ip)
		writeError(w, http.StatusUnprocessableEntity, "backup_invalid", "the backup file is not valid JSON")
		return
	}
	restoreTables, err := validateRestoreDocument(&document)
	if err != nil {
		slog.Warn("backup structure validation failed", "backup_id", record.ID, "error", err)
		s.recordAudit(r.Context(), actor.Name, "backup_restore_failed", "backup:"+record.ID, ip)
		writeError(w, http.StatusUnprocessableEntity, "backup_invalid", err.Error())
		return
	}

	// Consume the four-eyes approval only after the backup file itself has
	// been validated, so a corrupt/missing file cannot burn a valid approval.
	if approvalID != "" {
		// The approval is bound to the exact backup id through the canonical
		// payload {"backup_id":"<id>"} (target_path is reserved for filesystem
		// paths and is not used for restore approvals).
		planPayload, _ := json.Marshal(map[string]any{"backup_id": record.ID})
		planHash := approval.ComputePlanHash(approval.ActionBackupRestore, "", planPayload)
		if !s.consumeActionApproval(w, r, actor, approvalID, approval.ActionBackupRestore, planHash) {
			return
		}
	}

	// --- automatic safety backup of the current metadata -------------------
	// Enter the maintenance window: from here until the restore finishes,
	// every mutating request other than this restore is rejected with 503
	// maintenance_mode, so no concurrent write can interleave with the
	// destructive transaction. Read-only requests stay available for
	// monitoring. Only one restore may run at a time.
	if !s.restoreMu.TryLock() {
		writeError(w, http.StatusConflict, "restore_in_progress",
			"another backup restore is already in progress")
		return
	}
	defer s.restoreMu.Unlock()
	if !s.beginMaintenance("backup_restore:" + record.ID) {
		writeError(w, http.StatusConflict, "restore_in_progress",
			"another backup restore is already in progress")
		return
	}
	maintenanceStartedAt := s.nowTime()
	s.recordAudit(r.Context(), actor.Name, "maintenance_window_started", "backup:"+record.ID, ip)
	maintenanceClosed := false
	defer func() {
		if !maintenanceClosed {
			_, _, _ = s.endMaintenance()
			s.recordAudit(r.Context(), actor.Name, "maintenance_window_ended", "backup:"+record.ID, ip)
		}
	}()

	safety, err := s.performBackup(r.Context(), actor.Name, "pre-restore safety backup for "+record.ID, ip)
	if err != nil {
		slog.Error("pre-restore safety backup failed", "error", err)
		s.recordAudit(r.Context(), actor.Name, "backup_restore_failed", "backup:"+record.ID, ip)
		writeError(w, http.StatusInternalServerError, "restore_failed",
			"could not create the pre-restore safety backup; restore aborted")
		return
	}

	// --- restore metadata inside a single transaction ----------------------
	now := s.nowTime()
	result, err := s.store.RestoreMetadata(r.Context(), restoreTables, tokenHash, now)
	if err != nil {
		slog.Error("metadata restore failed", "error", err, "backup_id", record.ID)
		s.recordAudit(r.Context(), actor.Name, "backup_restore_failed", "backup:"+record.ID, ip)
		if errors.Is(err, store.ErrRestoreNoAdmin) || errors.Is(err, store.ErrRestoreInvalid) {
			writeError(w, http.StatusUnprocessableEntity, "backup_invalid", err.Error())
			return
		}
		writeError(w, http.StatusInternalServerError, "restore_failed",
			"the restore failed and was rolled back; the database is unchanged")
		return
	}
	chain, chainErr := s.store.VerifyAuditChain(r.Context())
	chainValid := chainErr == nil && chain.Valid
	s.recordAudit(r.Context(), actor.Name, "backup_restored", "backup:"+record.ID, ip)
	_, _, maintenanceEndedAt := s.endMaintenance()
	maintenanceClosed = true
	s.recordAudit(r.Context(), actor.Name, "maintenance_window_ended", "backup:"+record.ID, ip)
	writeOK(w, map[string]any{
		"restored":              true,
		"backup_id":             record.ID,
		"mode":                  mode,
		"approval_id":           approvalID,
		"restored_from":         backupPayload(record),
		"safety_backup":         backupPayload(safety),
		"tables":                result.Tables,
		"preserved_session":     result.PreservedSession,
		"audit_chain_preserved": true,
		"audit_chain_valid":     chainValid,
		"restored_at":           formatTime(result.RestoredAt),
		"maintenance": map[string]any{
			"window":       "backup_restore",
			"started_at":   maintenanceStartedAt.UTC().Format(time.RFC3339),
			"ended_at":     maintenanceEndedAt.UTC().Format(time.RFC3339),
			"duration_ms":  maintenanceEndedAt.Sub(maintenanceStartedAt).Milliseconds(),
			"writes_blocked": true,
			"active":       false,
			"note":         "mutating requests other than this restore were rejected with 503 maintenance_mode during the window",
		},
		"note":                  "only metadata tables were restored; audit events (login_events) were not modified and the pre-restore safety backup can be used to roll back",
	})
}
