package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

// ErrAuthProviderNotFound is returned when no provider configuration exists.
var ErrAuthProviderNotFound = errors.New("auth provider not found")

// AuthProvider is the persisted configuration for an external identity
// provider (OIDC, SAML or LDAP). Login flows are not implemented in this round;
// the configuration is stored so operators can prepare and audit it.
type AuthProvider struct {
	Type      string
	Enabled   bool
	Config    []byte
	UpdatedBy string
	UpdatedAt time.Time
}

// ListAuthProviders returns every configured identity provider.
func (s *Store) ListAuthProviders(ctx context.Context) ([]AuthProvider, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT type, enabled, config, updated_by, updated_at FROM auth_providers ORDER BY type ASC`)
	if err != nil {
		return nil, fmt.Errorf("list auth providers: %w", err)
	}
	defer rows.Close()
	providers := make([]AuthProvider, 0, 3)
	for rows.Next() {
		var provider AuthProvider
		if err := rows.Scan(&provider.Type, &provider.Enabled, &provider.Config,
			&provider.UpdatedBy, &provider.UpdatedAt); err != nil {
			return nil, fmt.Errorf("scan auth provider: %w", err)
		}
		providers = append(providers, provider)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate auth providers: %w", err)
	}
	return providers, nil
}

// FindAuthProvider returns one provider configuration by type.
func (s *Store) FindAuthProvider(ctx context.Context, providerType string) (AuthProvider, error) {
	var provider AuthProvider
	err := s.pool.QueryRow(ctx,
		`SELECT type, enabled, config, updated_by, updated_at FROM auth_providers WHERE type = $1`,
		providerType).Scan(&provider.Type, &provider.Enabled, &provider.Config,
		&provider.UpdatedBy, &provider.UpdatedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return AuthProvider{}, ErrAuthProviderNotFound
	}
	if err != nil {
		return AuthProvider{}, fmt.Errorf("find auth provider: %w", err)
	}
	return provider, nil
}

// SaveAuthProvider upserts a provider configuration.
func (s *Store) SaveAuthProvider(ctx context.Context, providerType string, enabled bool, config []byte, updatedBy string, now time.Time) (AuthProvider, error) {
	now = now.UTC().Truncate(time.Microsecond)
	var provider AuthProvider
	err := s.pool.QueryRow(ctx,
		`INSERT INTO auth_providers(type, enabled, config, updated_by, updated_at)
		 VALUES($1, $2, $3::jsonb, $4, $5)
		 ON CONFLICT (type) DO UPDATE
		 SET enabled = EXCLUDED.enabled, config = EXCLUDED.config,
		     updated_by = EXCLUDED.updated_by, updated_at = EXCLUDED.updated_at
		 RETURNING type, enabled, config, updated_by, updated_at`,
		providerType, enabled, string(config), updatedBy, now).Scan(
		&provider.Type, &provider.Enabled, &provider.Config, &provider.UpdatedBy, &provider.UpdatedAt)
	if err != nil {
		return AuthProvider{}, fmt.Errorf("save auth provider: %w", err)
	}
	return provider, nil
}

// DeleteAuthProvider removes a provider configuration.
func (s *Store) DeleteAuthProvider(ctx context.Context, providerType string) error {
	tag, err := s.pool.Exec(ctx, `DELETE FROM auth_providers WHERE type = $1`, providerType)
	if err != nil {
		return fmt.Errorf("delete auth provider: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrAuthProviderNotFound
	}
	return nil
}
