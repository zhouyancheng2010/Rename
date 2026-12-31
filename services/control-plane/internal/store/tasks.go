package store

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	"renamehub.local/control-plane/internal/auth"
)

// Task lifecycle states.
const (
	TaskStatusQueued    = "queued"
	TaskStatusClaimed   = "claimed"
	TaskStatusRunning   = "running"
	TaskStatusCompleted = "completed"
	TaskStatusFailed    = "failed"
	TaskStatusCancelled = "cancelled"
)

var (
	// ErrTaskNotFound is returned when a task does not exist.
	ErrTaskNotFound = errors.New("task not found")
	// ErrTaskNotOwned is returned when an agent reports on another agent's task.
	ErrTaskNotOwned = errors.New("task is not owned by this agent")
	// ErrTaskInvalidState is returned for an illegal lifecycle transition.
	ErrTaskInvalidState = errors.New("task is not in a valid state for this action")
	// ErrTaskNotRetryable is returned when retry is requested for a non-failed task.
	ErrTaskNotRetryable = errors.New("task is not retryable")
	// ErrMaxRetriesExceeded is returned when retry_count reached max_retries.
	ErrMaxRetriesExceeded = errors.New("task reached max retries")
	// ErrTaskNotCancellable is returned when cancelling a terminal task.
	ErrTaskNotCancellable = errors.New("task is not cancellable")
)

// Task is one queued / dispatched file-operation job.
type Task struct {
	ID             string
	Title          string
	Type           string
	Payload        []byte
	Priority       int
	Status         string
	AgentID        string
	OrganizationID string
	TargetPath     string
	RuleID         string
	RuleVersion    int
	RuleSnapshot   []byte
	RequestedBy    string
	RequestedByID  string
	ApprovalID     string
	RetryCount     int
	MaxRetries     int
	Error          string
	Result         []byte
	Output         string
	IdempotencyKey string
	CreatedAt      time.Time
	UpdatedAt      time.Time
	ClaimedAt      *time.Time
	StartedAt      *time.Time
	CompletedAt    *time.Time
	CancelledAt    *time.Time
	CancelledBy    string
}

// TaskInput describes a new task to enqueue.
type TaskInput struct {
	Title            string
	Type             string
	Payload          []byte
	Priority         int
	AgentID          string
	OrganizationID   string
	TargetPath       string
	RuleID           string
	RuleVersion      int
	RuleSnapshot     []byte
	RequestedBy      string
	RequestedByID    string
	ApprovalID       string
	ApprovalAction   string
	PlanHash         string
	MaxRetries       int
	IdempotencyKey   string
	Now              time.Time
}

// TaskFilter selects tasks for listing and report export.
type TaskFilter struct {
	Status         string
	AgentID        string
	OrganizationID string
	Priority       *int
	All            bool
	VisibleOrgIDs  []string
	RequestedByID  string
	Limit          int
}

const taskColumns = `id, title, type, payload, priority, status, agent_id, organization_id,
	target_path, rule_id, rule_version, rule_snapshot, requested_by, requested_by_id, approval_id,
	retry_count, max_retries, error, result, output, idempotency_key, created_at, updated_at,
	claimed_at, started_at, completed_at, cancelled_at, cancelled_by`

func scanTask(row rowScanner) (Task, error) {
	var task Task
	var payload, ruleSnapshot, result []byte
	err := row.Scan(&task.ID, &task.Title, &task.Type, &payload, &task.Priority, &task.Status,
		&task.AgentID, &task.OrganizationID, &task.TargetPath, &task.RuleID, &task.RuleVersion,
		&ruleSnapshot, &task.RequestedBy, &task.RequestedByID, &task.ApprovalID,
		&task.RetryCount, &task.MaxRetries, &task.Error, &result, &task.Output,
		&task.IdempotencyKey, &task.CreatedAt, &task.UpdatedAt, &task.ClaimedAt,
		&task.StartedAt, &task.CompletedAt, &task.CancelledAt, &task.CancelledBy)
	if err != nil {
		return Task{}, err
	}
	task.Payload = payload
	if len(ruleSnapshot) > 0 {
		task.RuleSnapshot = ruleSnapshot
	}
	if len(result) > 0 {
		task.Result = result
	}
	return task, nil
}

