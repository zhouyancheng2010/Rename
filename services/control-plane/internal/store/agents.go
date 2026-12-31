package store

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	"renamehub.local/control-plane/internal/auth"
)

const (
	// AgentStatusPending means a registration code was issued but the agent has
	// not exchanged it for a token yet.
	AgentStatusPending = "pending"
	// AgentStatusActive means the agent registered and holds a valid token.
	AgentStatusActive = "active"
	// AgentStatusRevoked means the agent was revoked by an administrator.
	AgentStatusRevoked = "revoked"
)

var (
	// ErrAgentNotFound is returned when an agent id or token is unknown.
	ErrAgentNotFound = errors.New("agent not found")
	// ErrAgentNameExists is returned when an agent name is already taken.
	ErrAgentNameExists = errors.New("agent name already exists")
	// ErrRegistrationCodeInvalid is returned when a registration code is
	// unknown, expired, already used, or belongs to a revoked agent.
	ErrRegistrationCodeInvalid = errors.New("registration code is invalid")
	// ErrAgentMTLSFingerprintInUse is returned when a client certificate
	// fingerprint is already bound to another active agent.
	ErrAgentMTLSFingerprintInUse = errors.New("mtls fingerprint is already bound to another agent")
)

// Agent is the persisted agent model. Secret digests are intentionally not
// part of this struct; only display prefixes leave the store.
type Agent struct {
	ID                        string
	Name                      string
	Description               string
	Status                    string
	RegistrationCodePrefix    string
	RegistrationCodeExpiresAt time.Time
	RegistrationCodeUsedAt    *time.Time
	TokenPrefix               string
	CreatedBy                 string
	OwnerUserID               string
	PathScopes                []string
	RegisteredRoots           []string
	CreatedAt                 time.Time
	RegisteredAt              *time.Time
	LastSeenAt                *time.Time
	RevokedAt                 *time.Time
	RevokedBy                 string
	// MTLS binding: the SHA-256 fingerprint (lowercase hex) of the client
	// certificate bound to the agent, its subject and SANs, and when it was
	// bound. Empty fingerprint means the agent authenticates with its bearer
	// token only (unless RH_AGENT_MTLS_REQUIRED forbids that).
	MTLSFingerprint string
	MTLSSubject     string
	MTLSSAN         []string
	MTLSBoundAt     *time.Time
}

const agentColumns = `id, name, description, status, registration_code_prefix,
	registration_code_expires_at, registration_code_used_at, token_prefix,
	created_by, owner_user_id, path_scopes, registered_roots,
	created_at, registered_at, last_seen_at, revoked_at, revoked_by,
	mtls_fingerprint, mtls_subject, mtls_san, mtls_bound_at`

type rowScanner interface {
	Scan(dest ...any) error
}

func scanAgent(row rowScanner) (Agent, error) {
	var agent Agent
	var pathScopesJSON, registeredRootsJSON, mtlsSANJSON []byte
	err := row.Scan(
		&agent.ID,
		&agent.Name,
		&agent.Description,
		&agent.Status,
		&agent.RegistrationCodePrefix,
		&agent.RegistrationCodeExpiresAt,
		&agent.RegistrationCodeUsedAt,
		&agent.TokenPrefix,
		&agent.CreatedBy,
		&agent.OwnerUserID,
		&pathScopesJSON,
		&registeredRootsJSON,
		&agent.CreatedAt,
		&agent.RegisteredAt,
		&agent.LastSeenAt,
		&agent.RevokedAt,
		&agent.RevokedBy,
		&agent.MTLSFingerprint,
		&agent.MTLSSubject,
		&mtlsSANJSON,
		&agent.MTLSBoundAt,
	)
	if err != nil {
		return Agent{}, err
	}
	agent.PathScopes = decodeStringArray(pathScopesJSON)
	agent.RegisteredRoots = decodeStringArray(registeredRootsJSON)
	agent.MTLSSAN = decodeStringArray(mtlsSANJSON)
	return agent, nil
}

