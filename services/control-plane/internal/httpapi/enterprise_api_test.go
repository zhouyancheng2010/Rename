package httpapi

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/license"
	"renamehub.local/control-plane/internal/store"
)

// TestEnterpriseOrganizationsIsolationAndMembers covers ENT-002: organization
// CRUD, membership management, cross-organization invisibility (404) and
// organization-scoped audit/session visibility.
func TestEnterpriseOrganizationsIsolationAndMembers(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operatorA, operatorAToken := addUserAndLogin(t, server, backend, "operatora", RoleOperator)
	operatorB, operatorBToken := addUserAndLogin(t, server, backend, "operatorb", RoleOperator)
	outsider, outsiderToken := addUserAndLogin(t, server, backend, "outsider", RoleOperator)
	deputy, deputyToken := addUserAndLogin(t, server, backend, "deputy", RoleOperator)
	auditor, auditorToken := addUserAndLogin(t, server, backend, "auditorx", RoleAuditor)
	outsiderAuditor, outsiderAuditorToken := addUserAndLogin(t, server, backend, "auditorout", RoleAuditor)
	_ = outsider
	_ = deputy

	orgA := createOrganizationAPI(t, server, adminToken, "Org A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Org B", "department")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	if orgA["kind"] != "company" || orgB["kind"] != "department" {
		t.Fatalf("unexpected organization kinds: %v / %v", orgA["kind"], orgB["kind"])
	}
	// Project nodes are organizations with kind=project and a parent.
	projectResponse := performRequest(server, http.MethodPost, "/api/v1/organizations",
		mustJSON(t, map[string]any{"name": "Project X", "kind": "project", "parent_id": orgAID}), adminToken)
	expectStatus(t, "create project org", projectResponse, http.StatusOK)
	if project := decodeData(t, projectResponse)["organization"].(map[string]any); project["parent_id"] != orgAID {
		t.Fatalf("project parent mismatch: %v", project)
	}
	// Invalid kind and missing parent are rejected.
	response := performRequest(server, http.MethodPost, "/api/v1/organizations",
		mustJSON(t, map[string]any{"name": "Bad Kind", "kind": "galaxy"}), adminToken)
	expectStatus(t, "invalid org kind", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid org kind", response, "invalid_organization")
	response = performRequest(server, http.MethodPost, "/api/v1/organizations",
		mustJSON(t, map[string]any{"name": "Orphan", "parent_id": "org_missing"}), adminToken)
	expectStatus(t, "invalid parent", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid parent", response, "invalid_parent")
	// Duplicate names conflict.
	response = performRequest(server, http.MethodPost, "/api/v1/organizations",
		mustJSON(t, map[string]any{"name": "Org A"}), adminToken)
	expectStatus(t, "duplicate org", response, http.StatusConflict)
	expectErrorCode(t, "duplicate org", response, "organization_exists")

	// Only administrators may create organizations.
	for _, testCase := range []struct {
		label string
		token string
	}{{"operator", operatorAToken}, {"auditor", auditorToken}} {
		response = performRequest(server, http.MethodPost, "/api/v1/organizations",
			mustJSON(t, map[string]any{"name": "Nope " + testCase.label}), testCase.token)
		expectStatus(t, testCase.label+" creates org", response, http.StatusForbidden)
		expectErrorCode(t, testCase.label+" creates org", response, "forbidden")
	}

	// operatorA is org_admin of A; operatorB is member of B; auditor is viewer of A.
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operatorA.ID, store.OrgRoleAdmin)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, auditor.ID, store.OrgRoleViewer)
	addOrganizationMemberAPI(t, server, adminToken, orgBID, operatorB.ID, store.OrgRoleMember)

	// Listing is scoped: admin sees all, others only their organizations.
	listFor := func(label, token string, want int) []any {
		t.Helper()
		response := performRequest(server, http.MethodGet, "/api/v1/organizations", "", token)
		expectStatus(t, label, response, http.StatusOK)
		organizations, _ := decodeData(t, response)["organizations"].([]any)
		if len(organizations) != want {
			t.Fatalf("%s: expected %d organizations, got %d: %v", label, want, len(organizations), organizations)
		}
		return organizations
	}
	listFor("admin lists organizations", adminToken, 3)
	listFor("operatorA lists organizations", operatorAToken, 1)
	listFor("operatorB lists organizations", operatorBToken, 1)
	listFor("auditor lists organizations", auditorToken, 1)

	// Direct reads of a foreign organization return 404 without leaking existence.
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID, "", operatorBToken)
	expectStatus(t, "operatorB reads org A", response, http.StatusNotFound)
	expectErrorCode(t, "operatorB reads org A", response, "not_found")
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID+"/members", "", operatorBToken)
	expectStatus(t, "operatorB reads org A members", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID+"/members", "", operatorAToken)
	expectStatus(t, "operatorA reads org A members", response, http.StatusOK)
	members, _ := decodeData(t, response)["members"].([]any)
	if len(members) != 2 {
		t.Fatalf("expected 2 members in org A, got %d", len(members))
	}
	for _, item := range members {
		member := item.(map[string]any)
		for _, field := range []string{"user_id", "user_name", "display_name", "role", "org_role", "added_at"} {
			if _, ok := member[field]; !ok {
				t.Fatalf("member payload missing %q: %v", field, member)
			}
		}
	}

	// org_admin (operatorA) can add/remove members in their own organization.
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgAID+"/members",
		mustJSON(t, map[string]any{"user_name": "operatorb", "org_role": "member"}), operatorAToken)
	expectStatus(t, "org_admin adds member", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgAID+"/members",
		mustJSON(t, map[string]any{"user_id": operatorB.ID}), operatorAToken)
	expectStatus(t, "duplicate member", response, http.StatusConflict)
	expectErrorCode(t, "duplicate member", response, "member_exists")
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgAID+"/members",
		mustJSON(t, map[string]any{"user_id": operatorB.ID, "org_role": "superuser"}), adminToken)
	expectStatus(t, "invalid org role", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid org role", response, "invalid_org_role")
	// A plain member cannot manage members.
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgBID+"/members",
		mustJSON(t, map[string]any{"user_id": auditor.ID}), operatorBToken)
	expectStatus(t, "plain member adds member", response, http.StatusForbidden)
	// Auditor is read-only even if it were org_admin; here it is a viewer.
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgAID+"/members",
		mustJSON(t, map[string]any{"user_id": operatorB.ID}), auditorToken)
	expectStatus(t, "auditor adds member", response, http.StatusForbidden)
	// Foreign org_admin cannot manage another organization.
	response = performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgAID+"/members",
		mustJSON(t, map[string]any{"user_id": operatorB.ID}), outsiderToken)
	expectStatus(t, "foreign member adds member", response, http.StatusNotFound)

	// The last org_admin cannot be removed; with a second org_admin removal works.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"/members/"+operatorA.ID, "", operatorAToken)
	expectStatus(t, "remove last org_admin", response, http.StatusConflict)
	expectErrorCode(t, "remove last org_admin", response, "last_org_admin")
	addOrganizationMemberAPI(t, server, adminToken, orgAID, deputy.ID, store.OrgRoleAdmin)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"/members/"+operatorA.ID, "", adminToken)
	expectStatus(t, "admin removes org_admin", response, http.StatusOK)
	// operatorA is no longer a member: org A is now invisible to them.
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID, "", operatorAToken)
	expectStatus(t, "removed member reads org", response, http.StatusNotFound)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"/members/"+deputy.ID, "", adminToken)
	expectStatus(t, "remove last remaining org_admin", response, http.StatusConflict)

	// Sessions can be associated with an organization at login.
	orgLogin := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "operatorb", "pass": "test-password", "organization_id": orgBID}), "")
	expectStatus(t, "org-scoped login", orgLogin, http.StatusOK)
	orgSessionToken := decodeData(t, orgLogin)["token"].(string)
	if orgSessionToken == "" {
		t.Fatal("org-scoped login did not return a session token")
	}
	if org := decodeData(t, orgLogin)["organization_id"]; org != orgBID {
		t.Fatalf("login response organization_id = %v, want %s", org, orgBID)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/sessions?organization_id="+orgBID, "", adminToken)
	expectStatus(t, "admin filters sessions by org", response, http.StatusOK)
	sessions := decodeData(t, response)["sessions"].([]any)
	if len(sessions) == 0 {
		t.Fatal("expected at least one session associated with org B")
	}
	for _, item := range sessions {
		if item.(map[string]any)["organization_id"] != orgBID {
			t.Fatalf("session filter leaked a foreign session: %v", item)
		}
	}
	response = performRequest(server, http.MethodGet, "/api/v1/sessions?organization_id="+orgAID, "", outsiderToken)
	expectStatus(t, "outsider filters foreign org sessions", response, http.StatusNotFound)
	// A non-member cannot log into an organization.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		mustJSON(t, map[string]any{"name": "outsider", "pass": "test-password", "organization_id": orgAID}), "")
	expectStatus(t, "foreign org login", response, http.StatusForbidden)
	expectErrorCode(t, "foreign org login", response, "organization_forbidden")

	// Organization-scoped audit: admin filters by org; members see their org's
	// events; non-members receive 404.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", adminToken)
	expectStatus(t, "admin org audit", response, http.StatusOK)
	orgEvents := decodeData(t, response)["events"].([]any)
	foundCreated, foundMemberAdded := false, false
	for _, item := range orgEvents {
		event := item.(map[string]any)
		if event["organization_id"] != orgAID {
			t.Fatalf("org audit filter leaked event: %v", event)
		}
		if event["event"] == "organization_created" && event["target"] == "organization:"+orgAID {
			foundCreated = true
		}
		if event["event"] == "organization_member_added" {
			foundMemberAdded = true
		}
	}
	if !foundCreated || !foundMemberAdded {
		t.Fatalf("expected org audit events, got %v", orgEvents)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", operatorBToken)
	expectStatus(t, "non-member org audit", response, http.StatusForbidden)
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgBID, "", operatorBToken)
	expectStatus(t, "member operator org audit", response, http.StatusForbidden)
	// A member auditor can read their organization's audit trail; a non-member
	// auditor receives 404 and never learns whether the organization exists.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", auditorToken)
	expectStatus(t, "member auditor org audit", response, http.StatusOK)
	for _, item := range decodeData(t, response)["events"].([]any) {
		if item.(map[string]any)["organization_id"] != orgAID {
			t.Fatalf("auditor org audit filter leaked event: %v", item)
		}
	}
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", outsiderAuditorToken)
	expectStatus(t, "non-member auditor org audit", response, http.StatusNotFound)
	_ = outsiderAuditor
	_ = deputyToken

	// Audit chain remains valid after all new event types.
	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid: %s", verify.Body.String())
	}
}

