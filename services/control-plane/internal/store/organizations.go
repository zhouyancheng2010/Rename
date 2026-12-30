package store

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	"renamehub.local/control-plane/internal/auth"
)

// Organization kinds. A project is represented as an organization node with
// kind "project" so tenants, departments and projects share one hierarchy.
const (
	OrganizationKindCompany    = "company"
	OrganizationKindDepartment = "department"
	OrganizationKindProject    = "project"
)

// Organization member roles.
const (
	OrgRoleAdmin  = "org_admin"
	OrgRoleMember = "member"
	OrgRoleViewer = "viewer"
)

var (
	// ErrOrganizationNotFound is returned when an organization does not exist.
	ErrOrganizationNotFound = errors.New("organization not found")
	// ErrOrganizationExists is returned when the name or slug is already taken.
	ErrOrganizationExists = errors.New("organization already exists")
	// ErrOrganizationMemberExists is returned when a user is already a member.
	ErrOrganizationMemberExists = errors.New("organization member already exists")
	// ErrOrganizationMemberNotFound is returned when a membership does not exist.
	ErrOrganizationMemberNotFound = errors.New("organization member not found")
	// ErrLastOrgAdmin is returned when removing the final org_admin.
	ErrLastOrgAdmin = errors.New("organization must keep at least one org_admin")
)

// Organization is a tenant / company / department / project node.
type Organization struct {
	ID          string    `json:"id"`
	Name        string    `json:"name"`
	Slug        string    `json:"slug"`
	Description string    `json:"description"`
	Kind        string    `json:"kind"`
	ParentID    string    `json:"parent_id"`
	CreatedBy   string    `json:"created_by"`
	CreatedAt   time.Time `json:"created_at"`
	MemberCount int       `json:"member_count"`
}

// OrganizationMember projects a membership together with account details.
type OrganizationMember struct {
	OrganizationID string    `json:"organization_id"`
	UserID         string    `json:"user_id"`
	UserName       string    `json:"user_name"`
	DisplayName    string    `json:"display_name"`
	GlobalRole     string    `json:"role"`
	OrgRole        string    `json:"org_role"`
	AddedBy        string    `json:"added_by"`
	AddedAt        time.Time `json:"added_at"`
}

const organizationColumns = `o.id, o.name, o.slug, o.description, o.kind, o.parent_id,
	o.created_by, o.created_at,
	(SELECT count(*) FROM organization_members m WHERE m.organization_id = o.id)`

// organizationReturningColumns is the INSERT ... RETURNING variant; it uses the
// target table directly because an alias is only available in SELECT queries.
const organizationReturningColumns = `id, name, slug, description, kind, parent_id,
	created_by, created_at,
	(SELECT count(*) FROM organization_members m WHERE m.organization_id = organizations.id)`

func scanOrganization(row rowScanner) (Organization, error) {
	var org Organization
	err := row.Scan(&org.ID, &org.Name, &org.Slug, &org.Description, &org.Kind,
		&org.ParentID, &org.CreatedBy, &org.CreatedAt, &org.MemberCount)
	if err != nil {
		return Organization{}, err
	}
	return org, nil
}

// CreateOrganization inserts a new organization node.
func (s *Store) CreateOrganization(ctx context.Context, name, slug, description, kind, parentID, createdBy string) (Organization, error) {
	id, err := auth.NewPrefixedID("org_")
	if err != nil {
		return Organization{}, fmt.Errorf("create organization id: %w", err)
	}
	org, err := scanOrganization(s.pool.QueryRow(ctx,
		`INSERT INTO organizations(id, name, slug, description, kind, parent_id, created_by)
		 VALUES($1, $2, $3, $4, $5, $6, $7)
		 RETURNING `+organizationReturningColumns,
		id, name, slug, description, kind, parentID, createdBy,
	))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" {
			return Organization{}, ErrOrganizationExists
		}
		return Organization{}, fmt.Errorf("create organization: %w", err)
	}
	return org, nil
}

// ListOrganizations returns organizations ordered by creation time. A nil
// orgIDs slice returns every organization (admin view); a non-nil slice limits
// the result to those ids. An empty kind disables kind filtering.
func (s *Store) ListOrganizations(ctx context.Context, orgIDs []string, kind string) ([]Organization, error) {
	query := `SELECT ` + organizationColumns + ` FROM organizations o`
	args := make([]any, 0, 2)
	conditions := make([]string, 0, 2)
	if orgIDs != nil {
		args = append(args, orgIDs)
		conditions = append(conditions, fmt.Sprintf("o.id = ANY($%d)", len(args)))
	}
	if kind != "" {
		args = append(args, kind)
		conditions = append(conditions, fmt.Sprintf("o.kind = $%d", len(args)))
	}
	if len(conditions) > 0 {
		query += " WHERE " + joinConditions(conditions)
	}
	query += " ORDER BY o.created_at ASC, o.id ASC"
	rows, err := s.pool.Query(ctx, query, args...)
	if err != nil {
		return nil, fmt.Errorf("list organizations: %w", err)
	}
	defer rows.Close()
	organizations := make([]Organization, 0, 8)
	for rows.Next() {
		org, scanErr := scanOrganization(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan organization: %w", scanErr)
		}
		organizations = append(organizations, org)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate organizations: %w", err)
	}
	return organizations, nil
}

