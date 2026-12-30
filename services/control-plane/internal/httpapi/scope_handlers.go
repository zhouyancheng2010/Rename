package httpapi

import (
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"strings"

	"renamehub.local/control-plane/internal/pathscope"
	"renamehub.local/control-plane/internal/store"
)

func pathScopesPayload(user store.User, scopes []string) map[string]any {
	if scopes == nil {
		scopes = []string{}
	}
	return map[string]any{
		"user_id":     user.ID,
		"user_name":   user.Name,
		"path_scopes": scopes,
		"scopes":      scopes,
	}
}

// handleUserScopes serves GET/PUT /api/v1/users/{id}/scopes. Any authenticated
// user may read their own scopes; only administrators may read another user's
// scopes or change them.
func (s *Server) handleUserScopes(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	userID := pathID(r, "id")
	if userID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "user id is required")
		return
	}
	if r.Method == http.MethodPut {
		s.setUserScopes(w, r, actor, userID)
		return
	}
	if actor.Role != RoleAdmin && actor.ID != userID {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden",
			"only administrators or the account owner may read path scopes")
		return
	}
	target, err := s.store.FindUserByID(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "user not found")
			return
		}
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load path scopes")
		return
	}
	scopes, err := s.store.GetUserPathScopes(r.Context(), target.ID)
	if err != nil {
		slog.Error("loading user path scopes failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load path scopes")
		return
	}
	writeOK(w, pathScopesPayload(target, scopes))
}

type setPathScopesRequest struct {
	PathScopes *[]json.RawMessage `json:"path_scopes"`
	Scopes     *[]json.RawMessage `json:"scopes"`
	Roots      *[]json.RawMessage `json:"roots"`
}

type pathScopeEntry struct {
	Path   string `json:"path"`
	Access string `json:"access"`
}

func parsePathScopeEntries(raw []json.RawMessage) ([]string, error) {
	entries := make([]string, 0, len(raw))
	for _, item := range raw {
		var asString string
		if err := json.Unmarshal(item, &asString); err == nil {
			entries = append(entries, asString)
			continue
		}
		var asObject pathScopeEntry
		if err := json.Unmarshal(item, &asObject); err != nil {
			return nil, pathscope.ErrInvalid
		}
		access := strings.ToLower(strings.TrimSpace(asObject.Access))
		switch access {
		case "", "allow", "read", "write", "rw", "ro":
		default:
			return nil, pathscope.ErrInvalid
		}
		if strings.TrimSpace(asObject.Path) == "" {
			return nil, pathscope.ErrEmpty
		}
		entries = append(entries, asObject.Path)
	}
	return entries, nil
}

func (s *Server) setUserScopes(w http.ResponseWriter, r *http.Request, actor store.User, userID string) {
	if actor.Role != RoleAdmin {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden",
			"only administrators may change path scopes")
		return
	}
	target, err := s.store.FindUserByID(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "user not found")
			return
		}
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not update path scopes")
		return
	}
	var request setPathScopesRequest
	if !readJSONBody(w, r, 128*1024, &request) {
		return
	}
	var raw []json.RawMessage
	switch {
	case request.PathScopes != nil:
		raw = *request.PathScopes
	case request.Scopes != nil:
		raw = *request.Scopes
	case request.Roots != nil:
		raw = *request.Roots
	default:
		writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
			"path_scopes is required")
		return
	}
	entries, err := parsePathScopeEntries(raw)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
			"each scope must be an absolute path string or {path, access} object")
		return
	}
	scopes, err := pathscope.ValidateRoots(entries)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_path_scope",
			pathScopeErrorMessage(err))
		return
	}
	if err := s.store.SetUserPathScopes(r.Context(), target.ID, scopes, actor.Name, s.nowTime()); err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "user not found")
			return
		}
		slog.Error("saving user path scopes failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not update path scopes")
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "user_scopes_updated", "user:"+target.ID,
		"", clientIP(r))
	writeOK(w, pathScopesPayload(target, scopes))
}

func pathScopeErrorMessage(err error) string {
	switch {
	case errors.Is(err, pathscope.ErrEmpty):
		return "path scope must not be empty"
	case errors.Is(err, pathscope.ErrNotAbsolute):
		return "path scope must be an absolute path"
	case errors.Is(err, pathscope.ErrTraversal):
		return "path scope must not contain '..' segments"
	case errors.Is(err, pathscope.ErrInvalid):
		return "path scope is invalid or too long"
	default:
		return "path scope is invalid"
	}
}
