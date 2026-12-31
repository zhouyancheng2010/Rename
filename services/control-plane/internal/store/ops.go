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
	"mfa_recovery_codes",
	"webauthn_credentials",
	"auth_providers",
}

// restoreInsertOrder lists the metadata tables restored from a backup in
// parent-before-child order. login_events (the append-only audit hash chain)
// is deliberately excluded so a restore can never rewrite audit history.
var restoreInsertOrder = []string{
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

// restoreDeleteOrder clears metadata tables child-before-parent before rows
// from the backup are inserted. Ephemeral MFA challenges and SSO exchange
// codes are cleared as well; sso_login_states carry no user reference.
var restoreDeleteOrder = []string{
	"catalog_versions",
	"catalog_items",
	"approvals",
	"tasks",
	"webauthn_credentials",
	"mfa_recovery_codes",
	"mfa_credentials",
	"auth_providers",
	"user_path_scopes",
	"organization_members",
	"organizations",
	"license_state",
	"retention_settings",
	"mfa_challenges",
	"sso_exchange_codes",
	"sessions",
	"agents",
	"users",
}

// ErrRestoreInvalid is returned when a backup document cannot be restored.
var ErrRestoreInvalid = errors.New("backup document is not restorable")

// ErrRestoreNoAdmin is returned when a backup does not contain any admin
// account; restoring it would leave the control plane unadministrable.
var ErrRestoreNoAdmin = errors.New("backup does not contain an administrator account")

// restoreColumnDefaults supplies values for columns that were added after a
// backup was taken (for example round-2 backups do not contain the round-3
// agent mTLS columns). RestoreMetadata uses INSERT ... SELECT * FROM
// json_populate_recordset, which yields NULL for missing JSON keys; without
// these defaults an older backup would fail on NOT NULL constraints. Keeping
// the defaults here preserves backward compatibility with backups produced by
// earlier releases while still failing and rolling back on genuinely
// incompatible documents (missing core columns, broken foreign keys).
var restoreColumnDefaults = map[string]map[string]any{
	"agents": {
		"owner_user_id":    "",
		"path_scopes":      []string{},
		"registered_roots": []string{},
		"mtls_fingerprint": "",
		"mtls_subject":     "",
		"mtls_san":         []string{},
		"mtls_bound_at":    nil,
	},
	"sessions": {
		"organization_id": "",
	},
	"webauthn_credentials": {
		"alg":    0,
		"aaguid": "",
	},
}

// injectRestoreDefaults adds missing columns with their defaults to every row
// of a backup table. Tables without added columns are returned unchanged; a
// malformed row array is returned unchanged so the insert reports the error.
func injectRestoreDefaults(table string, raw []byte) []byte {
	defaults := restoreColumnDefaults[table]
	if len(defaults) == 0 {
		return raw
	}
	var rows []map[string]json.RawMessage
	if err := json.Unmarshal(raw, &rows); err != nil {
		return raw
	}
	for index := range rows {
		if rows[index] == nil {
			rows[index] = map[string]json.RawMessage{}
		}
		for column, value := range defaults {
			if _, present := rows[index][column]; present {
				continue
			}
			encoded, err := json.Marshal(value)
			if err != nil {
				continue
			}
			rows[index][column] = encoded
		}
	}
	encoded, err := json.Marshal(rows)
	if err != nil {
		return raw
	}
	return encoded
}

// RestoreResult reports the outcome of a metadata restore.
type RestoreResult struct {
	Tables              map[string]int `json:"tables"`
	PreservedSession    bool           `json:"preserved_session"`
	AuditChainPreserved bool           `json:"audit_chain_preserved"`
	RestoredAt          time.Time      `json:"restored_at"`
}

// RestoreMetadata restores the metadata tables from a validated backup inside
// a single transaction. Only tables in restoreInsertOrder are touched;
// login_events (the audit chain) is never modified. The current admin session
// identified by preserveSessionTokenHash is preserved so the operator who
// triggered the restore stays logged in. On any error the transaction rolls
// back and the database is left untouched.
func (s *Store) RestoreMetadata(ctx context.Context, tables map[string]json.RawMessage, preserveSessionTokenHash string, now time.Time) (RestoreResult, error) {
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC().Truncate(time.Microsecond)
	allowed := make(map[string]bool, len(restoreInsertOrder))
	for _, table := range restoreInsertOrder {
		allowed[table] = true
	}
	for table := range tables {
		if !allowed[table] {
			return RestoreResult{}, fmt.Errorf("%w: unknown table %q", ErrRestoreInvalid, table)
		}
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return RestoreResult{}, fmt.Errorf("begin restore: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()
	// Serialise restores so two operators cannot interleave.
	if _, err := tx.Exec(ctx, `SELECT pg_advisory_xact_lock($1)`, migrationLockKey+1); err != nil {
		return RestoreResult{}, fmt.Errorf("lock restore: %w", err)
	}
	type sessionRow struct {
		tokenHash      string
		userID         string
		createdAt      time.Time
		expiresAt      time.Time
		lastSeenAt     time.Time
		ip             string
		userAgent      string
		organizationID string
	}
	var preserved sessionRow
	hasPreserved := false
	if preserveSessionTokenHash != "" {
		err := tx.QueryRow(ctx,
			`SELECT token_hash, user_id, created_at, expires_at, last_seen_at, ip, user_agent, organization_id
			 FROM sessions WHERE token_hash = $1`, preserveSessionTokenHash).
			Scan(&preserved.tokenHash, &preserved.userID, &preserved.createdAt, &preserved.expiresAt,
				&preserved.lastSeenAt, &preserved.ip, &preserved.userAgent, &preserved.organizationID)
		if err == nil {
			hasPreserved = true
		} else if !errors.Is(err, pgx.ErrNoRows) {
			return RestoreResult{}, fmt.Errorf("snapshot current session: %w", err)
		}
	}
	for _, table := range restoreDeleteOrder {
		if _, err := tx.Exec(ctx, `DELETE FROM `+table); err != nil {
			return RestoreResult{}, fmt.Errorf("clear table %s: %w", table, err)
		}
	}
	result := RestoreResult{
		Tables:              make(map[string]int, len(restoreInsertOrder)),
		AuditChainPreserved: true,
		RestoredAt:          now,
	}
	for _, table := range restoreInsertOrder {
		raw, present := tables[table]
		if !present {
			result.Tables[table] = 0
			continue
		}
		trimmed := bytes.TrimSpace(raw)
		if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
			result.Tables[table] = 0
			continue
		}
		if trimmed[0] != '[' {
			return RestoreResult{}, fmt.Errorf("%w: table %q is not a JSON array", ErrRestoreInvalid, table)
		}
		normalized := injectRestoreDefaults(table, trimmed)
		insertSQL := fmt.Sprintf(
			`INSERT INTO %s SELECT * FROM json_populate_recordset(NULL::%s, $1::json)`, table, table)
		tag, execErr := tx.Exec(ctx, insertSQL, string(normalized))
		if execErr != nil {
			return RestoreResult{}, fmt.Errorf("restore table %s: %w", table, execErr)
		}
		result.Tables[table] = int(tag.RowsAffected())
	}
	if hasPreserved {
		tag, restoreErr := tx.Exec(ctx,
			`INSERT INTO sessions(token_hash, user_id, created_at, expires_at, last_seen_at, ip, user_agent, organization_id)
			 SELECT $1, $2, $3, $4, $5, $6, $7, $8 WHERE EXISTS(SELECT 1 FROM users WHERE id = $2)
			 ON CONFLICT (token_hash) DO UPDATE
			 SET expires_at = GREATEST(sessions.expires_at, EXCLUDED.expires_at),
			     last_seen_at = EXCLUDED.last_seen_at`,
			preserved.tokenHash, preserved.userID, preserved.createdAt, preserved.expiresAt,
			preserved.lastSeenAt, preserved.ip, preserved.userAgent, preserved.organizationID)
		if restoreErr != nil {
			return RestoreResult{}, fmt.Errorf("preserve current session: %w", restoreErr)
		}
		result.PreservedSession = tag.RowsAffected() > 0
	}
	var adminCount int
	if err := tx.QueryRow(ctx, `SELECT count(*) FROM users WHERE role = 'admin'`).Scan(&adminCount); err != nil {
		return RestoreResult{}, fmt.Errorf("verify restored administrators: %w", err)
	}
	if adminCount == 0 {
		return RestoreResult{}, ErrRestoreNoAdmin
	}
	if err := tx.Commit(ctx); err != nil {
		return RestoreResult{}, fmt.Errorf("commit restore: %w", err)
	}
	return result, nil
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
	MFAChallengesDeleted     int64 `json:"mfa_challenges_deleted"`
	LoginAttemptsDeleted     int64 `json:"login_attempts_deleted"`
	SSOStatesDeleted         int64 `json:"sso_states_deleted"`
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

	// Expired ephemeral rows: MFA login challenges, SSO login states and
	// exchange codes, and stale login-attempt counters older than the session
	// retention window. None of these are audit records.
	ephemeral := []struct {
		name    string
		pred    string
		cutoff  time.Time
		counter *int64
	}{
		{"mfa_challenges", `expires_at < $1`, now, &counts.MFAChallengesDeleted},
		{"sso_login_states", `expires_at < $1`, now, &counts.SSOStatesDeleted},
		{"sso_exchange_codes", `expires_at < $1`, now, &counts.SSOStatesDeleted},
		{"login_attempts", `updated_at < $1`, cutoff(settings.SessionsDays), &counts.LoginAttemptsDeleted},
	}
	for _, item := range ephemeral {
		if dryRun {
			var count int64
			if err := tx.QueryRow(ctx,
				`SELECT count(*) FROM `+item.name+` WHERE `+item.pred, item.cutoff).Scan(&count); err != nil {
				return counts, nil, fmt.Errorf("count %s for cleanup: %w", item.name, err)
			}
			*item.counter += count
			continue
		}
		tag, execErr := tx.Exec(ctx,
			`DELETE FROM `+item.name+` WHERE `+item.pred, item.cutoff)
		if execErr != nil {
			return counts, nil, fmt.Errorf("cleanup %s: %w", item.name, execErr)
		}
		*item.counter += tag.RowsAffected()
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
