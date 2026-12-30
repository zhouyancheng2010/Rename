package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
)

// ErrLicenseNotFound is returned when no license has been activated.
var ErrLicenseNotFound = errors.New("license not found")

// StoredLicense is the persisted active license document and activation
// metadata. The raw document is re-verified at activation time; expiry is
// evaluated against the current clock on every read so an expired license
// restricts new tasks without deleting any historical data.
type StoredLicense struct {
	LicenseID      string
	Document       []byte
	SignatureValid bool
	ActivatedAt    time.Time
	ActivatedBy    string
}

// GetLicense returns the active license document.
func (s *Store) GetLicense(ctx context.Context) (StoredLicense, error) {
	var stored StoredLicense
	var document []byte
	err := s.pool.QueryRow(ctx,
		`SELECT license_id, document, signature_valid, activated_at, activated_by
		 FROM license_state WHERE id = 1`).Scan(
		&stored.LicenseID, &document, &stored.SignatureValid, &stored.ActivatedAt, &stored.ActivatedBy)
	if errors.Is(err, pgx.ErrNoRows) {
		return StoredLicense{}, ErrLicenseNotFound
	}
	if err != nil {
		return StoredLicense{}, fmt.Errorf("get license: %w", err)
	}
	stored.Document = document
	return stored, nil
}

// SaveLicense replaces the active license document. The caller must have
// verified the signature already; the persisted signature_valid flag records
// that verification result.
func (s *Store) SaveLicense(ctx context.Context, licenseID string, document []byte, signatureValid bool, activatedBy string, now time.Time) (StoredLicense, error) {
	now = now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	var stored StoredLicense
	var storedDocument []byte
	err := s.pool.QueryRow(ctx,
		`INSERT INTO license_state(id, license_id, document, signature_valid, activated_at, activated_by)
		 VALUES(1, $1, $2::jsonb, $3, $4, $5)
		 ON CONFLICT (id) DO UPDATE
		 SET license_id = EXCLUDED.license_id, document = EXCLUDED.document,
		     signature_valid = EXCLUDED.signature_valid, activated_at = EXCLUDED.activated_at,
		     activated_by = EXCLUDED.activated_by
		 RETURNING license_id, document, signature_valid, activated_at, activated_by`,
		licenseID, string(document), signatureValid, now, activatedBy).Scan(
		&stored.LicenseID, &storedDocument, &stored.SignatureValid, &stored.ActivatedAt, &stored.ActivatedBy)
	if err != nil {
		return StoredLicense{}, fmt.Errorf("save license: %w", err)
	}
	stored.Document = storedDocument
	return stored, nil
}