// FindOrganization returns one organization by id.
func (s *Store) FindOrganization(ctx context.Context, id string) (Organization, error) {
	org, err := scanOrganization(s.pool.QueryRow(ctx,
		`SELECT `+organizationColumns+` FROM organizations o WHERE o.id = $1`, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return Organization{}, ErrOrganizationNotFound
	}
	if err != nil {
		return Organization{}, fmt.Errorf("find organization: %w", err)
	}
	return org, nil
}

const organizationMemberColumns = `m.organization_id, m.user_id, u.name, u.display_name,
	u.role, m.org_role, m.added_by, m.added_at`

func scanOrganizationMember(row rowScanner) (OrganizationMember, error) {
	var member OrganizationMember
	err := row.Scan(&member.OrganizationID, &member.UserID, &member.UserName,
		&member.DisplayName, &member.GlobalRole, &member.OrgRole, &member.AddedBy, &member.AddedAt)
	if err != nil {
		return OrganizationMember{}, err
	}
	return member, nil
}

// AddOrganizationMember adds a user to an organization. Duplicate membership
// returns ErrOrganizationMemberExists.
func (s *Store) AddOrganizationMember(ctx context.Context, orgID, userID, orgRole, addedBy string, now time.Time) (OrganizationMember, error) {
	now = now.UTC().Truncate(time.Microsecond)
	var userExists bool
	if err := s.pool.QueryRow(ctx,
		`SELECT EXISTS(SELECT 1 FROM users WHERE id = $1)`, userID).Scan(&userExists); err != nil {
		return OrganizationMember{}, fmt.Errorf("check user for organization member: %w", err)
	}
	if !userExists {
		return OrganizationMember{}, ErrUserNotFound
	}
	_, err := s.pool.Exec(ctx,
		`INSERT INTO organization_members(organization_id, user_id, org_role, added_by, added_at)
		 VALUES($1, $2, $3, $4, $5)`,
		orgID, userID, orgRole, addedBy, now)
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) {
			switch pgErr.Code {
			case "23505":
				return OrganizationMember{}, ErrOrganizationMemberExists
			case "23503":
				return OrganizationMember{}, ErrOrganizationNotFound
			}
		}
		return OrganizationMember{}, fmt.Errorf("add organization member: %w", err)
	}
	return s.FindOrganizationMember(ctx, orgID, userID)
}

// FindOrganizationMember returns one membership joined with account details.
func (s *Store) FindOrganizationMember(ctx context.Context, orgID, userID string) (OrganizationMember, error) {
	member, err := scanOrganizationMember(s.pool.QueryRow(ctx,
		`SELECT `+organizationMemberColumns+`
		 FROM organization_members m JOIN users u ON u.id = m.user_id
		 WHERE m.organization_id = $1 AND m.user_id = $2`, orgID, userID))
	if errors.Is(err, pgx.ErrNoRows) {
		return OrganizationMember{}, ErrOrganizationMemberNotFound
	}
	if err != nil {
		return OrganizationMember{}, fmt.Errorf("find organization member: %w", err)
	}
	return member, nil
}

// ListOrganizationMembers returns members of an organization.
func (s *Store) ListOrganizationMembers(ctx context.Context, orgID string) ([]OrganizationMember, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT `+organizationMemberColumns+`
		 FROM organization_members m JOIN users u ON u.id = m.user_id
		 WHERE m.organization_id = $1
		 ORDER BY m.added_at ASC, m.user_id ASC`, orgID)
	if err != nil {
		return nil, fmt.Errorf("list organization members: %w", err)
	}
	defer rows.Close()
	members := make([]OrganizationMember, 0, 8)
	for rows.Next() {
		member, scanErr := scanOrganizationMember(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan organization member: %w", scanErr)
		}
		members = append(members, member)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate organization members: %w", err)
	}
	return members, nil
}

// RemoveOrganizationMember removes a membership. The final org_admin of an
// organization cannot be removed, so an organization never becomes orphaned.
func (s *Store) RemoveOrganizationMember(ctx context.Context, orgID, userID string) (bool, error) {
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return false, fmt.Errorf("begin remove organization member: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var orgRole string
	err = tx.QueryRow(ctx,
		`SELECT org_role FROM organization_members
		 WHERE organization_id = $1 AND user_id = $2 FOR UPDATE`, orgID, userID).Scan(&orgRole)
	if errors.Is(err, pgx.ErrNoRows) {
		return false, ErrOrganizationMemberNotFound
	}
	if err != nil {
		return false, fmt.Errorf("find organization member for removal: %w", err)
	}
	if orgRole == OrgRoleAdmin {
		var adminCount int
		if err := tx.QueryRow(ctx,
			`SELECT count(*) FROM organization_members
			 WHERE organization_id = $1 AND org_role = $2`, orgID, OrgRoleAdmin).Scan(&adminCount); err != nil {
			return false, fmt.Errorf("count organization admins: %w", err)
		}
		if adminCount <= 1 {
			return false, ErrLastOrgAdmin
		}
	}
	if _, err := tx.Exec(ctx,
		`DELETE FROM organization_members WHERE organization_id = $1 AND user_id = $2`,
		orgID, userID); err != nil {
		return false, fmt.Errorf("remove organization member: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return false, fmt.Errorf("commit remove organization member: %w", err)
	}
	return true, nil
}

// ListUserOrganizationIDs returns the organization ids a user belongs to.
func (s *Store) ListUserOrganizationIDs(ctx context.Context, userID string) ([]string, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT organization_id FROM organization_members WHERE user_id = $1
		 ORDER BY added_at ASC, organization_id ASC`, userID)
	if err != nil {
		return nil, fmt.Errorf("list user organizations: %w", err)
	}
	defer rows.Close()
	ids := make([]string, 0, 4)
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, fmt.Errorf("scan user organization: %w", err)
		}
		ids = append(ids, id)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate user organizations: %w", err)
	}
	return ids, nil
}

func joinConditions(conditions []string) string {
	result := ""
	for index, condition := range conditions {
		if index > 0 {
			result += " AND "
		}
		result += condition
	}
	return result
}
