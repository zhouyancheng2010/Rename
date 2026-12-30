package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

var (
	// ErrMFANotFound is returned when a user has no MFA credential enrolled.
	ErrMFANotFound = errors.New("mfa credential not found")
	// ErrMFAAlreadyEnabled is returned when setup is attempted for an account
	// that already has MFA enabled.
	ErrMFAAlreadyEnabled = errors.New("mfa already enabled")
	// ErrMFAChallengeNotFound is returned when an MFA login challenge is
	// unknown, expired or already consumed.
	ErrMFAChallengeNotFound = errors.New("mfa challenge not found")
)

// MFACredential is a user's TOTP enrollment state.
type MFACredential struct {
	UserID     string
	Secret     string
	Enabled    bool
	CreatedAt  time.Time
	EnabledAt  *time.Time
	LastUsedAt *time.Time
}

// MFAChallenge is a short-lived, single-use login challenge issued after the
// password step succeeded for an MFA-enabled account.
type MFAChallenge struct {
	TokenHash      string
	UserID         string
	OrganizationID string
	Attempts       int
	ExpiresAt      time.Time
	CreatedAt      time.Time
}

// GetMFACredential returns the user's MFA enrollment.
func (s *Store) GetMFACredential(ctx context.Context, userID string) (MFACredential, error) {
	var credential MFACredential
	err := s.pool.QueryRow(ctx,
		`SELECT user_id, secret, enabled, created_at, enabled_at, last_used_at
		 FROM mfa_credentials WHERE user_id = $1`, userID).Scan(
		&credential.UserID, &credential.Secret, &credential.Enabled,
		&credential.CreatedAt, &credential.EnabledAt, &credential.LastUsedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return MFACredential{}, ErrMFANotFound
	}
	if err != nil {
		return MFACredential{}, fmt.Errorf("get mfa credential: %w", err)
	}
	return credential, nil
}

// SaveMFASecret stores a pending (not yet enabled) TOTP secret. It refuses to
// overwrite an already enabled credential so an attacker with a session cannot
// silently re-enroll MFA.
func (s *Store) SaveMFASecret(ctx context.Context, userID, secret string, now time.Time) error {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`INSERT INTO mfa_credentials(user_id, secret, enabled, created_at)
		 VALUES($1, $2, false, $3)
		 ON CONFLICT (user_id) DO UPDATE
		 SET secret = EXCLUDED.secret, created_at = EXCLUDED.created_at,
		     enabled = false, enabled_at = NULL
		 WHERE mfa_credentials.enabled = false`,
		userID, secret, now)
	if err != nil {
		return fmt.Errorf("save mfa secret: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrMFAAlreadyEnabled
	}
	return nil
}

// EnableMFA flips a pending enrollment to enabled.
func (s *Store) EnableMFA(ctx context.Context, userID string, now time.Time) error {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`UPDATE mfa_credentials SET enabled = true, enabled_at = $2
		 WHERE user_id = $1 AND enabled = false`, userID, now)
	if err != nil {
		return fmt.Errorf("enable mfa: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrMFANotFound
	}
	return nil
}

// DisableMFA removes a user's MFA enrollment.
func (s *Store) DisableMFA(ctx context.Context, userID string) error {
	tag, err := s.pool.Exec(ctx, `DELETE FROM mfa_credentials WHERE user_id = $1`, userID)
	if err != nil {
		return fmt.Errorf("disable mfa: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrMFANotFound
	}
	return nil
}

// TouchMFALastUsed records a successful TOTP verification.
func (s *Store) TouchMFALastUsed(ctx context.Context, userID string, now time.Time) error {
	now = now.UTC().Truncate(time.Microsecond)
	if _, err := s.pool.Exec(ctx,
		`UPDATE mfa_credentials SET last_used_at = $2 WHERE user_id = $1`, userID, now); err != nil {
		return fmt.Errorf("touch mfa last used: %w", err)
	}
	return nil
}

// CreateMFAChallenge stores a hashed MFA login challenge.
func (s *Store) CreateMFAChallenge(ctx context.Context, tokenHash, userID, organizationID string, expiresAt time.Time) error {
	now := time.Now().UTC().Truncate(time.Microsecond)
	if _, err := s.pool.Exec(ctx,
		`INSERT INTO mfa_challenges(token_hash, user_id, organization_id, expires_at, created_at)
		 VALUES($1, $2, $3, $4, $5)`,
		tokenHash, userID, organizationID, expiresAt.UTC(), now); err != nil {
		return fmt.Errorf("create mfa challenge: %w", err)
	}
	return nil
}

// FindMFAChallenge resolves a challenge digest.
func (s *Store) FindMFAChallenge(ctx context.Context, tokenHash string) (MFAChallenge, error) {
	var challenge MFAChallenge
	err := s.pool.QueryRow(ctx,
		`SELECT token_hash, user_id, organization_id, attempts, expires_at, created_at
		 FROM mfa_challenges WHERE token_hash = $1`, tokenHash).Scan(
		&challenge.TokenHash, &challenge.UserID, &challenge.OrganizationID,
		&challenge.Attempts, &challenge.ExpiresAt, &challenge.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return MFAChallenge{}, ErrMFAChallengeNotFound
	}
	if err != nil {
		return MFAChallenge{}, fmt.Errorf("find mfa challenge: %w", err)
	}
	return challenge, nil
}

// IncrementMFAChallengeAttempts counts a failed verification attempt.
func (s *Store) IncrementMFAChallengeAttempts(ctx context.Context, tokenHash string) error {
	if _, err := s.pool.Exec(ctx,
		`UPDATE mfa_challenges SET attempts = attempts + 1 WHERE token_hash = $1`, tokenHash); err != nil {
		return fmt.Errorf("increment mfa challenge attempts: %w", err)
	}
	return nil
}

// DeleteMFAChallenge consumes or clears a challenge.
func (s *Store) DeleteMFAChallenge(ctx context.Context, tokenHash string) error {
	if _, err := s.pool.Exec(ctx, `DELETE FROM mfa_challenges WHERE token_hash = $1`, tokenHash); err != nil {
		return fmt.Errorf("delete mfa challenge: %w", err)
	}
	return nil
}

// DeleteMFAChallengesForUser clears all outstanding challenges for a user.
func (s *Store) DeleteMFAChallengesForUser(ctx context.Context, userID string) error {
	if _, err := s.pool.Exec(ctx, `DELETE FROM mfa_challenges WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete user mfa challenges: %w", err)
	}
	return nil
}
