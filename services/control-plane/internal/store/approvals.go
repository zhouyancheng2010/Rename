package store

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"

	"renamehub.local/control-plane/internal/auth"
)

var (
	// ErrApprovalNotFound is returned when an approval does not exist.
	ErrApprovalNotFound = errors.New("approval not found")
	// ErrApprovalAlreadyDecided is returned when an approval is no longer pending.
	ErrApprovalAlreadyDecided = errors.New("approval already decided")
	// ErrApprovalAlreadyUsed is returned when an approved approval was consumed.
	ErrApprovalAlreadyUsed = errors.New("approval already used")
	// ErrApprovalExpired is returned when an approval is past its expiry.
	ErrApprovalExpired = errors.New("approval expired")
	// ErrApprovalNotApproved is returned when an approval was rejected or is pending.
	ErrApprovalNotApproved = errors.New("approval is not approved")
	// ErrApprovalNotOwned is returned when an approval belongs to another requester.
	ErrApprovalNotOwned = errors.New("approval belongs to another requester")
	// ErrApprovalPlanMismatch is returned when the plan changed after approval.
	ErrApprovalPlanMismatch = errors.New("approval plan mismatch")
	// ErrApprovalActionMismatch is returned when the approval action differs.
	ErrApprovalActionMismatch = errors.New("approval action mismatch")
)

// Approval is one four-eyes approval request.
type Approval struct {
	ID              string
	Action          string
	TargetID        string
	TargetPath      string
	Payload         []byte
	OrganizationID  string
	Reason          string
	PlanHash        string
	Status          string
	RequestedBy     string
	RequestedByID   string
	ExpiresAt       time.Time
	DecidedBy       string
	DecidedByID     string
	DecidedAt       *time.Time
	DecisionComment string
	UsedAt          *time.Time
	UsedByTaskID    string
	CreatedAt       time.Time
}

// ApprovalInput describes a new approval request.
type ApprovalInput struct {
	Action         string
	TargetID       string
	TargetPath     string
	Payload        []byte
	OrganizationID string
	Reason         string
	PlanHash       string
	RequestedBy    string
	RequestedByID  string
	ExpiresAt      time.Time
	Now            time.Time
}

// ApprovalFilter selects approvals for listing.
type ApprovalFilter struct {
	Status         string
	OrganizationID string
	All            bool
	VisibleOrgIDs  []string
	RequestedByID  string
	Limit          int
	Now            time.Time
}

const approvalColumns = `id, action, target_id, target_path, payload, organization_id, reason,
	plan_hash, status, requested_by, requested_by_id, expires_at, decided_by, decided_by_id,
	decided_at, decision_comment, used_at, used_by_task_id, created_at`

func scanApproval(row rowScanner) (Approval, error) {
	var approval Approval
	var payload []byte
	err := row.Scan(&approval.ID, &approval.Action, &approval.TargetID, &approval.TargetPath,
		&payload, &approval.OrganizationID, &approval.Reason, &approval.PlanHash,
		&approval.Status, &approval.RequestedBy, &approval.RequestedByID, &approval.ExpiresAt,
		&approval.DecidedBy, &approval.DecidedByID, &approval.DecidedAt, &approval.DecisionComment,
		&approval.UsedAt, &approval.UsedByTaskID, &approval.CreatedAt)
	if err != nil {
		return Approval{}, err
	}
	if len(payload) > 0 {
		approval.Payload = payload
	}
	return approval, nil
}

// CreateApproval inserts a pending approval request.
func (s *Store) CreateApproval(ctx context.Context, input ApprovalInput) (Approval, error) {
	id, err := auth.NewPrefixedID("apr_")
	if err != nil {
		return Approval{}, fmt.Errorf("create approval id: %w", err)
	}
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	approval, err := scanApproval(s.pool.QueryRow(ctx,
		`INSERT INTO approvals(id, action, target_id, target_path, payload, organization_id, reason,
		                       plan_hash, status, requested_by, requested_by_id, expires_at, created_at)
		 VALUES($1, $2, $3, $4, $5::jsonb, $6, $7, $8, $9, $10, $11, $12, $13)
		 RETURNING `+approvalColumns,
		id, input.Action, input.TargetID, input.TargetPath, nullableJSON(input.Payload),
		input.OrganizationID, input.Reason, input.PlanHash, "pending",
		input.RequestedBy, input.RequestedByID, input.ExpiresAt.UTC(), now,
	))
	if err != nil {
		return Approval{}, fmt.Errorf("create approval: %w", err)
	}
	return approval, nil
}