func decodeStringArray(raw []byte) []string {
	if len(raw) == 0 {
		return []string{}
	}
	var values []string
	if err := json.Unmarshal(raw, &values); err != nil || values == nil {
		return []string{}
	}
	return values
}

func encodeStringArray(values []string) string {
	if values == nil {
		values = []string{}
	}
	encoded, err := json.Marshal(values)
	if err != nil {
		return "[]"
	}
	return string(encoded)
}

// AgentCreateInput carries the extended agent creation options.
type AgentCreateInput struct {
	Name                      string
	Description               string
	CreatedBy                 string
	OwnerUserID               string
	PathScopes                []string
	RegistrationCodeHash      string
	RegistrationCodePrefix    string
	RegistrationExpiresAt     time.Time
	// MTLSFingerprint optionally pre-binds an expected client certificate
	// fingerprint (SHA-256 hex) at agent creation time.
	MTLSFingerprint string
}

// CreateAgent stores a pending agent and the digest/prefix of its one-time
// registration code. The raw code is never persisted.
func (s *Store) CreateAgent(ctx context.Context, name, description, createdBy, registrationCodeHash, registrationCodePrefix string, registrationExpiresAt time.Time) (Agent, error) {
	return s.CreateAgentWithOptions(ctx, AgentCreateInput{
		Name:                   name,
		Description:            description,
		CreatedBy:              createdBy,
		RegistrationCodeHash:   registrationCodeHash,
		RegistrationCodePrefix: registrationCodePrefix,
		RegistrationExpiresAt:  registrationExpiresAt,
	})
}

// CreateAgentWithOptions stores a pending agent together with its owner and
// optional explicit path scopes.
func (s *Store) CreateAgentWithOptions(ctx context.Context, input AgentCreateInput) (Agent, error) {
	id, err := auth.NewPrefixedID("agt_")
	if err != nil {
		return Agent{}, fmt.Errorf("create agent id: %w", err)
	}
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`INSERT INTO agents(id, name, description, status, registration_code_hash,
		                    registration_code_prefix, registration_code_expires_at, created_by,
		                    owner_user_id, path_scopes, registered_roots, mtls_fingerprint)
		 VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9, $10::jsonb, '[]'::jsonb, $11)
		 RETURNING `+agentColumns,
		id, input.Name, input.Description, AgentStatusPending, input.RegistrationCodeHash,
		input.RegistrationCodePrefix, input.RegistrationExpiresAt.UTC(), input.CreatedBy,
		input.OwnerUserID, encodeStringArray(input.PathScopes), strings.ToLower(strings.TrimSpace(input.MTLSFingerprint)),
	))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" && pgErr.ConstraintName == "agents_name_key" {
			return Agent{}, ErrAgentNameExists
		}
		if errors.As(err, &pgErr) && pgErr.Code == "23505" && pgErr.ConstraintName == "agents_mtls_fingerprint_idx" {
			return Agent{}, ErrAgentMTLSFingerprintInUse
		}
		return Agent{}, fmt.Errorf("create agent: %w", err)
	}
	return agent, nil
}

// BindAgentMTLS records the client certificate bound to an agent. It is called
// after a successful registration when the agent presented a verified client
// certificate. The fingerprint is stored as lowercase hex SHA-256.
func (s *Store) BindAgentMTLS(ctx context.Context, agentID, fingerprint, subject string, sans []string, now time.Time) (Agent, error) {
	fingerprint = strings.ToLower(strings.TrimSpace(fingerprint))
	if fingerprint == "" {
		return Agent{}, errors.New("mtls fingerprint is required")
	}
	now = now.UTC().Truncate(time.Microsecond)
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`UPDATE agents
		 SET mtls_fingerprint = $2, mtls_subject = $3, mtls_san = $4::jsonb, mtls_bound_at = $5
		 WHERE id = $1
		 RETURNING `+agentColumns,
		agentID, fingerprint, subject, encodeStringArray(sans), now))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrAgentNotFound
	}
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" && pgErr.ConstraintName == "agents_mtls_fingerprint_idx" {
			return Agent{}, ErrAgentMTLSFingerprintInUse
		}
		return Agent{}, fmt.Errorf("bind agent mtls: %w", err)
	}
	return agent, nil
}