// TestEnterprisePathScopesEnforcement covers ENT-003: scope storage, agent
// registration scope check, task dispatch scope check, directory/path check
// endpoints and scope-aware task claiming.
func TestEnterprisePathScopesEnforcement(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operator, operatorToken := addUserAndLogin(t, server, backend, "scopeop", RoleOperator)
	_, otherToken := addUserAndLogin(t, server, backend, "scopeother", RoleOperator)

	// Admin sets the operator's path scopes.
	response := performRequest(server, http.MethodPut, "/api/v1/users/"+operator.ID+"/scopes",
		mustJSON(t, map[string]any{"path_scopes": []string{`D:\Data`}}), adminToken)
	expectStatus(t, "set scopes", response, http.StatusOK)
	data := decodeData(t, response)
	if len(data["path_scopes"].([]any)) != 1 || len(data["scopes"].([]any)) != 1 {
		t.Fatalf("scope payload mismatch: %v", data)
	}
	// Self read is allowed; another operator is not.
	response = performRequest(server, http.MethodGet, "/api/v1/users/"+operator.ID+"/scopes", "", operatorToken)
	expectStatus(t, "self reads scopes", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/users/"+operator.ID+"/scopes", "", otherToken)
	expectStatus(t, "other reads scopes", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPut, "/api/v1/users/"+operator.ID+"/scopes",
		mustJSON(t, map[string]any{"path_scopes": []string{`D:\Data`}}), operatorToken)
	expectStatus(t, "operator writes scopes", response, http.StatusForbidden)
	// Invalid roots are rejected.
	for _, bad := range []string{`relative/path`, `D:\Data\..\Windows`, `E:\Data\..\x`} {
		response = performRequest(server, http.MethodPut, "/api/v1/users/"+operator.ID+"/scopes",
			mustJSON(t, map[string]any{"path_scopes": []string{bad}}), adminToken)
		expectStatus(t, "invalid scope "+bad, response, http.StatusUnprocessableEntity)
		expectErrorCode(t, "invalid scope "+bad, response, "invalid_path_scope")
	}
	response = performRequest(server, http.MethodPut, "/api/v1/users/"+operator.ID+"/scopes",
		mustJSON(t, map[string]any{"path_scopes": []map[string]any{{"path": `D:\Data`, "access": "allow"}}}), adminToken)
	expectStatus(t, "object scope entry", response, http.StatusOK)
	response = performRequest(server, http.MethodPut, "/api/v1/users/"+operator.ID+"/scopes",
		mustJSON(t, map[string]any{"path_scopes": []map[string]any{{"path": `D:\Data`, "access": "deny"}}}), adminToken)
	expectStatus(t, "deny access entry", response, http.StatusUnprocessableEntity)

	// Agent owned by the operator inherits the operator's scopes.
	agentID, code := createAgentWithOptions(t, server, adminToken, "scope-agent", operator.ID, nil)
	// Registering with a root outside the owner's scope is rejected and the
	// one-time code is NOT consumed, so a corrected registration still works.
	response = registerAgentAPI(server, code, []string{`E:\Other`})
	expectStatus(t, "out-of-scope registration", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "out-of-scope registration", response, "path_scope_denied")
	response = registerAgentAPI(server, code, []string{`D:\Data\project`})
	expectStatus(t, "in-scope registration", response, http.StatusOK)
	agentToken := decodeData(t, response)["token"].(string)
	agent := decodeData(t, response)["agent"].(map[string]any)
	if roots := agent["registered_roots"].([]any); len(roots) != 1 || roots[0] != `D:\Data\project` {
		t.Fatalf("registered roots mismatch: %v", agent)
	}
	if agent["owner_user_id"] != operator.ID {
		t.Fatalf("owner mismatch: %v", agent["owner_user_id"])
	}
	// Invalid roots are rejected at registration.
	_, badCode := createAgentWithOptions(t, server, adminToken, "scope-agent-bad", operator.ID, nil)
	response = registerAgentAPI(server, badCode, []string{`relative`})
	expectStatus(t, "invalid registration root", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid registration root", response, "invalid_path_scope")

	// Agent explicit scopes must be within the owner's scopes.
	response = performRequest(server, http.MethodPost, "/api/v1/agents",
		mustJSON(t, map[string]any{"name": "scope-agent-explicit", "owner_user_id": operator.ID, "path_scopes": []string{`E:\Other`}}), adminToken)
	expectStatus(t, "agent scope outside owner", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "agent scope outside owner", response, "invalid_path_scope")

	// Directory/path check endpoints.
	response = performRequest(server, http.MethodPost, "/api/v1/paths/check",
		mustJSON(t, map[string]any{"path": `D:\Data\project\file.txt`, "agent_id": agentID}), operatorToken)
	expectStatus(t, "paths check allowed", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/paths/check",
		mustJSON(t, map[string]any{"path": `D:\Data\other\file.txt`, "agent_id": agentID}), operatorToken)
	expectStatus(t, "paths check outside registered roots", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "paths check outside registered roots", response, "agent_root_mismatch")
	response = performRequest(server, http.MethodPost, "/api/v1/paths/check",
		mustJSON(t, map[string]any{"path": `E:\Other\file.txt`}), operatorToken)
	expectStatus(t, "paths check outside user scope", response, http.StatusForbidden)
	expectErrorCode(t, "paths check outside user scope", response, "path_scope_denied")
	response = performRequest(server, http.MethodPost, "/api/v1/agent/fs/check",
		mustJSON(t, map[string]any{"path": `D:\Data\project\file.txt`}), agentToken)
	expectStatus(t, "agent fs check allowed", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agent/fs/check",
		mustJSON(t, map[string]any{"path": `E:\Other\file.txt`}), agentToken)
	expectStatus(t, "agent fs check denied", response, http.StatusForbidden)
	expectErrorCode(t, "agent fs check denied", response, "path_scope_denied")

	// Task dispatch scope enforcement.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "in scope", "target_path": `D:\Data\a.txt`}), operatorToken)
	expectStatus(t, "task inside scope", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "out of scope", "target_path": `E:\Other\a.txt`}), operatorToken)
	expectStatus(t, "task outside scope", response, http.StatusForbidden)
	expectErrorCode(t, "task outside scope", response, "path_scope_denied")
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "traversal", "target_path": `D:\Data\..\Windows\a.txt`}), operatorToken)
	expectStatus(t, "task traversal", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "task traversal", response, "path_traversal")
	// Payload paths are also checked.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "payload path", "payload": map[string]any{"paths": []string{`E:\Other\x`}}}), operatorToken)
	expectStatus(t, "payload path outside scope", response, http.StatusForbidden)
	expectErrorCode(t, "payload path outside scope", response, "path_scope_denied")
	// Agent registered roots are enforced on dispatch.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "agent outside roots", "target_path": `D:\Data\other\a.txt`, "agent_id": agentID}), operatorToken)
	expectStatus(t, "task outside agent roots", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "task outside agent roots", response, "agent_root_mismatch")
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "agent inside roots", "target_path": `D:\Data\project\a.txt`, "agent_id": agentID}), operatorToken)
	expectStatus(t, "task inside agent roots", response, http.StatusOK)

	// Claiming skips out-of-scope tasks: an unassigned task inside the user's
	// scope but outside the agent's registered roots must not be claimed.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "unassigned outside agent roots", "target_path": `D:\Data\other\skip.txt`}), operatorToken)
	expectStatus(t, "create unassigned out-of-roots task", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim",
		mustJSON(t, map[string]any{"limit": 5}), agentToken)
	expectStatus(t, "agent claim", response, http.StatusOK)
	claimData := decodeData(t, response)
	claimed := claimData["tasks"].([]any)
	if len(claimed) != 1 {
		t.Fatalf("expected exactly 1 in-scope task claimed, got %d: %v", len(claimed), claimed)
	}
	if claimed[0].(map[string]any)["target_path"] != `D:\Data\project\a.txt` {
		t.Fatalf("agent claimed wrong task: %v", claimed[0])
	}
	if claimData["skipped_scope"].(float64) < 1 {
		t.Fatalf("expected skipped_scope >= 1, got %v", claimData["skipped_scope"])
	}
	if scope := claimData["scope"].(map[string]any); scope["checked"] != true {
		t.Fatalf("claim response missing scope check: %v", claimData)
	}
}

