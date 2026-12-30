package httpapi

import (
	"errors"
	"log/slog"
	"net/http"
	"regexp"
	"strings"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

var organizationSlugPattern = regexp.MustCompile(`^[a-z0-9][a-z0-9-]{1,63}$`)

func organizationPayload(org store.Organization) map[string]any {
	return map[string]any{
		"id":           org.ID,
		"name":         org.Name,
		"slug":         org.Slug,
		"description":  org.Description,
		"kind":         org.Kind,
		"parent_id":    org.ParentID,
		"created_by":   org.CreatedBy,
		"created_at":   formatTime(org.CreatedAt),
		"member_count": org.MemberCount,
	}
}

func organizationMemberPayload(member store.OrganizationMember) map[string]any {
	return map[string]any{
		"organization_id": member.OrganizationID,
		"user_id":         member.UserID,
		"user_name":       member.UserName,
		"display_name":    member.DisplayName,
		"role":            member.GlobalRole,
		"org_role":        member.OrgRole,
		"added_by":        member.AddedBy,
		"added_at":        formatTime(member.AddedAt),
	}
}

func validOrganizationKind(kind string) bool {
	switch kind {
	case store.OrganizationKindCompany, store.OrganizationKindDepartment, store.OrganizationKindProject:
		return true
	}
	return false
}

func validOrgRole(role string) bool {
	switch role {
	case store.OrgRoleAdmin, store.OrgRoleMember, store.OrgRoleViewer:
		return true
	}
	return false
}

func (s *Server) handleOrganizations(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	if r.Method == http.MethodPost {
		s.createOrganization(w, r, actor)
		return
	}
	kind := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("kind")))
	if kind != "" && !validOrganizationKind(kind) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"kind must be one of: company, department, project")
		return
	}
	var orgIDs []string
	if actor.Role != RoleAdmin {
		ids, err := s.userOrgIDs(r.Context(), actor)
		if err != nil {
			slog.Error("listing user organizations failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not list organizations")
			return
		}
		orgIDs = ids
	}
	organizations, err := s.store.ListOrganizations(r.Context(), orgIDs, kind)
	if err != nil {
		slog.Error("listing organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list organizations")
		return
	}
	payload := make([]map[string]any, 0, len(organizations))
	for _, org := range organizations {
		payload = append(payload, organizationPayload(org))
	}
	writeOK(w, map[string]any{"organizations": payload})
}

type createOrganizationRequest struct {
	Name        string `json:"name"`
	Slug        string `json:"slug"`
	Description string `json:"description"`
	Kind        string `json:"kind"`
	ParentID    string `json:"parent_id"`
}

func (s *Server) createOrganization(w http.ResponseWriter, r *http.Request, actor store.User) {
	if actor.Role != RoleAdmin {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden", "insufficient permissions for this action")
		return
	}
	var request createOrganizationRequest
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	request.Slug = strings.ToLower(strings.TrimSpace(request.Slug))
	request.Description = strings.TrimSpace(request.Description)
	request.Kind = strings.ToLower(strings.TrimSpace(request.Kind))
	request.ParentID = strings.TrimSpace(request.ParentID)
	if request.Name == "" || len([]rune(request.Name)) > 80 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"name is required and must be at most 80 characters")
		return
	}
	if len([]rune(request.Description)) > 500 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"description must be at most 500 characters")
		return
	}
	if request.Kind == "" {
		request.Kind = store.OrganizationKindCompany
	}
	if !validOrganizationKind(request.Kind) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"kind must be one of: company, department, project")
		return
	}
	if request.Slug == "" {
		id, err := auth.NewID()
		if err != nil {
			slog.Error("organization slug generation failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create organization")
			return
		}
		request.Slug = "org-" + id[:8]
	}
	if !organizationSlugPattern.MatchString(request.Slug) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"slug must be 2-64 characters of lowercase letters, digits or hyphen")
		return
	}
	if request.ParentID != "" {
		if _, err := s.store.FindOrganization(r.Context(), request.ParentID); err != nil {
			if errors.Is(err, store.ErrOrganizationNotFound) {
				writeError(w, http.StatusUnprocessableEntity, "invalid_parent",
					"parent organization does not exist")
				return
			}
			slog.Error("parent organization lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not create organization")
			return
		}
	}
	org, err := s.store.CreateOrganization(r.Context(), request.Name, request.Slug,
		request.Description, request.Kind, request.ParentID, actor.Name)
	if err != nil {
		if errors.Is(err, store.ErrOrganizationExists) {
			writeError(w, http.StatusConflict, "organization_exists",
				"an organization with this name or slug already exists")
			return
		}
		slog.Error("organization creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create organization")
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "organization_created", "organization:"+org.ID,
		org.ID, clientIP(r))
	writeOK(w, map[string]any{"organization": organizationPayload(org)})
}

func (s *Server) handleOrganization(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	orgID := pathID(r, "id")
	if orgID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "organization id is required")
		return
	}
	org, err := s.store.FindOrganization(r.Context(), orgID)
	if err != nil {
		if errors.Is(err, store.ErrOrganizationNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
		slog.Error("organization lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load organization")
		return
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load organization")
		return
	}
	if !s.requireOrgVisible(w, r, actor, orgIDs, org.ID) {
		return
	}
	writeOK(w, map[string]any{"organization": organizationPayload(org)})
}