// ClearAgentMTLS removes the client certificate binding from an agent. The
// agent can then re-register or be re-bound by an administrator.
func (s *Store) ClearAgentMTLS(ctx context.Context, agentID string) (Agent, error) {
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`UPDATE agents
		 SET mtls_fingerprint = '', mtls_subject = '', mtls_san = '[]'::jsonb, mtls_bound_at = NULL
		 WHERE id = $1
		 RETURNING `+agentColumns, agentID))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrAgentNotFound
	}
	if err != nil {
		return Agent{}, fmt.Errorf("clear agent mtls: %w", err)
	}
	return agent, nil
}

// FindAgentByName looks up an agent by its unique name.
func (s *Store) FindAgentByName(ctx context.Context, name string) (Agent, error) {
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`SELECT `+agentColumns+` FROM agents WHERE name = $1`, name))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrAgentNotFound
	}
	if err != nil {
		return Agent{}, fmt.Errorf("find agent by name: %w", err)
	}
	return agent, nil
}

// FindAgentByID looks up an agent by its opaque id.
func (s *Store) FindAgentByID(ctx context.Context, agentID string) (Agent, error) {
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`SELECT `+agentColumns+` FROM agents WHERE id = $1`, agentID))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrAgentNotFound
	}
	if err != nil {
		return Agent{}, fmt.Errorf("find agent by id: %w", err)
	}
	return agent, nil
}

// FindAgentByRegistrationCodeHash resolves the pending agent that owns a
// registration code digest. It is used to enforce path scopes before the
// one-time code is consumed; RegisterAgentWithRoots still consumes it
// atomically.
func (s *Store) FindAgentByRegistrationCodeHash(ctx context.Context, registrationCodeHash string) (Agent, error) {
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`SELECT `+agentColumns+` FROM agents WHERE registration_code_hash = $1`,
		registrationCodeHash))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrRegistrationCodeInvalid
	}
	if err != nil {
		return Agent{}, fmt.Errorf("find agent by registration code: %w", err)
	}
	return agent, nil
}