// TestEnterpriseApprovalsAndFourEyes covers ENT-005: approval creation, no
// self-approval, duplicate rejection, plan binding, one-time consumption,
// rejection and organization isolation.
func TestEnterpriseApprovalsAndFourEyes(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operatorA, operatorAToken := addUserAndLogin(t, server, backend, "approverA", RoleOperator)
	operatorB, operatorBToken := addUserAndLogin(t, server, backend, "approverB", RoleOperator)
	_, auditorToken := addUserAndLogin(t, server, backend, "approverAud", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Approval Org A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Approval Org B", "company")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operatorA.ID, store.OrgRoleMember)
	addOrganizationMemberAPI(t, server, adminToken, orgBID, operatorB.ID, store.OrgRoleMember)

	payload := map[string]any{"overwrite": true, "target": "D:\\Data"}
	approvalBody := map[string]any{
		"action":          "high_risk_task",
		"target_path":     `D:\Data`,
		"payload":         payload,
		"organization_id": orgAID,
		"reason":          "overwrite batch",
	}
	response := performRequest(server, http.MethodPost, "/api/v1/approvals", mustJSON(t, approvalBody), operatorAToken)
	expectStatus(t, "create approval", response, http.StatusOK)
	approval := decodeData(t, response)["approval"].(map[string]any)
	approvalID := approval["id"].(string)
	if approval["status"] != "pending" || approval["action"] != "high_risk_task" || approval["plan_hash"] == "" {
		t.Fatalf("unexpected approval payload: %v", approval)
	}
	for _, field := range []string{"title", "type", "target", "requester", "created_by", "requested_by"} {
		if _, ok := approval[field]; !ok {
			t.Fatalf("approval payload missing alias %q: %v", field, approval)
		}
	}
	// Duplicate pending request for the same plan is rejected.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals", mustJSON(t, approvalBody), operatorAToken)
	expectStatus(t, "duplicate approval", response, http.StatusConflict)
	expectErrorCode(t, "duplicate approval", response, "approval_duplicate")
	// Requester cannot approve their own request.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), operatorAToken)
	expectStatus(t, "self approval", response, http.StatusForbidden)
	expectErrorCode(t, "self approval", response, "self_approval_forbidden")
	// Auditor cannot decide (read-only).
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), auditorToken)
	expectStatus(t, "auditor decides", response, http.StatusForbidden)
	// A non-member of the approval's organization cannot see or decide it.
	response = performRequest(server, http.MethodGet, "/api/v1/approvals?organization_id="+orgAID, "", operatorBToken)
	expectStatus(t, "foreign member lists approvals", response, http.StatusNotFound)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), operatorBToken)
	expectStatus(t, "foreign member decides", response, http.StatusNotFound)
	// Operator B's list must not include org A's approval.
	response = performRequest(server, http.MethodGet, "/api/v1/approvals", "", operatorBToken)
	expectStatus(t, "operatorB lists approvals", response, http.StatusOK)
	if approvals := decodeData(t, response)["approvals"].([]any); len(approvals) != 0 {
		t.Fatalf("operatorB should not see org A approvals: %v", approvals)
	}

	// High-risk task without approval is blocked.
	highRiskTask := map[string]any{
		"title":           "overwrite task",
		"target_path":     `D:\Data`,
		"payload":         payload,
		"organization_id": orgAID,
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, highRiskTask), operatorAToken)
	expectStatus(t, "high risk without approval", response, http.StatusForbidden)
	expectErrorCode(t, "high risk without approval", response, "approval_required")
	// Pending approval cannot be used.
	highRiskTask["approval_id"] = approvalID
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, highRiskTask), operatorAToken)
	expectStatus(t, "pending approval used", response, http.StatusConflict)
	expectErrorCode(t, "pending approval used", response, "approval_not_approved")

	// Another operator (or admin) approves; the requester still cannot.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approve", "comment": "looks fine"}), adminToken)
	expectStatus(t, "admin approves", response, http.StatusOK)
	decided := decodeData(t, response)["approval"].(map[string]any)
	if decided["status"] != "approved" || decided["decided_by"] != "admin" || decided["decision_comment"] != "looks fine" {
		t.Fatalf("unexpected decided approval: %v", decided)
	}
	// Second decision conflicts.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "rejected"}), adminToken)
	expectStatus(t, "decide twice", response, http.StatusConflict)
	expectErrorCode(t, "decide twice", response, "approval_already_decided")

	// A changed plan does not match the approved approval and does not consume it.
	changedPlan := map[string]any{
		"title":           "overwrite task",
		"target_path":     `D:\Data`,
		"payload":         map[string]any{"overwrite": true, "target": "D:\\Data\\extra"},
		"organization_id": orgAID,
		"approval_id":     approvalID,
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, changedPlan), operatorAToken)
	expectStatus(t, "changed plan", response, http.StatusConflict)
	expectErrorCode(t, "changed plan", response, "approval_plan_mismatch")

	// The approved plan can be used exactly once.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, highRiskTask), operatorAToken)
	expectStatus(t, "approved high risk task", response, http.StatusOK)
	task := decodeData(t, response)["task"].(map[string]any)
	if task["approval_id"] != approvalID {
		t.Fatalf("task approval_id mismatch: %v", task)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/approvals?status=approved", "", adminToken)
	expectStatus(t, "list approved approvals", response, http.StatusOK)
	approved := decodeData(t, response)["approvals"].([]any)
	consumed := false
	for _, item := range approved {
		entry := item.(map[string]any)
		if entry["id"] == approvalID && entry["used_by_task_id"] == task["id"] && entry["consumed"] == true {
			consumed = true
		}
	}
	if !consumed {
		t.Fatalf("approval was not marked consumed: %v", approved)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, highRiskTask), operatorAToken)
	expectStatus(t, "reuse approval", response, http.StatusConflict)
	expectErrorCode(t, "reuse approval", response, "approval_already_used")

	// Rejection path.
	rejectBody := map[string]any{
		"action":          "high_risk_task",
		"target_path":     `D:\Data\reject`,
		"payload":         map[string]any{"delete": true},
		"organization_id": orgAID,
	}
	response = performRequest(server, http.MethodPost, "/api/v1/approvals", mustJSON(t, rejectBody), operatorAToken)
	expectStatus(t, "create reject approval", response, http.StatusOK)
	rejectID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+rejectID+"/decide",
		mustJSON(t, map[string]any{"decision": "rejected", "comment": "too risky"}), adminToken)
	expectStatus(t, "reject approval", response, http.StatusOK)
	rejectTask := map[string]any{
		"title":           "deleted task",
		"target_path":     `D:\Data\reject`,
		"payload":         map[string]any{"delete": true},
		"organization_id": orgAID,
		"approval_id":     rejectID,
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, rejectTask), operatorAToken)
	expectStatus(t, "rejected approval used", response, http.StatusConflict)
	expectErrorCode(t, "rejected approval used", response, "approval_not_approved")

	// Approval lists: requester sees own; auditor sees org approvals only when member.
	response = performRequest(server, http.MethodGet, "/api/v1/approvals", "", operatorAToken)
	expectStatus(t, "requester lists approvals", response, http.StatusOK)
	if items := decodeData(t, response)["approvals"].([]any); len(items) < 2 {
		t.Fatalf("expected requester to see own approvals, got %d", len(items))
	}
	response = performRequest(server, http.MethodGet, "/api/v1/approvals", "", auditorToken)
	expectStatus(t, "auditor lists approvals", response, http.StatusOK)
	if items := decodeData(t, response)["approvals"].([]any); len(items) != 0 {
		t.Fatalf("auditor not in org should see no org approvals: %v", items)
	}
}

