package httpapi

import (
	"bytes"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"strings"

	"renamehub.local/control-plane/internal/store"
)

func catalogNoun(kind string) string {
	if kind == store.CatalogKindTemplate {
		return "template"
	}
	return "rule"
}

func catalogItemPayload(item store.CatalogItem) map[string]any {
	tags := item.Tags
	if tags == nil {
		tags = []string{}
	}
	payload := map[string]any{
		"id":              item.ID,
		"name":            item.Name,
		"description":     item.Description,
		"organization_id": item.OrganizationID,
		"version":         item.Version,
		"enabled":         item.Enabled,
		"author":          item.Author,
		"author_id":       item.AuthorID,
		"updated_by":      item.UpdatedBy,
		"tags":            tags,
		"created_at":      formatTime(item.CreatedAt),
		"updated_at":      formatTime(item.UpdatedAt),
	}
	if item.Kind == store.CatalogKindTemplate {
		payload["template"] = rawJSON(item.Content)
		if len(item.Extra) > 0 {
			payload["variables"] = rawJSON(item.Extra)
		} else {
			payload["variables"] = map[string]any{}
		}
	} else {
		payload["definition"] = rawJSON(item.Content)
	}
	return payload
}

func catalogVersionPayload(version store.CatalogVersion, kind string) map[string]any {
	tags := version.Tags
	if tags == nil {
		tags = []string{}
	}
	payload := map[string]any{
		"kind":        version.Kind,
		"item_id":     version.ItemID,
		"version":     version.Version,
		"name":        version.Name,
		"description": version.Description,
		"enabled":     version.Enabled,
		"author":      version.Author,
		"updated_by":  version.UpdatedBy,
		"tags":        tags,
		"created_at":  formatTime(version.CreatedAt),
	}
	if kind == store.CatalogKindTemplate {
		payload["template"] = rawJSON(version.Content)
		if len(version.Extra) > 0 {
			payload["variables"] = rawJSON(version.Extra)
		} else {
			payload["variables"] = map[string]any{}
		}
	} else {
		payload["definition"] = rawJSON(version.Content)
	}
	return payload
}

func normalizeTags(tags []string) ([]string, bool) {
	if len(tags) > 20 {
		return nil, false
	}
	normalized := make([]string, 0, len(tags))
	seen := make(map[string]struct{}, len(tags))
	for _, tag := range tags {
		trimmed := strings.TrimSpace(tag)
		if trimmed == "" || len([]rune(trimmed)) > 40 {
			return nil, false
		}
		if _, exists := seen[trimmed]; exists {
			continue
		}
		seen[trimmed] = struct{}{}
		normalized = append(normalized, trimmed)
	}
	return normalized, true
}

// normalizeCatalogContent validates a rule definition or template body. Both
// may be a JSON object or a string (a textual DSL / template); null and other
// scalar shapes are rejected.
func normalizeCatalogContent(raw json.RawMessage, allowString bool) ([]byte, bool) {
	trimmed := bytes.TrimSpace(raw)
	if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
		return nil, false
	}
	var decoded any
	if err := json.Unmarshal(trimmed, &decoded); err != nil {
		return nil, false
	}
	switch decoded.(type) {
	case map[string]any:
		return append([]byte(nil), trimmed...), true
	case string:
		if allowString {
			return append([]byte(nil), trimmed...), true
		}
	}
	return nil, false
}

// normalizeVariables validates template variables (object or array).
func normalizeVariables(raw json.RawMessage) ([]byte, bool) {
	trimmed := bytes.TrimSpace(raw)
	if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
		return nil, true
	}
	var decoded any
	if err := json.Unmarshal(trimmed, &decoded); err != nil {
		return nil, false
	}
	switch decoded.(type) {
	case map[string]any, []any:
		return append([]byte(nil), trimmed...), true
	}
	return nil, false
}

type catalogWriteRequest struct {
	Name           *string         `json:"name"`
	Description    *string         `json:"description"`
	OrganizationID *string         `json:"organization_id"`
	Enabled        *bool           `json:"enabled"`
	Definition     json.RawMessage `json:"definition"`
	DSL            json.RawMessage `json:"dsl"`
	Content        json.RawMessage `json:"content"`
	Template       json.RawMessage `json:"template"`
	Variables      json.RawMessage `json:"variables"`
	Tags           *[]string       `json:"tags"`
}

func firstNonEmptyRaw(values ...json.RawMessage) json.RawMessage {
	for _, value := range values {
		trimmed := bytes.TrimSpace(value)
		if len(trimmed) > 0 && !bytes.Equal(trimmed, []byte("null")) {
			return trimmed
		}
	}
	return nil
}

