package httpapi

import (
	"net/http"

	"renamehub.local/control-plane/internal/store"
)

const (
	// RoleAdmin can manage users, sessions, audit, agents and system settings.
	RoleAdmin = "admin"
	// RoleOperator can read sessions but cannot manage users or audit.
	RoleOperator = "operator"
	// RoleAuditor has read-only access to audit and system information.
	RoleAuditor = "auditor"
)

var knownRoles = map[string]struct{}{
	RoleAdmin:    {},
	RoleOperator: {},
	RoleAuditor:  {},
}

func validRole(role string) bool {
	_, ok := knownRoles[role]
	return ok
}

func roleAllowed(role string, allowed ...string) bool {
	for _, candidate := range allowed {
		if role == candidate {
			return true
		}
	}
	return false
}

// requireRole authenticates the request and enforces one of the allowed roles.
// Unauthenticated callers receive 401; authenticated callers without a
// permitted role receive 403 and an access_denied audit entry.
func (s *Server) requireRole(w http.ResponseWriter, r *http.Request, allowed ...string) (store.User, string, bool) {
	user, tokenHash, ok := s.authenticate(w, r)
	if !ok {
		return store.User{}, "", false
	}
	if !roleAllowed(user.Role, allowed...) {
		s.recordAudit(r.Context(), user.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden",
			"insufficient permissions for this action")
		return store.User{}, "", false
	}
	return user, tokenHash, true
}