// TestEnterpriseApprovalExpiryWithClock verifies expired approvals cannot be
// approved or consumed, using an injected clock.
func TestEnterpriseApprovalExpiryWithClock(t *testing.T) {
	clock := &testClock{current: time.Now().UTC().Truncate(time.Second)}
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, backend *fakeStore) {
		cfg.Now = clock.Now
		cfg.SessionTTL = 24 * time.Hour
		backend.now = clock.Now
	})
	operator, operatorToken := addUserAndLogin(t, server, backend, "expiryop", RoleOperator)
	_ = operator

	body := map[string]any{
		"action":           "high_risk_task",
		"target_path":      `D:\Data`,
		"payload":          map[string]any{"overwrite": true},
		"expires_in_hours": 1,
	}
	response := performRequest(server, http.MethodPost, "/api/v1/approvals", mustJSON(t, body), operatorToken)
	expectStatus(t, "create expiring approval", response, http.StatusOK)
	approvalID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	clock.Advance(2 * time.Hour)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), adminToken)
	expectStatus(t, "decide expired approval", response, http.StatusConflict)
	expectErrorCode(t, "decide expired approval", response, "approval_expired")
	response = performRequest(server, http.MethodGet, "/api/v1/approvals?status=expired", "", adminToken)
	expectStatus(t, "list expired approvals", response, http.StatusOK)
	if items := decodeData(t, response)["approvals"].([]any); len(items) != 1 {
		t.Fatalf("expected 1 expired approval, got %d: %v", len(items), items)
	}
	// Even if the status were approved, an expired approval cannot be consumed.
	approval := backend.approvals[approvalID]
	approval.Status = "approved"
	clock.Advance(time.Hour)
	taskBody := map[string]any{
		"title":       "expired approval task",
		"target_path": `D:\Data`,
		"payload":     map[string]any{"overwrite": true},
		"approval_id": approvalID,
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, taskBody), operatorToken)
	expectStatus(t, "expired approval task", response, http.StatusConflict)
	expectErrorCode(t, "expired approval task", response, "approval_expired")
}

