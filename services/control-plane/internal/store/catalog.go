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

// Catalog kinds. Rules and templates share one versioned catalog table so
// their version history and organization isolation stay identical.
const (
	CatalogKindRule     = "rule"
	CatalogKindTemplate = "template"
)

var (
	// ErrCatalogNotFound is returned when a rule or template does not exist.
	ErrCatalogNotFound = errors.New("catalog item not found")
	// ErrCatalogNameExists is returned when a name is taken in the same scope.
	ErrCatalogNameExists = errors.New("catalog item name already exists")
)

// CatalogItem is a versioned rule or template.
type CatalogItem struct {
	ID             string
	Kind           string
	Name           string
	Description    string
	OrganizationID string
	Version        int
	Enabled        bool
	Author         string
	AuthorID       string
	UpdatedBy      string
	Content        []byte
	Extra          []byte
	Tags           []string
	CreatedAt      time.Time
	UpdatedAt      time.Time
}

// CatalogInput describes a new rule or template.
type CatalogInput struct {
	Kind           string
	Name           string
	Description    string
	OrganizationID string
	Enabled        bool
	Author         string
	AuthorID       string
	Content        []byte
	Extra          []byte
	Tags           []string
	Now            time.Time
}

// CatalogUpdate carries partial updates; nil fields are left unchanged.
type CatalogUpdate struct {
	Name           *string
	Description    *string
	OrganizationID *string
	Enabled        *bool
	Content        []byte
	Extra          []byte
	Tags           *[]string
}

// CatalogFilter selects rules or templates for listing.
type CatalogFilter struct {
	Kind       string
	All        bool
	OrgIDs     []string
	FilterOrg  string
	Enabled    *bool
	Limit      int
}

// CatalogVersion is one immutable snapshot of a rule or template.
type CatalogVersion struct {
	Kind        string
	ItemID      string
	Version     int
	Name        string
	Description string
	Content     []byte
	Extra       []byte
	Tags        []string
	Enabled     bool
	Author      string
	UpdatedBy   string
	CreatedAt   time.Time
}

const catalogColumns = `id, kind, name, description, organization_id, version, enabled,
	author, author_id, updated_by, content, extra, tags, created_at, updated_at`

func scanCatalogItem(row rowScanner) (CatalogItem, error) {
	var item CatalogItem
	var content, extra, tags []byte
	err := row.Scan(&item.ID, &item.Kind, &item.Name, &item.Description, &item.OrganizationID,
		&item.Version, &item.Enabled, &item.Author, &item.AuthorID, &item.UpdatedBy,
		&content, &extra, &tags, &item.CreatedAt, &item.UpdatedAt)
	if err != nil {
		return CatalogItem{}, err
	}
	item.Content = content
	if len(extra) > 0 {
		item.Extra = extra
	}
	item.Tags = decodeStringArray(tags)
	return item, nil
}

// CreateCatalogItem inserts a rule/template at version 1 and records its first
// version snapshot.
func (s *Store) CreateCatalogItem(ctx context.Context, input CatalogInput) (CatalogItem, error) {
	id, err := auth.NewPrefixedID(input.Kind + "_")
	if err != nil {
		return CatalogItem{}, fmt.Errorf("create catalog id: %w", err)
	}
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return CatalogItem{}, fmt.Errorf("begin catalog create: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	item, err := scanCatalogItem(tx.QueryRow(ctx,
		`INSERT INTO catalog_items(id, kind, name, description, organization_id, version, enabled,
		                          author, author_id, updated_by, content, extra, tags, created_at, updated_at)
		 VALUES($1, $2, $3, $4, $5, 1, $6, $7, $8, $9, $10::jsonb, $11::jsonb, $12::jsonb, $13, $13)
		 RETURNING `+catalogColumns,
		id, input.Kind, input.Name, input.Description, input.OrganizationID, input.Enabled,
		input.Author, input.AuthorID, input.Author, string(input.Content),
		nullableJSON(input.Extra), encodeStringArray(input.Tags), now))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" {
			return CatalogItem{}, ErrCatalogNameExists
		}
		return CatalogItem{}, fmt.Errorf("create catalog item: %w", err)
	}
	if err := insertCatalogVersion(ctx, tx, item); err != nil {
		return CatalogItem{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return CatalogItem{}, fmt.Errorf("commit catalog create: %w", err)
	}
	return item, nil
}

func insertCatalogVersion(ctx context.Context, tx pgx.Tx, item CatalogItem) error {
	if _, err := tx.Exec(ctx,
		`INSERT INTO catalog_versions(kind, item_id, version, name, description, content, extra,
		                              tags, enabled, author, updated_by, created_at)
		 VALUES($1, $2, $3, $4, $5, $6::jsonb, $7::jsonb, $8::jsonb, $9, $10, $11, $12)`,
		item.Kind, item.ID, item.Version, item.Name, item.Description, string(item.Content),
		nullableJSON(item.Extra), encodeStringArray(item.Tags), item.Enabled,
		item.Author, item.UpdatedBy, item.UpdatedAt); err != nil {
		return fmt.Errorf("record catalog version: %w", err)
	}
	return nil
}

