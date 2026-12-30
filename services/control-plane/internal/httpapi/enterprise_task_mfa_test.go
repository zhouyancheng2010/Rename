package httpapi

import (
	"net/http"
	"strings"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// TestEnterpriseTaskQueueAndAgentDispatch covers ENT-012 / AUTO-005: priority
// ordering, idempotency, agent claim/result, retry counters, cancellation and
// audit events.
func TestEnterpriseTaskQueueAndAgentDispatch(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	_, operatorToken := addUserAndLogin(t, server, backend, "taskop", RoleOperator)
	_, auditorToken := addUserAndLogin(t, server, backend, "taskaud", RoleAuditor)
	agent1ID, agent1Token := createAndRegisterAgent(t, server, adminToken, "task-agent-1", "", nil, nil)
	agent2ID, agent2Token := createAndRegisterAgent(t, server, adminToken, "task-agent-2", "", nil, nil)

	createTask := func(body map[string]any) map[string]any {
		t.Helper()
		response := performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, body), operatorToken)
		expectStatus(t, "create task", response, http.StatusOK)
		task, _ := decodeData(t, response)["task"].(map[string]any)
		if task == nil || task["id"] == "" {
			t.Fatalf("task payload missing: %s", response.Body.String())
		}
		return task
	}

	low := createTask(map[string]any{"title": "low priority", "priority": 10, "target_path": `D:\Data\low.txt`})
	high := createTask(map[string]any{"title": "high priority", "priority": 90, "target_path": `D:\Data\high.txt`})
	mid := createTask(map[string]any{"title": "mid priority", "priority": 50, "payload": map[string]any{"operation": "rename"}})
	assigned := createTask(map[string]any{"title": "assigned to agent2", "priority": 100, "agent_id": agent2ID})
	idemBody := map[string]any{"title": "idempotent task", "priority": 50, "idempotency_key": "idem-1"}
	idem := createTask(idemBody)
	response := performRequest(server, http.MethodPost, "/api/v1/tasks", mustJSON(t, idemBody), operatorToken)
	expectStatus(t, "idempotent repeat", response, http.StatusOK)
	idemRepeat := decodeData(t, response)
	if idemRepeat["idempotent"] != true || idemRepeat["task"].(map[string]any)["id"] != idem["id"] {
		t.Fatalf("idempotency not honoured: %v", idemRepeat)
	}

	// Validation and RBAC.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "bad priority", "priority": 101}), operatorToken)
	expectStatus(t, "invalid priority", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid priority", response, "invalid_priority")
	response = performRequest(server, http.MethodPost, "/api/v1/tasks", `{"title":""}`, operatorToken)
	expectStatus(t, "missing title", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "missing title", response, "invalid_task")
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "bad agent", "agent_id": "agt_missing"}), operatorToken)
	expectStatus(t, "missing agent", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "missing agent", response, "agent_not_found")
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "auditor task"}), auditorToken)
	expectStatus(t, "auditor creates task", response, http.StatusForbidden)

	// List: operator and auditor can read; payload carries display aliases.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks", "", auditorToken)
	expectStatus(t, "auditor lists tasks", response, http.StatusOK)
	tasks := decodeData(t, response)["tasks"].([]any)
	if len(tasks) != 5 {
		t.Fatalf("expected 5 tasks, got %d", len(tasks))
	}
	first := tasks[0].(map[string]any)
	for _, field := range []string{"id", "title", "name", "type", "payload", "priority", "status",
		"agent_id", "agent_name", "organization_id", "retry_count", "attempts", "max_retries", "created_at"} {
		if _, ok := first[field]; !ok {
			t.Fatalf("task payload missing %q: %v", field, first)
		}
	}
	if first["status"] != "queued" || first["attempts"].(float64) != 1 {
		t.Fatalf("unexpected initial task state: %v", first)
	}
	// Status filter.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks?status=queued", "", operatorToken)
	expectStatus(t, "queued filter", response, http.StatusOK)
	if items := decodeData(t, response)["tasks"].([]any); len(items) != 5 {
		t.Fatalf("expected 5 queued tasks, got %d", len(items))
	}
	response = performRequest(server, http.MethodGet, "/api/v1/tasks?status=bogus", "", operatorToken)
	expectStatus(t, "invalid status filter", response, http.StatusUnprocessableEntity)

	// Agent 1 claims the two highest-priority unassigned tasks (90 then 50).
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":2}`, agent1Token)
	expectStatus(t, "agent1 claim", response, http.StatusOK)
	claimData := decodeData(t, response)
	claimed := claimData["tasks"].([]any)
	if len(claimed) != 2 {
		t.Fatalf("expected agent1 to claim 2 tasks, got %d: %v", len(claimed), claimed)
	}
	if claimed[0].(map[string]any)["id"] != high["id"] || claimed[1].(map[string]any)["id"] != mid["id"] {
		t.Fatalf("priority ordering wrong: %v then %v", claimed[0].(map[string]any)["id"], claimed[1].(map[string]any)["id"])
	}
	for _, item := range claimed {
		task := item.(map[string]any)
		if task["status"] != "claimed" || task["agent_id"] != agent1ID || task["agent_name"] != "task-agent-1" {
			t.Fatalf("unexpected claimed task: %v", task)
		}
	}
	if scope := claimData["scope"].(map[string]any); scope["checked"] != true || scope["agent_id"] != agent1ID {
		t.Fatalf("claim scope payload missing: %v", claimData)
	}
	// Agent 1 must not claim the task assigned to agent 2.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":10}`, agent1Token)
	expectStatus(t, "agent1 claim more", response, http.StatusOK)
	for _, item := range decodeData(t, response)["tasks"].([]any) {
		if item.(map[string]any)["id"] == assigned["id"] {
			t.Fatal("agent1 claimed a task assigned to agent2")
		}
	}
	// Agent 2 claims its assigned task first (priority 100), then the remaining
	// unassigned task at priority 50 (idempotent task).
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":1}`, agent2Token)
	expectStatus(t, "agent2 claim assigned", response, http.StatusOK)
	agent2Claimed := decodeData(t, response)["tasks"].([]any)
	if len(agent2Claimed) != 1 || agent2Claimed[0].(map[string]any)["id"] != assigned["id"] {
		t.Fatalf("agent2 should claim its assigned task: %v", agent2Claimed)
	}
	// Invalid claim limit.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":99}`, agent1Token)
	expectStatus(t, "invalid claim limit", response, http.StatusUnprocessableEntity)

	// Complete / fail results.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+high["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "completed", "output": "renamed 3 files", "result": map[string]any{"renamed": 3}}), agent1Token)
	expectStatus(t, "complete high task", response, http.StatusOK)
	completed := decodeData(t, response)["task"].(map[string]any)
	if completed["status"] != "completed" || completed["output"] != "renamed 3 files" ||
		completed["result"].(map[string]any)["renamed"].(float64) != 3 || completed["completed_at"] == nil {
		t.Fatalf("unexpected completed task: %v", completed)
	}
	// Agent 2 reports failure on its assigned task.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+assigned["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "failed", "error": "disk full"}), agent2Token)
	expectStatus(t, "fail assigned task", response, http.StatusOK)
	failed := decodeData(t, response)["task"].(map[string]any)
	if failed["status"] != "failed" || failed["error"] != "disk full" {
		t.Fatalf("unexpected failed task: %v", failed)
	}
	// The wrong agent cannot report on a task it does not own (404, no leak).
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+assigned["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "completed"}), agent1Token)
	expectStatus(t, "wrong agent result", response, http.StatusNotFound)
	// Invalid result payloads.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+mid["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "running"}), agent1Token)
	expectStatus(t, "invalid result status", response, http.StatusUnprocessableEntity)

	// Retry a failed task: status returns to queued, retry_count increments.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+assigned["id"].(string)+"/retry", `{}`, operatorToken)
	expectStatus(t, "retry failed task", response, http.StatusOK)
	retried := decodeData(t, response)["task"].(map[string]any)
	if retried["status"] != "queued" || retried["retry_count"].(float64) != 1 || retried["attempts"].(float64) != 2 || retried["error"] != "" {
		t.Fatalf("unexpected retried task: %v", retried)
	}
	// Retrying a non-failed task conflicts.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+low["id"].(string)+"/retry", `{}`, operatorToken)
	expectStatus(t, "retry queued task", response, http.StatusConflict)
	expectErrorCode(t, "retry queued task", response, "task_not_retryable")

	// max_retries is enforced.
	maxTask := createTask(map[string]any{"title": "max retries", "priority": 95, "max_retries": 1})
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":1}`, agent1Token)
	expectStatus(t, "claim max task", response, http.StatusOK)
	if claimedNow := decodeData(t, response)["tasks"].([]any); len(claimedNow) != 1 || claimedNow[0].(map[string]any)["id"] != maxTask["id"] {
		t.Fatalf("expected max task to be claimed, got %v", claimedNow)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+maxTask["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "failed", "error": "first failure"}), agent1Token)
	expectStatus(t, "fail max task", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+maxTask["id"].(string)+"/retry", `{}`, operatorToken)
	expectStatus(t, "first retry", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":1}`, agent1Token)
	expectStatus(t, "reclaim max task", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/"+maxTask["id"].(string)+"/result",
		mustJSON(t, map[string]any{"status": "failed", "error": "second failure"}), agent1Token)
	expectStatus(t, "fail max task again", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+maxTask["id"].(string)+"/retry", `{}`, operatorToken)
	expectStatus(t, "retry beyond max", response, http.StatusConflict)
	expectErrorCode(t, "retry beyond max", response, "max_retries_exceeded")

	// Cancel: queued task cancels; repeated cancel is idempotent; terminal tasks
	// cannot be cancelled.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+low["id"].(string)+"/cancel", `{}`, operatorToken)
	expectStatus(t, "cancel queued task", response, http.StatusOK)
	cancelData := decodeData(t, response)
	if cancelData["cancelled"] != true || cancelData["task"].(map[string]any)["status"] != "cancelled" {
		t.Fatalf("unexpected cancel response: %v", cancelData)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+low["id"].(string)+"/cancel", `{}`, operatorToken)
	expectStatus(t, "cancel twice", response, http.StatusOK)
	if cancelData := decodeData(t, response); cancelData["already_cancelled"] != true {
		t.Fatalf("second cancel should be idempotent: %v", cancelData)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+high["id"].(string)+"/cancel", `{}`, operatorToken)
	expectStatus(t, "cancel completed task", response, http.StatusConflict)
	expectErrorCode(t, "cancel completed task", response, "task_not_cancellable")
	// A cancelled task is never claimed.
	response = performRequest(server, http.MethodPost, "/api/v1/agent/tasks/claim", `{"limit":10}`, agent2Token)
	expectStatus(t, "agent2 claim remaining", response, http.StatusOK)
	for _, item := range decodeData(t, response)["tasks"].([]any) {
		if item.(map[string]any)["id"] == low["id"] {
			t.Fatal("cancelled task was claimed")
		}
	}
	// Unknown task ids return 404.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks/tsk_missing", "", operatorToken)
	expectStatus(t, "missing task", response, http.StatusNotFound)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/tsk_missing/cancel", `{}`, operatorToken)
	expectStatus(t, "cancel missing task", response, http.StatusNotFound)

	// Audit trail contains the lifecycle events and the chain stays valid.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "audit list", response, http.StatusOK)
	seen := map[string]bool{}
	for _, item := range decodeData(t, response)["events"].([]any) {
		event := item.(map[string]any)
		seen[event["event"].(string)] = true
	}
	for _, required := range []string{"task_created", "task_claimed", "task_completed", "task_failed", "task_retried", "task_cancelled"} {
		if !seen[required] {
			t.Fatalf("audit trail missing %q: %v", required, seen)
		}
	}
	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid: %s", verify.Body.String())
	}
}

// TestEnterpriseTaskOrganizationIsolation covers cross-organization task and
// approval visibility: foreign tasks are neither listed nor readable/mutable.
func TestEnterpriseTaskOrganizationIsolation(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operatorA, operatorAToken := addUserAndLogin(t, server, backend, "taskorgA", RoleOperator)
	operatorB, operatorBToken := addUserAndLogin(t, server, backend, "taskorgB", RoleOperator)
	auditorA, auditorAToken := addUserAndLogin(t, server, backend, "taskaudA", RoleAuditor)
	_, auditorBToken := addUserAndLogin(t, server, backend, "taskaudB", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Task Org A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Task Org B", "company")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operatorA.ID, store.OrgRoleMember)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, auditorA.ID, store.OrgRoleViewer)
	addOrganizationMemberAPI(t, server, adminToken, orgBID, operatorB.ID, store.OrgRoleMember)

	response := performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "org A task", "organization_id": orgAID}), operatorAToken)
	expectStatus(t, "create org A task", response, http.StatusOK)
	taskID := decodeData(t, response)["task"].(map[string]any)["id"].(string)

	// Foreign operator cannot create a task in org A.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "foreign task", "organization_id": orgAID}), operatorBToken)
	expectStatus(t, "foreign operator creates org A task", response, http.StatusNotFound)

	// Listing: org A task is visible to admin, operatorA and auditorA only.
	listTaskIDs := func(label, token string, wantVisible bool) {
		t.Helper()
		response := performRequest(server, http.MethodGet, "/api/v1/tasks", "", token)
		expectStatus(t, label, response, http.StatusOK)
		visible := false
		for _, item := range decodeData(t, response)["tasks"].([]any) {
			if item.(map[string]any)["id"] == taskID {
				visible = true
			}
		}
		if visible != wantVisible {
			t.Fatalf("%s: visible=%v, want %v", label, visible, wantVisible)
		}
	}
	listTaskIDs("admin lists tasks", adminToken, true)
	listTaskIDs("operatorA lists tasks", operatorAToken, true)
	listTaskIDs("operatorB lists tasks", operatorBToken, false)
	listTaskIDs("auditorA lists tasks", auditorAToken, true)
	listTaskIDs("auditorB lists tasks", auditorBToken, false)

	// Direct read/retry/cancel by a foreign operator returns 404 (no existence leak).
	for _, testCase := range []struct {
		label  string
		method string
		path   string
		body   string
	}{
		{"read", http.MethodGet, "/api/v1/tasks/" + taskID, ""},
		{"retry", http.MethodPost, "/api/v1/tasks/" + taskID + "/retry", `{}`},
		{"cancel", http.MethodPost, "/api/v1/tasks/" + taskID + "/cancel", `{}`},
	} {
		response := performRequest(server, testCase.method, testCase.path, testCase.body, operatorBToken)
		expectStatus(t, "foreign operator "+testCase.label, response, http.StatusNotFound)
		expectErrorCode(t, "foreign operator "+testCase.label, response, "not_found")
	}
	// Org filter on a foreign organization returns 404.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks?organization_id="+orgAID, "", operatorBToken)
	expectStatus(t, "foreign operator org filter", response, http.StatusNotFound)
	// Org B has no tasks for operatorB.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks", "", operatorBToken)
	expectStatus(t, "operatorB tasks", response, http.StatusOK)
	if items := decodeData(t, response)["tasks"].([]any); len(items) != 0 {
		t.Fatalf("operatorB should not see org A tasks: %v", items)
	}
	// Task audit events carry the organization id.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", adminToken)
	expectStatus(t, "org A task audit", response, http.StatusOK)
	foundTaskCreated := false
	for _, item := range decodeData(t, response)["events"].([]any) {
		event := item.(map[string]any)
		if event["event"] == "task_created" && event["target"] == "task:"+taskID {
			foundTaskCreated = true
		}
	}
	if !foundTaskCreated {
		t.Fatal("task_created audit event missing organization association")
	}
	// Auditor B (non-member) cannot read org A audit.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?organization_id="+orgAID, "", auditorBToken)
	expectStatus(t, "foreign auditor org audit", response, http.StatusNotFound)
}