// TestEnterpriseLicenseLifecycle covers ENT-007: signature verification,
// activation, expiry enforcement for new tasks only, grace period, feature
// gating and Ed25519 verification.
func TestEnterpriseLicenseLifecycle(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	_, operatorToken := addUserAndLogin(t, server, backend, "licenseop", RoleOperator)

	// Unlicensed mode.
	response := performRequest(server, http.MethodGet, "/api/v1/license", "", operatorToken)
	expectStatus(t, "license missing", response, http.StatusOK)
	data := decodeData(t, response)
	if data["status"] != "missing" || data["activated"] != false || data["new_tasks_allowed"] != true {
		t.Fatalf("unexpected unlicensed state: %v", data)
	}
	// Operator cannot activate.
	doc := signedLicenseJSON(t, testLicenseDocument())
	response = activateLicense(t, server, operatorToken, doc)
	expectStatus(t, "operator activates license", response, http.StatusForbidden)
	// Invalid signature, malformed JSON and missing body are rejected.
	tampered := testLicenseDocument()
	tampered.Signature = strings.Repeat("0", 64)
	tamperedJSON, _ := json.Marshal(tampered)
	response = activateLicense(t, server, adminToken, string(tamperedJSON))
	expectStatus(t, "tampered license", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "tampered license", response, "license_invalid")
	response = activateLicense(t, server, adminToken, "not-json")
	expectStatus(t, "malformed license", response, http.StatusBadRequest)
	expectErrorCode(t, "malformed license", response, "invalid_license")
	response = performRequest(server, http.MethodPost, "/api/v1/license/activate", `{}`, adminToken)
	expectStatus(t, "missing license body", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "missing license body", response, "invalid_license")

	// Valid activation.
	response = activateLicense(t, server, adminToken, doc)
	expectStatus(t, "activate license", response, http.StatusOK)
	data = decodeData(t, response)
	if data["status"] != "active" || data["valid"] != true || data["license_id"] != "lic-test-001" ||
		data["seats"].(float64) != 50 || data["signature_valid"] != true {
		t.Fatalf("unexpected active license payload: %v", data)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/license", "", operatorToken)
	expectStatus(t, "license active read", response, http.StatusOK)
	if decodeData(t, response)["status"] != "active" {
		t.Fatalf("license should be active: %s", response.Body.String())
	}

	// Feature gating: a license without reports/backups denies those endpoints.
	coreOnly := signedLicenseJSON(t, testLicenseDocument("core"))
	response = activateLicense(t, server, adminToken, coreOnly)
	expectStatus(t, "activate core-only license", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users&format=json", "", adminToken)
	expectStatus(t, "reports without feature", response, http.StatusForbidden)
	expectErrorCode(t, "reports without feature", response, "license_feature_denied")
	response = performRequest(server, http.MethodGet, "/api/v1/backups", "", adminToken)
	expectStatus(t, "backups without feature", response, http.StatusForbidden)
	expectErrorCode(t, "backups without feature", response, "license_feature_denied")
	response = performRequest(server, http.MethodGet, "/api/v1/rules", "", adminToken)
	expectStatus(t, "core endpoints unaffected by features", response, http.StatusOK)
	// Re-activating the full license restores the features.
	response = activateLicense(t, server, adminToken, doc)
	expectStatus(t, "reactivate full license", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users&format=json", "", adminToken)
	expectStatus(t, "reports with feature", response, http.StatusOK)

	// Expiry blocks new tasks only: create a task and register an agent while
	// the license is valid, then activate an expired license.
	agentID, agentToken := createAndRegisterAgent(t, server, adminToken, "license-agent", "", nil, nil)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "before expiry", "agent_id": agentID}), operatorToken)
	expectStatus(t, "task before expiry", response, http.StatusOK)
	beforeTaskID := decodeData(t, response)["task"].(map[string]any)["id"].(string)

	expired := testLicenseDocument()
	expired.IssuedAt = "2020-01-01T00:00:00Z"
	expired.ExpiresAt = "2021-01-01T00:00:00Z"
	response = activateLicense(t, server, adminToken, signedLicenseJSON(t, expired))
	expectStatus(t, "activate expired license", response, http.StatusOK)
	data = decodeData(t, response)
	if data["status"] != "expired" || data["expired"] != true || data["new_tasks_allowed"] != false {
		t.Fatalf("unexpected expired license payload: %v", data)
	}
	if enforcement := data["enforcement"].(map[string]any); enforcement["reason"] != "license_expired" {
		t.Fatalf("unexpected enforcement reason: %v", enforcement)
	}
	// New tasks are blocked.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "after expiry"}), operatorToken)
	expectStatus(t, "task after expiry", response, http.StatusForbidden)
	expectErrorCode(t, "task after expiry", response, "license_expired")
	// History and in-flight work are unaffected.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks/"+beforeTaskID, "", operatorToken)
	expectStatus(t, "historical task after expiry", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{}`, agentToken)
	expectStatus(t, "claim after expiry", response, http.StatusOK)
	claimed := decodeData(t, response)["tasks"].([]any)
	if len(claimed) != 1 {
		t.Fatalf("expected the pre-expiry task to remain claimable, got %d", len(claimed))
	}
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+beforeTaskID+"/result",
		mustJSON(t, map[string]any{"status": "completed", "output": "done"}), agentToken)
	expectStatus(t, "complete after expiry", response, http.StatusOK)

	// Grace period: expired but within grace_days still allows new tasks.
	grace := testLicenseDocument()
	grace.IssuedAt = "2020-01-01T00:00:00Z"
	grace.ExpiresAt = time.Now().UTC().Add(-24 * time.Hour).Format(time.RFC3339)
	grace.GraceDays = 7
	response = activateLicense(t, server, adminToken, signedLicenseJSON(t, grace))
	expectStatus(t, "activate grace license", response, http.StatusOK)
	data = decodeData(t, response)
	if data["status"] != "expired" || data["new_tasks_allowed"] != true {
		t.Fatalf("unexpected grace license payload: %v", data)
	}
	if enforcement := data["enforcement"].(map[string]any); enforcement["reason"] != "license_grace_period" {
		t.Fatalf("unexpected grace enforcement: %v", enforcement)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "during grace"}), operatorToken)
	expectStatus(t, "task during grace", response, http.StatusOK)

	// Ed25519 verification with an injected public key.
	publicKey, privateKey, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("generate ed25519 key: %v", err)
	}
	edServer, edBackend, edAdminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.LicenseHMACSecret = ""
		cfg.LicenseEd25519PublicKey = base64.StdEncoding.EncodeToString(publicKey)
	})
	edDoc := testLicenseDocument()
	edDoc.Alg = license.AlgorithmEd25519
	if err := license.SignEd25519(&edDoc, privateKey); err != nil {
		t.Fatalf("sign ed25519 license: %v", err)
	}
	edJSON, _ := json.Marshal(edDoc)
	response = activateLicense(t, edServer, edAdminToken, string(edJSON))
	expectStatus(t, "activate ed25519 license", response, http.StatusOK)
	if decodeData(t, response)["alg"] != "ed25519" {
		t.Fatalf("expected ed25519 license: %s", response.Body.String())
	}
	_ = edBackend

	// Without any configured verification key activation returns 503.
	noKeyServer, noKeyBackend, noKeyAdminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.LicenseHMACSecret = ""
	})
	_ = noKeyBackend
	response = activateLicense(t, noKeyServer, noKeyAdminToken, signedLicenseJSON(t, testLicenseDocument()))
	expectStatus(t, "license without key", response, http.StatusServiceUnavailable)
	expectErrorCode(t, "license without key", response, "license_verification_unconfigured")
}

// TestEnterpriseRulesAndTemplatesCatalog covers ENT-009: versioned rules and
// templates, organization isolation, RBAC write rules and version snapshots.
func TestEnterpriseRulesAndTemplatesCatalog(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operatorA, operatorAToken := addUserAndLogin(t, server, backend, "ruleopA", RoleOperator)
	operatorB, operatorBToken := addUserAndLogin(t, server, backend, "ruleopB", RoleOperator)
	auditor, auditorToken := addUserAndLogin(t, server, backend, "ruleaud", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Rules Org A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Rules Org B", "company")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operatorA.ID, store.OrgRoleMember)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, auditor.ID, store.OrgRoleViewer)
	addOrganizationMemberAPI(t, server, adminToken, orgBID, operatorB.ID, store.OrgRoleMember)

	// operatorA creates a rule in org A.
	ruleBody := map[string]any{
		"name":            "Rename Pattern A",
		"description":     "first version",
		"organization_id": orgAID,
		"definition":      map[string]any{"pattern": "{name}_{index}", "operation": "rename"},
		"tags":            []string{"rename", "batch"},
	}
	response := performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, ruleBody), operatorAToken)
	expectStatus(t, "create rule", response, http.StatusOK)
	rule := decodeData(t, response)["rule"].(map[string]any)
	ruleID := rule["id"].(string)
	if rule["version"].(float64) != 1 || rule["author"] != "ruleopA" || rule["enabled"] != true {
		t.Fatalf("unexpected created rule: %v", rule)
	}
	if definition, ok := rule["definition"].(map[string]any); !ok || definition["pattern"] != "{name}_{index}" {
		t.Fatalf("rule definition mismatch: %v", rule["definition"])
	}
	// Duplicate name in the same organization conflicts; same name in another org is fine.
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, ruleBody), operatorAToken)
	expectStatus(t, "duplicate rule", response, http.StatusConflict)
	expectErrorCode(t, "duplicate rule", response, "rule_exists")
	otherOrgRule := map[string]any{"name": "Rename Pattern A", "organization_id": orgBID, "definition": map[string]any{"pattern": "x"}}
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, otherOrgRule), operatorBToken)
	expectStatus(t, "same rule name in org B", response, http.StatusOK)

	// Isolation: operatorB cannot list, read, update or delete org A's rule.
	listRules := func(label, token, query string, want int) []any {
		t.Helper()
		response := performRequest(server, http.MethodGet, "/api/v1/rules"+query, "", token)
		expectStatus(t, label, response, http.StatusOK)
		items, _ := decodeData(t, response)["rules"].([]any)
		if len(items) != want {
			t.Fatalf("%s: expected %d rules, got %d: %v", label, want, len(items), items)
		}
		return items
	}
	listRules("operatorA lists rules", operatorAToken, "", 1)
	listRules("operatorB lists rules", operatorBToken, "", 1)
	listRules("admin lists rules", adminToken, "", 2)
	listRules("auditor lists org A rules", auditorToken, "", 1)
	listRules("filter org A", adminToken, "?organization_id="+orgAID, 1)
	response = performRequest(server, http.MethodGet, "/api/v1/rules/"+ruleID, "", operatorBToken)
	expectStatus(t, "operatorB reads org A rule", response, http.StatusNotFound)
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+ruleID,
		mustJSON(t, map[string]any{"description": "hacked"}), operatorBToken)
	expectStatus(t, "operatorB updates org A rule", response, http.StatusNotFound)
	response = performRequest(server, http.MethodDelete, "/api/v1/rules/"+ruleID, "", operatorBToken)
	expectStatus(t, "operatorB deletes org A rule", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/rules?organization_id="+orgAID, "", operatorBToken)
	expectStatus(t, "operatorB filters foreign org rules", response, http.StatusNotFound)

	// Auditor is read-only.
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+ruleID,
		mustJSON(t, map[string]any{"description": "auditor edit"}), auditorToken)
	expectStatus(t, "auditor updates rule", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, ruleBody), auditorToken)
	expectStatus(t, "auditor creates rule", response, http.StatusForbidden)

	// Update increments the version and records history.
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+ruleID,
		mustJSON(t, map[string]any{"definition": map[string]any{"pattern": "{name}_{index}", "operation": "rename", "v": 2}, "enabled": false}), operatorAToken)
	expectStatus(t, "update rule", response, http.StatusOK)
	updated := decodeData(t, response)["rule"].(map[string]any)
	if updated["version"].(float64) != 2 || updated["enabled"] != false || updated["updated_by"] != "ruleopA" {
		t.Fatalf("unexpected updated rule: %v", updated)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/rules/"+ruleID+"/versions", "", operatorAToken)
	expectStatus(t, "rule versions", response, http.StatusOK)
	versions := decodeData(t, response)["versions"].([]any)
	if len(versions) != 2 {
		t.Fatalf("expected 2 rule versions, got %d", len(versions))
	}
	if versions[0].(map[string]any)["version"].(float64) != 2 || versions[1].(map[string]any)["version"].(float64) != 1 {
		t.Fatalf("rule versions out of order: %v", versions)
	}
	listRules("enabled filter", operatorAToken, "?enabled=true", 0)
	listRules("disabled filter", operatorAToken, "?enabled=false", 1)

	// Global rules: operators may manage their own global items but not others'.
	globalAdminBody := map[string]any{"name": "Global Admin Rule", "definition": map[string]any{"pattern": "admin"}}
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, globalAdminBody), adminToken)
	expectStatus(t, "admin creates global rule", response, http.StatusOK)
	globalAdminID := decodeData(t, response)["rule"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+globalAdminID,
		mustJSON(t, map[string]any{"description": "operator edit"}), operatorAToken)
	expectStatus(t, "operator edits admin global rule", response, http.StatusForbidden)
	globalOpBody := map[string]any{"name": "Global Op Rule", "definition": map[string]any{"pattern": "op"}}
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, globalOpBody), operatorAToken)
	expectStatus(t, "operator creates global rule", response, http.StatusOK)
	globalOpID := decodeData(t, response)["rule"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+globalOpID,
		mustJSON(t, map[string]any{"description": "own edit"}), operatorAToken)
	expectStatus(t, "operator edits own global rule", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/rules/"+globalAdminID, "", operatorBToken)
	expectStatus(t, "operatorB reads global rule", response, http.StatusOK)
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+globalAdminID,
		mustJSON(t, map[string]any{"description": "other edit"}), operatorBToken)
	expectStatus(t, "operatorB edits admin global rule", response, http.StatusForbidden)

	// Templates share the same semantics and expose template/variables.
	templateBody := map[string]any{
		"name":            "Naming Template A",
		"organization_id": orgAID,
		"template":        "{name}_{date}",
		"variables":       map[string]any{"date": "YYYYMMDD"},
		"tags":            []string{"naming"},
	}
	response = performRequest(server, http.MethodPost, "/api/v1/templates", mustJSON(t, templateBody), operatorAToken)
	expectStatus(t, "create template", response, http.StatusOK)
	template := decodeData(t, response)["template"].(map[string]any)
	templateID := template["id"].(string)
	if template["template"] != "{name}_{date}" || template["version"].(float64) != 1 {
		t.Fatalf("unexpected template: %v", template)
	}
	if variables, ok := template["variables"].(map[string]any); !ok || variables["date"] != "YYYYMMDD" {
		t.Fatalf("template variables mismatch: %v", template["variables"])
	}
	response = performRequest(server, http.MethodGet, "/api/v1/templates/"+templateID, "", operatorBToken)
	expectStatus(t, "operatorB reads org A template", response, http.StatusNotFound)
	response = performRequest(server, http.MethodPut, "/api/v1/templates/"+templateID,
		mustJSON(t, map[string]any{"template": "{name}-{date}", "enabled": false}), operatorAToken)
	expectStatus(t, "update template", response, http.StatusOK)
	updatedTemplate := decodeData(t, response)["template"].(map[string]any)
	if updatedTemplate["version"].(float64) != 2 || updatedTemplate["template"] != "{name}-{date}" || updatedTemplate["enabled"] != false {
		t.Fatalf("unexpected updated template: %v", updatedTemplate)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/templates/"+templateID+"/versions", "", operatorAToken)
	expectStatus(t, "template versions", response, http.StatusOK)
	if versions := decodeData(t, response)["versions"].([]any); len(versions) != 2 {
		t.Fatalf("expected 2 template versions, got %d", len(versions))
	}
	response = performRequest(server, http.MethodDelete, "/api/v1/templates/"+templateID, "", operatorAToken)
	expectStatus(t, "delete template", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/templates/"+templateID, "", operatorAToken)
	expectStatus(t, "deleted template read", response, http.StatusNotFound)
	response = performRequest(server, http.MethodDelete, "/api/v1/rules/"+globalOpID, "", operatorAToken)
	expectStatus(t, "delete own global rule", response, http.StatusOK)

	// Rule snapshots on tasks preserve old versions for reproduction.
	response = performRequest(server, http.MethodPost, "/api/v1/rules", mustJSON(t, map[string]any{
		"name": "Snapshot Rule", "definition": map[string]any{"pattern": "v1"},
	}), adminToken)
	expectStatus(t, "create snapshot rule", response, http.StatusOK)
	snapshotRuleID := decodeData(t, response)["rule"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+snapshotRuleID,
		mustJSON(t, map[string]any{"definition": map[string]any{"pattern": "v2"}}), adminToken)
	expectStatus(t, "update snapshot rule", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "old rule task", "rule_id": snapshotRuleID, "rule_version": 1}), operatorAToken)
	expectStatus(t, "task with old rule version", response, http.StatusOK)
	task := decodeData(t, response)["task"].(map[string]any)
	if task["rule_version"].(float64) != 1 {
		t.Fatalf("expected rule_version 1 snapshot, got %v", task["rule_version"])
	}
	if snapshot, ok := task["rule_snapshot"].(map[string]any); !ok || snapshot["pattern"] != "v1" {
		t.Fatalf("expected v1 rule snapshot, got %v", task["rule_snapshot"])
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "bad rule version", "rule_id": snapshotRuleID, "rule_version": 99}), operatorAToken)
	expectStatus(t, "task with missing rule version", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "task with missing rule version", response, "invalid_rule_version")
	// Disabled rules cannot be used for new tasks.
	response = performRequest(server, http.MethodPut, "/api/v1/rules/"+snapshotRuleID,
		mustJSON(t, map[string]any{"enabled": false}), adminToken)
	expectStatus(t, "disable snapshot rule", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "disabled rule task", "rule_id": snapshotRuleID}), operatorAToken)
	expectStatus(t, "task with disabled rule", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "task with disabled rule", response, "rule_disabled")

	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid: %s", verify.Body.String())
	}
}

// TestEnterpriseReportsExport covers ENT-010: JSON/CSV export, UTF-8 BOM,
// CRLF, CSV escaping, RBAC and organization isolation for auditors.
func TestEnterpriseReportsExport(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operator, operatorToken := addUserAndLogin(t, server, backend, "reportop", RoleOperator)
	auditor, auditorToken := addUserAndLogin(t, server, backend, "reportaud", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Report Org A", "company")
	orgAID := orgA["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operator.ID, store.OrgRoleMember)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, auditor.ID, store.OrgRoleViewer)

	// A task title with comma, quotes and a newline exercises CSV escaping.
	trickyTitle := "Report \"A\", task\nline2"
	response := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": trickyTitle, "organization_id": orgAID, "priority": 77}), operatorToken)
	expectStatus(t, "create report task", response, http.StatusOK)

	// JSON export for users: envelope with columns/rows/count and no secrets.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users&format=json", "", adminToken)
	expectStatus(t, "users json", response, http.StatusOK)
	data := decodeData(t, response)
	if data["kind"] != "users" || data["format"] != "json" || data["count"].(float64) < 2 {
		t.Fatalf("unexpected users report: %v", data)
	}
	columns := data["columns"].([]any)
	if len(columns) != 5 || columns[0] != "id" || columns[4] != "created_at" {
		t.Fatalf("unexpected user columns: %v", columns)
	}
	rows := data["rows"].([]any)
	for _, item := range rows {
		row := item.(map[string]any)
		for _, forbidden := range []string{"password_hash", "token_hash", "secret"} {
			if _, leaked := row[forbidden]; leaked {
				t.Fatalf("user report leaked %q", forbidden)
			}
		}
	}

	// Tasks JSON includes the tricky title; auditor is read-only but allowed.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=tasks&format=json&organization_id="+orgAID, "", auditorToken)
	expectStatus(t, "auditor tasks json", response, http.StatusOK)
	taskRows := decodeData(t, response)["rows"].([]any)
	if len(taskRows) != 1 || taskRows[0].(map[string]any)["title"] != trickyTitle {
		t.Fatalf("unexpected task report rows: %v", taskRows)
	}

	// CSV: BOM, CRLF, header, escaping and attachment disposition.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=tasks&format=csv&organization_id="+orgAID, "", adminToken)
	expectStatus(t, "tasks csv", response, http.StatusOK)
	if contentType := response.Header().Get("Content-Type"); !strings.HasPrefix(contentType, "text/csv") {
		t.Fatalf("unexpected CSV content type: %q", contentType)
	}
	if disposition := response.Header().Get("Content-Disposition"); !strings.Contains(disposition, "attachment") ||
		!strings.Contains(disposition, "renamehub-tasks-") || !strings.Contains(disposition, ".csv") {
		t.Fatalf("unexpected CSV disposition: %q", disposition)
	}
	body := response.Body.String()
	if !strings.HasPrefix(body, "\xEF\xBB\xBF") {
		t.Fatal("CSV export must start with a UTF-8 BOM")
	}
	if !strings.Contains(body, "\r\n") {
		t.Fatal("CSV export must use CRLF line endings")
	}
	if !strings.Contains(body, `"Report ""A"", task`) {
		t.Fatalf("CSV did not quote/escape the task title: %q", body)
	}
	if !strings.Contains(body, "id,title,type,status,priority") {
		t.Fatalf("CSV header missing: %q", body)
	}
	// Audit CSV keeps the documented column order.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=csv", "", adminToken)
	expectStatus(t, "audit csv", response, http.StatusOK)
	if !strings.Contains(response.Body.String(), "id,created_at,user_name,event,target,organization_id,ip,prev_hash,hash") {
		t.Fatalf("audit CSV header mismatch: %q", response.Body.String()[:200])
	}
	// Sessions and approvals exports are available and contain no secrets.
	for _, kind := range []string{"sessions", "agents", "approvals"} {
		response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind="+kind+"&format=json", "", adminToken)
		expectStatus(t, kind+" json", response, http.StatusOK)
		if decodeData(t, response)["kind"] != kind {
			t.Fatalf("%s report kind mismatch", kind)
		}
	}

	// RBAC: operators cannot export; unauthenticated callers get 401.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users&format=json", "", operatorToken)
	expectStatus(t, "operator export", response, http.StatusForbidden)
	expectErrorCode(t, "operator export", response, "forbidden")
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users", "", "")
	expectStatus(t, "anonymous export", response, http.StatusUnauthorized)
	// Invalid parameters.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=secrets&format=json", "", adminToken)
	expectStatus(t, "invalid kind", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid kind", response, "invalid_kind")
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=users&format=xlsx", "", adminToken)
	expectStatus(t, "invalid format", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid format", response, "invalid_format")

	// Auditor audit export only includes visible organizations: add a second
	// org the auditor is not a member of and verify its events stay hidden.
	orgB := createOrganizationAPI(t, server, adminToken, "Report Org B", "company")
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json", "", auditorToken)
	expectStatus(t, "auditor audit json", response, http.StatusOK)
	for _, item := range decodeData(t, response)["rows"].([]any) {
		row := item.(map[string]any)
		if row["organization_id"] == orgB["id"] {
			t.Fatalf("auditor audit export leaked org B event: %v", row)
		}
	}
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json&organization_id="+orgB["id"].(string), "", auditorToken)
	expectStatus(t, "auditor foreign org audit export", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json", "", adminToken)
	expectStatus(t, "admin audit json", response, http.StatusOK)
	leaked := false
	for _, item := range decodeData(t, response)["rows"].([]any) {
		if item.(map[string]any)["organization_id"] == orgB["id"] {
			leaked = true
		}
	}
	if !leaked {
		t.Fatal("admin audit export should include org B events")
	}
}

// TestEnterpriseBackupsRetentionCleanup covers ENT-011: consistent backup file
// generation/listing/verification/download, retention settings, dry-run
// cleanup and approval-gated destructive cleanup.
func TestEnterpriseBackupsRetentionCleanup(t *testing.T) {
	backupDir := t.TempDir()
	server, backend := newTestServerWith(t, func(cfg *Config, _ *fakeStore) {
		cfg.BackupDir = backupDir
		cfg.LicenseHMACSecret = testLicenseSecret
	})
	adminToken, adminLogin := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "admin login", adminLogin, http.StatusOK)
	_, operatorToken := addUserAndLogin(t, server, backend, "backupop", RoleOperator)
	_, auditorToken := addUserAndLogin(t, server, backend, "backupaud", RoleAuditor)

	// Create a backup.
	response := performRequest(server, http.MethodPost, "/api/v1/backups", mustJSON(t, map[string]any{"label": "nightly"}), adminToken)
	expectStatus(t, "create backup", response, http.StatusOK)
	backup := decodeData(t, response)["backup"].(map[string]any)
	backupID := backup["id"].(string)
	filename := backup["filename"].(string)
	sha := backup["sha256"].(string)
	size := int64(backup["size_bytes"].(float64))
	if backup["status"] != "completed" || backup["label"] != "nightly" || sha == "" || size == 0 {
		t.Fatalf("unexpected backup payload: %v", backup)
	}
	// The file exists, is private and matches the recorded digest/size.
	filePath := filepath.Join(backupDir, filename)
	content, err := os.ReadFile(filePath)
	if err != nil {
		t.Fatalf("backup file was not written: %v", err)
	}
	if int64(len(content)) != size {
		t.Fatalf("recorded size %d != file size %d", size, len(content))
	}
	info, err := os.Stat(filePath)
	if err != nil {
		t.Fatalf("stat backup: %v", err)
	}
	// Windows does not model POSIX permission bits; only assert on Unix hosts.
	if runtime.GOOS != "windows" && info.Mode().Perm() != 0o600 {
		t.Fatalf("backup file permissions = %o, want 600", info.Mode().Perm())
	}
	var document map[string]any
	if err := json.Unmarshal(content, &document); err != nil {
		t.Fatalf("backup is not valid JSON: %v", err)
	}
	if document["format_version"].(float64) != 1 {
		t.Fatalf("unexpected backup format: %v", document["format_version"])
	}
	tables, _ := document["tables"].(map[string]any)
	if _, ok := tables["users"]; !ok {
		t.Fatalf("backup missing users table: %v", tables)
	}
	if counts, ok := document["table_counts"].(map[string]any); !ok || counts["users"] == nil {
		t.Fatalf("backup missing table_counts: %v", document["table_counts"])
	}

	// Listing: admin/auditor allowed, operator forbidden.
	response = performRequest(server, http.MethodGet, "/api/v1/backups", "", adminToken)
	expectStatus(t, "admin lists backups", response, http.StatusOK)
	if items := decodeData(t, response)["backups"].([]any); len(items) != 1 {
		t.Fatalf("expected 1 backup, got %d", len(items))
	}
	response = performRequest(server, http.MethodGet, "/api/v1/backups", "", auditorToken)
	expectStatus(t, "auditor lists backups", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/backups", "", operatorToken)
	expectStatus(t, "operator lists backups", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPost, "/api/v1/backups", `{}`, operatorToken)
	expectStatus(t, "operator creates backup", response, http.StatusForbidden)

	// Verify and download.
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+backupID, "", adminToken)
	expectStatus(t, "get backup", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+backupID+"/verify", "", auditorToken)
	expectStatus(t, "verify backup", response, http.StatusOK)
	verifyData := decodeData(t, response)
	if verifyData["exists"] != true || verifyData["sha256_match"] != true || verifyData["size_match"] != true {
		t.Fatalf("backup verification failed: %v", verifyData)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+backupID+"/download", "", adminToken)
	expectStatus(t, "download backup", response, http.StatusOK)
	if response.Body.Len() != len(content) || !strings.Contains(response.Header().Get("Content-Disposition"), filename) {
		t.Fatalf("download mismatch: disposition=%q len=%d", response.Header().Get("Content-Disposition"), response.Body.Len())
	}
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+backupID+"/download", "", operatorToken)
	expectStatus(t, "operator downloads backup", response, http.StatusForbidden)
	// Tampering with the file is detected by verify.
	if err := os.WriteFile(filePath, append(content, ' '), 0o600); err != nil {
		t.Fatalf("tamper backup: %v", err)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+backupID+"/verify", "", adminToken)
	expectStatus(t, "verify tampered backup", response, http.StatusOK)
	if verifyData := decodeData(t, response); verifyData["sha256_match"] != false || verifyData["size_match"] != false {
		t.Fatalf("tampered backup was not detected: %v", verifyData)
	}
	if err := os.WriteFile(filePath, content, 0o600); err != nil {
		t.Fatalf("restore backup: %v", err)
	}

	// Retention settings: defaults, update, validation and RBAC.
	response = performRequest(server, http.MethodGet, "/api/v1/retention", "", auditorToken)
	expectStatus(t, "auditor reads retention", response, http.StatusOK)
	retention := decodeData(t, response)["retention"].(map[string]any)
	if retention["audit_days"].(float64) != 365 || retention["backup_keep_count"].(float64) != 10 {
		t.Fatalf("unexpected default retention: %v", retention)
	}
	response = performRequest(server, http.MethodPut, "/api/v1/retention",
		mustJSON(t, map[string]any{"tasks_days": 90, "backups_days": 30, "backup_keep_count": 2}), adminToken)
	expectStatus(t, "update retention", response, http.StatusOK)
	retention = decodeData(t, response)["retention"].(map[string]any)
	if retention["tasks_days"].(float64) != 90 || retention["backups_days"].(float64) != 30 ||
		retention["backup_keep_count"].(float64) != 2 || retention["updated_by"] != "admin" {
		t.Fatalf("unexpected updated retention: %v", retention)
	}
	response = performRequest(server, http.MethodPut, "/api/v1/retention",
		mustJSON(t, map[string]any{"tasks_days": 0}), adminToken)
	expectStatus(t, "invalid retention", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid retention", response, "invalid_retention")
	response = performRequest(server, http.MethodPut, "/api/v1/retention",
		mustJSON(t, map[string]any{"backup_keep_count": 0}), adminToken)
	expectStatus(t, "invalid keep count", response, http.StatusUnprocessableEntity)
	response = performRequest(server, http.MethodPut, "/api/v1/retention",
		mustJSON(t, map[string]any{"tasks_days": 60}), operatorToken)
	expectStatus(t, "operator updates retention", response, http.StatusForbidden)
	response = performRequest(server, http.MethodGet, "/api/v1/retention", "", operatorToken)
	expectStatus(t, "operator reads retention", response, http.StatusForbidden)

	// Cleanup: dry-run needs no approval; real run requires an approved,
	// unconsumed approval requested by the executing admin.
	backend.cleanupCounts = store.CleanupCounts{SessionsDeleted: 3, TasksDeleted: 2, ApprovalsDeleted: 1, BackupsDeleted: 1, AuditEventsOlderThanDays: 5}
	backend.cleanupBackups = []store.BackupRecord{{
		ID: backupID, Filename: filename, CreatedBy: "admin", CreatedAt: time.Now().UTC(), SHA256: sha,
	}}
	response = performRequest(server, http.MethodPost, "/api/v1/retention/cleanup", `{}`, adminToken)
	expectStatus(t, "dry-run cleanup", response, http.StatusOK)
	cleanup := decodeData(t, response)["cleanup"].(map[string]any)
	if cleanup["dry_run"] != true || cleanup["audit_events_retained"] != true ||
		cleanup["sessions_deleted"].(float64) != 3 || cleanup["audit_events_older_than_days"].(float64) != 5 {
		t.Fatalf("unexpected dry-run cleanup: %v", cleanup)
	}
	if _, err := os.Stat(filePath); err != nil {
		t.Fatalf("dry-run must not remove backup files: %v", err)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/retention/cleanup",
		mustJSON(t, map[string]any{"dry_run": false}), adminToken)
	expectStatus(t, "cleanup without approval", response, http.StatusForbidden)
	expectErrorCode(t, "cleanup without approval", response, "approval_required")

	// The executing admin requests approval; the operator (a second person)
	// approves; the admin then consumes it.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "retention_cleanup", "reason": "quarterly cleanup"}), adminToken)
	expectStatus(t, "request cleanup approval", response, http.StatusOK)
	cleanupApprovalID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+cleanupApprovalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), operatorToken)
	expectStatus(t, "operator approves cleanup", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/retention/cleanup",
		mustJSON(t, map[string]any{"dry_run": false, "approval_id": cleanupApprovalID}), adminToken)
	expectStatus(t, "real cleanup", response, http.StatusOK)
	cleanup = decodeData(t, response)["cleanup"].(map[string]any)
	if cleanup["dry_run"] != false || cleanup["backups_deleted"].(float64) != 1 ||
		cleanup["backup_files_removed"].(float64) != 1 || cleanup["audit_events_retained"] != true {
		t.Fatalf("unexpected real cleanup: %v", cleanup)
	}
	if _, err := os.Stat(filePath); !os.IsNotExist(err) {
		t.Fatalf("expired backup file should have been removed: %v", err)
	}
	// The approval is consumed and cannot be reused.
	response = performRequest(server, http.MethodPost, "/api/v1/retention/cleanup",
		mustJSON(t, map[string]any{"dry_run": false, "approval_id": cleanupApprovalID}), adminToken)
	expectStatus(t, "reuse cleanup approval", response, http.StatusConflict)
	expectErrorCode(t, "reuse cleanup approval", response, "approval_already_used")

	// Cleanup is admin-only.
	response = performRequest(server, http.MethodPost, "/api/v1/retention/cleanup", `{}`, operatorToken)
	expectStatus(t, "operator cleanup", response, http.StatusForbidden)

	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid: %s", verify.Body.String())
	}
}

