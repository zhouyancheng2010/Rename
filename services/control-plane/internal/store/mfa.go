package store

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	"renamehub.local/control-plane/internal/auth"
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

/* ----------------------------- recovery codes ----------------------------- */

// ReplaceMFARecoveryCodes atomically replaces all recovery codes for a user
// with a fresh batch of salted hashes.
func (s *Store) ReplaceMFARecoveryCodes(ctx context.Context, userID string, hashes []string, now time.Time) error {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return fmt.Errorf("begin replace recovery codes: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()
	if _, err := tx.Exec(ctx, `DELETE FROM mfa_recovery_codes WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete recovery codes: %w", err)
	}
	for _, hash := range hashes {
		if _, err := tx.Exec(ctx,
			`INSERT INTO mfa_recovery_codes(user_id, code_hash, created_at) VALUES($1, $2, $3)`,
			userID, hash, now); err != nil {
			return fmt.Errorf("insert recovery code: %w", err)
		}
	}
	if err := tx.Commit(ctx); err != nil {
		return fmt.Errorf("commit recovery codes: %w", err)
	}
	return nil
}

// ListUnusedMFARecoveryCodeHashes returns the salted hashes of unused
// recovery codes so callers can match a submitted code in constant time.
func (s *Store) ListUnusedMFARecoveryCodeHashes(ctx context.Context, userID string) ([]string, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT code_hash FROM mfa_recovery_codes WHERE user_id = $1 AND used_at IS NULL`, userID)
	if err != nil {
		return nil, fmt.Errorf("list recovery codes: %w", err)
	}
	defer rows.Close()
	hashes := make([]string, 0, 10)
	for rows.Next() {
		var hash string
		if err := rows.Scan(&hash); err != nil {
			return nil, fmt.Errorf("scan recovery code: %w", err)
		}
		hashes = append(hashes, hash)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate recovery codes: %w", err)
	}
	return hashes, nil
}

// ConsumeMFARecoveryCode marks a specific recovery code as used. It returns
// false when the code was already consumed (concurrent request) or missing.
func (s *Store) ConsumeMFARecoveryCode(ctx context.Context, userID, codeHash string, now time.Time) (bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`UPDATE mfa_recovery_codes SET used_at = $3
		 WHERE user_id = $1 AND code_hash = $2 AND used_at IS NULL`,
		userID, codeHash, now)
	if err != nil {
		return false, fmt.Errorf("consume recovery code: %w", err)
	}
	return tag.RowsAffected() > 0, nil
}

// CountMFARecoveryCodes returns the total and unused recovery code counts.
func (s *Store) CountMFARecoveryCodes(ctx context.Context, userID string) (int, int, error) {
	var total, unused int
	err := s.pool.QueryRow(ctx,
		`SELECT count(*), count(*) FILTER (WHERE used_at IS NULL)
		 FROM mfa_recovery_codes WHERE user_id = $1`, userID).Scan(&total, &unused)
	if err != nil {
		return 0, 0, fmt.Errorf("count recovery codes: %w", err)
	}
	return total, unused, nil
}

// DeleteMFARecoveryCodes removes all recovery codes for a user.
func (s *Store) DeleteMFARecoveryCodes(ctx context.Context, userID string) error {
	if _, err := s.pool.Exec(ctx, `DELETE FROM mfa_recovery_codes WHERE user_id = $1`, userID); err != nil {
		return fmt.Errorf("delete recovery codes: %w", err)
	}
	return nil
}

/* -------------------------------- WebAuthn -------------------------------- */

var (
	// ErrWebAuthnCredentialNotFound is returned when a credential id is unknown
	// or revoked.
	ErrWebAuthnCredentialNotFound = errors.New("webauthn credential not found")
	// ErrWebAuthnCredentialExists is returned when a credential id is already
	// registered (active) or belongs to another account.
	ErrWebAuthnCredentialExists = errors.New("webauthn credential already exists")
	// ErrWebAuthnChallengeNotFound is returned when a ceremony challenge is
	// unknown, already used, or bound to another user/purpose.
	ErrWebAuthnChallengeNotFound = errors.New("webauthn challenge not found")
	// ErrWebAuthnChallengeExpired is returned when a challenge exists but its
	// TTL has elapsed. The challenge is not consumed by an expired attempt.
	ErrWebAuthnChallengeExpired = errors.New("webauthn challenge expired")
)

// WebAuthn credential purposes stored in webauthn_challenges.purpose.
const (
	WebAuthnPurposeRegistration = "register"
	WebAuthnPurposeLogin        = "login"
)

