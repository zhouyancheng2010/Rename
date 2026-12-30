package httpapi

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"path/filepath"
	"strings"

	"renamehub.local/control-plane/internal/approval"
	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

func backupPayload(record store.BackupRecord) map[string]any {
	var tableCounts any = map[string]any{}
	if len(record.TableCounts) > 0 {
		tableCounts = rawJSON(record.TableCounts)
	}
	return map[string]any{
		"id":           record.ID,
		"name":         record.Filename,
		"filename":     record.Filename,
		"label":        record.Label,
		"size_bytes":   record.SizeBytes,
		"sha256":       record.SHA256,
		"status":       record.Status,
		"table_counts": tableCounts,
		"created_by":   record.CreatedBy,
		"created_at":   formatTime(record.CreatedAt),
	}
}

// handleBackups serves GET /api/v1/backups (list) and POST /api/v1/backups
// (create a consistency backup).
func (s *Server) handleBackups(w http.ResponseWriter, r *http.Request) {
	if r.Method == http.MethodPost {
		s.createBackup(w, r)
		return
	}
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	records, err := s.store.ListBackups(r.Context())
	if err != nil {
		slog.Error("listing backups failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not list backups")
		return
	}
	payload := make([]map[string]any, 0, len(records))
	for _, record := range records {
		payload = append(payload, backupPayload(record))
	}
	writeOK(w, map[string]any{"backups": payload})
}

type backupDocument struct {
	FormatVersion int                        `json:"format_version"`
	CreatedAt     string                     `json:"created_at"`
	ServerVersion string                     `json:"server_version"`
	BuildID       string                     `json:"build_id"`
	Tables        map[string]json.RawMessage `json:"tables"`
	TableCounts   map[string]int             `json:"table_counts"`
}

type createBackupRequest struct {
	Label string `json:"label"`
}

func (s *Server) createBackup(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	var request createBackupRequest
	if !readOptionalJSONBody(w, r, 16*1024, &request) {
		return
	}
	label := strings.TrimSpace(request.Label)
	if len([]rune(label)) > 80 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_label",
			"label must be at most 80 characters")
		return
	}
	record, err := s.performBackup(r.Context(), actor.Name, label, clientIP(r))
	if err != nil {
		writeError(w, http.StatusInternalServerError, "backup_failed", "could not create backup")
		return
	}
	writeOK(w, map[string]any{"backup": backupPayload(record)})
}

