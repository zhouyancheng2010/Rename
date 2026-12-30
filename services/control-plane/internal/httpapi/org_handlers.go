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
	if r.Method == http.MethodPut {
		s.updateOrganization(w, r)
		return
	}
	if r.Method == http.MethodDelete {
		s.deleteOrganization(w, r)
		return
	}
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

type updateOrganizationRequest struct {
	Name        *string `json:"name"`
	Slug        *string `json:"slug"`
	Description *string `json:"description"`
	Kind        *string `json:"kind"`
	ParentID    *string `json:"parent_id"`
}

// updateOrganization implements PUT /organizations/{id}: rename and metadata
// update. Only administrators may rename organizations; uniqueness of name and
// slug and parent-cycle safety are enforced by the store.
func (s *Server) updateOrganization(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
	if !ok {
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
		writeError(w, http.StatusInternalServerError, "internal_error", "could not update organization")
		return
	}
	var request updateOrganizationRequest
	if !readJSONBody(w, r, 64*1024, &request) {
		return
	}
	update := store.OrganizationUpdate{}
	if request.Name != nil {
		name := strings.TrimSpace(*request.Name)
		if name == "" || len([]rune(name)) > 80 {
			writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
				"name is required and must be at most 80 characters")
			return
		}
		update.Name = &name
	}
	if request.Slug != nil {
		slug := strings.ToLower(strings.TrimSpace(*request.Slug))
		if !organizationSlugPattern.MatchString(slug) {
			writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
				"slug must be 2-64 characters of lowercase letters, digits or hyphen")
			return
		}
		update.Slug = &slug
	}
	if request.Description != nil {
		description := strings.TrimSpace(*request.Description)
		if len([]rune(description)) > 500 {
			writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
				"description must be at most 500 characters")
			return
		}
		update.Description = &description
	}
	if request.Kind != nil {
		kind := strings.ToLower(strings.TrimSpace(*request.Kind))
		if !validOrganizationKind(kind) {
			writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
				"kind must be one of: company, department, project")
			return
		}
		update.Kind = &kind
	}
	if request.ParentID != nil {
		parentID := strings.TrimSpace(*request.ParentID)
		update.ParentID = &parentID
	}
	if update.Name == nil && update.Slug == nil && update.Description == nil &&
		update.Kind == nil && update.ParentID == nil {
		writeError(w, http.StatusUnprocessableEntity, "invalid_organization",
			"at least one of name, slug, description, kind or parent_id is required")
		return
	}
	org, err := s.store.UpdateOrganization(r.Context(), orgID, update)
	if err != nil {
		switch {
		case errors.Is(err, store.ErrOrganizationNotFound):
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
		case errors.Is(err, store.ErrOrganizationExists):
			writeError(w, http.StatusConflict, "organization_exists",
				"an organization with this name or slug already exists")
		case errors.Is(err, store.ErrOrganizationInvalidParent):
			writeError(w, http.StatusUnprocessableEntity, "invalid_parent",
				"parent organization does not exist or would create a cycle")
		default:
			slog.Error("organization update failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not update organization")
		}
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "organization_updated", "organization:"+org.ID,
		org.ID, clientIP(r))
	writeOK(w, map[string]any{"organization": organizationPayload(org)})
}

type deleteOrganizationRequest struct {
	Force       bool   `json:"force"`
	Confirm     bool   `json:"confirm"`
	ConfirmName string `json:"confirm_name"`
}

func writeOrganizationConflict(w http.ResponseWriter, status int, code, message string, usage store.OrganizationUsage) {
	writeJSON(w, status, map[string]any{
		"ok":         false,
		"code":       code,
		"message":    message,
		"references": usage,
	})
}

