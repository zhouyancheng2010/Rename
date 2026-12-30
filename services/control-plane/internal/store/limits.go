package store

import (
	"context"
	"fmt"
)

// LicenseUsage is the current consumption of the license-limited resources.
//   - Seats: every user account.
//   - Agents: non-revoked agents (pending + active).
//   - Endpoints: active, registered agents.
type LicenseUsage struct {
	Seats     int `json:"seats"`
	Agents    int `json:"agents"`
	Endpoints int `json:"endpoints"`
}

// LicenseUsage counts the resources governed by license limits.
func (s *Store) LicenseUsage(ctx context.Context) (LicenseUsage, error) {
	var usage LicenseUsage
	err := s.pool.QueryRow(ctx,
		`SELECT
			(SELECT count(*) FROM users),
			(SELECT count(*) FROM agents WHERE revoked_at IS NULL AND status <> 'revoked'),
			(SELECT count(*) FROM agents WHERE revoked_at IS NULL AND status = 'active')`).
		Scan(&usage.Seats, &usage.Agents, &usage.Endpoints)
	if err != nil {
		return LicenseUsage{}, fmt.Errorf("license usage: %w", err)
	}
	return usage, nil
}