func (s *Server) handleCatalogList(kind string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
		if !ok {
			return
		}
		orgFilter := strings.TrimSpace(r.URL.Query().Get("organization_id"))
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list "+catalogNoun(kind)+"s")
			return
		}
		if orgFilter != "" {
			if _, err := s.store.FindOrganization(r.Context(), orgFilter); err != nil {
				if errors.Is(err, store.ErrOrganizationNotFound) {
					writeError(w, http.StatusNotFound, "not_found", "organization not found")
					return
				}
				slog.Error("organization lookup failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error",
					"could not list "+catalogNoun(kind)+"s")
				return
			}
			if !s.requireOrgVisible(w, r, actor, orgIDs, orgFilter) {
				return
			}
		}
		filter := store.CatalogFilter{
			Kind:      kind,
			All:       actor.Role == RoleAdmin,
			OrgIDs:    orgIDs,
			FilterOrg: orgFilter,
			Enabled:   queryBool(r, "enabled"),
			Limit:     queryLimit(r, 200, 500),
		}
		items, err := s.store.ListCatalogItems(r.Context(), filter)
		if err != nil {
			slog.Error("listing catalog items failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list "+catalogNoun(kind)+"s")
			return
		}
		payload := make([]map[string]any, 0, len(items))
		for _, item := range items {
			payload = append(payload, catalogItemPayload(item))
		}
		key := catalogNoun(kind) + "s"
		writeOK(w, map[string]any{key: payload})
	}
}

func (s *Server) handleCatalogCreate(kind string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
		if !ok {
			return
		}
		var request catalogWriteRequest
		if !readJSONBody(w, r, 512*1024, &request) {
			return
		}
		noun := catalogNoun(kind)
		invalidCode := "invalid_" + noun
		if request.Name == nil || strings.TrimSpace(*request.Name) == "" {
			writeError(w, http.StatusUnprocessableEntity, invalidCode, "name is required")
			return
		}
		name := strings.TrimSpace(*request.Name)
		if len([]rune(name)) > 100 {
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				"name must be at most 100 characters")
			return
		}
		description := ""
		if request.Description != nil {
			description = strings.TrimSpace(*request.Description)
		}
		if len([]rune(description)) > 500 {
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				"description must be at most 500 characters")
			return
		}
		enabled := true
		if request.Enabled != nil {
			enabled = *request.Enabled
		}
		tags := []string{}
		if request.Tags != nil {
			normalized, ok := normalizeTags(*request.Tags)
			if !ok {
				writeError(w, http.StatusUnprocessableEntity, invalidCode,
					"tags must be at most 20 non-empty entries of at most 40 characters")
				return
			}
			tags = normalized
		}
		var contentRaw json.RawMessage
		var extra []byte
		if kind == store.CatalogKindTemplate {
			contentRaw = firstNonEmptyRaw(request.Template, request.Content)
		} else {
			contentRaw = firstNonEmptyRaw(request.Definition, request.DSL, request.Content)
		}
		content, valid := normalizeCatalogContent(contentRaw, true)
		if !valid {
			field := "definition"
			if kind == store.CatalogKindTemplate {
				field = "template"
			}
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				field+" is required and must be a JSON object or string")
			return
		}
		if kind == store.CatalogKindTemplate {
			variables, ok := normalizeVariables(request.Variables)
			if !ok {
				writeError(w, http.StatusUnprocessableEntity, invalidCode,
					"variables must be a JSON object or array")
				return
			}
			extra = variables
		}
		orgID := ""
		if request.OrganizationID != nil {
			orgID = strings.TrimSpace(*request.OrganizationID)
		}
		if orgID != "" {
			if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
				if errors.Is(err, store.ErrOrganizationNotFound) {
					writeError(w, http.StatusNotFound, "not_found", "organization not found")
					return
				}
				slog.Error("organization lookup failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error",
					"could not create "+noun)
				return
			}
			orgIDs, err := s.userOrgIDs(r.Context(), actor)
			if err != nil {
				slog.Error("listing user organizations failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error",
					"could not create "+noun)
				return
			}
			if !s.requireOrgVisible(w, r, actor, orgIDs, orgID) {
				return
			}
		}
		item, err := s.store.CreateCatalogItem(r.Context(), store.CatalogInput{
			Kind:           kind,
			Name:           name,
			Description:    description,
			OrganizationID: orgID,
			Enabled:        enabled,
			Author:         actor.Name,
			AuthorID:       actor.ID,
			Content:        content,
			Extra:          extra,
			Tags:           tags,
			Now:            s.nowTime(),
		})
		if err != nil {
			if errors.Is(err, store.ErrCatalogNameExists) {
				writeError(w, http.StatusConflict, noun+"_exists",
					"a "+noun+" with this name already exists in this scope")
				return
			}
			slog.Error("creating catalog item failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create "+noun)
			return
		}
		s.recordAuditOrg(r.Context(), actor.Name, noun+"_created", noun+":"+item.ID,
			item.OrganizationID, clientIP(r))
		writeOK(w, map[string]any{noun: catalogItemPayload(item)})
	}
}

