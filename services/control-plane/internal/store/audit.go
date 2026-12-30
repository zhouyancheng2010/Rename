package store

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
)

// GenesisAuditHash is the prev_hash value of the first audit event in a chain.
const GenesisAuditHash = "0000000000000000000000000000000000000000000000000000000000000000"

// auditChainLockKey serialises audit chain appends across connections and
// processes using a PostgreSQL transaction-scoped advisory lock.
const auditChainLockKey int64 = 2026123001

// AuditEventInput describes one append-only audit entry.
type AuditEventInput struct {
	UserName       string
	Event          string
	Target         string
	IP             string
	OrganizationID string
}

// AuditEvent is one persisted entry in the append-only audit hash chain.
type AuditEvent struct {
	ID             int64
	UserName       string
	Event          string
	Target         string
	IP             string
	OrganizationID string
	PrevHash       string
	Hash           string
	CreatedAt      time.Time
}

// AuditFilter selects audit events for the console and report exports.
// OrganizationID filters to one organization when non-empty. When All is
// false, only global events and events belonging to VisibleOrgIDs are
// returned so non-admin auditors cannot read other tenants' audit trails.
type AuditFilter struct {
	Limit          int
	OrganizationID string
	All            bool
	VisibleOrgIDs  []string
}

// AuditVerifyResult reports the outcome of walking the audit hash chain.
type AuditVerifyResult struct {
	Valid             bool   `json:"valid"`
	Total             int64  `json:"total"`
	Verified          int64  `json:"verified"`
	HeadHash          string `json:"head_hash"`
	FirstInvalidID    int64  `json:"first_invalid_id"`
	FirstInvalidIndex int64  `json:"first_invalid_index"`
	Reason            string `json:"reason,omitempty"`
}

type auditHashMaterial struct {
	Version   int    `json:"v"`
	PrevHash  string `json:"prev_hash"`
	CreatedAt string `json:"created_at"`
	UserName  string `json:"user_name"`
	Event     string `json:"event"`
	Target    string `json:"target"`
	IP        string `json:"ip"`
}

func canonicalAuditTime(value time.Time) string {
	return value.UTC().Truncate(time.Microsecond).Format(time.RFC3339Nano)
}

// ComputeAuditHash returns the SHA-256 hex digest binding one audit event to
// its predecessor. The material covers the event time, actor, event name,
// target, source IP and the previous hash. JSON keeps field boundaries
// unambiguous even when a field contains separators or newlines.
func ComputeAuditHash(prevHash string, createdAt time.Time, userName, event, target, ip string) string {
	material := auditHashMaterial{
		Version:   1,
		PrevHash:  prevHash,
		CreatedAt: canonicalAuditTime(createdAt),
		UserName:  userName,
		Event:     event,
		Target:    target,
		IP:        ip,
	}
	encoded, err := json.Marshal(material)
	if err != nil {
		// The material only contains strings and an int, so encoding cannot
		// fail; panic rather than silently weakening the chain.
		panic(fmt.Sprintf("encode audit hash material: %v", err))
	}
	digest := sha256.Sum256(encoded)
	return hex.EncodeToString(digest[:])
}

type auditChainState struct {
	prev     string
	total    int64
	verified int64
	invalid  *AuditVerifyResult
}

func newAuditChainState() *auditChainState {
	return &auditChainState{prev: GenesisAuditHash}
}

// add consumes one event in chain order and reports whether it was valid. Once
// an anomaly is found the first invalid position is retained.
func (s *auditChainState) add(event AuditEvent) bool {
	s.total++
	if s.invalid != nil {
		return false
	}
	reason := ""
	switch {
	case event.PrevHash != s.prev:
		reason = "prev_hash mismatch"
	case event.Hash == "":
		reason = "missing hash"
	case event.Hash != ComputeAuditHash(event.PrevHash, event.CreatedAt,
		event.UserName, event.Event, event.Target, event.IP):
		reason = "hash mismatch"
	}
	if reason != "" {
		s.invalid = &AuditVerifyResult{
			Valid:             false,
			Total:             s.total,
			Verified:          s.verified,
			HeadHash:          s.prev,
			FirstInvalidID:    event.ID,
			FirstInvalidIndex: s.total,
			Reason:            reason,
		}
		return false
	}
	s.prev = event.Hash
	s.verified++
	return true
}

func (s *auditChainState) result() AuditVerifyResult {
	if s.invalid != nil {
		return *s.invalid
	}
	return AuditVerifyResult{
		Valid:    true,
		Total:    s.total,
		Verified: s.verified,
		HeadHash: s.prev,
	}
}

// VerifyAuditEntries verifies a slice of audit events supplied in ascending
// chain order (oldest first). It stops at the first invalid entry and reports
// its 1-based chain position and database id.
func VerifyAuditEntries(events []AuditEvent) AuditVerifyResult {
	state := newAuditChainState()
	for _, event := range events {
		if !state.add(event) {
			break
		}
	}
	return state.result()
}

