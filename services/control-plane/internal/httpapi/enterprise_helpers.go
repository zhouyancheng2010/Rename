package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// pathID extracts a single URL path segment and rejects values that could be
// used to smuggle path separators or traversal sequences into identifiers.
func pathID(r *http.Request, name string) string {
	value := strings.TrimSpace(r.PathValue(name))
	if value == "" || value == "." || value == ".." ||
		strings.ContainsAny(value, "/\\") {
		return ""
	}
	return value
}

// readJSONBody decodes a required JSON request body with a size cap.
func readJSONBody(w http.ResponseWriter, r *http.Request, maxBytes int64, dst any) bool {
	r.Body = http.MaxBytesReader(w, r.Body, maxBytes)
	if err := json.NewDecoder(r.Body).Decode(dst); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return false
	}
	return true
}

// readOptionalJSONBody decodes a JSON request body when present. An empty body
// leaves dst untouched and succeeds; malformed JSON fails with 400.
func readOptionalJSONBody(w http.ResponseWriter, r *http.Request, maxBytes int64, dst any) bool {
	r.Body = http.MaxBytesReader(w, r.Body, maxBytes)
	raw, err := io.ReadAll(r.Body)
	if err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return false
	}
	trimmed := bytes.TrimSpace(raw)
	if len(trimmed) == 0 {
		return true
	}
	if err := json.Unmarshal(trimmed, dst); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json", "request body must be valid JSON")
		return false
	}
	return true
}

// rawJSON embeds a stored JSON document in a response, or nil when absent.
func rawJSON(raw []byte) any {
	trimmed := bytes.TrimSpace(raw)
	if len(trimmed) == 0 || bytes.Equal(trimmed, []byte("null")) {
		return nil
	}
	return json.RawMessage(trimmed)
}

func containsString(values []string, target string) bool {
	for _, value := range values {
		if value == target {
			return true
		}
	}
	return false
}

func formatTime(value time.Time) string {
	return value.UTC().Format(time.RFC3339)
}

func optionalTime(value *time.Time) any {
	if value == nil {
		return nil
	}
	return value.UTC().Format(time.RFC3339)
}

// loginOrganizationAllowed reports whether a user may bind a login session to
// the requested organization. Administrators may select any existing
// organization; other accounts must be members.
func (s *Server) loginOrganizationAllowed(ctx context.Context, user store.User, orgID string) (bool, error) {
	if _, err := s.store.FindOrganization(ctx, orgID); err != nil {
		if errors.Is(err, store.ErrOrganizationNotFound) {
			return false, nil
		}
		return false, err
	}
	if user.Role == RoleAdmin {
		return true, nil
	}
	orgIDs, err := s.store.ListUserOrganizationIDs(ctx, user.ID)
	if err != nil {
		return false, err
	}
	return containsString(orgIDs, orgID), nil
}

// userOrgIDs returns the organization ids a user belongs to.
func (s *Server) userOrgIDs(ctx context.Context, user store.User) ([]string, error) {
	return s.store.ListUserOrganizationIDs(ctx, user.ID)
}

// canAccessOrg reports whether the user may see data associated with an
// organization. Global data (empty organization id) is visible to every staff
// account; organization-scoped data is visible to administrators and members.
func canAccessOrg(user store.User, orgIDs []string, organizationID string) bool {
	if organizationID == "" {
		return true
	}
	if user.Role == RoleAdmin {
		return true
	}
	return containsString(orgIDs, organizationID)
}

// requireOrgVisible writes a generic 404 when a non-admin caller is not a
// member of the organization, avoiding existence leaks across tenants.
func (s *Server) requireOrgVisible(w http.ResponseWriter, r *http.Request, user store.User, orgIDs []string, organizationID string) bool {
	if canAccessOrg(user, orgIDs, organizationID) {
		return true
	}
	writeError(w, http.StatusNotFound, "not_found", "resource not found")
	return false
}

// queryLimit parses a bounded limit query parameter.
func queryLimit(r *http.Request, fallback, maximum int) int {
	raw := strings.TrimSpace(r.URL.Query().Get("limit"))
	if raw == "" {
		return fallback
	}
	parsed, err := strconv.Atoi(raw)
	if err != nil || parsed <= 0 {
		return fallback
	}
	if parsed > maximum {
		return maximum
	}
	return parsed
}

// queryBool parses an optional boolean query parameter. It returns nil when the
// parameter is absent or invalid.
func queryBool(r *http.Request, name string) *bool {
	raw := strings.ToLower(strings.TrimSpace(r.URL.Query().Get(name)))
	if raw == "" {
		return nil
	}
	switch raw {
	case "1", "true", "yes":
		value := true
		return &value
	case "0", "false", "no":
		value := false
		return &value
	default:
		return nil
	}
}