// catalogWriteAllowed enforces the catalog write policy: administrators may
// manage any item; operators may manage items in organizations they belong to
// or global items they authored. Non-members never learn that an item exists.
func (s *Server) catalogWriteAllowed(w http.ResponseWriter, r *http.Request, actor store.User, item store.CatalogItem) bool {
	if actor.Role == RoleAdmin {
		return true
	}
	if item.OrganizationID != "" {
		// Membership was already verified by the visibility check.
		return true
	}
	if item.AuthorID != "" {
		if item.AuthorID == actor.ID {
			return true
		}
	} else if item.Author == actor.Name {
		return true
	}
	s.recordAuditOrg(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path,
		item.OrganizationID, clientIP(r))
	writeError(w, http.StatusForbidden, "forbidden",
		"only administrators or the item author may modify a global "+catalogNoun(item.Kind))
	return false
}

func (s *Server) handleCatalogItem(kind string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
		if !ok {
			return
		}
		noun := catalogNoun(kind)
		itemID := pathID(r, "id")
		if itemID == "" {
			writeError(w, http.StatusBadRequest, "invalid_request", noun+" id is required")
			return
		}
		item, err := s.store.FindCatalogItem(r.Context(), kind, itemID)
		if err != nil {
			if errors.Is(err, store.ErrCatalogNotFound) {
				writeError(w, http.StatusNotFound, "not_found", noun+" not found")
				return
			}
			slog.Error("catalog lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not load "+noun)
			return
		}
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not load "+noun)
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, item.OrganizationID) {
			return
		}
		switch r.Method {
		case http.MethodGet:
			writeOK(w, map[string]any{noun: catalogItemPayload(item)})
			return
		case http.MethodDelete:
			if actor.Role == RoleAuditor {
				s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
					r.Method+" "+r.URL.Path, item.OrganizationID, clientIP(r))
				writeError(w, http.StatusForbidden, "forbidden",
					"insufficient permissions for this action")
				return
			}
			if !s.catalogWriteAllowed(w, r, actor, item) {
				return
			}
			if err := s.store.DeleteCatalogItem(r.Context(), kind, item.ID); err != nil {
				if errors.Is(err, store.ErrCatalogNotFound) {
					writeError(w, http.StatusNotFound, "not_found", noun+" not found")
					return
				}
				slog.Error("deleting catalog item failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error",
					"could not delete "+noun)
				return
			}
			s.recordAuditOrg(r.Context(), actor.Name, noun+"_deleted", noun+":"+item.ID,
				item.OrganizationID, clientIP(r))
			writeOK(w, map[string]any{"deleted": true, "id": item.ID})
			return
		case http.MethodPut:
			if actor.Role == RoleAuditor {
				s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
					r.Method+" "+r.URL.Path, item.OrganizationID, clientIP(r))
				writeError(w, http.StatusForbidden, "forbidden",
					"insufficient permissions for this action")
				return
			}
			if !s.catalogWriteAllowed(w, r, actor, item) {
				return
			}
			s.updateCatalogItem(w, r, actor, item)
			return
		default:
			writeError(w, http.StatusMethodNotAllowed, "method_not_allowed", "method not allowed")
		}
	}
}

