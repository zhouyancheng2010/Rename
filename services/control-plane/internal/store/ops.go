package store

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

// ErrBackupNotFound is returned when a backup record does not exist.
var ErrBackupNotFound = errors.New("backup not found")

// backupTables is the fixed, ordered set of core metadata tables captured by a
// consistency backup. The backups table itself and ephemeral MFA challenges are
// intentionally excluded.
var backupTables = []string{
	"users",
	"sessions",
	"agents",
	"organizations",
	"organization_members",
	"user_path_scopes",
	"login_events",
	"approvals",
	"catalog_items",
	"catalog_versions",
	"tasks",
	"license_state",
	"retention_settings",
	"mfa_credentials",
	"auth_providers",
}

// TableSnapshot is the JSON rows of one table inside a backup snapshot.
type TableSnapshot struct {
	Name  string
	Rows  []byte
	Count int
}

// BackupRecord is the metadata stored for one backup file.
type BackupRecord struct {
	ID          string
	Filename    string
	Label       string
	SizeBytes   int64
	SHA256      string
	Status      string
	TableCounts []byte
	CreatedBy   string
	CreatedAt   time.Time
}

// SnapshotMetadata reads every core metadata table inside a single
// REPEATABLE READ, READ ONLY transaction so the JSON backup is internally
// consistent (foreign-key related rows come from the same snapshot).
func (s *Store) SnapshotMetadata(ctx context.Context) ([]TableSnapshot, error) {
	tx, err := s.pool.BeginTx(ctx, pgx.TxOptions{
		IsoLevel:   pgx.RepeatableRead,
		AccessMode: pgx.ReadOnly,
	})
	if err != nil {
		return nil, fmt.Errorf("begin backup snapshot: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	snapshots := make([]TableSnapshot, 0, len(backupTables))
	for _, table := range backupTables {
		var raw string
		query := fmt.Sprintf(
			`SELECT coalesce(json_agg(t), '[]'::json)::text FROM (SELECT * FROM %s) t`, table)
		if err := tx.QueryRow(ctx, query).Scan(&raw); err != nil {
			return nil, fmt.Errorf("snapshot table %s: %w", table, err)
		}
		var rows []json.RawMessage
		if err := json.Unmarshal([]byte(raw), &rows); err != nil {
			return nil, fmt.Errorf("decode snapshot table %s: %w", table, err)
		}
		snapshots = append(snapshots, TableSnapshot{
			Name:  table,
			Rows:  []byte(raw),
			Count: len(rows),
		})
	}
	return snapshots, nil
}

// CreateBackupRecord stores metadata for a completed backup file.
func (s *Store) CreateBackupRecord(ctx context.Context, record BackupRecord) error {
	now := record.CreatedAt.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	tableCounts := record.TableCounts
	if len(bytes.TrimSpace(tableCounts)) == 0 {
		tableCounts = []byte("{}")
	}
	_, err := s.pool.Exec(ctx,
		`INSERT INTO backups(id, filename, label, size_bytes, sha256, status, table_counts, created_by, created_at)
		 VALUES($1, $2, $3, $4, $5, $6, $7::jsonb, $8, $9)`,
		record.ID, record.Filename, record.Label, record.SizeBytes, record.SHA256,
		record.Status, string(tableCounts), record.CreatedBy, now)
	if err != nil {
		return fmt.Errorf("create backup record: %w", err)
	}
	return nil
}

const backupColumns = `id, filename, label, size_bytes, sha256, status, table_counts, created_by, created_at`

func scanBackup(row rowScanner) (BackupRecord, error) {
	var record BackupRecord
	var counts []byte
	err := row.Scan(&record.ID, &record.Filename, &record.Label, &record.SizeBytes,
		&record.SHA256, &record.Status, &counts, &record.CreatedBy, &record.CreatedAt)
	if err != nil {
		return BackupRecord{}, err
	}
	if len(counts) > 0 {
		record.TableCounts = counts
	}
	return record, nil
}

// ListBackups returns backup metadata ordered newest first.
func (s *Store) ListBackups(ctx context.Context) ([]BackupRecord, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT `+backupColumns+` FROM backups ORDER BY created_at DESC, id DESC`)
	if err != nil {
		return nil, fmt.Errorf("list backups: %w", err)
	}
	defer rows.Close()
	records := make([]BackupRecord, 0, 8)
	for rows.Next() {
		record, scanErr := scanBackup(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan backup: %w", scanErr)
		}
		records = append(records, record)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate backups: %w", err)
	}
	return records, nil
}

// FindBackup returns one backup record by id.
func (s *Store) FindBackup(ctx context.Context, id string) (BackupRecord, error) {
	record, err := scanBackup(s.pool.QueryRow(ctx,
		`SELECT `+backupColumns+` FROM backups WHERE id = $1`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return BackupRecord{}, ErrBackupNotFound
	}
	if err != nil {
		return BackupRecord{}, fmt.Errorf("find backup: %w", err)
	}
	return record, nil
}

// RetentionSettings holds the configurable retention policy. Audit events are
// never physically deleted because login_events is an append-only hash chain;
// audit_days is reported for planning and cleanup reporting only.
type RetentionSettings struct {
	AuditDays        int       `json:"audit_days"`
	SessionsDays     int       `json:"sessions_days"`
	TasksDays        int       `json:"tasks_days"`
	ApprovalsDays    int       `json:"approvals_days"`
	BackupsDays      int       `json:"backups_days"`
	BackupKeepCount  int       `json:"backup_keep_count"`
	CleanupEnabled   bool      `json:"cleanup_enabled"`
	UpdatedBy        string    `json:"updated_by"`
	UpdatedAt        time.Time `json:"updated_at"`
}

// DefaultRetentionSettings returns the built-in policy used before any update.
func DefaultRetentionSettings() RetentionSettings {
	return RetentionSettings{
		AuditDays:       365,
		SessionsDays:    30,
		TasksDays:       180,
		ApprovalsDays:   365,
		BackupsDays:     90,
		BackupKeepCount: 10,
		CleanupEnabled:  false,
	}
}

// GetRetention returns the retention policy, falling back to defaults when the
// settings row has not been created yet.
func (s *Store) GetRetention(ctx context.Context) (RetentionSettings, error) {
	settings := DefaultRetentionSettings()
	err := s.pool.QueryRow(ctx,
		`SELECT audit_days, sessions_days, tasks_days, approvals_days, backups_days,
		        backup_keep_count, cleanup_enabled, updated_by, updated_at
		 FROM retention_settings WHERE id = 1`).Scan(
		&settings.AuditDays, &settings.SessionsDays, &settings.TasksDays,
		&settings.ApprovalsDays, &settings.BackupsDays, &settings.BackupKeepCount,
		&settings.CleanupEnabled, &settings.UpdatedBy, &settings.UpdatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return settings, nil
	}
	if err != nil {
		return RetentionSettings{}, fmt.Errorf("get retention settings: %w", err)
	}
	return settings, nil
}

// SaveRetention upserts the retention policy.
func (s *Store) SaveRetention(ctx context.Context, settings RetentionSettings, updatedBy string, now time.Time) (RetentionSettings, error) {
	now = now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	settings.UpdatedBy = updatedBy
	settings.UpdatedAt = now
	_, err := s.pool.Exec(ctx,
		`INSERT INTO retention_settings(id, audit_days, sessions_days, tasks_days, approvals_days,
		                               backups_days, backup_keep_count, cleanup_enabled, updated_by, updated_at)
		 VALUES(1, $1, $2, $3, $4, $5, $6, $7, $8, $9)
		 ON CONFLICT (id) DO UPDATE
		 SET audit_days = EXCLUDED.audit_days, sessions_days = EXCLUDED.sessions_days,
		     tasks_days = EXCLUDED.tasks_days, approvals_days = EXCLUDED.approvals_days,
		     backups_days = EXCLUDED.backups_days, backup_keep_count = EXCLUDED.backup_keep_count,
		     cleanup_enabled = EXCLUDED.cleanup_enabled, updated_by = EXCLUDED.updated_by,
		     updated_at = EXCLUDED.updated_at`,
		settings.AuditDays, settings.SessionsDays, settings.TasksDays, settings.ApprovalsDays,
		settings.BackupsDays, settings.BackupKeepCount, settings.CleanupEnabled, updatedBy, now)
	if err != nil {
		return RetentionSettings{}, fmt.Errorf("save retention settings: %w", err)
	}
	return settings, nil
}

// CleanupCounts reports how many rows a retention cleanup touched (or would
// touch in dry-run mode).
type CleanupCounts struct {
	SessionsDeleted          int64 `json:"sessions_deleted"`
	TasksDeleted             int64 `json:"tasks_deleted"`
	ApprovalsDeleted         int64 `json:"approvals_deleted"`
	BackupsDeleted           int64 `json:"backups_deleted"`
	AuditEventsOlderThanDays int64 `json:"audit_events_older_than_days"`
}

// CleanupMetadata applies the retention policy to sessions, terminal tasks,
// decided approvals and backup metadata. It never deletes audit events (the
// append-only hash chain must remain verifiable) and returns the backup
// records whose files the caller should remove from disk. In dry-run mode no
// rows are changed.
func (s *Store) CleanupMetadata(ctx context.Context, settings RetentionSettings, now time.Time, dryRun bool) (CleanupCounts, []BackupRecord, error) {
	now = now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	cutoff := func(days int) time.Time {
		return now.Add(-time.Duration(days) * 24 * time.Hour)
	}
	counts := CleanupCounts{}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return counts, nil, fmt.Errorf("begin retention cleanup: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	// Expired sessions.
	if dryRun {
		if err := tx.QueryRow(ctx,
			`SELECT count(*) FROM sessions WHERE expires_at < $1`, cutoff(settings.SessionsDays)).Scan(&counts.SessionsDeleted); err != nil {
			return counts, nil, fmt.Errorf("count sessions for cleanup: %w", err)
		}
	} else {
		tag, execErr := tx.Exec(ctx, `DELETE FROM sessions WHERE expires_at < $1`, cutoff(settings.SessionsDays))
		if execErr != nil {
			return counts, nil, fmt.Errorf("cleanup sessions: %w", execErr)
		}
		counts.SessionsDeleted = tag.RowsAffected()
	}

	// Terminal tasks.
	taskPredicate := `status IN ('completed','failed','cancelled') AND updated_at < $1`
	if dryRun {
		if err := tx.QueryRow(ctx,
			`SELECT count(*) FROM tasks WHERE `+taskPredicate, cutoff(settings.TasksDays)).Scan(&counts.TasksDeleted); err != nil {
			return counts, nil, fmt.Errorf("count tasks for cleanup: %w", err)
		}
	} else {
		tag, execErr := tx.Exec(ctx, `DELETE FROM tasks WHERE `+taskPredicate, cutoff(settings.TasksDays))
		if execErr != nil {
			return counts, nil, fmt.Errorf("cleanup tasks: %w", execErr)
		}
		counts.TasksDeleted = tag.RowsAffected()
	}

	// Decided approvals.
	approvalPredicate := `status IN ('approved','rejected') AND COALESCE(decided_at, created_at) < $1`
	if dryRun {
		if err := tx.QueryRow(ctx,
			`SELECT count(*) FROM approvals WHERE `+approvalPredicate, cutoff(settings.ApprovalsDays)).Scan(&counts.ApprovalsDeleted); err != nil {
			return counts, nil, fmt.Errorf("count approvals for cleanup: %w", err)
		}
	} else {
		tag, execErr := tx.Exec(ctx, `DELETE FROM approvals WHERE `+approvalPredicate, cutoff(settings.ApprovalsDays))
		if execErr != nil {
			return counts, nil, fmt.Errorf("cleanup approvals: %w", execErr)
		}
		counts.ApprovalsDeleted = tag.RowsAffected()
	}

	// Audit events are append-only: report how many are older than the policy
	// window but never delete them.
	if err := tx.QueryRow(ctx,
		`SELECT count(*) FROM login_events WHERE created_at < $1`, cutoff(settings.AuditDays)).Scan(&counts.AuditEventsOlderThanDays); err != nil {
		return counts, nil, fmt.Errorf("count audit events for cleanup: %w", err)
	}

	// Backups: keep the newest backup_keep_count files and remove any older
	// than backups_days.
	rows, err := tx.Query(ctx,
		`SELECT `+backupColumns+` FROM backups ORDER BY created_at DESC, id DESC`)
	if err != nil {
		return counts, nil, fmt.Errorf("list backups for cleanup: %w", err)
	}
	allBackups := make([]BackupRecord, 0, 16)
	for rows.Next() {
		record, scanErr := scanBackup(rows)
		if scanErr != nil {
			rows.Close()
			return counts, nil, fmt.Errorf("scan backup for cleanup: %w", scanErr)
		}
		allBackups = append(allBackups, record)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return counts, nil, fmt.Errorf("iterate backups for cleanup: %w", err)
	}
	rows.Close()

	toDelete := make([]BackupRecord, 0, len(allBackups))
	backupCutoff := cutoff(settings.BackupsDays)
	for index, record := range allBackups {
		if index >= settings.BackupKeepCount || record.CreatedAt.Before(backupCutoff) {
			toDelete = append(toDelete, record)
		}
	}
	counts.BackupsDeleted = int64(len(toDelete))
	if !dryRun {
		for _, record := range toDelete {
			if _, err := tx.Exec(ctx, `DELETE FROM backups WHERE id = $1`, record.ID); err != nil {
				return counts, nil, fmt.Errorf("cleanup backup record %s: %w", record.ID, err)
			}
		}
	}
	if err := tx.Commit(ctx); err != nil {
		return counts, nil, fmt.Errorf("commit retention cleanup: %w", err)
	}
	if dryRun {
		// Dry run: no records were deleted; return the would-be list for
		// reporting but callers must not remove files.
		return counts, nil, nil
	}
	return counts, toDelete, nil
}