// TestEnterpriseIdentityProvidersConfigOnly verifies the provider
// configuration surface (admin-only, redacted secrets) and that saving a
// complete, enabled provider flips login_enabled / SSO status to true. The
// actual login flows are covered by the identity handler tests.
func TestEnterpriseIdentityProvidersConfigOnly(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operator, operatorToken := addUserAndLogin(t, server, backend, "ssoop", RoleOperator)
	_ = operator
	_, auditorToken := addUserAndLogin(t, server, backend, "ssoaud", RoleAuditor)

	response := performRequest(server, http.MethodGet, "/api/v1/auth/providers", "", adminToken)
	expectStatus(t, "list providers", response, http.StatusOK)
	providers := decodeData(t, response)["providers"].([]any)
	if len(providers) != 3 {
		t.Fatalf("expected 3 provider slots, got %d", len(providers))
	}
	for _, item := range providers {
		provider := item.(map[string]any)
		if provider["configured"] != false || provider["login_enabled"] != false {
			t.Fatalf("unexpected default provider: %v", provider)
		}
	}
	// Only administrators may read or write provider configuration.
	response = performRequest(server, http.MethodGet, "/api/v1/auth/providers", "", operatorToken)
	expectStatus(t, "operator lists providers", response, http.StatusForbidden)
	response = performRequest(server, http.MethodGet, "/api/v1/auth/providers", "", auditorToken)
	expectStatus(t, "auditor lists providers", response, http.StatusForbidden)

	// Invalid OIDC config is rejected (http issuer outside localhost).
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/oidc",
		mustJSON(t, map[string]any{"config": map[string]any{"issuer": "http://idp.example.com", "client_id": "x", "redirect_uri": "https://cp.example.com/cb"}}), adminToken)
	expectStatus(t, "invalid oidc config", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid oidc config", response, "invalid_provider")
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/oidc",
		mustJSON(t, map[string]any{"config": map[string]any{"issuer": "https://idp.example.com", "client_id": "renamehub", "client_secret": "top-secret", "redirect_uri": "https://cp.example.com/cb"}}), adminToken)
	expectStatus(t, "valid oidc config", response, http.StatusOK)
	provider := decodeData(t, response)["provider"].(map[string]any)
	config := provider["config"].(map[string]any)
	if config["client_secret"] != "***" || provider["has_secret"] != true || provider["configured"] != true {
		t.Fatalf("provider secret not redacted: %v", provider)
	}
	if provider["login_enabled"] != true {
		t.Fatalf("configured OIDC provider should report login_enabled=true: %v", provider)
	}
	// Re-submitting the redacted placeholder preserves the stored secret.
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/oidc",
		mustJSON(t, map[string]any{"config": map[string]any{"issuer": "https://idp.example.com", "client_id": "renamehub", "client_secret": "***", "redirect_uri": "https://cp.example.com/cb"}}), adminToken)
	expectStatus(t, "update oidc with placeholder", response, http.StatusOK)
	if stored := string(backend.providers["oidc"].Config); !strings.Contains(stored, "top-secret") {
		t.Fatalf("secret was not preserved: %s", stored)
	}
	if provider := decodeData(t, response)["provider"].(map[string]any); provider["login_enabled"] != true {
		t.Fatalf("configured OIDC provider should report login_enabled=true: %v", provider)
	}
	// LDAP and SAML validation.
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/ldap",
		mustJSON(t, map[string]any{"config": map[string]any{"url": "http://ldap.example.com", "bind_dn": "cn=svc", "base_dn": "dc=example,dc=com"}}), adminToken)
	expectStatus(t, "invalid ldap url", response, http.StatusUnprocessableEntity)
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/ldap",
		mustJSON(t, map[string]any{"config": map[string]any{"url": "ldaps://ldap.example.com:636", "bind_dn": "cn=svc", "bind_password": "pw", "base_dn": "dc=example,dc=com"}}), adminToken)
	expectStatus(t, "valid ldap config", response, http.StatusOK)
	if provider := decodeData(t, response)["provider"].(map[string]any); provider["config"].(map[string]any)["bind_password"] != "***" {
		t.Fatalf("ldap bind_password not redacted: %v", provider)
	}
	if provider := decodeData(t, response)["provider"].(map[string]any); provider["login_enabled"] != true {
		t.Fatalf("configured LDAP provider should report login_enabled=true: %v", provider)
	}
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/saml",
		mustJSON(t, map[string]any{"config": map[string]any{"entity_id": "renamehub", "sso_url": "https://idp.example.com/sso", "certificate": "-----BEGIN CERTIFICATE-----"}}), adminToken)
	expectStatus(t, "valid saml config", response, http.StatusOK)
	if provider := decodeData(t, response)["provider"].(map[string]any); provider["login_enabled"] != true {
		t.Fatalf("configured SAML provider should report login_enabled=true: %v", provider)
	}

	// SSO status is public (the login page reads it before authentication) and
	// reports the available login methods.
	response = performRequest(server, http.MethodGet, "/api/v1/auth/sso/status", "", "")
	expectStatus(t, "anonymous sso status", response, http.StatusOK)
	anonymousStatus := decodeData(t, response)
	if anonymousStatus["login_enabled"] != true || anonymousStatus["local_login_enabled"] != true {
		t.Fatalf("unexpected anonymous sso status: %v", anonymousStatus)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/auth/sso/status", "", operatorToken)
	expectStatus(t, "sso status", response, http.StatusOK)
	status := decodeData(t, response)
	if status["login_enabled"] != true {
		t.Fatalf("sso status must report login_enabled=true once providers are configured: %v", status)
	}
	methods, _ := status["methods"].([]any)
	if len(methods) != 3 {
		t.Fatalf("expected oidc/saml/ldap methods, got %v", status["methods"])
	}
	if ssoProviders := status["providers"].(map[string]any); ssoProviders["oidc"].(map[string]any)["configured"] != true {
		t.Fatalf("oidc should be configured: %v", ssoProviders)
	}
	if note, _ := status["note"].(string); note == "" {
		t.Fatal("sso status should include an explanatory note")
	}
	// Operator cannot modify providers.
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/oidc",
		mustJSON(t, map[string]any{"config": map[string]any{}}), operatorToken)
	expectStatus(t, "operator updates provider", response, http.StatusForbidden)
	// Delete.
	response = performRequest(server, http.MethodDelete, "/api/v1/auth/providers/oidc", "", adminToken)
	expectStatus(t, "delete provider", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/auth/sso/status", "", "")
	expectStatus(t, "sso status after delete", response, http.StatusOK)
	afterDelete := decodeData(t, response)
	if afterDelete["providers"].(map[string]any)["oidc"].(map[string]any)["login_enabled"] != false {
		t.Fatalf("deleted provider should report login_enabled=false: %v", afterDelete["providers"])
	}
	if methods, _ := afterDelete["methods"].([]any); len(methods) != 2 {
		t.Fatalf("expected 2 remaining methods, got %v", afterDelete["methods"])
	}
	response = performRequest(server, http.MethodDelete, "/api/v1/auth/providers/oidc", "", adminToken)
	expectStatus(t, "delete missing provider", response, http.StatusNotFound)
	response = performRequest(server, http.MethodPut, "/api/v1/auth/providers/unknown",
		mustJSON(t, map[string]any{"config": map[string]any{}}), adminToken)
	expectStatus(t, "unknown provider type", response, http.StatusNotFound)
}
