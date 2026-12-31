package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"renamehub.local/control-plane/internal/auth"
)

var (
	// ErrUserNotFound is returned when a user does not exist.
	ErrUserNotFound = errors.New("user not found")
	// ErrSessionNotFound is returned when a session token is unknown or expired.
	ErrSessionNotFound = errors.New("session not found")
	// ErrSeatLimitExceeded is returned by CreateUserLimited when the account
	// count has already reached the license seat limit.
	ErrSeatLimitExceeded = errors.New("license seat limit reached")
)

// seatLimitLockKey serialises seat-limited account creation so concurrent
// provisioning requests cannot overshoot the license seat limit.
const seatLimitLockKey int64 = migrationLockKey + 2

// User is the persisted account model.
type User struct {
	ID           string
	Name         string
	DisplayName  string
	Role         string
	PasswordHash string
	CreatedAt    time.Time
}

// SessionInfo is an active session projected for the admin console. TokenHash
// is never serialized; PublicID is a non-reversible display identifier.
type SessionInfo struct {
	PublicID    string
	TokenHash   string
	UserName    string
	DisplayName string
	Role        string
	IP          string
	UserAgent   string
	OrganizationID string
	CreatedAt   time.Time
	ExpiresAt   time.Time
	LastSeenAt  time.Time
}

// Store wraps the PostgreSQL connection pool.
type Store struct {
	pool *pgxpool.Pool
}

// Open connects to PostgreSQL and verifies the connection.
func Open(ctx context.Context, databaseURL string) (*Store, error) {
	poolConfig, err := pgxpool.ParseConfig(databaseURL)
	if err != nil {
		return nil, fmt.Errorf("parse database url: %w", err)
	}
	poolConfig.MaxConns = 10
	poolConfig.MinConns = 1
	poolConfig.MaxConnLifetime = time.Hour
	poolConfig.MaxConnIdleTime = 30 * time.Minute
	poolConfig.ConnConfig.ConnectTimeout = 5 * time.Second

	pool, err := pgxpool.NewWithConfig(ctx, poolConfig)
	if err != nil {
		return nil, fmt.Errorf("create database pool: %w", err)
	}
	if err := pool.Ping(ctx); err != nil {
		pool.Close()
		return nil, fmt.Errorf("ping database: %w", err)
	}
	return &Store{pool: pool}, nil
}

// Close shuts down the pool.
func (s *Store) Close() {
	if s != nil && s.pool != nil {
		s.pool.Close()
	}
}

// Ping verifies database availability.
func (s *Store) Ping(ctx context.Context) error {
	return s.pool.Ping(ctx)
}

// migrationLockKey serialises schema migrations across server instances.
const migrationLockKey int64 = 2026123002