// deleteOrganization implements DELETE /organizations/{id} with a safe-delete
// policy: child organizations always block; members/tasks/approvals/rules/
// templates block unless force=true is confirmed with the exact organization
// name; active tasks and pending approvals block even with force. Forced
// deletes remove memberships and organization-scoped rules/templates, while
// historical tasks, approvals and audit events are retained.
func (s *Server) deleteOrganization(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.requireRole(w, r, RoleAdmin)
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
		writeError(w, http.StatusInternalServerError, "internal_error", "could not delete organization")
		return
	}
	var request deleteOrganizationRequest
	if !readOptionalJSONBody(w, r, 64*1024, &request) {
		return
	}
	query := r.URL.Query()
	force := request.Force
	if raw := strings.ToLower(strings.TrimSpace(query.Get("force"))); raw == "1" || raw == "true" || raw == "yes" {
		force = true
	}
	confirmName := strings.TrimSpace(request.ConfirmName)
	if confirmName == "" {
		confirmName = strings.TrimSpace(query.Get("confirm_name"))
	}
	if confirmName == "" {
		confirmName = strings.TrimSpace(query.Get("confirm"))
	}
	now := s.nowTime()
	usage, err := s.store.OrganizationUsage(r.Context(), orgID, now)
	if err != nil {
		slog.Error("organization usage lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error", "could not delete organization")
		return
	}
	if !force {
		if !usage.Empty() {
			writeOrganizationConflict(w, http.StatusConflict, "organization_in_use",
				"the organization still has members, tasks, approvals, rules or templates; remove them first or repeat with force=true and confirm_name", usage)
			return
		}
	} else {
		if usage.Children > 0 {
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_children",
				"the organization still has child organizations; delete or move them first", usage)
			return
		}
		if usage.ActiveTasks > 0 {
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_active_tasks",
				"the organization still has queued, claimed or running tasks; finish or cancel them first", usage)
			return
		}
		if usage.PendingApprovals > 0 {
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_pending_approvals",
				"the organization still has pending approvals; decide them first", usage)
			return
		}
		if confirmName == "" || confirmName != org.Name {
			writeError(w, http.StatusUnprocessableEntity, "confirmation_required",
				"forced deletion requires confirm_name to exactly match the organization name")
			return
		}
	}
	deletion, err := s.store.DeleteOrganization(r.Context(), orgID, force, now)
	if err != nil {
		switch {
		case errors.Is(err, store.ErrOrganizationNotFound):
			writeError(w, http.StatusNotFound, "not_found", "organization not found")
		case errors.Is(err, store.ErrOrganizationHasChildren):
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_children",
				"the organization still has child organizations", usage)
		case errors.Is(err, store.ErrOrganizationInUse):
			writeOrganizationConflict(w, http.StatusConflict, "organization_in_use",
				"the organization is still in use", usage)
		case errors.Is(err, store.ErrOrganizationHasActiveTasks):
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_active_tasks",
				"the organization still has active tasks", usage)
		case errors.Is(err, store.ErrOrganizationHasPendingApprovals):
			writeOrganizationConflict(w, http.StatusConflict, "organization_has_pending_approvals",
				"the organization still has pending approvals", usage)
		default:
			slog.Error("organization deletion failed", "error", err)
			writeError(w, http.StatusInternalServerError, "internal_error", "could not delete organization")
		}
		return
	}
	s.recordAuditOrg(r.Context(), actor.Name, "organization_deleted", "organization:"+org.ID,
		org.ID, clientIP(r))
	writeOK(w, map[string]any{
		"deleted":         true,
		"organization_id": org.ID,
		"organization":    map[string]any{"id": org.ID, "name": org.Name, "slug": org.Slug},
		"force":           force,
		"removed": map[string]any{
			"members_deleted":   deletion.MembersDeleted,
			"rules_deleted":     deletion.RulesDeleted,
			"templates_deleted": deletion.TemplatesDeleted,
		},
		"retained": map[string]any{
			"tasks":        usage.Tasks,
			"approvals":    usage.Approvals,
			"audit_events": true,
		},
	})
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