// ListCatalogItems returns rules or templates ordered by creation time.
func (s *Store) ListCatalogItems(ctx context.Context, filter CatalogFilter) ([]CatalogItem, error) {
	limit := filter.Limit
	if limit <= 0 || limit > 500 {
		limit = 200
	}
	query := `SELECT ` + catalogColumns + ` FROM catalog_items WHERE kind = $1`
	args := []any{filter.Kind}
	if filter.FilterOrg != "" {
		args = append(args, filter.FilterOrg)
		query += fmt.Sprintf(" AND organization_id = $%d", len(args))
	} else if !filter.All {
		args = append(args, filter.OrgIDs)
		query += fmt.Sprintf(" AND (organization_id = '' OR organization_id = ANY($%d))", len(args))
	}
	if filter.Enabled != nil {
		args = append(args, *filter.Enabled)
		query += fmt.Sprintf(" AND enabled = $%d", len(args))
	}
	args = append(args, limit)
	query += fmt.Sprintf(" ORDER BY created_at ASC, id ASC LIMIT $%d", len(args))

	rows, err := s.pool.Query(ctx, query, args...)
	if err != nil {
		return nil, fmt.Errorf("list catalog items: %w", err)
	}
	defer rows.Close()
	items := make([]CatalogItem, 0, 16)
	for rows.Next() {
		item, scanErr := scanCatalogItem(rows)
		if scanErr != nil {
			return nil, fmt.Errorf("scan catalog item: %w", scanErr)
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate catalog items: %w", err)
	}
	return items, nil
}

// FindCatalogItem returns one rule or template by kind and id.
func (s *Store) FindCatalogItem(ctx context.Context, kind, id string) (CatalogItem, error) {
	item, err := scanCatalogItem(s.pool.QueryRow(ctx,
		`SELECT `+catalogColumns+` FROM catalog_items WHERE kind = $1 AND id = $2`, kind, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return CatalogItem{}, ErrCatalogNotFound
	}
	if err != nil {
		return CatalogItem{}, fmt.Errorf("find catalog item: %w", err)
	}
	return item, nil
}

// UpdateCatalogItem applies a partial update, increments the version and
// records an immutable version snapshot in the same transaction.
func (s *Store) UpdateCatalogItem(ctx context.Context, kind, id string, update CatalogUpdate, updatedBy string, now time.Time) (CatalogItem, error) {
	now = now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = time.Now().UTC().Truncate(time.Microsecond)
	}
	tx, err := s.pool.Begin(ctx)
	if err != nil {
		return CatalogItem{}, fmt.Errorf("begin catalog update: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	current, err := scanCatalogItem(tx.QueryRow(ctx,
		`SELECT `+catalogColumns+` FROM catalog_items WHERE kind = $1 AND id = $2 FOR UPDATE`, kind, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return CatalogItem{}, ErrCatalogNotFound
	}
	if err != nil {
		return CatalogItem{}, fmt.Errorf("find catalog item for update: %w", err)
	}
	if update.Name != nil {
		current.Name = *update.Name
	}
	if update.Description != nil {
		current.Description = *update.Description
	}
	if update.OrganizationID != nil {
		current.OrganizationID = *update.OrganizationID
	}
	if update.Enabled != nil {
		current.Enabled = *update.Enabled
	}
	if len(update.Content) > 0 {
		current.Content = update.Content
	}
	if len(update.Extra) > 0 {
		current.Extra = update.Extra
	}
	if update.Tags != nil {
		current.Tags = *update.Tags
	}
	current.Version++
	current.UpdatedBy = updatedBy
	current.UpdatedAt = now

	updated, err := scanCatalogItem(tx.QueryRow(ctx,
		`UPDATE catalog_items
		 SET name = $3, description = $4, organization_id = $5, version = $6, enabled = $7,
		     updated_by = $8, content = $9::jsonb, extra = $10::jsonb, tags = $11::jsonb, updated_at = $12
		 WHERE kind = $1 AND id = $2
		 RETURNING `+catalogColumns,
		kind, id, current.Name, current.Description, current.OrganizationID, current.Version,
		current.Enabled, current.UpdatedBy, string(current.Content), nullableJSON(current.Extra),
		encodeStringArray(current.Tags), now))
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" {
			return CatalogItem{}, ErrCatalogNameExists
		}
		return CatalogItem{}, fmt.Errorf("update catalog item: %w", err)
	}
	if err := insertCatalogVersion(ctx, tx, updated); err != nil {
		return CatalogItem{}, err
	}
	if err := tx.Commit(ctx); err != nil {
		return CatalogItem{}, fmt.Errorf("commit catalog update: %w", err)
	}
	return updated, nil
}

// DeleteCatalogItem removes a rule or template and its version history.
func (s *Store) DeleteCatalogItem(ctx context.Context, kind, id string) error {
	tag, err := s.pool.Exec(ctx, `DELETE FROM catalog_items WHERE kind = $1 AND id = $2`, kind, id)
	if err != nil {
		return fmt.Errorf("delete catalog item: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrCatalogNotFound
	}
	return nil
}

// ListCatalogVersions returns every snapshot of a rule or template, newest
// version first.
func (s *Store) ListCatalogVersions(ctx context.Context, kind, itemID string) ([]CatalogVersion, error) {
	rows, err := s.pool.Query(ctx,
		`SELECT kind, item_id, version, name, description, content, extra, tags, enabled,
		        author, updated_by, created_at
		 FROM catalog_versions WHERE kind = $1 AND item_id = $2
		 ORDER BY version DESC`, kind, itemID)
	if err != nil {
		return nil, fmt.Errorf("list catalog versions: %w", err)
	}
	defer rows.Close()
	versions := make([]CatalogVersion, 0, 8)
	for rows.Next() {
		var version CatalogVersion
		var content, extra, tags []byte
		if err := rows.Scan(&version.Kind, &version.ItemID, &version.Version, &version.Name,
			&version.Description, &content, &extra, &tags, &version.Enabled,
			&version.Author, &version.UpdatedBy, &version.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan catalog version: %w", err)
		}
		version.Content = content
		if len(extra) > 0 {
			version.Extra = extra
		}
		version.Tags = decodeStringArray(tags)
		versions = append(versions, version)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate catalog versions: %w", err)
	}
	return versions, nil
}
