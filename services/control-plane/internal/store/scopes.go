package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

// GetUserPathScopes returns the configured roots for a user. An account with
// no configured roots returns an empty slice, which callers treat as
// unrestricted for legacy compatibility.
func (s *Store) GetUserPathScopes(ctx context.Context, userID string) ([]string, error) {
	var raw []byte
	err := s.pool.QueryRow(ctx,
		`SELECT scopes FROM user_path_scopes WHERE user_id = $1`, userID).Scan(&raw)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return []string{}, nil
		}
		return nil, fmt.Errorf("get user path scopes: %w", err)
	}
	return decodeStringArray(raw), nil
}

// SetUserPathScopes replaces a user's path roots.
func (s *Store) SetUserPathScopes(ctx context.Context, userID string, scopes []string, updatedBy string, now time.Time) error {
	now = now.UTC().Truncate(time.Microsecond)
	_, err := s.pool.Exec(ctx,
		`INSERT INTO user_path_scopes(user_id, scopes, updated_by, updated_at)
		 VALUES($1, $2::jsonb, $3, $4)
		 ON CONFLICT (user_id) DO UPDATE
		 SET scopes = EXCLUDED.scopes, updated_by = EXCLUDED.updated_by, updated_at = EXCLUDED.updated_at`,
		userID, encodeStringArray(scopes), updatedBy, now)
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23503" {
			return ErrUserNotFound
		}
		return fmt.Errorf("set user path scopes: %w", err)
	}
	return nil
}
