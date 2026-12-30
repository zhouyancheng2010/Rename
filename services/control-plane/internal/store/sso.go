package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

var (
	// ErrSSOStateNotFound is returned when a login state is unknown, expired
	// or has already been consumed.
	ErrSSOStateNotFound = errors.New("sso login state not found")
	// ErrSSOExchangeNotFound is returned when a one-time SSO exchange code is
	// unknown, expired or already used.
	ErrSSOExchangeNotFound = errors.New("sso exchange code not found")
)

// SSOState is the one-time server-side binding for an in-flight OIDC or SAML
// login. Only the SHA-256 digest of the browser-visible state is stored.
type SSOState struct {
	StateHash      string
	Provider       string
	RequestID      string
	Nonce          string
	CodeVerifier   string
	RedirectURI    string
	RelayState     string
	OrganizationID string
	ExpiresAt      time.Time
	CreatedAt      time.Time
}

// CreateSSOState stores a pending login state. Expired states are pruned
// opportunistically to keep the table small.
func (s *Store) CreateSSOState(ctx context.Context, state SSOState) error {
	now := state.CreatedAt
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC().Truncate(time.Microsecond)
	_, _ = s.pool.Exec(ctx, `DELETE FROM sso_login_states WHERE expires_at < $1`, now)
	if _, err := s.pool.Exec(ctx,
		`INSERT INTO sso_login_states(state_hash, provider, request_id, nonce, code_verifier,
		                              redirect_uri, relay_state, organization_id, expires_at, created_at)
		 VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)`,
		state.StateHash, state.Provider, state.RequestID, state.Nonce, state.CodeVerifier,
		state.RedirectURI, state.RelayState, state.OrganizationID,
		state.ExpiresAt.UTC().Truncate(time.Microsecond), now); err != nil {
		return fmt.Errorf("create sso state: %w", err)
	}
	return nil
}

// ConsumeSSOState atomically marks a login state as used and returns it. A
// state can only be consumed once; expired or unknown states return
// ErrSSOStateNotFound.
func (s *Store) ConsumeSSOState(ctx context.Context, stateHash string, now time.Time) (SSOState, error) {
	now = now.UTC().Truncate(time.Microsecond)
	var state SSOState
	err := s.pool.QueryRow(ctx,
		`UPDATE sso_login_states SET used_at = $2
		 WHERE state_hash = $1 AND used_at IS NULL AND expires_at > $2
		 RETURNING state_hash, provider, request_id, nonce, code_verifier,
		           redirect_uri, relay_state, organization_id, expires_at, created_at`,
		stateHash, now).Scan(&state.StateHash, &state.Provider, &state.RequestID,
		&state.Nonce, &state.CodeVerifier, &state.RedirectURI, &state.RelayState,
		&state.OrganizationID, &state.ExpiresAt, &state.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return SSOState{}, ErrSSOStateNotFound
	}
	if err != nil {
		return SSOState{}, fmt.Errorf("consume sso state: %w", err)
	}
	return state, nil
}

// SSOExchangeCode is a short-lived, one-time code exchanged by the SPA for a
// session token after a successful OIDC/SAML callback.
type SSOExchangeCode struct {
	CodeHash       string
	UserID         string
	OrganizationID string
	Provider       string
	ExpiresAt      time.Time
	CreatedAt      time.Time
}

// CreateSSOExchangeCode stores a one-time exchange code digest.
func (s *Store) CreateSSOExchangeCode(ctx context.Context, code SSOExchangeCode) error {
	now := code.CreatedAt
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC().Truncate(time.Microsecond)
	_, _ = s.pool.Exec(ctx, `DELETE FROM sso_exchange_codes WHERE expires_at < $1`, now)
	if _, err := s.pool.Exec(ctx,
		`INSERT INTO sso_exchange_codes(code_hash, user_id, organization_id, provider, expires_at, created_at)
		 VALUES($1, $2, $3, $4, $5, $6)`,
		code.CodeHash, code.UserID, code.OrganizationID, code.Provider,
		code.ExpiresAt.UTC().Truncate(time.Microsecond), now); err != nil {
		return fmt.Errorf("create sso exchange code: %w", err)
	}
	return nil
}

// ConsumeSSOExchangeCode atomically consumes a one-time exchange code.
func (s *Store) ConsumeSSOExchangeCode(ctx context.Context, codeHash string, now time.Time) (SSOExchangeCode, error) {
	now = now.UTC().Truncate(time.Microsecond)
	var code SSOExchangeCode
	err := s.pool.QueryRow(ctx,
		`UPDATE sso_exchange_codes SET used_at = $2
		 WHERE code_hash = $1 AND used_at IS NULL AND expires_at > $2
		 RETURNING code_hash, user_id, organization_id, provider, expires_at, created_at`,
		codeHash, now).Scan(&code.CodeHash, &code.UserID, &code.OrganizationID,
		&code.Provider, &code.ExpiresAt, &code.CreatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return SSOExchangeCode{}, ErrSSOExchangeNotFound
	}
	if err != nil {
		return SSOExchangeCode{}, fmt.Errorf("consume sso exchange code: %w", err)
	}
	return code, nil
}