// ListApprovals returns approvals ordered newest first.
func (s *Store) ListApprovals(ctx context.Context, filter ApprovalFilter) ([]Approval, error) {
	limit := filter.Limit
	if limit <= 0 || limit > 500 {
		limit = 100
	}
	now := filter.Now.UTC()
	if now.IsZero() {
		now = time.Now().UTC()
	}
	query := `SELECT ` + approvalColumns + ` FROM approvals`
	args := make([]any, 0, 6)
	conditions := make([]string, 0, 4)
	switch filter.Status {
	case "", "all":
	case "pending":
		args = append(args, now)
		conditions = append(conditions, fmt.Sprintf("status = 'pending' AND expires_at > $%d", len(args)))
	case "expired":
		args = append(args, now)
		conditions = append(conditions, fmt.Sprintf("status = 'pending' AND expires_at <= $%d", len(args)))
	case "approved", "rejected":
		args = append(args, filter.Status)
		conditions = append(conditions, fmt.Sprintf("status = $%d", len(args)))
	default:
		args = append(args, filter.Status)
		conditions = append(conditions, fmt.Sprintf("status = $%d", len(args)))
	}
	if filter.OrganizationID != "" {
		args = append(args, filter.OrganizationID)
		conditions = append(conditions, fmt.Sprintf("organization_id = $%d", len(args)))
	}
	if !filter.All {
		args = append(args, filter.VisibleOrgIDs)
		args = append(args, filter.RequestedByID)
		conditions = append(conditions, fmt.Sprintf(
			"(organization_id = '' OR organization_id = ANY($%d) OR requested_by_id = $%d)",
			len(args)-1, len(args)))
	}
	if len(conditions) > 0 {
		query += " WHERE " + joinConditions(conditions)
	}
	args = append(args, limit)
	query += fmt.Sprintf(" ORDER BY created_at DESC, id DESC LIMIT $%d", len(args))

	rows, err := s.pool.Query(ctx, query, args...)
	if err != nil {
		return nil, fmt.Errorf("list approvals: %w", err)
	}
	defer rows.Close()
	approvals := make([]Approval, 0, limit)
	for rows.Next() {
		approval, scanErr := scanApproval(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan approval: %w", scanErr)
		}
		approvals = append(approvals, approval)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate approvals: %w", err)
	}
	return approvals, nil
}

// FindApproval returns one approval by id.
func (s *Store) FindApproval(ctx context.Context, id string) (Approval, error) {
	approval, err := scanApproval(s.pool.QueryRow(ctx,
		`SELECT `+approvalColumns+` FROM approvals WHERE id = $1`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return Approval{}, ErrApprovalNotFound
	}
	if err != nil {
		return Approval{}, fmt.Errorf("find approval: %w", err)
	}
	return approval, nil
}

// DecideApproval atomically transitions a pending approval to approved or
// rejected. The caller is responsible for the four-eyes check (decider must
// not be the requester) and expiry check.
func (s *Store) DecideApproval(ctx context.Context, id, decision, decidedBy, decidedByID, comment string, now time.Time) (Approval, error) {
	now = now.UTC().Truncate(time.Microsecond)
	approval, err := scanApproval(s.pool.QueryRow(ctx,
		`UPDATE approvals
		 SET status = $2, decided_by = $3, decided_by_id = $4, decided_at = $5, decision_comment = $6
		 WHERE id = $1 AND status = 'pending'
		 RETURNING `+approvalColumns,
		id, decision, decidedBy, decidedByID, now, comment))
	if errors.Is(err, pgx.ErrNoRows) {
		if _, findErr := s.FindApproval(ctx, id); findErr != nil {
			return Approval{}, findErr
		}
		return Approval{}, ErrApprovalAlreadyDecided
	}
	if err != nil {
		return Approval{}, fmt.Errorf("decide approval: %w", err)
	}
	return approval, nil
}

// ConsumeApproval marks an approved approval as used by a non-task action
// (retention cleanup). It returns false when the approval was already used or
// is no longer approved/valid.
func (s *Store) ConsumeApproval(ctx context.Context, id, usedBy string, now time.Time) (bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tag, err := s.pool.Exec(ctx,
		`UPDATE approvals SET used_at = $2, used_by_task_id = $3
		 WHERE id = $1 AND status = 'approved' AND used_at IS NULL AND expires_at > $2`,
		id, now, usedBy)
	if err != nil {
		return false, fmt.Errorf("consume approval: %w", err)
	}
	return tag.RowsAffected() > 0, nil
}

// nullableJSON turns empty/raw-null bytes into a SQL NULL value.
func nullableJSON(raw []byte) any {
	trimmed := bytes.TrimSpace(raw)
	if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
		return nil
	}
	return string(trimmed)
}