// CreateTask inserts a queued task. When ApprovalID is set the approval is
// validated and consumed atomically in the same transaction so one approval
// can never authorise two tasks. When IdempotencyKey repeats for the same
// requester the existing task is returned with idempotent=true.
func (s *Store) CreateTask(ctx context.Context, input TaskInput) (Task, bool, error) {
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	if input.Type == "" {
		input.Type = "general"
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Task{}, false, fmt.Errorf("begin task create: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	if input.IdempotencyKey != "" {
		existing, findErr := scanTask(tx.QueryRow(ctx,
			`SELECT `+taskColumns+` FROM tasks
			 WHERE requested_by = $1 AND idempotency_key = $2`,
			input.RequestedBy, input.IdempotencyKey))
		if findErr == nil {
			return existing, true, nil
		}
		if !errors.Is(findErr, pgx.ErrNoRows) {
			return Task{}, false, fmt.Errorf("find idempotent task: %w", findErr)
		}
	}

	id, err := auth.NewPrefixedID("tsk_")
	if err != nil {
		return Task{}, false, fmt.Errorf("create task id: %w", err)
	}
	task, err := scanTask(tx.QueryRow(ctx,
		`INSERT INTO tasks(id, title, type, payload, priority, status, agent_id, organization_id,
		                   target_path, rule_id, rule_version, rule_snapshot, requested_by,
		                   requested_by_id, approval_id, max_retries, idempotency_key,
		                   created_at, updated_at)
		 VALUES($1, $2, $3, $4::jsonb, $5, $6, $7, $8, $9, $10, $11, $12::jsonb, $13, $14,
		        $15, $16, $17, $18, $18)
		 RETURNING `+taskColumns,
		id, input.Title, input.Type, string(input.Payload), input.Priority, TaskStatusQueued,
		input.AgentID, input.OrganizationID, input.TargetPath, input.RuleID, input.RuleVersion,
		nullableJSON(input.RuleSnapshot), input.RequestedBy, input.RequestedByID,
		input.ApprovalID, input.MaxRetries, input.IdempotencyKey, now))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" && input.IdempotencyKey != "" {
			// A concurrent request won the idempotency race; return its task.
			_ = tx.Rollback(ctx)
			existing, findErr := scanTask(s.pool.QueryRow(ctx,
				`SELECT `+taskColumns+` FROM tasks
				 WHERE requested_by = $1 AND idempotency_key = $2`,
				input.RequestedBy, input.IdempotencyKey))
			if findErr != nil {
				return Task{}, false, fmt.Errorf("find idempotent task after race: %w", findErr)
			}
			return existing, true, nil
		}
		return Task{}, false, fmt.Errorf("create task: %w", err)
	}

	if input.ApprovalID != "" {
		if err := consumeApprovalForTask(ctx, tx, input, task.ID, now); err != nil {
			return Task{}, false, err
		}
	}
	if err := tx.Commit(ctx); err != nil {
		return Task{}, false, fmt.Errorf("commit task create: %w", err)
	}
	return task, false, nil
}

// consumeApprovalForTask validates and consumes an approval inside the task
// creation transaction.
func consumeApprovalForTask(ctx context.Context, tx pgx.Tx, input TaskInput, taskID string, now time.Time) error {
	approval, err := scanApproval(tx.QueryRow(ctx,
		`SELECT `+approvalColumns+` FROM approvals WHERE id = $1 FOR UPDATE`, input.ApprovalID))
	if errors.Is(err, pgx.ErrNoRows) {
		return ErrApprovalNotFound
	}
	if err != nil {
		return fmt.Errorf("find approval for task: %w", err)
	}
	switch {
	case approval.Status != "approved":
		return ErrApprovalNotApproved
	case approval.UsedAt != nil:
		return ErrApprovalAlreadyUsed
	case !approval.ExpiresAt.After(now):
		return ErrApprovalExpired
	case input.ApprovalAction != "" && approval.Action != input.ApprovalAction:
		return ErrApprovalActionMismatch
	case approval.RequestedByID != "" && input.RequestedByID != "" && approval.RequestedByID != input.RequestedByID:
		return ErrApprovalNotOwned
	case approval.RequestedByID == "" && approval.RequestedBy != input.RequestedBy:
		return ErrApprovalNotOwned
	case approval.PlanHash != input.PlanHash:
		return ErrApprovalPlanMismatch
	}
	if _, err := tx.Exec(ctx,
		`UPDATE approvals SET used_at = $2, used_by_task_id = $3 WHERE id = $1`,
		approval.ID, now, taskID); err != nil {
		return fmt.Errorf("consume approval for task: %w", err)
	}
	return nil
}

