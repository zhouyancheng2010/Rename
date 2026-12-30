package store

import (
	"context"
	"errors"
	"fmt"
	"net/url"
	"os"
	"strings"
	"sync"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
)

// integrationDatabaseURL returns RH_TEST_DATABASE_URL only when it points at a
// dedicated test database. Integration tests reset the public schema, so they
// refuse to run against anything whose name does not contain "test".
func integrationDatabaseURL(t *testing.T) string {
	t.Helper()
	raw := strings.TrimSpace(os.Getenv("RH_TEST_DATABASE_URL"))
	if raw == "" {
		t.Skip("RH_TEST_DATABASE_URL is not set; skipping PostgreSQL integration tests")
	}
	parsed, err := url.Parse(raw)
	if err != nil {
		t.Fatalf("parse RH_TEST_DATABASE_URL: %v", err)
	}
	databaseName := strings.TrimPrefix(parsed.Path, "/")
	if !strings.Contains(strings.ToLower(databaseName), "test") {
		t.Fatalf("refusing to reset non-test database %q", databaseName)
	}
	return raw
}

func resetIntegrationSchema(t *testing.T, ctx context.Context, s *Store) {
	t.Helper()
	statements := []string{
		`DROP TABLE IF EXISTS catalog_versions CASCADE`,
		`DROP TABLE IF EXISTS catalog_items CASCADE`,
		`DROP TABLE IF EXISTS approvals CASCADE`,
		`DROP TABLE IF EXISTS tasks CASCADE`,
		`DROP TABLE IF EXISTS backups CASCADE`,
		`DROP TABLE IF EXISTS retention_settings CASCADE`,
		`DROP TABLE IF EXISTS mfa_challenges CASCADE`,
		`DROP TABLE IF EXISTS mfa_credentials CASCADE`,
		`DROP TABLE IF EXISTS mfa_recovery_codes CASCADE`,
		`DROP TABLE IF EXISTS webauthn_credentials CASCADE`,
		`DROP TABLE IF EXISTS sso_login_states CASCADE`,
		`DROP TABLE IF EXISTS sso_exchange_codes CASCADE`,
		`DROP TABLE IF EXISTS auth_providers CASCADE`,
		`DROP TABLE IF EXISTS license_state CASCADE`,
		`DROP TABLE IF EXISTS organization_members CASCADE`,
		`DROP TABLE IF EXISTS organizations CASCADE`,
		`DROP TABLE IF EXISTS user_path_scopes CASCADE`,
		`DROP TABLE IF EXISTS agents CASCADE`,
		`DROP TABLE IF EXISTS login_attempts CASCADE`,
		`DROP TABLE IF EXISTS login_events CASCADE`,
		`DROP TABLE IF EXISTS sessions CASCADE`,
		`DROP TABLE IF EXISTS users CASCADE`,
		`DROP FUNCTION IF EXISTS login_events_append_only() CASCADE`,
	}
	for _, statement := range statements {
		if _, err := s.pool.Exec(ctx, statement); err != nil {
			t.Fatalf("reset test schema: %v", err)
		}
	}
}

func openIntegrationStore(t *testing.T) (*Store, context.Context) {
	t.Helper()
	ctx := context.Background()
	s, err := Open(ctx, integrationDatabaseURL(t))
	if err != nil {
		t.Fatalf("open test database: %v", err)
	}
	t.Cleanup(s.Close)
	resetIntegrationSchema(t, ctx, s)
	return s, ctx
}