// Migrate creates and upgrades the control-plane schema. It is intentionally
// idempotent and safe to run against databases created by earlier releases:
// legacy login_events rows are preserved and their hash chain is backfilled.
func (s *Store) Migrate(ctx context.Context) error {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return fmt.Errorf("begin migration: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	if _, err := tx.Exec(ctx, `SELECT pg_advisory_xact_lock($1)`, migrationLockKey); err != nil {
		return fmt.Errorf("lock migration: %w", err)
	}

	statements := []string{
		`CREATE TABLE IF NOT EXISTS users (
			id TEXT PRIMARY KEY,
			name TEXT NOT NULL UNIQUE,
			display_name TEXT NOT NULL,
			role TEXT NOT NULL,
			password_hash TEXT NOT NULL,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE TABLE IF NOT EXISTS sessions (
			token_hash TEXT PRIMARY KEY,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			expires_at TIMESTAMPTZ NOT NULL,
			last_seen_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS sessions_user_id_idx ON sessions(user_id)`,
		`CREATE INDEX IF NOT EXISTS sessions_expires_at_idx ON sessions(expires_at)`,
		`ALTER TABLE sessions ADD COLUMN IF NOT EXISTS ip TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE sessions ADD COLUMN IF NOT EXISTS user_agent TEXT NOT NULL DEFAULT ''`,
		`CREATE TABLE IF NOT EXISTS login_events (
			id BIGSERIAL PRIMARY KEY,
			user_name TEXT NOT NULL,
			event TEXT NOT NULL,
			ip TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS login_events_created_at_idx ON login_events(created_at DESC)`,
		`ALTER TABLE login_events ADD COLUMN IF NOT EXISTS target TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE login_events ADD COLUMN IF NOT EXISTS prev_hash TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE login_events ADD COLUMN IF NOT EXISTS hash TEXT NOT NULL DEFAULT ''`,
		`CREATE TABLE IF NOT EXISTS login_attempts (
			account_key TEXT PRIMARY KEY,
			failed_count INTEGER NOT NULL DEFAULT 0,
			locked_until TIMESTAMPTZ,
			last_failed_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE TABLE IF NOT EXISTS agents (
			id TEXT PRIMARY KEY,
			name TEXT NOT NULL UNIQUE,
			description TEXT NOT NULL DEFAULT '',
			status TEXT NOT NULL DEFAULT 'pending',
			registration_code_hash TEXT NOT NULL,
			registration_code_prefix TEXT NOT NULL,
			registration_code_expires_at TIMESTAMPTZ NOT NULL,
			registration_code_used_at TIMESTAMPTZ,
			token_hash TEXT NOT NULL DEFAULT '',
			token_prefix TEXT NOT NULL DEFAULT '',
			created_by TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			registered_at TIMESTAMPTZ,
			last_seen_at TIMESTAMPTZ,
			revoked_at TIMESTAMPTZ,
			revoked_by TEXT NOT NULL DEFAULT ''
		)`,
		`CREATE UNIQUE INDEX IF NOT EXISTS agents_registration_code_hash_idx ON agents(registration_code_hash)`,
		`CREATE UNIQUE INDEX IF NOT EXISTS agents_token_hash_idx ON agents(token_hash) WHERE token_hash <> ''`,
		// Migrations and backfills need to update legacy rows, so remove the
		// append-only guard first and recreate it after the backfill.
		`DROP TRIGGER IF EXISTS login_events_append_only ON login_events`,
	}
	statements = append(statements, enterpriseSchemaStatements()...)
	for _, statement := range statements {
		if _, err := tx.Exec(ctx, statement); err != nil {
			return fmt.Errorf("apply migration: %w", err)
		}
	}
	if err := backfillAuditChain(ctx, tx); err != nil {
		return err
	}
	appendOnlyStatements := []string{
		`CREATE OR REPLACE FUNCTION login_events_append_only() RETURNS trigger AS $$
		BEGIN
			RAISE EXCEPTION 'login_events is append-only' USING ERRCODE = '55000';
		END;
		$$ LANGUAGE plpgsql`,
		`CREATE TRIGGER login_events_append_only
		 BEFORE UPDATE OR DELETE ON login_events
		 FOR EACH ROW EXECUTE FUNCTION login_events_append_only()`,
	}
	for _, statement := range appendOnlyStatements {
		if _, err := tx.Exec(ctx, statement); err != nil {
			return fmt.Errorf("apply audit append-only guard: %w", err)
		}
	}
	if err := tx.Commit(ctx); err != nil {
		return fmt.Errorf("commit migration: %w", err)
	}
	return nil
}

// backfillAuditChain computes hashes for login_events rows written before the
// hash chain existed. Rows that already have a hash are treated as anchors so
// the migration is idempotent.
func backfillAuditChain(ctx context.Context, tx pgx.Tx) error {
	rows, err := tx.Query(ctx,
		`SELECT id, user_name, event, target, ip, prev_hash, hash, created_at
		 FROM login_events ORDER BY id ASC`)
	if err != nil {
		return fmt.Errorf("read legacy audit events: %w", err)
	}
	type legacyRow struct {
		id        int64
		userName  string
		event     string
		target    string
		ip        string
		prevHash  string
		hash      string
		createdAt time.Time
	}
	legacy := make([]legacyRow, 0, 64)
	for rows.Next() {
		var row legacyRow
		if err := rows.Scan(&row.id, &row.userName, &row.event, &row.target,
			&row.ip, &row.prevHash, &row.hash, &row.createdAt); err != nil {
			rows.Close()
			return fmt.Errorf("scan legacy audit event: %w", err)
		}
		legacy = append(legacy, row)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return fmt.Errorf("iterate legacy audit events: %w", err)
	}
	rows.Close()

	prevHash := GenesisAuditHash
	for _, row := range legacy {
		if row.hash != "" {
			prevHash = row.hash
			continue
		}
		hash := ComputeAuditHash(prevHash, row.createdAt, row.userName, row.event, row.target, row.ip)
		if _, err := tx.Exec(ctx,
			`UPDATE login_events SET prev_hash = $2, hash = $3 WHERE id = $1`,
			row.id, prevHash, hash,
		); err != nil {
			return fmt.Errorf("backfill audit event %d: %w", row.id, err)
		}
		prevHash = hash
	}
	return nil
}