// ListAgents returns every agent ordered by creation time. Secret digests are
// never selected.
func (s *Store) ListAgents(ctx context.Context) ([]Agent, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT `+agentColumns+` FROM agents ORDER BY created_at ASC, id ASC`)
	if err != nil {
		return nil, fmt.Errorf("list agents: %w", err)
	}
	defer rows.Close()
	agents := make([]Agent, 0, 8)
	for rows.Next() {
		agent, err := scanAgent(rows)
		if err != nil {
			return nil, fmt.Errorf("scan agent: %w", err)
		}
		agents = append(agents, agent)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate agents: %w", err)
	}
	return agents, nil
}

// RegisterAgent atomically consumes a one-time registration code and attaches
// the supplied token digest/prefix to the agent. The raw token is never
// persisted.
func (s *Store) RegisterAgent(ctx context.Context, registrationCodeHash, tokenHash, tokenPrefix string, now time.Time) (Agent, error) {
	return s.RegisterAgentWithRoots(ctx, registrationCodeHash, tokenHash, tokenPrefix, nil, now)
}

// RegisterAgentWithRoots atomically consumes a one-time registration code,
// attaches the supplied token digest/prefix and records the agent's declared
// filesystem roots.
func (s *Store) RegisterAgentWithRoots(ctx context.Context, registrationCodeHash, tokenHash, tokenPrefix string, roots []string, now time.Time) (Agent, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Agent{}, fmt.Errorf("begin agent registration: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var id, status string
	var usedAt *time.Time
	var expiresAt time.Time
	var revokedAt *time.Time
	err = tx.QueryRow(ctx,
		`SELECT id, status, registration_code_used_at, registration_code_expires_at, revoked_at
		 FROM agents WHERE registration_code_hash = $1 FOR UPDATE`,
		registrationCodeHash,
	).Scan(&id, &status, &usedAt, &expiresAt, &revokedAt)
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrRegistrationCodeInvalid
	}
	if err != nil {
		return Agent{}, fmt.Errorf("find agent registration code: %w", err)
	}
	if status != AgentStatusPending || usedAt != nil || revokedAt != nil || !expiresAt.After(now) {
		return Agent{}, ErrRegistrationCodeInvalid
	}
	agent, err := scanAgent(tx.QueryRow(ctx,
		`UPDATE agents
		 SET status = $2, registration_code_used_at = $3, registered_at = $3,
		     token_hash = $4, token_prefix = $5, registered_roots = $6::jsonb
		 WHERE id = $1
		 RETURNING `+agentColumns,
		id, AgentStatusActive, now, tokenHash, tokenPrefix, encodeStringArray(roots),
	))
	if err != nil {
		return Agent{}, fmt.Errorf("activate agent: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return Agent{}, fmt.Errorf("commit agent registration: %w", err)
	}
	return agent, nil
}

// FindAgentByTokenHash resolves an agent bearer token digest.
func (s *Store) FindAgentByTokenHash(ctx context.Context, tokenHash string) (Agent, error) {
	agent, err := scanAgent(s.pool.QueryRow(ctx,
		`SELECT `+agentColumns+` FROM agents WHERE token_hash = $1 AND token_hash <> ''`,
		tokenHash))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, ErrAgentNotFound
	}
	if err != nil {
		return Agent{}, fmt.Errorf("find agent by token: %w", err)
	}
	return agent, nil
}

// TouchAgentLastSeen records a heartbeat timestamp for an active agent.
func (s *Store) TouchAgentLastSeen(ctx context.Context, agentID string, now time.Time) error {
	tag, err := s.pool.Exec(ctx,
		`UPDATE agents SET last_seen_at = $2 WHERE id = $1`,
		agentID, now.UTC().Truncate(time.Microsecond))
	if err != nil {
		return fmt.Errorf("touch agent: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrAgentNotFound
	}
	return nil
}

// RevokeAgent marks an agent as revoked. It is idempotent: revoking an already
// revoked agent returns the current record and changed=false.
func (s *Store) RevokeAgent(ctx context.Context, agentID, revokedBy string, now time.Time) (Agent, bool, error) {
	now = now.UTC().Truncate(time.Microsecond)
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return Agent{}, false, fmt.Errorf("begin agent revoke: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	agent, err := scanAgent(tx.QueryRow(ctx,
		`SELECT `+agentColumns+` FROM agents WHERE id = $1 FOR UPDATE`, agentID))
	if errors.Is(err, pgx.ErrNoRows) {
		return Agent{}, false, ErrAgentNotFound
	}
	if err != nil {
		return Agent{}, false, fmt.Errorf("find agent for revoke: %w", err)
	}
	if agent.Status == AgentStatusRevoked || agent.RevokedAt != nil {
		if err := tx.Commit(ctx); err != nil {
			return Agent{}, false, fmt.Errorf("commit agent revoke read: %w", err)
		}
		return agent, false, nil
	}
	updated, err := scanAgent(tx.QueryRow(ctx,
		`UPDATE agents
		 SET status = $2, revoked_at = $3, revoked_by = $4
		 WHERE id = $1
		 RETURNING `+agentColumns,
		agentID, AgentStatusRevoked, now, revokedBy,
	))
	if err != nil {
		return Agent{}, false, fmt.Errorf("revoke agent: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return Agent{}, false, fmt.Errorf("commit agent revoke: %w", err)
	}
	return updated, true, nil
}