// ListTasks returns tasks ordered newest first.
func (s *Store) ListTasks(ctx context.Context, filter TaskFilter) ([]Task, error) {
	limit := filter.Limit
	if limit <= 0 || limit > 10000 {
		limit = 200
	}
	query := `SELECT ` + taskColumns + ` FROM tasks`
	args := make([]any, 0, 8)
	conditions := make([]string, 0, 6)
	if filter.Status != "" {
		args = append(args, filter.Status)
		conditions = append(conditions, fmt.Sprintf("status = $%d", len(args)))
	}
	if filter.AgentID != "" {
		args = append(args, filter.AgentID)
		conditions = append(conditions, fmt.Sprintf("agent_id = $%d", len(args)))
	}
	if filter.OrganizationID != "" {
		args = append(args, filter.OrganizationID)
		conditions = append(conditions, fmt.Sprintf("organization_id = $%d", len(args)))
	}
	if filter.Priority != nil {
		args = append(args, *filter.Priority)
		conditions = append(conditions, fmt.Sprintf("priority = $%d", len(args)))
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
		return nil, fmt.Errorf("list tasks: %w", err)
	}
	defer rows.Close()
	tasks := make([]Task, 0, limit)
	for rows.Next() {
		task, scanErr := scanTask(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan task: %w", scanErr)
		}
		tasks = append(tasks, task)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate tasks: %w", err)
	}
	return tasks, nil
}