// performBackup snapshots the metadata tables, writes the backup file
// atomically, records its metadata and audits backup_created. It is shared by
// POST /backups and the automatic pre-restore safety backup.
func (s *Server) performBackup(ctx context.Context, createdBy, label, ip string) (store.BackupRecord, error) {
	now := s.nowTime()
	snapshots, err := s.store.SnapshotMetadata(ctx)
	if err != nil {
		slog.Error("metadata snapshot failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("snapshot metadata: %w", err)
	}
	document := backupDocument{
		FormatVersion: 1,
		CreatedAt:     formatTime(now),
		ServerVersion: s.cfg.Version,
		BuildID:       s.cfg.BuildID,
		Tables:        make(map[string]json.RawMessage, len(snapshots)),
		TableCounts:   make(map[string]int, len(snapshots)),
	}
	for _, snapshot := range snapshots {
		document.Tables[snapshot.Name] = json.RawMessage(snapshot.Rows)
		document.TableCounts[snapshot.Name] = snapshot.Count
	}
	encoded, err := json.MarshalIndent(document, "", "  ")
	if err != nil {
		slog.Error("encoding backup failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("encode backup: %w", err)
	}
	encoded = append(encoded, '\n')
	digest := sha256.Sum256(encoded)
	checksum := hex.EncodeToString(digest[:])
	id, err := auth.NewPrefixedID("bkp_")
	if err != nil {
		slog.Error("backup id generation failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("generate backup id: %w", err)
	}
	filename := fmt.Sprintf("renamehub-backup-%s-%s.json", now.UTC().Format("20060102-150405"), id)
	if err := os.MkdirAll(s.backupDir, 0o700); err != nil {
		slog.Error("creating backup directory failed", "error", err, "dir", s.backupDir)
		return store.BackupRecord{}, fmt.Errorf("create backup directory: %w", err)
	}
	finalPath := filepath.Join(s.backupDir, filename)
	tempFile, err := os.CreateTemp(s.backupDir, ".renamehub-backup-*.tmp")
	if err != nil {
		slog.Error("creating backup temp file failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("create backup temp file: %w", err)
	}
	tempPath := tempFile.Name()
	cleanupTemp := func() {
		_ = tempFile.Close()
		_ = os.Remove(tempPath)
	}
	if err := tempFile.Chmod(0o600); err != nil {
		cleanupTemp()
		slog.Error("setting backup file permissions failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("set backup permissions: %w", err)
	}
	if _, err := tempFile.Write(encoded); err != nil {
		cleanupTemp()
		slog.Error("writing backup file failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("write backup file: %w", err)
	}
	if err := tempFile.Sync(); err != nil {
		cleanupTemp()
		slog.Error("syncing backup file failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("sync backup file: %w", err)
	}
	if err := tempFile.Close(); err != nil {
		_ = os.Remove(tempPath)
		slog.Error("closing backup file failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("close backup file: %w", err)
	}
	if err := os.Rename(tempPath, finalPath); err != nil {
		_ = os.Remove(tempPath)
		slog.Error("finalizing backup file failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("finalize backup file: %w", err)
	}
	countsJSON, _ := json.Marshal(document.TableCounts)
	record := store.BackupRecord{
		ID:          id,
		Filename:    filename,
		Label:       label,
		SizeBytes:   int64(len(encoded)),
		SHA256:      checksum,
		Status:      "completed",
		TableCounts: countsJSON,
		CreatedBy:   createdBy,
		CreatedAt:   now,
	}
	if err := s.store.CreateBackupRecord(ctx, record); err != nil {
		_ = os.Remove(finalPath)
		slog.Error("recording backup metadata failed", "error", err)
		return store.BackupRecord{}, fmt.Errorf("record backup metadata: %w", err)
	}
	s.recordAudit(ctx, createdBy, "backup_created", "backup:"+record.ID, ip)
	slog.Info("metadata backup created", "backup_id", record.ID, "filename", filename,
		"size_bytes", record.SizeBytes, "sha256", checksum)
	return record, nil
}

func (s *Server) backupPath(record store.BackupRecord) (string, error) {
	name := filepath.Base(record.Filename)
	if name == "" || name == "." || name == ".." || name != record.Filename ||
		strings.ContainsAny(name, `/\`) {
		return "", errors.New("invalid backup filename")
	}
	return filepath.Join(s.backupDir, name), nil
}

func (s *Server) loadBackupForRead(w http.ResponseWriter, r *http.Request, actor store.User) (store.BackupRecord, bool) {
	backupID := pathID(r, "id")
	if backupID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "backup id is required")
		return store.BackupRecord{}, false
	}
	record, err := s.store.FindBackup(r.Context(), backupID)
	if err != nil {
		if errors.Is(err, store.ErrBackupNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "backup not found")
			return store.BackupRecord{}, false
		}
		slog.Error("backup lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load backup")
		return store.BackupRecord{}, false
	}
	return record, true
}

func (s *Server) handleBackupItem(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	record, ok := s.loadBackupForRead(w, r, actor)
	if !ok {
		return
	}
	writeOK(w, map[string]any{"backup": backupPayload(record)})
}

func (s *Server) handleBackupVerify(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	record, ok := s.loadBackupForRead(w, r, actor)
	if !ok {
		return
	}
	response := map[string]any{
		"backup_id":           record.ID,
		"exists":              false,
		"sha256_match":        false,
		"size_match":          false,
		"sha256":              "",
		"size_bytes":          int64(0),
		"recorded_sha256":     record.SHA256,
		"recorded_size_bytes": record.SizeBytes,
		"verified_at":         formatTime(s.nowTime()),
	}
	path, pathErr := s.backupPath(record)
	if pathErr != nil {
		writeError(w, http.StatusInternalServerError, "backup_failed", "invalid backup filename")
		return
	}
	content, err := os.ReadFile(path)
	if err == nil {
		digest := sha256.Sum256(content)
		response["exists"] = true
		response["sha256"] = hex.EncodeToString(digest[:])
		response["size_bytes"] = int64(len(content))
		response["sha256_match"] = hex.EncodeToString(digest[:]) == record.SHA256
		response["size_match"] = int64(len(content)) == record.SizeBytes
	}
	writeOK(w, response)
}

func (s *Server) handleBackupDownload(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	if !s.requireFeature(w, r, actor, "backups") {
		return
	}
	record, ok := s.loadBackupForRead(w, r, actor)
	if !ok {
		return
	}
	path, pathErr := s.backupPath(record)
	if pathErr != nil {
		writeError(w, http.StatusInternalServerError, "backup_failed", "invalid backup filename")
		return
	}
	content, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			writeError(w, http.StatusNotFound, "not_found", "backup file is missing from disk")
			return
		}
		slog.Error("reading backup file failed", "error", err)
		writeError(w, http.StatusInternalServerError, "backup_failed", "could not read backup file")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "backup_downloaded", "backup:"+record.ID, clientIP(r))
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Content-Disposition", `attachment; filename="`+filepath.Base(record.Filename)+`"`)
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(content)
}

func retentionPayload(settings store.RetentionSettings) map[string]any {
	return map[string]any{
		"audit_days":         settings.AuditDays,
		"sessions_days":      settings.SessionsDays,
		"tasks_days":         settings.TasksDays,
		"approvals_days":     settings.ApprovalsDays,
		"backups_days":       settings.BackupsDays,
		"backup_keep_count":  settings.BackupKeepCount,
		"cleanup_enabled":    settings.CleanupEnabled,
		"updated_by":         settings.UpdatedBy,
		"updated_at":         optionalTime(&settings.UpdatedAt),
		"audit_append_only":  true,
	}
}

func (s *Server) handleRetention(w http.ResponseWriter, r *http.Request) {
	if r.Method == http.MethodPut {
		s.updateRetention(w, r)
		return
	}
	if _, _, ok := s.requireRole(w, r, RoleAdmin, RoleAuditor); !ok {
		return
	}
	settings, err := s.store.GetRetention(r.Context())
	if err != nil {
		slog.Error("loading retention settings failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not load retention settings")
		return
	}
	writeOK(w, map[string]any{"retention": retentionPayload(settings)})
}

type retentionUpdateRequest struct {
	AuditDays       *int  `json:"audit_days"`
	SessionsDays    *int  `json:"sessions_days"`
	TasksDays       *int  `json:"tasks_days"`
	ApprovalsDays   *int  `json:"approvals_days"`
	BackupsDays     *int  `json:"backups_days"`
	BackupKeepCount *int  `json:"backup_keep_count"`
	CleanupEnabled  *bool `json:"cleanup_enabled"`
}

func validRetentionDays(value int) bool {
	return value >= 1 && value <= 3650
}

func (s *Server) updateRetention(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	current, err := s.store.GetRetention(r.Context())
	if err != nil {
		slog.Error("loading retention settings failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not update retention settings")
		return
	}
	var request retentionUpdateRequest
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	if request.AuditDays != nil {
		current.AuditDays = *request.AuditDays
	}
	if request.SessionsDays != nil {
		current.SessionsDays = *request.SessionsDays
	}
	if request.TasksDays != nil {
		current.TasksDays = *request.TasksDays
	}
	if request.ApprovalsDays != nil {
		current.ApprovalsDays = *request.ApprovalsDays
	}
	if request.BackupsDays != nil {
		current.BackupsDays = *request.BackupsDays
	}
	if request.BackupKeepCount != nil {
		current.BackupKeepCount = *request.BackupKeepCount
	}
	if request.CleanupEnabled != nil {
		current.CleanupEnabled = *request.CleanupEnabled
	}
	if !validRetentionDays(current.AuditDays) || !validRetentionDays(current.SessionsDays) ||
		!validRetentionDays(current.TasksDays) || !validRetentionDays(current.ApprovalsDays) ||
		!validRetentionDays(current.BackupsDays) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_retention",
			"retention days must be between 1 and 3650")
		return
	}
	if current.BackupKeepCount < 1 || current.BackupKeepCount > 1000 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_retention",
			"backup_keep_count must be between 1 and 1000")
		return
	}
	saved, err := s.store.SaveRetention(r.Context(), current, actor.Name, s.nowTime())
	if err != nil {
		slog.Error("saving retention settings failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not update retention settings")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "retention_updated", "retention:policy", clientIP(r))
	writeOK(w, map[string]any{"retention": retentionPayload(saved)})
}

// consumeActionApproval validates and consumes an approved approval for a
// non-task action (retention cleanup), enforcing the same four-eyes binding as
// task creation.
func (s *Server) consumeActionApproval(w http.ResponseWriter, r *http.Request, actor store.User, approvalID, action, planHash string) bool {
	record, err := s.store.FindApproval(r.Context(), approvalID)
	if err != nil {
		if errors.Is(err, store.ErrApprovalNotFound) {
			writeError(w, http.StatusNotFound, "approval_not_found", "approval not found")
			return false
		}
		slog.Error("approval lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify approval")
		return false
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not verify approval")
		return false
	}
	if !s.requireOrgVisible(w, r, actor, orgIDs, record.OrganizationID) {
		return false
	}
	now := s.nowTime()
	switch {
	case record.Status != approval.StatusApproved:
		writeError(w, http.StatusConflict, "approval_not_approved", "approval has not been approved")
		return false
	case record.UsedAt != nil:
		writeError(w, http.StatusConflict, "approval_already_used", "approval has already been used")
		return false
	case !record.ExpiresAt.After(now):
		writeError(w, http.StatusConflict, "approval_expired", "approval has expired")
		return false
	case record.Action != action:
		writeError(w, http.StatusConflict, "approval_action_mismatch",
			"approval action does not match this operation")
		return false
	case record.PlanHash != planHash:
		writeError(w, http.StatusConflict, "approval_plan_mismatch",
			"the operation differs from the approved plan; request a new approval")
		return false
	case !((record.RequestedByID != "" && record.RequestedByID == actor.ID) ||
		(record.RequestedByID == "" && record.RequestedBy == actor.Name)):
		writeError(w, http.StatusForbidden, "approval_not_owned",
			"approval belongs to another requester")
		return false
	}
	consumed, err := s.store.ConsumeApproval(r.Context(), record.ID, action, now)
	if err != nil {
		slog.Error("consuming approval failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not consume approval")
		return false
	}
	if !consumed {
		writeError(w, http.StatusConflict, "approval_already_used", "approval has already been used")
		return false
	}
	s.recordAuditOrg(r.Context(), actor.Name, "approval_used", "approval:"+record.ID,
		record.OrganizationID, clientIP(r))
	return true
}

type retentionCleanupRequest struct {
	DryRun     *bool  `json:"dry_run"`
	ApprovalID string `json:"approval_id"`
}

func (s *Server) handleRetentionCleanup(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
		return
	}
	var request retentionCleanupRequest
	if !readOptionalJSONBody(w, r, 64*1024, &request) {
		return
	}
	dryRun := true
	if request.DryRun != nil {
		dryRun = *request.DryRun
	}
	approvalID := strings.TrimSpace(request.ApprovalID)
	if !dryRun {
		if approvalID == "" {
			s.recordAudit(r.Context(), actor.Name, "access_denied",
				r.Method+" "+r.URL.Path, clientIP(r))
			writeError(w, http.StatusForbidden, "approval_required",
				"retention cleanup with dry_run=false requires an approved approval_id")
			return
		}
		planHash := approval.ComputePlanHash(approval.ActionRetentionCleanup, "", nil)
		if !s.consumeActionApproval(w, r, actor, approvalID, approval.ActionRetentionCleanup, planHash) {
			return
		}
	}
	settings, err := s.store.GetRetention(r.Context())
	if err != nil {
		slog.Error("loading retention settings failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not run retention cleanup")
		return
	}
	now := s.nowTime()
	counts, backupRecords, err := s.store.CleanupMetadata(r.Context(), settings, now, dryRun)
	if err != nil {
		slog.Error("retention cleanup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not run retention cleanup")
		return
	}
	filesRemoved := 0
	if !dryRun {
		for _, record := range backupRecords {
			path, pathErr := s.backupPath(record)
			if pathErr != nil {
				continue
			}
			if removeErr := os.Remove(path); removeErr == nil {
				filesRemoved++
			} else if !errors.Is(removeErr, os.ErrNotExist) {
				slog.Warn("could not remove expired backup file", "error", removeErr, "backup_id", record.ID)
			}
		}
		s.recordAudit(r.Context(), actor.Name, "retention_cleanup", "retention:cleanup", clientIP(r))
	}
	writeOK(w, map[string]any{
		"cleanup": map[string]any{
			"dry_run":                      dryRun,
			"sessions_deleted":             counts.SessionsDeleted,
			"tasks_deleted":                counts.TasksDeleted,
			"approvals_deleted":            counts.ApprovalsDeleted,
			"backups_deleted":              counts.BackupsDeleted,
			"backup_files_removed":         filesRemoved,
			"mfa_challenges_deleted":       counts.MFAChallengesDeleted,
			"login_attempts_deleted":       counts.LoginAttemptsDeleted,
			"sso_states_deleted":           counts.SSOStatesDeleted,
			"audit_events_retained":        true,
			"audit_events_older_than_days": counts.AuditEventsOlderThanDays,
			"audit_policy":                 "audit events are append-only and never physically deleted; audit_days is reported for planning and export retention",
			"policy": map[string]any{
				"audit_days":        settings.AuditDays,
				"sessions_days":     settings.SessionsDays,
				"tasks_days":        settings.TasksDays,
				"approvals_days":    settings.ApprovalsDays,
				"backups_days":      settings.BackupsDays,
				"backup_keep_count": settings.BackupKeepCount,
			},
			"executed_by":                  actor.Name,
			"executed_at":                  formatTime(now),
		},
	})
}