// RecordAuditEvent appends one hashed audit event. Appends are serialised with
// a transaction-scoped advisory lock so concurrent requests cannot fork the
// chain, and the hash is computed from the exact values persisted.
func (s *Store) RecordAuditEvent(ctx context.Context, input AuditEventInput) (AuditEvent, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return AuditEvent{}, fmt.Errorf("begin audit append: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	if _, err := tx.Exec(ctx, `SELECT pg_advisory_xact_lock($1)`, auditChainLockKey); err != nil {
		return AuditEvent{}, fmt.Errorf("lock audit chain: %w", err)
	}
	prevHash := GenesisAuditHash
	err = tx.QueryRow(ctx,
		`SELECT hash FROM login_events ORDER BY id DESC LIMIT 1`).Scan(&prevHash)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return AuditEvent{}, fmt.Errorf("read audit chain head: %w", err)
	}

	createdAt := time.Now().UTC().Truncate(time.Microsecond)
	hash := ComputeAuditHash(prevHash, createdAt, input.UserName, input.Event, input.Target, input.IP)
	var id int64
	err = tx.QueryRow(ctx,
		`INSERT INTO login_events(user_name, event, ip, target, organization_id, prev_hash, hash, created_at)
		 VALUES($1, $2, $3, $4, $5, $6, $7, $8)
		 RETURNING id`,
		input.UserName, input.Event, input.IP, input.Target, input.OrganizationID,
		prevHash, hash, createdAt,
	).Scan(&id)
	if err != nil {
		return AuditEvent{}, fmt.Errorf("insert audit event: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return AuditEvent{}, fmt.Errorf("commit audit event: %w", err)
	}
	return AuditEvent{
		ID:             id,
		UserName:       input.UserName,
		Event:          input.Event,
		Target:         input.Target,
		IP:             input.IP,
		OrganizationID: input.OrganizationID,
		PrevHash:       prevHash,
		Hash:           hash,
		CreatedAt:      createdAt,
	}, nil
}

// ListAuditEvents returns the most recent audit entries, newest first.
func (s *Store) ListAuditEvents(ctx context.Context, limit int) ([]AuditEvent, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	rows, err := s.pool.Query(ctx,
		`SELECT id, user_name, event, target, ip, organization_id, prev_hash, hash, created_at
		 FROM login_events ORDER BY id DESC LIMIT $1`, limit)
	if err != nil {
		return nil, fmt.Errorf("list audit events: %w", err)
	}
	defer rows.Close()
	events := make([]AuditEvent, 0, limit)
	for rows.Next() {
		var event AuditEvent
		if err := rows.Scan(&event.ID, &event.UserName, &event.Event, &event.Target,
			&event.IP, &event.OrganizationID, &event.PrevHash, &event.Hash, &event.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan audit event: %w", err)
		}
		events = append(events, event)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate audit events: %w", err)
	}
	return events, nil
}

// ListAuditEventsFor returns the most recent audit entries matching filter,
// newest first. The hash chain verification path never uses this method, so
// filtering cannot hide tampering from VerifyAuditChain.
func (s *Store) ListAuditEventsFor(ctx context.Context, filter AuditFilter) ([]AuditEvent, error) {
	limit := filter.Limit
	if limit <= 0 || limit > 10000 {
		limit = 100
	}
	query := `SELECT id, user_name, event, target, ip, organization_id, prev_hash, hash, created_at
		FROM login_events`
	args := make([]any, 0, 3)
	conditions := make([]string, 0, 2)
	if filter.OrganizationID != "" {
		args = append(args, filter.OrganizationID)
		conditions = append(conditions, fmt.Sprintf("organization_id = $%d", len(args)))
	}
	if !filter.All {
		args = append(args, filter.VisibleOrgIDs)
		conditions = append(conditions, fmt.Sprintf("(organization_id = '' OR organization_id = ANY($%d))", len(args)))
	}
	if len(conditions) > 0 {
		query += " WHERE " + strings.Join(conditions, " AND ")
	}
	args = append(args, limit)
	query += fmt.Sprintf(" ORDER BY id DESC LIMIT $%d", len(args))

	rows, err := s.pool.Query(ctx, query, args...)
	if err != nil {
		return nil, fmt.Errorf("list audit events: %w", err)
	}
	defer rows.Close()
	events := make([]AuditEvent, 0, limit)
	for rows.Next() {
		var event AuditEvent
		if err := rows.Scan(&event.ID, &event.UserName, &event.Event, &event.Target,
			&event.IP, &event.OrganizationID, &event.PrevHash, &event.Hash, &event.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan audit event: %w", err)
		}
		events = append(events, event)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate audit events: %w", err)
	}
	return events, nil
}

// VerifyAuditChain walks every audit event in chain order and reports the
// first anomaly. Rows are streamed so verification does not need to hold the
// entire audit trail in memory.
func (s *Store) VerifyAuditChain(ctx context.Context) (AuditVerifyResult, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT id, user_name, event, target, ip, prev_hash, hash, created_at
		 FROM login_events ORDER BY id ASC`)
	if err != nil {
		return AuditVerifyResult{}, fmt.Errorf("read audit chain: %w", err)
	}
	defer rows.Close()
	state := newAuditChainState()
	for rows.Next() {
		var event AuditEvent
		if err := rows.Scan(&event.ID, &event.UserName, &event.Event, &event.Target,
			&event.IP, &event.PrevHash, &event.Hash, &event.CreatedAt); err != nil {
			return AuditVerifyResult{}, fmt.Errorf("scan audit event: %w", err)
		}
		if !state.add(event) {
			return state.result(), nil
		}
	}
	if err := rows.Err(); err != nil {
		return AuditVerifyResult{}, fmt.Errorf("iterate audit events: %w", err)
	}
	return state.result(), nil
}