// TestEnterpriseMFAFlow covers the TOTP MFA enrollment, two-step login,
// replay/attempt limits, disable and admin reset paths.
func TestEnterpriseMFAFlow(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	user, userToken := addUserAndLogin(t, server, backend, "mfauser", RoleOperator)

	// MFA is off by default; the existing login flow still returns a session.
	response := performRequest(server, http.MethodGet, "/api/v1/auth/mfa", "", userToken)
	expectStatus(t, "mfa status", response, http.StatusOK)
	if decodeData(t, response)["enabled"] != false {
		t.Fatalf("MFA should be disabled by default: %s", response.Body.String())
	}
	plainToken, plainLogin := loginAs(t, server, "mfauser", "test-password")
	expectStatus(t, "plain login", plainLogin, http.StatusOK)
	if plainToken == "" {
		t.Fatal("plain login should return a token when MFA is disabled")
	}

	// Enroll: setup returns a secret and otpauth URL.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", `{}`, userToken)
	expectStatus(t, "mfa setup", response, http.StatusOK)
	setup := decodeData(t, response)
	secret, _ := setup["secret"].(string)
	if secret == "" || !strings.Contains(setup["otpauth_url"].(string), "otpauth://totp/") ||
		!strings.Contains(setup["otpauth_url"].(string), "secret="+secret) {
		t.Fatalf("unexpected mfa setup payload: %v", setup)
	}
	if setup["enabled"] != false {
		t.Fatalf("setup must not enable MFA before code verification: %v", setup)
	}
	// Wrong code cannot enable.
	code := currentTOTP(t, secret)
	wrong := "000000"
	if code == wrong {
		wrong = "111111"
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": wrong}), userToken)
	expectStatus(t, "enable with wrong code", response, http.StatusUnauthorized)
	expectErrorCode(t, "enable with wrong code", response, "invalid_mfa_code")
	// Correct code enables.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), userToken)
	expectStatus(t, "enable mfa", response, http.StatusOK)
	if decodeData(t, response)["enabled"] != true {
		t.Fatalf("MFA should be enabled: %s", response.Body.String())
	}
	// Setup again while enabled is rejected.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", `{}`, userToken)
	expectStatus(t, "setup while enabled", response, http.StatusConflict)
	expectErrorCode(t, "setup while enabled", response, "mfa_already_enabled")

	// Password step no longer returns a session; it returns a challenge.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"mfauser","pass":"test-password"}`, "")
	expectStatus(t, "mfa login step 1", response, http.StatusOK)
	challenge := decodeData(t, response)
	if challenge["mfa_required"] != true {
		t.Fatalf("expected mfa_required=true: %v", challenge)
	}
	if _, hasToken := challenge["token"]; hasToken {
		t.Fatalf("MFA-enabled login must not return a session token: %v", challenge)
	}
	mfaToken, _ := challenge["mfa_token"].(string)
	if mfaToken == "" {
		t.Fatalf("missing mfa_token: %v", challenge)
	}
	// Wrong TOTP code is rejected.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": mfaToken, "code": wrong}), "")
	expectStatus(t, "verify wrong code", response, http.StatusUnauthorized)
	expectErrorCode(t, "verify wrong code", response, "invalid_mfa_code")
	// Correct code yields a session.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": mfaToken, "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "verify correct code", response, http.StatusOK)
	verified := decodeData(t, response)
	sessionToken, _ := verified["token"].(string)
	if sessionToken == "" || verified["user"].(map[string]any)["name"] != "mfauser" {
		t.Fatalf("unexpected verify payload: %v", verified)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", sessionToken)
	expectStatus(t, "session works after mfa", response, http.StatusOK)
	// The challenge is single-use.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": mfaToken, "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "replay challenge", response, http.StatusUnauthorized)
	expectErrorCode(t, "replay challenge", response, "invalid_mfa_token")
	// Unknown challenge token.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": "not-a-real-challenge", "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "unknown challenge", response, http.StatusUnauthorized)
	expectErrorCode(t, "unknown challenge", response, "invalid_mfa_token")

	// Five wrong attempts burn the challenge.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"mfauser","pass":"test-password"}`, "")
	expectStatus(t, "mfa login step 1 again", response, http.StatusOK)
	burnToken := decodeData(t, response)["mfa_token"].(string)
	for attempt := 0; attempt < 5; attempt++ {
		response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
			mustJSON(t, map[string]any{"mfa_token": burnToken, "code": wrong}), "")
		expectStatus(t, "burn attempt", response, http.StatusUnauthorized)
		expectErrorCode(t, "burn attempt", response, "invalid_mfa_code")
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/verify",
		mustJSON(t, map[string]any{"mfa_token": burnToken, "code": currentTOTP(t, secret)}), "")
	expectStatus(t, "burned challenge", response, http.StatusUnauthorized)
	expectErrorCode(t, "burned challenge", response, "invalid_mfa_token")

	// Wrong password still fails at step 1 with invalid_credentials.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"mfauser","pass":"wrong-password"}`, "")
	expectStatus(t, "wrong password with mfa", response, http.StatusUnauthorized)
	expectErrorCode(t, "wrong password with mfa", response, "invalid_credentials")

	// Disable MFA with a current TOTP code.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/disable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), userToken)
	expectStatus(t, "disable mfa", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/auth/mfa", "", userToken)
	expectStatus(t, "mfa status after disable", response, http.StatusOK)
	if decodeData(t, response)["enabled"] != false {
		t.Fatalf("MFA should be disabled: %s", response.Body.String())
	}
	plainToken, plainLogin = loginAs(t, server, "mfauser", "test-password")
	expectStatus(t, "login after disable", plainLogin, http.StatusOK)
	if plainToken == "" {
		t.Fatal("login should return a token after MFA was disabled")
	}

	// Re-enroll, then an administrator resets the credential.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/setup", `{}`, userToken)
	expectStatus(t, "mfa setup again", response, http.StatusOK)
	secret = decodeData(t, response)["secret"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/mfa/enable",
		mustJSON(t, map[string]any{"code": currentTOTP(t, secret)}), userToken)
	expectStatus(t, "mfa enable again", response, http.StatusOK)
	// Only admins can reset another account's MFA.
	response = performRequest(server, http.MethodPost, "/api/v1/users/"+user.ID+"/mfa/reset", `{}`, userToken)
	expectStatus(t, "self mfa reset", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPost, "/api/v1/users/"+user.ID+"/mfa/reset", `{}`, adminToken)
	expectStatus(t, "admin mfa reset", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/users/user-missing/mfa/reset", `{}`, adminToken)
	expectStatus(t, "reset missing user mfa", response, http.StatusNotFound)
	plainToken, plainLogin = loginAs(t, server, "mfauser", "test-password")
	expectStatus(t, "login after admin reset", plainLogin, http.StatusOK)
	if plainToken == "" {
		t.Fatal("login should return a token after an admin MFA reset")
	}

	// Audit events and chain integrity.
	response = performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "mfa audit list", response, http.StatusOK)
	seen := map[string]bool{}
	for _, item := range decodeData(t, response)["events"].([]any) {
		seen[item.(map[string]any)["event"].(string)] = true
	}
	for _, required := range []string{"mfa_setup", "mfa_enabled", "mfa_challenge_issued", "mfa_verified", "mfa_verify_failed", "mfa_disabled", "mfa_reset"} {
		if !seen[required] {
			t.Fatalf("audit trail missing %q: %v", required, seen)
		}
	}
	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "mfa audit verify", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid: %s", verify.Body.String())
	}
	// Keep the test deterministic across a 30-second TOTP boundary: the flow
	// above only depends on codes generated immediately before verification.
	_ = time.Now()
}