// FindTask returns one task by id.
func (s *Store) FindTask(ctx context.Context, id string) (Task, error) {
	task, err := scanTask(s.pool.QueryRow(ctx,
		`SELECT `+taskColumns+` FROM tasks WHERE id = $1`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return Task{}, ErrTaskNotFound
	}
	if err != nil {
		return Task{}, fmt.Errorf("find task: %w", err)
	}
	return task, nil
}

// ListQueuedTasksForAgent returns claimable queued tasks ordered by priority
// (highest first), then FIFO. Tasks explicitly assigned to another agent are
// excluded; unassigned tasks and tasks assigned to this agent are eligible.
func (s *Store) ListQueuedTasksForAgent(ctx context.Context, agentID string, limit int) ([]Task, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	rows, err := s.pool.Query(ctx,
		`SELECT `+taskColumns+` FROM tasks
		 WHERE status = $1 AND (agent_id = $2 OR agent_id = '')
		 ORDER BY priority DESC, created_at ASC, id ASC
		 LIMIT $3`, TaskStatusQueued, agentID, limit)
	if err != nil {
		return nil, fmt.Errorf("list queued tasks for agent: %w", err)
	}
	defer rows.Close()
	tasks := make([]Task, 0, limit)
	for rows.Next() {
		task, scanErr := scanTask(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan queued task: %w", scanErr)
		}
		tasks = append(tasks, task)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate queued tasks: %w", err)
	}
	return tasks, nil
}

// ClaimTask atomically claims one queued task for an agent. It returns false
// when the task is no longer claimable (already claimed, cancelled, or assigned
// to a different agent), letting the caller move on to the next candidate.
func (s *Store) ClaimTask(ctx context.Context, taskID, agentID string, now time.Time) (Task, bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	task, err := scanTask(s.pool.QueryRow(ctx,
		`UPDATE tasks
		 SET status = $3, agent_id = $2, claimed_at = $4, started_at = $4, updated_at = $4
		 WHERE id = $1 AND status = $5 AND (agent_id = $2 OR agent_id = '')
		 RETURNING `+taskColumns,
		taskID, agentID, TaskStatusClaimed, now, TaskStatusQueued))
	if errors.Is(err, pgx.ErrNoRows) {
		return Task{}, false, nil
	}
	if err != nil {
		return Task{}, false, fmt.Errorf("claim task: %w", err)
	}
	return task, true, nil
}

// ListResumableTasksForAgent returns tasks that are already claimed or running
// under this agent. Agents call it after reconnecting to resume in-flight work
// that was claimed before the connection dropped, instead of waiting for new
// queued tasks. Tasks are ordered by claim time so the oldest work resumes
// first.
func (s *Store) ListResumableTasksForAgent(ctx context.Context, agentID string, limit int) ([]Task, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	rows, err := s.pool.Query(ctx,
		`SELECT `+taskColumns+` FROM tasks
		 WHERE agent_id = $1 AND status IN ($2, $3)
		 ORDER BY claimed_at ASC NULLS LAST, id ASC
		 LIMIT $4`, agentID, TaskStatusClaimed, TaskStatusRunning, limit)
	if err != nil {
		return nil, fmt.Errorf("list resumable tasks for agent: %w", err)
	}
	defer rows.Close()
	tasks := make([]Task, 0, limit)
	for rows.Next() {
		task, scanErr := scanTask(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan resumable task: %w", scanErr)
		}
		tasks = append(tasks, task)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate resumable tasks: %w", err)
	}
	return tasks, nil
}

// FinishTask records the terminal result of a claimed task. Only the agent
// that claimed the task may report on it.
func (s *Store) FinishTask(ctx context.Context, taskID, agentID, status, output string, result []byte, errMsg string, now time.Time) (Task, error) {
	now = now.UTC().Truncate(time.Microsecond)
	if status != TaskStatusCompleted && status != TaskStatusFailed {
		return Task{}, fmt.Errorf("%w: invalid result status %q", ErrTaskInvalidState, status)
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Task{}, fmt.Errorf("begin task finish: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	current, err := scanTask(tx.QueryRow(ctx,
		`SELECT `+taskColumns+` FROM tasks WHERE id = $1 FOR UPDATE`, taskID))
	if errors.Is(err, pgx.ErrNoRows) {
		return Task{}, ErrTaskNotFound
	}
	if err != nil {
		return Task{}, fmt.Errorf("find task for finish: %w", err)
	}
	if current.AgentID != agentID {
		return Task{}, ErrTaskNotOwned
	}
	if current.Status != TaskStatusClaimed && current.Status != TaskStatusRunning {
		return Task{}, fmt.Errorf("%w: task is %s", ErrTaskInvalidState, current.Status)
	}
	updated, err := scanTask(tx.QueryRow(ctx,
		`UPDATE tasks
		 SET status = $2, output = $3, result = $4::jsonb, error = $5, completed_at = $6, updated_at = $6
		 WHERE id = $1
		 RETURNING `+taskColumns,
		taskID, status, output, nullableJSON(result), errMsg, now))
	if err != nil {
		return Task{}, fmt.Errorf("finish task: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return Task{}, fmt.Errorf("commit task finish: %w", err)
	}
	return updated, nil
}

// RetryTask re-queues a failed task, incrementing retry_count. It refuses
// tasks that are not failed or that exhausted max_retries.
func (s *Store) RetryTask(ctx context.Context, id string, now time.Time) (Task, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Task{}, fmt.Errorf("begin task retry: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	current, err := scanTask(tx.QueryRow(ctx,
		`SELECT `+taskColumns+` FROM tasks WHERE id = $1 FOR UPDATE`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return Task{}, ErrTaskNotFound
	}
	if err != nil {
		return Task{}, fmt.Errorf("find task for retry: %w", err)
	}
	if current.Status != TaskStatusFailed {
		return Task{}, fmt.Errorf("%w: task is %s", ErrTaskNotRetryable, current.Status)
	}
	if current.RetryCount >= current.MaxRetries {
		return Task{}, ErrMaxRetriesExceeded
	}
	updated, err := scanTask(tx.QueryRow(ctx,
		`UPDATE tasks
		 SET status = $2, retry_count = retry_count + 1, error = '', output = '',
		     result = NULL, completed_at = NULL, claimed_at = NULL, started_at = NULL, updated_at = $3
		 WHERE id = $1
		 RETURNING `+taskColumns,
		id, TaskStatusQueued, now))
	if err != nil {
		return Task{}, fmt.Errorf("retry task: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return Task{}, fmt.Errorf("commit task retry: %w", err)
	}
	return updated, nil
}

// CancelTask cancels a queued or claimed task. Cancelling an already cancelled
// task is idempotent and returns changed=false; terminal completed/failed tasks
// cannot be cancelled.
func (s *Store) CancelTask(ctx context.Context, id, cancelledBy string, now time.Time) (Task, bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Task{}, false, fmt.Errorf("begin task cancel: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	current, err := scanTask(tx.QueryRow(ctx,
		`SELECT `+taskColumns+` FROM tasks WHERE id = $1 FOR UPDATE`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return Task{}, false, ErrTaskNotFound
	}
	if err != nil {
		return Task{}, false, fmt.Errorf("find task for cancel: %w", err)
	}
	if current.Status == TaskStatusCancelled {
		return current, false, nil
	}
	if current.Status == TaskStatusCompleted || current.Status == TaskStatusFailed {
		return Task{}, false, fmt.Errorf("%w: task is %s", ErrTaskNotCancellable, current.Status)
	}
	updated, err := scanTask(tx.QueryRow(ctx,
		`UPDATE tasks SET status = $2, cancelled_at = $3, cancelled_by = $4, updated_at = $3
		 WHERE id = $1
		 RETURNING `+taskColumns,
		id, TaskStatusCancelled, now, cancelledBy))
	if err != nil {
		return Task{}, false, fmt.Errorf("cancel task: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return Task{}, false, fmt.Errorf("commit task cancel: %w", err)
	}
	return updated, true, nil
}

// taskPayloadBytes is a small helper for callers building TaskInput payloads.
func TaskPayloadOrEmpty(raw []byte) []byte {
	if len(bytes.TrimSpace(raw)) == 0 {
		return []byte("{}")
	}
	return raw
}