func TestIntegrationMigrateLegacyAuditData(t *testing.T) {
	s, ctx := openIntegrationStore(t)

	// Recreate the pre-RBAC/pre-hash-chain schema and seed legacy rows.
	legacyStatements := []string{
		`CREATE TABLE users (
			id TEXT PRIMARY KEY,
			name TEXT NOT NULL UNIQUE,
			display_name TEXT NOT NULL,
			role TEXT NOT NULL,
			password_hash TEXT NOT NULL,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE TABLE sessions (
			token_hash TEXT PRIMARY KEY,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			expires_at TIMESTAMPTZ NOT NULL,
			last_seen_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE TABLE login_events (
			id BIGSERIAL PRIMARY KEY,
			user_name TEXT NOT NULL,
			event TEXT NOT NULL,
			ip TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`INSERT INTO users(id, name, display_name, role, password_hash) VALUES
			('legacy-admin', 'admin', 'Administrator', 'admin', 'legacy-hash'),
			('legacy-operator', 'operator1', 'Operator', 'operator', 'legacy-hash')`,
		`INSERT INTO login_events(user_name, event, ip, created_at) VALUES
			('admin', 'login_success', '127.0.0.1', '2026-12-28T07:37:13.997798Z'),
			('admin', 'login_failed', '127.0.0.1', '2026-12-28T07:38:00.123456Z'),
			('admin', 'logout', '127.0.0.1', '2026-12-28T07:39:00Z')`,
	}
	for _, statement := range legacyStatements {
		if _, err := s.pool.Exec(ctx, statement); err != nil {
			t.Fatalf("seed legacy schema: %v", err)
		}
	}

	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("migrate legacy database: %v", err)
	}

	var total, hashed int
	if err := s.pool.QueryRow(ctx,
		`SELECT count(*), count(*) FILTER (WHERE hash <> '' AND prev_hash <> '') FROM login_events`).Scan(&total, &hashed); err != nil {
		t.Fatalf("inspect migrated rows: %v", err)
	}
	if total != 3 || hashed != 3 {
		t.Fatalf("expected 3 backfilled rows, got total=%d hashed=%d", total, hashed)
	}
	verify, err := s.VerifyAuditChain(ctx)
	if err != nil {
		t.Fatalf("verify migrated chain: %v", err)
	}
	if !verify.Valid || verify.Total != 3 || verify.Verified != 3 {
		t.Fatalf("legacy chain should be valid after backfill: %+v", verify)
	}
	var firstPrev, firstTarget string
	if err := s.pool.QueryRow(ctx,
		`SELECT prev_hash, target FROM login_events WHERE id = 1`).Scan(&firstPrev, &firstTarget); err != nil {
		t.Fatalf("inspect first legacy row: %v", err)
	}
	if firstPrev != GenesisAuditHash || firstTarget != "" {
		t.Fatalf("unexpected first legacy row: prev=%q target=%q", firstPrev, firstTarget)
	}

	// New appends continue the backfilled chain.
	appended, err := s.RecordAuditEvent(ctx, AuditEventInput{
		UserName: "admin",
		Event:    "user_created",
		Target:   "operator1",
		IP:       "127.0.0.1",
	})
	if err != nil {
		t.Fatalf("append after migration: %v", err)
	}
	if appended.PrevHash != verify.HeadHash {
		t.Fatalf("new event did not link to legacy head: %q vs %q", appended.PrevHash, verify.HeadHash)
	}
	verify, err = s.VerifyAuditChain(ctx)
	if err != nil {
		t.Fatalf("verify extended chain: %v", err)
	}
	if !verify.Valid || verify.Total != 4 || verify.HeadHash != appended.Hash {
		t.Fatalf("extended chain invalid: %+v", verify)
	}

	// Append-only guard blocks UPDATE and DELETE.
	if _, err := s.pool.Exec(ctx, `UPDATE login_events SET event = 'tampered' WHERE id = 1`); err == nil {
		t.Fatal("UPDATE on login_events must be rejected")
	} else if !strings.Contains(err.Error(), "append-only") {
		t.Fatalf("unexpected UPDATE error: %v", err)
	}
	if _, err := s.pool.Exec(ctx, `DELETE FROM login_events WHERE id = 1`); err == nil {
		t.Fatal("DELETE on login_events must be rejected")
	} else if !strings.Contains(err.Error(), "append-only") {
		t.Fatalf("unexpected DELETE error: %v", err)
	}

	// Re-running the migration is idempotent and keeps the chain intact.
	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("second migration failed: %v", err)
	}
	verify, err = s.VerifyAuditChain(ctx)
	if err != nil {
		t.Fatalf("verify after second migration: %v", err)
	}
	if !verify.Valid || verify.Total != 4 {
		t.Fatalf("chain changed after second migration: %+v", verify)
	}
	if _, err := s.pool.Exec(ctx, `DELETE FROM login_events WHERE id = 1`); err == nil {
		t.Fatal("append-only trigger should be recreated after migration")
	}

	admins, err := s.CountAdmins(ctx)
	if err != nil {
		t.Fatalf("count admins: %v", err)
	}
	if admins != 1 {
		t.Fatalf("expected 1 admin, got %d", admins)
	}
	users, err := s.CountUsers(ctx)
	if err != nil || users != 2 {
		t.Fatalf("expected 2 users, got %d (err=%v)", users, err)
	}
}

func TestIntegrationAuditChainConcurrentAppends(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("migrate: %v", err)
	}

	const appendCount = 24
	var waitGroup sync.WaitGroup
	errChannel := make(chan error, appendCount)
	for index := 0; index < appendCount; index++ {
		waitGroup.Add(1)
		go func(index int) {
			defer waitGroup.Done()
			_, err := s.RecordAuditEvent(ctx, AuditEventInput{
				UserName: fmt.Sprintf("user-%02d", index),
				Event:    "concurrent_event",
				Target:   fmt.Sprintf("target-%02d", index),
				IP:       "127.0.0.1",
			})
			if err != nil {
				errChannel <- err
			}
		}(index)
	}
	waitGroup.Wait()
	close(errChannel)
	for err := range errChannel {
		t.Fatalf("concurrent append failed: %v", err)
	}

	verify, err := s.VerifyAuditChain(ctx)
	if err != nil {
		t.Fatalf("verify concurrent chain: %v", err)
	}
	if !verify.Valid || verify.Total != appendCount || verify.Verified != appendCount {
		t.Fatalf("concurrent chain invalid: %+v", verify)
	}
	events, err := s.ListAuditEvents(ctx, 200)
	if err != nil {
		t.Fatalf("list concurrent events: %v", err)
	}
	if len(events) != appendCount {
		t.Fatalf("expected %d events, got %d", appendCount, len(events))
	}
	for index := 1; index < len(events); index++ {
		if events[index].ID >= events[index-1].ID {
			t.Fatalf("audit list is not newest-first: %d then %d", events[index-1].ID, events[index].ID)
		}
	}

	// Disable the append-only guard in the test database only, tamper with one
	// event, and confirm verification reports the exact first invalid position.
	var tamperedID int64
	if err := s.pool.QueryRow(ctx,
		`SELECT id FROM login_events ORDER BY id ASC OFFSET 10 LIMIT 1`).Scan(&tamperedID); err != nil {
		t.Fatalf("select tamper target: %v", err)
	}
	if _, err := s.pool.Exec(ctx, `ALTER TABLE login_events DISABLE TRIGGER login_events_append_only`); err != nil {
		t.Fatalf("disable trigger: %v", err)
	}
	if _, err := s.pool.Exec(ctx,
		`UPDATE login_events SET target = 'tampered' WHERE id = $1`, tamperedID); err != nil {
		t.Fatalf("tamper event: %v", err)
	}
	if _, err := s.pool.Exec(ctx, `ALTER TABLE login_events ENABLE TRIGGER login_events_append_only`); err != nil {
		t.Fatalf("enable trigger: %v", err)
	}
	tamperedVerify, err := s.VerifyAuditChain(ctx)
	if err != nil {
		t.Fatalf("verify tampered chain: %v", err)
	}
	if tamperedVerify.Valid {
		t.Fatal("tampered chain must be invalid")
	}
	if tamperedVerify.FirstInvalidID != tamperedID || tamperedVerify.FirstInvalidIndex != 11 || tamperedVerify.Reason != "hash mismatch" {
		t.Fatalf("unexpected tampered verification: %+v", tamperedVerify)
	}
	if tamperedVerify.Verified != 10 {
		t.Fatalf("expected 10 verified entries before tamper, got %d", tamperedVerify.Verified)
	}
}

func TestIntegrationLoginAttempts(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("migrate: %v", err)
	}
	now := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)

	status, err := s.LoginLockStatus(ctx, "admin", now)
	if err != nil || status.Locked || status.FailedCount != 0 {
		t.Fatalf("unexpected initial status: %+v err=%v", status, err)
	}
	for attempt := 1; attempt <= 4; attempt++ {
		result, err := s.RecordLoginFailure(ctx, "admin", now, 5, 15*time.Minute)
		if err != nil {
			t.Fatalf("record failure %d: %v", attempt, err)
		}
		if result.FailedCount != attempt || result.Locked {
			t.Fatalf("unexpected failure result %d: %+v", attempt, result)
		}
	}
	locked, err := s.RecordLoginFailure(ctx, "admin", now, 5, 15*time.Minute)
	if err != nil {
		t.Fatalf("record threshold failure: %v", err)
	}
	if !locked.Locked || locked.FailedCount != 5 || locked.RetryAfter != 15*time.Minute {
		t.Fatalf("expected lock on fifth failure: %+v", locked)
	}
	expectedUntil := now.Add(15 * time.Minute)
	if !locked.LockedUntil.Equal(expectedUntil) {
		t.Fatalf("unexpected locked_until: %v", locked.LockedUntil)
	}
	status, err = s.LoginLockStatus(ctx, "admin", now.Add(time.Minute))
	if err != nil || !status.Locked || status.FailedCount != 5 {
		t.Fatalf("expected active lock: %+v err=%v", status, err)
	}
	if status.RetryAfter != 14*time.Minute {
		t.Fatalf("unexpected retry after: %v", status.RetryAfter)
	}

	// An attempt during an active lock must not extend the lock.
	repeated, err := s.RecordLoginFailure(ctx, "admin", now.Add(time.Minute), 5, 15*time.Minute)
	if err != nil {
		t.Fatalf("record failure during lock: %v", err)
	}
	if !repeated.Locked || !repeated.LockedUntil.Equal(expectedUntil) {
		t.Fatalf("active lock must not be extended: %+v", repeated)
	}

	// After expiry the counter starts over.
	afterExpiry := now.Add(16 * time.Minute)
	status, err = s.LoginLockStatus(ctx, "admin", afterExpiry)
	if err != nil || status.Locked {
		t.Fatalf("lock should have expired: %+v err=%v", status, err)
	}
	fresh, err := s.RecordLoginFailure(ctx, "admin", afterExpiry, 5, 15*time.Minute)
	if err != nil {
		t.Fatalf("record failure after expiry: %v", err)
	}
	if fresh.FailedCount != 1 || fresh.Locked {
		t.Fatalf("counter should reset after expiry: %+v", fresh)
	}

	if err := s.ClearLoginFailures(ctx, "admin"); err != nil {
		t.Fatalf("clear failures: %v", err)
	}
	status, err = s.LoginLockStatus(ctx, "admin", afterExpiry)
	if err != nil || status.Locked || status.FailedCount != 0 {
		t.Fatalf("failures were not cleared: %+v err=%v", status, err)
	}
}

func TestIntegrationAgents(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("migrate: %v", err)
	}
	now := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)
	rawCode, codeHash, codePrefix, err := auth.NewAgentRegistrationCode()
	if err != nil {
		t.Fatalf("generate registration code: %v", err)
	}

	agent, err := s.CreateAgent(ctx, "agent-win-01", "Windows endpoint", "admin",
		codeHash, codePrefix, now.Add(time.Hour))
	if err != nil {
		t.Fatalf("create agent: %v", err)
	}
	if !strings.HasPrefix(agent.ID, "agt_") || agent.Status != AgentStatusPending || agent.TokenPrefix != "" {
		t.Fatalf("unexpected created agent: %+v", agent)
	}
	_, duplicateHash, duplicatePrefix, err := auth.NewAgentRegistrationCode()
	if err != nil {
		t.Fatalf("generate duplicate-name registration code: %v", err)
	}
	if _, err := s.CreateAgent(ctx, "agent-win-01", "", "admin", duplicateHash, duplicatePrefix, now.Add(time.Hour)); !errors.Is(err, ErrAgentNameExists) {
		t.Fatalf("expected duplicate name error, got %v", err)
	}
	if found, err := s.FindAgentByName(ctx, "agent-win-01"); err != nil || found.ID != agent.ID {
		t.Fatalf("find agent by name: %+v err=%v", found, err)
	}
	agents, err := s.ListAgents(ctx)
	if err != nil || len(agents) != 1 {
		t.Fatalf("list agents: %+v err=%v", agents, err)
	}

	// Raw secrets are never stored; only digests and prefixes are.
	var storedCodeHash, storedTokenHash, storedCodePrefix string
	if err := s.pool.QueryRow(ctx,
		`SELECT registration_code_hash, registration_code_prefix, token_hash FROM agents WHERE id = $1`,
		agent.ID).Scan(&storedCodeHash, &storedCodePrefix, &storedTokenHash); err != nil {
		t.Fatalf("inspect agent secrets: %v", err)
	}
	if storedCodeHash == rawCode || storedCodeHash != auth.HashToken(rawCode) || storedCodePrefix != codePrefix {
		t.Fatalf("registration code was not stored as digest+prefix: hash=%q prefix=%q", storedCodeHash, storedCodePrefix)
	}
	if storedTokenHash != "" {
		t.Fatalf("pending agent should not have a token digest: %q", storedTokenHash)
	}

	rawToken, tokenHash, tokenPrefix, err := auth.NewAgentToken()
	if err != nil {
		t.Fatalf("generate agent token: %v", err)
	}
	if _, err := s.RegisterAgent(ctx, auth.HashToken("wrong-code"), tokenHash, tokenPrefix, now); !errors.Is(err, ErrRegistrationCodeInvalid) {
		t.Fatalf("expected invalid code error, got %v", err)
	}
	registered, err := s.RegisterAgent(ctx, codeHash, tokenHash, tokenPrefix, now)
	if err != nil {
		t.Fatalf("register agent: %v", err)
	}
	if registered.Status != AgentStatusActive || registered.TokenPrefix != tokenPrefix || registered.RegisteredAt == nil {
		t.Fatalf("unexpected registered agent: %+v", registered)
	}
	if _, err := s.RegisterAgent(ctx, codeHash, tokenHash, tokenPrefix, now); !errors.Is(err, ErrRegistrationCodeInvalid) {
		t.Fatalf("registration code must be one-time, got %v", err)
	}
	if err := s.pool.QueryRow(ctx, `SELECT token_hash FROM agents WHERE id = $1`, agent.ID).Scan(&storedTokenHash); err != nil {
		t.Fatalf("inspect token hash: %v", err)
	}
	if storedTokenHash == rawToken || storedTokenHash != auth.HashToken(rawToken) {
		t.Fatal("agent token must be stored only as a digest")
	}
	if found, err := s.FindAgentByTokenHash(ctx, tokenHash); err != nil || found.ID != agent.ID {
		t.Fatalf("find agent by token: %+v err=%v", found, err)
	}
	if err := s.TouchAgentLastSeen(ctx, agent.ID, now.Add(time.Minute)); err != nil {
		t.Fatalf("touch agent: %v", err)
	}
	if found, err := s.FindAgentByName(ctx, "agent-win-01"); err != nil || found.LastSeenAt == nil || !found.LastSeenAt.Equal(now.Add(time.Minute)) {
		t.Fatalf("last_seen_at was not updated: %+v err=%v", found, err)
	}

	revoked, changed, err := s.RevokeAgent(ctx, agent.ID, "admin", now.Add(2*time.Minute))
	if err != nil || !changed || revoked.Status != AgentStatusRevoked || revoked.RevokedBy != "admin" || revoked.RevokedAt == nil {
		t.Fatalf("unexpected revoke result: %+v changed=%v err=%v", revoked, changed, err)
	}
	again, changed, err := s.RevokeAgent(ctx, agent.ID, "admin", now.Add(3*time.Minute))
	if err != nil || changed || again.Status != AgentStatusRevoked {
		t.Fatalf("second revoke should be idempotent: %+v changed=%v err=%v", again, changed, err)
	}
	if _, _, err := s.RevokeAgent(ctx, "agt_missing", "admin", now); !errors.Is(err, ErrAgentNotFound) {
		t.Fatalf("expected not found for missing agent, got %v", err)
	}

	// A revoked agent cannot register and an expired code cannot be used.
	revokedCode, revokedHash, revokedPrefix, err := auth.NewAgentRegistrationCode()
	if err != nil {
		t.Fatalf("generate second registration code: %v", err)
	}
	second, err := s.CreateAgent(ctx, "agent-win-02", "", "admin", revokedHash, revokedPrefix, now.Add(time.Hour))
	if err != nil {
		t.Fatalf("create second agent: %v", err)
	}
	if _, _, err := s.RevokeAgent(ctx, second.ID, "admin", now); err != nil {
		t.Fatalf("revoke second agent: %v", err)
	}
	if _, err := s.RegisterAgent(ctx, auth.HashToken(revokedCode), tokenHash, tokenPrefix, now); !errors.Is(err, ErrRegistrationCodeInvalid) {
		t.Fatalf("revoked agent code must be rejected, got %v", err)
	}
	expiredCode, expiredHash, expiredPrefix, err := auth.NewAgentRegistrationCode()
	if err != nil {
		t.Fatalf("generate third registration code: %v", err)
	}
	if _, err := s.CreateAgent(ctx, "agent-win-03", "", "admin", expiredHash, expiredPrefix, now.Add(time.Hour)); err != nil {
		t.Fatalf("create third agent: %v", err)
	}
	if _, err := s.RegisterAgent(ctx, auth.HashToken(expiredCode), tokenHash, tokenPrefix, now.Add(2*time.Hour)); !errors.Is(err, ErrRegistrationCodeInvalid) {
		t.Fatalf("expired code must be rejected, got %v", err)
	}
}

func TestIntegrationUserAndSessionLifecycle(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	if err := s.Migrate(ctx); err != nil {
		t.Fatalf("migrate: %v", err)
	}
	admin, err := s.CreateUser(ctx, "admin", "Administrator", "admin", "hash-1")
	if err != nil {
		t.Fatalf("create admin: %v", err)
	}
	if _, err := s.CreateUser(ctx, "operator1", "Operator", "operator", "hash-2"); err != nil {
		t.Fatalf("create operator: %v", err)
	}
	admins, err := s.CountAdmins(ctx)
	if err != nil || admins != 1 {
		t.Fatalf("expected 1 admin, got %d err=%v", admins, err)
	}
	found, err := s.FindUserByName(ctx, "admin")
	if err != nil || found.ID != admin.ID {
		t.Fatalf("find admin: %+v err=%v", found, err)
	}
	now := time.Now().UTC()
	if err := s.CreateSession(ctx, admin.ID, "session-hash-1", now.Add(time.Hour), "127.0.0.1", "test-agent"); err != nil {
		t.Fatalf("create session: %v", err)
	}
	user, err := s.FindSessionUser(ctx, "session-hash-1")
	if err != nil || user.Name != "admin" {
		t.Fatalf("find session user: %+v err=%v", user, err)
	}
	sessions, err := s.ListSessions(ctx)
	if err != nil || len(sessions) != 1 || sessions[0].UserName != "admin" {
		t.Fatalf("list sessions: %+v err=%v", sessions, err)
	}
	if err := s.TouchSession(ctx, "session-hash-1"); err != nil {
		t.Fatalf("touch session: %v", err)
	}
	if err := s.DeleteSession(ctx, "session-hash-1"); err != nil {
		t.Fatalf("delete session: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, "session-hash-1"); !errors.Is(err, ErrSessionNotFound) {
		t.Fatalf("expected session not found, got %v", err)
	}
	if err := s.UpdateUserPassword(ctx, admin.ID, "hash-new"); err != nil {
		t.Fatalf("update password: %v", err)
	}
	updated, err := s.FindUserByID(ctx, admin.ID)
	if err != nil || updated.PasswordHash != "hash-new" {
		t.Fatalf("password was not updated: %+v err=%v", updated, err)
	}
	if err := s.UpdateUserPassword(ctx, "missing", "hash"); !errors.Is(err, ErrUserNotFound) {
		t.Fatalf("expected user not found, got %v", err)
	}
}