func (s *Server) handleOrganizationMembers(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator, RoleAuditor)
	if !ok {
		return
	}
	if r.Method == http.MethodPost {
		s.addOrganizationMember(w, r, actor)
		return
	}
	orgID := pathID(r, "id")
	if orgID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "organization id is required")
		return
	}
	if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
		if errors.Is(err, store.ErrOrganizationNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
		slog.Error("organization lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load organization members")
		return
	}
	orgIDs, err := s.userOrgIDs(r.Context(), actor)
	if err != nil {
		slog.Error("listing user organizations failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load organization members")
		return
	}
	if !s.requireOrgVisible(w, r, actor, orgIDs, orgID) {
		return
	}
	members, err := s.store.ListOrganizationMembers(r.Context(), orgID)
	if err != nil {
		slog.Error("listing organization members failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not load organization members")
		return
	}
	payload := make([]map[string]any, 0, len(members))
	for _, member := range members {
		payload = append(payload, organizationMemberPayload(member))
	}
	writeOK(w, map[string]any{"members": payload})
}

type addOrganizationMemberRequest struct {
	UserID   string `json:"user_id"`
	UserName string `json:"user_name"`
	Name     string `json:"name"`
	OrgRole  string `json:"org_role"`
	Role     string `json:"role"`
}

func (s *Server) addOrganizationMember(w http.ResponseWriter, r *http.Request, actor store.User) {
	if actor.Role == RoleAuditor {
		s.recordAudit(r.Context(), actor.Name, "access_denied", r.Method+" "+r.URL.Path, clientIP(r))
		writeError(w, http.StatusForbidden, "forbidden", "insufficient permissions for this action")
		return
	}
	orgID := pathID(r, "id")
	if orgID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request", "organization id is required")
		return
	}
	if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
		if errors.Is(err, store.ErrOrganizationNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
		slog.Error("organization lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not add organization member")
		return
	}
	if actor.Role != RoleAdmin {
		membership, err := s.store.FindOrganizationMember(r.Context(), orgID, actor.ID)
		if err != nil {
			if errors.Is(err, store.ErrOrganizationMemberNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization membership lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not add organization member")
			return
		}
		if membership.OrgRole != store.OrgRoleAdmin {
			s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
				r.Method+" "+r.URL.Path, orgID, clientIP(r))
			writeError(w, http.StatusForbidden, "forbidden",
				"organization administrator role is required")
			return
		}
	}
	var request addOrganizationMemberRequest
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	request.UserID = strings.TrimSpace(request.UserID)
	request.UserName = strings.TrimSpace(request.UserName)
	request.Name = strings.TrimSpace(request.Name)
	orgRole := strings.ToLower(strings.TrimSpace(request.OrgRole))
	if orgRole == "" {
		orgRole = strings.ToLower(strings.TrimSpace(request.Role))
	}
	if orgRole == "" {
		orgRole = store.OrgRoleMember
	}
	if !validOrgRole(orgRole) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_org_role",
			"org_role must be one of: org_admin, member, viewer")
		return
	}
	var target store.User
	var err error
	switch {
	case request.UserID != "":
		target, err = s.store.FindUserByID(r.Context(), request.UserID)
	case request.UserName != "" || request.Name != "":
		name := request.UserName
		if name == "" {
			name = request.Name
		}
		target, err = s.store.FindUserByName(r.Context(), name)
	default:
		writeError(w, http.StatusUnprocessableEntity, "invalid_request",
			"user_id or user_name is required")
		return
	}
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "user_not_found", "user not found")
			return
		}
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not add organization member")
		return
	}
	member, err := s.store.AddOrganizationMember(r.Context(), orgID, target.ID, orgRole,
		actor.Name, s.nowTime())
	if err != nil {
		if errors.Is(err, store.ErrOrganizationMemberExists) {
			writeError(w, http.StatusConflict, "member_exists",
				"user is already a member of this organization")
			return
		}
		slog.Error("adding organization member failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not add organization member")
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "organization_member_added",
		"user:"+target.ID, orgID, clientIP(r))
	writeOK(w, map[string]any{"member": organizationMemberPayload(member)})
}

func (s *Server) handleRemoveOrganizationMember(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin, RoleOperator)
	if !ok {
		return
	}
	orgID := pathID(r, "id")
	userID := pathID(r, "userId")
	if orgID == "" || userID == "" {
		writeError(w, http.StatusBadRequest, "invalid_request",
			"organization id and user id are required")
		return
	}
	if _, err := s.store.FindOrganization(r.Context(), orgID); err != nil {
		if errors.Is(err, store.ErrOrganizationNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
			return
		}
		slog.Error("organization lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not remove organization member")
		return
	}
	if actor.Role != RoleAdmin {
		membership, err := s.store.FindOrganizationMember(r.Context(), orgID, actor.ID)
		if err != nil {
			if errors.Is(err, store.ErrOrganizationMemberNotFound) {
				writeError(w, http.StatusNotFound, "not_found", "organization not found")
				return
			}
			slog.Error("organization membership lookup failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not remove organization member")
			return
		}
		if membership.OrgRole != store.OrgRoleAdmin {
			s.recordAuditOrg(r.Context(), actor.Name, "access_denied",
				r.Method+" "+r.URL.Path, orgID, clientIP(r))
			writeError(w, http.StatusForbidden, "forbidden",
				"organization administrator role is required")
			return
		}
	}
	if _, err := s.store.RemoveOrganizationMember(r.Context(), orgID, userID); err != nil {
		switch {
		case errors.Is(err, store.ErrOrganizationMemberNotFound):
			writeError(w, http.StatusNotFound, "not_found", "organization member not found")
		case errors.Is(err, store.ErrLastOrgAdmin):
			writeError(w, http.StatusConflict, "last_org_admin",
				"the last org_admin of an organization cannot be removed")
		default:
			slog.Error("removing organization member failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error",
				"could not remove organization member")
		}
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "organization_member_removed",
		"user:"+userID, orgID, clientIP(r))
	writeOK(w, map[string]any{
		"removed":         true,
		"organization_id": orgID,
		"user_id":         userID,
	})
}
