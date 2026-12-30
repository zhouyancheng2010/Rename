package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

// LoginLockStatus describes whether an account is currently locked out.
type LoginLockStatus struct {
	Locked      bool
	FailedCount int
	LockedUntil time.Time
	RetryAfter  time.Duration
}

// LoginFailureResult is returned after recording one failed login attempt.
type LoginFailureResult struct {
	FailedCount int
	Locked      bool
	LockedUntil time.Time
	RetryAfter  time.Duration
}

// LoginLockStatus reports the lockout state for an account key. Unknown
// accounts are tracked exactly like known accounts so lockout behaviour cannot
// be used to enumerate valid names.
func (s *Store) LoginLockStatus(ctx context.Context, account string, now time.Time) (LoginLockStatus, error) {
	var failed int
	var lockedUntil *time.Time
	err := s.pool.QueryRow(ctx,
		`SELECT failed_count, locked_until FROM login_attempts WHERE account_key = $1`,
		account,
	).Scan(&failed, &lockedUntil)
	if errors.Is(err, pgx.ErrNoRows) {
		return LoginLockStatus{}, nil
	}
	if err != nil {
		return LoginLockStatus{}, fmt.Errorf("read login lock status: %w", err)
	}
	status := LoginLockStatus{FailedCount: failed}
	now = now.UTC()
	if lockedUntil != nil && lockedUntil.After(now) {
		status.Locked = true
		status.LockedUntil = lockedUntil.UTC()
		status.RetryAfter = lockedUntil.Sub(now)
	}
	return status, nil
}

// RecordLoginFailure increments the consecutive failure counter for an account
// and locks it once maxFailures is reached. An already active lock is returned
// unchanged rather than extended. An expired lock resets the counter first.
func (s *Store) RecordLoginFailure(ctx context.Context, account string, now time.Time, maxFailures int, lockDuration time.Duration) (LoginFailureResult, error) {
	if maxFailures < 1 {
		maxFailures = 1
	}
	if lockDuration <= 0 {
		lockDuration = time.Minute
	}
	now = now.UTC().Truncate(time.Microsecond)

	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return LoginFailureResult{}, fmt.Errorf("begin login failure update: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var failed int
	var lockedUntil *time.Time
	err = tx.QueryRow(ctx,
		`SELECT failed_count, locked_until FROM login_attempts WHERE account_key = $1 FOR UPDATE`,
		account,
	).Scan(&failed, &lockedUntil)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return LoginFailureResult{}, fmt.Errorf("read login attempt row: %w", err)
	}
	if lockedUntil != nil && lockedUntil.After(now) {
		if err := tx.Commit(ctx); err != nil {
			return LoginFailureResult{}, fmt.Errorf("commit login attempt read: %w", err)
		}
		return LoginFailureResult{
			FailedCount: failed,
			Locked:      true,
			LockedUntil: lockedUntil.UTC(),
			RetryAfter:  lockedUntil.Sub(now),
		}, nil
	}
	if lockedUntil != nil {
		// The previous lock has expired; start a fresh consecutive series.
		failed = 0
	}
	failed++
	result := LoginFailureResult{FailedCount: failed}
	var until any
	if failed >= maxFailures {
		lockedAt := now.Add(lockDuration)
		result.Locked = true
		result.LockedUntil = lockedAt
		result.RetryAfter = lockDuration
		until = lockedAt
	}
	_, err = tx.Exec(ctx,
		`INSERT INTO login_attempts(account_key, failed_count, locked_until, last_failed_at, updated_at)
		 VALUES($1, $2, $3, $4, $4)
		 ON CONFLICT (account_key) DO UPDATE SET
		   failed_count = EXCLUDED.failed_count,
		   locked_until = EXCLUDED.locked_until,
		   last_failed_at = EXCLUDED.last_failed_at,
		   updated_at = EXCLUDED.updated_at`,
		account, failed, until, now,
	)
	if err != nil {
		return LoginFailureResult{}, fmt.Errorf("upsert login attempt: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return LoginFailureResult{}, fmt.Errorf("commit login attempt update: %w", err)
	}
	return result, nil
}

// ClearLoginFailures removes the failure counter for an account after a
// successful login or an administrative password reset.
func (s *Store) ClearLoginFailures(ctx context.Context, account string) error {
	if _, err := s.pool.Exec(ctx,
		`DELETE FROM login_attempts WHERE account_key = $1`, account); err != nil {
		return fmt.Errorf("clear login attempts: %w", err)
	}
	return nil
}