func (s *Server) updateCatalogItem(w http.ResponseWriter, r *http.Request, actor store.User, item store.CatalogItem) {
	kind := item.Kind
	noun := catalogNoun(kind)
	invalidCode := "invalid_" + noun
	var request catalogWriteRequest
	if !readJSONBody(w, r, 512*1024, &request) {
		return
	}
	update := store.CatalogUpdate{}
	if request.Name != nil {
		name := strings.TrimSpace(*request.Name)
		if name == "" || len([]rune(name)) > 100 {
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				"name must be 1-100 characters")
			return
		}
		update.Name = &name
	}
	if request.Description != nil {
		description := strings.TrimSpace(*request.Description)
		if len([]rune(description)) > 500 {
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				"description must be at most 500 characters")
			return
		}
		update.Description = &description
	}
	if request.Enabled != nil {
		update.Enabled = request.Enabled
	}
	if request.Tags != nil {
		normalized, ok := normalizeTags(*request.Tags)
		if !ok {
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				"tags must be at most 20 non-empty entries of at most 40 characters")
			return
		}
		update.Tags = &normalized
	}
	var contentRaw json.RawMessage
	if kind == store.CatalogKindTemplate {
		contentRaw = firstNonEmptyRaw(request.Template, request.Content)
	} else {
		contentRaw = firstNonEmptyRaw(request.Definition, request.DSL, request.Content)
	}
	if contentRaw != nil {
		content, valid := normalizeCatalogContent(contentRaw, true)
		if !valid {
			field := "definition"
			if kind == store.CatalogKindTemplate {
				field = "template"
			}
			writeError(w, http.StatusUnprocessableEntity, invalidCode,
				field+" must be a JSON object or string")
			return
		}
		update.Content = content
	}
	if kind == store.CatalogKindTemplate {
		if len(bytes.TrimSpace(request.Variables)) > 0 {
			variables, ok := normalizeVariables(request.Variables)
			if !ok {
				writeError(w, http.StatusUnprocessableEntity, invalidCode,
					"variables must be a JSON object or array")
				return
			}
			update.Extra = variables
		}
	}
	if request.OrganizationID != nil {
		orgID := strings.TrimSpace(*request.OrganizationID)
		if orgID != "" {
			if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
				if errors.Is(err, store.ErrOrganizationNotFound) {
					writeError(w, http.StatusNotFound, "not_found", "organization not found")
					return
				}
				slog.Error("organization lookup failed", "error", err)
				writeError(w, http.StatusInternalServerError, "internal_error",
					"could not update "+noun)
				return
			}
			if actor.Role != RoleAdmin {
				orgIDs, err := s.userOrgIDs(r.Context(), actor)
				if err != nil {
					slog.Error("listing user organizations failed", "error", err)
					writeError(w, http.StatusInternalServerError, "internal_error",
						"could not update "+noun)
					return
				}
				if !containsString(orgIDs, orgID) {
					writeError(w, http.StatusNotFound, "not_found", "organization not found")
					return
				}
			}
		} else if actor.Role != RoleAdmin && item.OrganizationID != "" {
			// Operators cannot move an organization item into the global scope.
			s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
				r.Method+" "+r.URL.Path, item.OrganizationID, clientIP(r))
			writeError(w, http.StatusForbidden, "forbidden",
				"only administrators may move an organization item to the global scope")
			return
		}
		update.OrganizationID = &orgID
	}
	updated, err := s.store.UpdateCatalogItem(r.Context(), kind, item.ID, update,
		actor.Name, s.nowTime())
	if err != nil {
		switch {
		case errors.Is(err, store.ErrCatalogNotFound):
			writeError(w, http.StatusNotFound, "not_found", noun+" not found")
		case errors.Is(err, store.ErrCatalogNameExists):
			writeError(w, http.StatusConflict, noun+"_exists",
				"a "+noun+" with this name already exists in this scope")
		default:
			slog.Error("updating catalog item failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not update "+noun)
		}
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, noun+"_updated", noun+":"+updated.ID,
		updated.OrganizationID, clientIP(r))
	writeOK(w, map[string]any{noun: catalogItemPayload(updated)})
}

func (s *Server) handleCatalogVersions(kind string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
		if !ok {
			return
		}
		noun := catalogNoun(kind)
		itemID := pathID(r, "id")
		if itemID == "" {
			writeError(w, http.StatusBadRequest, "invalid_request", noun+" id is required")
			return
		}
		item, err := s.store.FindCatalogItem(r.Context(), kind, itemID)
		if err != nil {
			if errors.Is(err, store.ErrCatalogNotFound) {
				writeError(w, http.StatusNotFound, "not_found", noun+" not found")
				return
			}
			slog.Error("catalog lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not load "+noun+" versions")
			return
		}
		orgIDs, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not load "+noun+" versions")
			return
		}
		if !s.requireOrgVisible(w, r, actor, orgIDs, item.OrganizationID) {
			return
		}
		versions, err := s.store.ListCatalogVersions(r.Context(), kind, item.ID)
		if err != nil {
			slog.Error("listing catalog versions failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not load "+noun+" versions")
			return
		}
		payload := make([]map[string]any, 0, len(versions))
		for _, version := range versions {
			payload = append(payload, catalogVersionPayload(version, kind))
		}
		writeOK(w, map[string]any{"versions": payload})
	}
}