// WebAuthnCredential is a registered passkey/security key. PublicKey holds the
// COSE_Key bytes encoded as unpadded base64url; Alg is the COSE algorithm
// identifier (ES256 -7 or RS256 -257) and AAGUID identifies the authenticator
// model.
type WebAuthnCredential struct {
	ID           string
	UserID       string
	CredentialID string
	PublicKey    string
	Alg          int64
	AAGUID       string
	SignCount    int64
	Name         string
	Transports   []string
	CreatedAt    time.Time
	LastUsedAt   *time.Time
	RevokedAt    *time.Time
}

// WebAuthnCredentialInput carries the fields required to register (or revive a
// revoked) WebAuthn credential.
type WebAuthnCredentialInput struct {
	UserID       string
	CredentialID string
	PublicKey    string
	Alg          int64
	AAGUID       string
	SignCount    int64
	Name         string
	Transports   []string
	Now          time.Time
}

// WebAuthnChallenge is a one-time ceremony nonce. Purpose is "register" (bound
// to a user) or "login" (not bound to a user).
type WebAuthnChallenge struct {
	ChallengeHash string
	Challenge     string
	Purpose       string
	UserID        string
	ExpiresAt     time.Time
	UsedAt        *time.Time
	CreatedAt     time.Time
}

// ListWebAuthnCredentials returns a user's non-revoked WebAuthn credentials.
func (s *Store) ListWebAuthnCredentials(ctx context.Context, userID string) ([]WebAuthnCredential, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT id, user_id, credential_id, public_key, alg, aaguid, sign_count, name, transports,
		        created_at, last_used_at, revoked_at
		 FROM webauthn_credentials WHERE user_id = $1 AND revoked_at IS NULL
		 ORDER BY created_at ASC, id ASC`, userID)
	if err != nil {
		return nil, fmt.Errorf("list webauthn credentials: %w", err)
	}
	defer rows.Close()
	credentials := make([]WebAuthnCredential, 0, 4)
	for rows.Next() {
		var credential WebAuthnCredential
		var transportsRaw []byte
		if err := rows.Scan(&credential.ID, &credential.UserID, &credential.CredentialID,
			&credential.PublicKey, &credential.Alg, &credential.AAGUID, &credential.SignCount, &credential.Name, &transportsRaw,
			&credential.CreatedAt, &credential.LastUsedAt, &credential.RevokedAt); err != nil {
			return nil, fmt.Errorf("scan webauthn credential: %w", err)
		}
		credential.Transports = decodeStringList(transportsRaw)
		credentials = append(credentials, credential)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate webauthn credentials: %w", err)
	}
	return credentials, nil
}

const webAuthnCredentialColumns = `id, user_id, credential_id, public_key, alg, aaguid, sign_count, name, transports, created_at, last_used_at, revoked_at`

func scanWebAuthnCredential(row rowScanner) (WebAuthnCredential, error) {
	var credential WebAuthnCredential
	var transportsRaw []byte
	err := row.Scan(&credential.ID, &credential.UserID, &credential.CredentialID,
		&credential.PublicKey, &credential.Alg, &credential.AAGUID, &credential.SignCount,
		&credential.Name, &transportsRaw, &credential.CreatedAt, &credential.LastUsedAt, &credential.RevokedAt)
	if err != nil {
		return WebAuthnCredential{}, err
	}
	credential.Transports = decodeStringList(transportsRaw)
	return credential, nil
}

// FindWebAuthnCredentialByCredentialID resolves an active credential by its
// base64url credential id. Revoked credentials are treated as not found.
func (s *Store) FindWebAuthnCredentialByCredentialID(ctx context.Context, credentialID string) (WebAuthnCredential, error) {
	credential, err := scanWebAuthnCredential(s.pool.QueryRow(ctx,
		`SELECT `+webAuthnCredentialColumns+`
		 FROM webauthn_credentials WHERE credential_id = $1 AND revoked_at IS NULL`, credentialID))
	if errors.Is(err, pgx.ErrNoRows) {
		return WebAuthnCredential{}, ErrWebAuthnCredentialNotFound
	}
	if err != nil {
		return WebAuthnCredential{}, fmt.Errorf("find webauthn credential: %w", err)
	}
	return credential, nil
}

// CreateWebAuthnCredential registers a new credential. If the same credential
// id was previously revoked for the same account, the row is revived with the
// fresh key material (re-registration of the same authenticator); an active
// credential or one owned by another account is rejected with
// ErrWebAuthnCredentialExists.
func (s *Store) CreateWebAuthnCredential(ctx context.Context, input WebAuthnCredentialInput) (WebAuthnCredential, error) {
	now := input.Now
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return WebAuthnCredential{}, fmt.Errorf("begin create webauthn credential: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()
	existing, err := scanWebAuthnCredential(tx.QueryRow(ctx,
		`SELECT `+webAuthnCredentialColumns+`
		 FROM webauthn_credentials WHERE credential_id = $1 FOR UPDATE`, input.CredentialID))
	switch {
	case err == nil:
		if existing.UserID != input.UserID || existing.RevokedAt == nil {
			return WebAuthnCredential{}, ErrWebAuthnCredentialExists
		}
		revived, updateErr := scanWebAuthnCredential(tx.QueryRow(ctx,
			`UPDATE webauthn_credentials
			 SET public_key = $2, alg = $3, aaguid = $4, sign_count = $5, name = $6,
			     transports = $7::jsonb, created_at = $8, last_used_at = NULL, revoked_at = NULL
			 WHERE id = $1
			 RETURNING `+webAuthnCredentialColumns,
			existing.ID, input.PublicKey, input.Alg, input.AAGUID, input.SignCount,
			input.Name, encodeStringArray(input.Transports), now))
		if updateErr != nil {
			return WebAuthnCredential{}, fmt.Errorf("revive webauthn credential: %w", updateErr)
		}
		if err := tx.Commit(ctx); err != nil {
			return WebAuthnCredential{}, fmt.Errorf("commit revive webauthn credential: %w", err)
		}
		return revived, nil
	case !errors.Is(err, pgx.ErrNoRows):
		return WebAuthnCredential{}, fmt.Errorf("look up existing webauthn credential: %w", err)
	}
	id, err := auth.NewPrefixedID("wa_")
	if err != nil {
		return WebAuthnCredential{}, fmt.Errorf("create webauthn credential id: %w", err)
	}
	created, err := scanWebAuthnCredential(tx.QueryRow(ctx,
		`INSERT INTO webauthn_credentials(id, user_id, credential_id, public_key, alg, aaguid,
		                                  sign_count, name, transports, created_at)
		 VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9::jsonb, $10)
		 RETURNING `+webAuthnCredentialColumns,
		id, input.UserID, input.CredentialID, input.PublicKey, input.Alg, input.AAGUID,
		input.SignCount, input.Name, encodeStringArray(input.Transports), now))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" {
			return WebAuthnCredential{}, ErrWebAuthnCredentialExists
		}
		return WebAuthnCredential{}, fmt.Errorf("create webauthn credential: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return WebAuthnCredential{}, fmt.Errorf("commit create webauthn credential: %w", err)
	}
	return created, nil
}

// UpdateWebAuthnCredentialUsage atomically advances the signature counter and
// records last use. The conditional update rejects a stale or replayed
// assertion: when newSignCount is zero the stored counter must still be zero,
// otherwise the stored counter must be strictly lower than newSignCount. A
// false result means the credential was revoked or a concurrent request
// already advanced the counter, so the assertion must be rejected.
func (s *Store) UpdateWebAuthnCredentialUsage(ctx context.Context, credentialID string, newSignCount int64, now time.Time) (bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	var tag pgconn.CommandTag
	var err error
	if newSignCount > 0 {
		tag, err = s.pool.Exec(ctx,
			`UPDATE webauthn_credentials
			 SET sign_count = $2, last_used_at = $3
			 WHERE credential_id = $1 AND revoked_at IS NULL AND sign_count < $2`,
			credentialID, newSignCount, now)
	} else {
		tag, err = s.pool.Exec(ctx,
			`UPDATE webauthn_credentials
			 SET last_used_at = $2
			 WHERE credential_id = $1 AND revoked_at IS NULL AND sign_count = 0`,
			credentialID, now)
	}
	if err != nil {
		return false, fmt.Errorf("update webauthn credential usage: %w", err)
	}
	return tag.RowsAffected() > 0, nil
}

// RevokeWebAuthnCredential revokes one of a user's credentials. The credential
// may be addressed by its stored id (wa_...) or its base64url credential id.
// It returns false when the credential does not exist, is already revoked or
// belongs to another user.
func (s *Store) RevokeWebAuthnCredential(ctx context.Context, userID, idOrCredentialID string, now time.Time) (bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`UPDATE webauthn_credentials SET revoked_at = $3
		 WHERE user_id = $1 AND (id = $2 OR credential_id = $2) AND revoked_at IS NULL`,
		userID, idOrCredentialID, now)
	if err != nil {
		return false, fmt.Errorf("revoke webauthn credential: %w", err)
	}
	return tag.RowsAffected() > 0, nil
}

// RevokeAllWebAuthnCredentials revokes every active credential of a user and
// returns how many were revoked. It is used by the administrator MFA reset.
func (s *Store) RevokeAllWebAuthnCredentials(ctx context.Context, userID string, now time.Time) (int, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`UPDATE webauthn_credentials SET revoked_at = $2 WHERE user_id = $1 AND revoked_at IS NULL`,
		userID, now)
	if err != nil {
		return 0, fmt.Errorf("revoke all webauthn credentials: %w", err)
	}
	return int(tag.RowsAffected()), nil
}

/* ---------------------------- WebAuthn challenges -------------------------- */

// CreateWebAuthnChallenge stores a one-time ceremony challenge. The caller
// keeps the raw challenge (returned to the client) and stores its digest as the
// primary key so replay attempts cannot be looked up without the nonce.
func (s *Store) CreateWebAuthnChallenge(ctx context.Context, challengeHash, challenge, purpose, userID string, expiresAt time.Time) error {
	now := time.Now().UTC().Truncate(time.Microsecond)
	if _, err := s.pool.Exec(ctx,
		`INSERT INTO webauthn_challenges(challenge_hash, challenge, purpose, user_id, expires_at, created_at)
		 VALUES($1, $2, $3, $4, $5, $6)`,
		challengeHash, challenge, purpose, userID, expiresAt.UTC().Truncate(time.Microsecond), now); err != nil {
		return fmt.Errorf("create webauthn challenge: %w", err)
	}
	return nil
}

// ConsumeWebAuthnChallenge atomically resolves and marks a challenge as used.
// A challenge is one-time: once consumed, any replay returns
// ErrWebAuthnChallengeNotFound. Unknown, already used, or purpose/user-mismatched
// challenges return ErrWebAuthnChallengeNotFound; an expired challenge returns
// ErrWebAuthnChallengeExpired and stays unconsumed.
func (s *Store) ConsumeWebAuthnChallenge(ctx context.Context, challengeHash, purpose, userID string, now time.Time) (WebAuthnChallenge, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return WebAuthnChallenge{}, fmt.Errorf("begin consume webauthn challenge: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()
	var challenge WebAuthnChallenge
	err = tx.QueryRow(ctx,
		`SELECT challenge_hash, challenge, purpose, user_id, expires_at, used_at, created_at
		 FROM webauthn_challenges WHERE challenge_hash = $1 FOR UPDATE`, challengeHash).Scan(
		&challenge.ChallengeHash, &challenge.Challenge, &challenge.Purpose,
		&challenge.UserID, &challenge.ExpiresAt, &challenge.UsedAt, &challenge.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return WebAuthnChallenge{}, ErrWebAuthnChallengeNotFound
	}
	if err != nil {
		return WebAuthnChallenge{}, fmt.Errorf("find webauthn challenge: %w", err)
	}
	if challenge.UsedAt != nil || challenge.Purpose != purpose || challenge.UserID != userID {
		return WebAuthnChallenge{}, ErrWebAuthnChallengeNotFound
	}
	if !challenge.ExpiresAt.After(now) {
		return WebAuthnChallenge{}, ErrWebAuthnChallengeExpired
	}
	if _, err := tx.Exec(ctx,
		`UPDATE webauthn_challenges SET used_at = $2 WHERE challenge_hash = $1`,
		challengeHash, now); err != nil {
		return WebAuthnChallenge{}, fmt.Errorf("consume webauthn challenge: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return WebAuthnChallenge{}, fmt.Errorf("commit consume webauthn challenge: %w", err)
	}
	challenge.UsedAt = &now
	return challenge, nil
}

// DeleteExpiredWebAuthnChallenges removes challenges whose TTL elapsed more
// than one hour ago. It is best-effort housekeeping called during ceremony
// handling; failure is not fatal.
func (s *Store) DeleteExpiredWebAuthnChallenges(ctx context.Context, now time.Time) (int64, error) {
	tag, err := s.pool.Exec(ctx,
		`DELETE FROM webauthn_challenges WHERE expires_at < $1`,
		now.UTC().Add(-time.Hour))
	if err != nil {
		return 0, fmt.Errorf("delete expired webauthn challenges: %w", err)
	}
	return tag.RowsAffected(), nil
}

func decodeStringList(raw []byte) []string {
	if len(raw) == 0 {
		return []string{}
	}
	var values []string
	if err := json.Unmarshal(raw, &values); err != nil || values == nil {
		return []string{}
	}
	return values
}