// CountUsers returns the number of accounts.
func (s *Store) CountUsers(ctx context.Context) (int, error) {
	var count int
	if err := s.pool.QueryRow(ctx, `SELECT count(*) FROM users`).Scan(&count); err != nil {
		return 0, fmt.Errorf("count users: %w", err)
	}
	return count, nil
}

// CountAdmins returns the number of accounts with the admin role. The server
// refuses to start without at least one administrator.
func (s *Store) CountAdmins(ctx context.Context) (int, error) {
	var count int
	if err := s.pool.QueryRow(ctx,
		`SELECT count(*) FROM users WHERE role = 'admin'`).Scan(&count); err != nil {
		return 0, fmt.Errorf("count admins: %w", err)
	}
	return count, nil
}

// CreateUser inserts an account with a bcrypt password hash.
func (s *Store) CreateUser(ctx context.Context, name, displayName, role, passwordHash string) (User, error) {
	return s.CreateUserLimited(ctx, name, displayName, role, passwordHash, 0)
}

// CreateUserLimited inserts an account with a bcrypt password hash only when
// the current account count is below seatLimit. seatLimit <= 0 means the seat
// limit is not enforced (unlicensed mode, expired/invalid license, or a limit
// of zero meaning unlimited). The count check and the insert run in a single
// transaction serialised by an advisory lock, so every account-creation path
// (admin POST /users, self-registration, OIDC/SAML/LDAP auto-provisioning)
// shares the same atomic enforcement and cannot overshoot the limit under
// concurrent requests.
func (s *Store) CreateUserLimited(ctx context.Context, name, displayName, role, passwordHash string, seatLimit int) (User, error) {
	id, err := auth.NewID()
	if err != nil {
		return User{}, err
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return User{}, fmt.Errorf("begin create user: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()
	if seatLimit > 0 {
		if _, err := tx.Exec(ctx, `SELECT pg_advisory_xact_lock($1)`, seatLimitLockKey); err != nil {
			return User{}, fmt.Errorf("lock seat limit: %w", err)
		}
		var existing int
		if err := tx.QueryRow(ctx, `SELECT count(*) FROM users`).Scan(&existing); err != nil {
			return User{}, fmt.Errorf("count users for seat limit: %w", err)
		}
		if existing >= seatLimit {
			return User{}, ErrSeatLimitExceeded
		}
	}
	var createdAt time.Time
	err = tx.QueryRow(
		ctx,
		`INSERT INTO users(id, name, display_name, role, password_hash)
		 VALUES($1, $2, $3, $4, $5)
		 RETURNING created_at`,
		id, name, displayName, role, passwordHash,
	).Scan(&createdAt)
	if err != nil {
		return User{}, fmt.Errorf("create user: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return User{}, fmt.Errorf("commit create user: %w", err)
	}
	return User{
		ID:           id,
		Name:         name,
		DisplayName:  displayName,
		Role:         role,
		PasswordHash: passwordHash,
		CreatedAt:    createdAt,
	}, nil
}

// FindUserByName finds an account by login name.
func (s *Store) FindUserByName(ctx context.Context, name string) (User, error) {
	var user User
	err := s.pool.QueryRow(
		ctx,
		`SELECT id, name, display_name, role, password_hash, created_at
		 FROM users WHERE name = $1`,
		name,
	).Scan(&user.ID, &user.Name, &user.DisplayName, &user.Role, &user.PasswordHash, &user.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, ErrUserNotFound
	}
	if err != nil {
		return User{}, fmt.Errorf("find user: %w", err)
	}
	return user, nil
}

// CreateSession stores a hashed session token together with its origin.
func (s *Store) CreateSession(ctx context.Context, userID, tokenHash string, expiresAt time.Time, ip, userAgent string) error {
	_, err := s.pool.Exec(
		ctx,
		`INSERT INTO sessions(token_hash, user_id, expires_at, ip, user_agent)
		 VALUES($1, $2, $3, $4, $5)`,
		tokenHash, userID, expiresAt, ip, userAgent,
	)
	if err != nil {
		return fmt.Errorf("create session: %w", err)
	}
	return nil
}

// FindSessionUser resolves an active session to its user.
func (s *Store) FindSessionUser(ctx context.Context, tokenHash string) (User, error) {
	var user User
	err := s.pool.QueryRow(
		ctx,
		`SELECT u.id, u.name, u.display_name, u.role, u.password_hash, u.created_at
		 FROM sessions s
		 JOIN users u ON u.id = s.user_id
		 WHERE s.token_hash = $1 AND s.expires_at > now()`,
		tokenHash,
	).Scan(&user.ID, &user.Name, &user.DisplayName, &user.Role, &user.PasswordHash, &user.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, ErrSessionNotFound
	}
	if err != nil {
		return User{}, fmt.Errorf("find session: %w", err)
	}
	return user, nil
}

// DeleteSession invalidates a session token.
func (s *Store) DeleteSession(ctx context.Context, tokenHash string) error {
	if _, err := s.pool.Exec(ctx, `DELETE FROM sessions WHERE token_hash = $1`, tokenHash); err != nil {
		return fmt.Errorf("delete session: %w", err)
	}
	return nil
}

// SetSessionOrganization associates an existing session with an organization.
// An empty organizationID clears the association.
func (s *Store) SetSessionOrganization(ctx context.Context, tokenHash, organizationID string) error {
	if _, err := s.pool.Exec(ctx,
		`UPDATE sessions SET organization_id = $2 WHERE token_hash = $1`,
		tokenHash, organizationID); err != nil {
		return fmt.Errorf("set session organization: %w", err)
	}
	return nil
}

// TouchSession refreshes the last-seen timestamp for an active session.
func (s *Store) TouchSession(ctx context.Context, tokenHash string) error {
	if _, err := s.pool.Exec(ctx,
		`UPDATE sessions SET last_seen_at = now() WHERE token_hash = $1`, tokenHash); err != nil {
		return fmt.Errorf("touch session: %w", err)
	}
	return nil
}

// ListUsers returns every account ordered by creation time.
func (s *Store) ListUsers(ctx context.Context) ([]User, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT id, name, display_name, role, created_at FROM users ORDER BY created_at`)
	if err != nil {
		return nil, fmt.Errorf("list users: %w", err)
	}
	defer rows.Close()
	users := make([]User, 0, 8)
	for rows.Next() {
		var user User
		if err := rows.Scan(&user.ID, &user.Name, &user.DisplayName, &user.Role, &user.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan user: %w", err)
		}
		users = append(users, user)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate users: %w", err)
	}
	return users, nil
}

// ListSessions returns unexpired sessions ordered by most recent activity.
func (s *Store) ListSessions(ctx context.Context) ([]SessionInfo, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT s.token_hash, u.name, u.display_name, u.role, s.ip, s.user_agent, s.organization_id,
		        s.created_at, s.expires_at, s.last_seen_at
		 FROM sessions s
		 JOIN users u ON u.id = s.user_id
		 WHERE s.expires_at > now()
		 ORDER BY s.last_seen_at DESC`)
	if err != nil {
		return nil, fmt.Errorf("list sessions: %w", err)
	}
	defer rows.Close()
	sessions := make([]SessionInfo, 0, 8)
	for rows.Next() {
		var session SessionInfo
		if err := rows.Scan(&session.TokenHash, &session.UserName, &session.DisplayName,
			&session.Role, &session.IP, &session.UserAgent, &session.OrganizationID,
			&session.CreatedAt, &session.ExpiresAt, &session.LastSeenAt); err != nil {
			return nil, fmt.Errorf("scan session: %w", err)
		}
		session.PublicID = auth.SessionPublicID(session.TokenHash)
		sessions = append(sessions, session)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate sessions: %w", err)
	}
	return sessions, nil
}

// UpdateUserPassword replaces an account password hash.
func (s *Store) UpdateUserPassword(ctx context.Context, userID, passwordHash string) error {
	tag, err := s.pool.Exec(ctx,
		`UPDATE users SET password_hash = $2 WHERE id = $1`, userID, passwordHash)
	if err != nil {
		return fmt.Errorf("update user password: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrUserNotFound
	}
	return nil
}

// DeleteUserSessions revokes every active session belonging to an account.
// Used after an administrator password reset so stolen tokens stop working.
func (s *Store) DeleteUserSessions(ctx context.Context, userID string) error {
	if _, err := s.pool.Exec(ctx,
		`DELETE FROM sessions WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete user sessions: %w", err)
	}
	return nil
}

// FindUserByID looks up an account by its opaque id.
func (s *Store) FindUserByID(ctx context.Context, userID string) (User, error) {
	var user User
	err := s.pool.QueryRow(
		ctx,
		`SELECT id, name, display_name, role, password_hash, created_at
		 FROM users WHERE id = $1`,
		userID,
	).Scan(&user.ID, &user.Name, &user.DisplayName, &user.Role, &user.PasswordHash, &user.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return User{}, ErrUserNotFound
	}
	if err != nil {
		return User{}, fmt.Errorf("find user by id: %w", err)
	}
	return user, nil
}
