package httpapi

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"renamehub.local/control-plane/internal/license"
	"renamehub.local/control-plane/internal/store"
)

func licenseWithLimits(t *testing.T, seats, agents, endpoints int) string {
	t.Helper()
	doc := testLicenseDocument()
	doc.Limits = license.Limits{Seats: seats, Agents: agents, Endpoints: endpoints}
	return signedLicenseJSON(t, doc)
}

func expiredLicenseWithLimits(t *testing.T, seats, agents, endpoints int) string {
	t.Helper()
	doc := testLicenseDocument()
	doc.IssuedAt = "2020-01-01T00:00:00Z"
	doc.ExpiresAt = "2021-01-01T00:00:00Z"
	doc.Limits = license.Limits{Seats: seats, Agents: agents, Endpoints: endpoints}
	return signedLicenseJSON(t, doc)
}

/* ----------------------------- license limits ----------------------------- */

func TestLicenseSeatAgentEndpointLimits(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)

	// --- seats ---------------------------------------------------------------
	response := activateLicense(t, server, adminToken, licenseWithLimits(t, 2, 5, 5))
	expectStatus(t, "activate seats=2 license", response, http.StatusOK)
	data := decodeData(t, response)
	if data["usage"].(map[string]any)["seats"].(float64) != 1 {
		t.Fatalf("expected usage.seats=1: %v", data["usage"])
	}
	if limitsExceeded, _ := data["limits_exceeded"].([]any); len(limitsExceeded) != 0 {
		t.Fatalf("no limit should be exceeded yet: %v", data["limits_exceeded"])
	}
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "limitop", "display_name": "Limit Op", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user within seat limit", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "limitop2", "display_name": "Limit Op 2", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user beyond seat limit", response, http.StatusForbidden)
	expectErrorCode(t, "create user beyond seat limit", response, "license_seat_limit_exceeded")
	if _, exists := backend.users["limitop2"]; exists {
		t.Fatal("user must not be created beyond the seat limit")
	}
	// GET /license reports usage and the limit enforcement state.
	response = performRequest(server, http.MethodGet, "/api/v1/license", "", adminToken)
	expectStatus(t, "license with usage", response, http.StatusOK)
	data = decodeData(t, response)
	seatLimit := data["enforcement"].(map[string]any)["limits"].(map[string]any)["seats"].(map[string]any)
	if seatLimit["limit"].(float64) != 2 || seatLimit["used"].(float64) != 2 ||
		seatLimit["enforced"] != true || seatLimit["exceeded"] != true {
		t.Fatalf("unexpected seat enforcement info: %v", seatLimit)
	}
	if exceeded, _ := data["limits_exceeded"].([]any); len(exceeded) != 1 || exceeded[0] != "seats" {
		t.Fatalf("expected limits_exceeded=[seats]: %v", data["limits_exceeded"])
	}

	// --- agents --------------------------------------------------------------
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 50, 1, 5))
	expectStatus(t, "activate agents=1 license", response, http.StatusOK)
	agentID, _ := createAgentWithOptions(t, server, adminToken, "limit-agent-1", "", nil)
	if agentID == "" {
		t.Fatal("first agent should be created")
	}
	response = performRequest(server, http.MethodPost, "/api/v1/agents",
		mustJSON(t, map[string]any{"name": "limit-agent-2"}), adminToken)
	expectStatus(t, "create agent beyond agent limit", response, http.StatusForbidden)
	expectErrorCode(t, "create agent beyond agent limit", response, "license_agent_limit_exceeded")

	// --- endpoints -----------------------------------------------------------
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 50, 5, 1))
	expectStatus(t, "activate endpoints=1 license", response, http.StatusOK)
	_, codeA := createAgentWithOptions(t, server, adminToken, "endpoint-agent-a", "", nil)
	_, codeB := createAgentWithOptions(t, server, adminToken, "endpoint-agent-b", "", nil)
	response = registerAgentAPI(server, codeA, nil)
	expectStatus(t, "register first endpoint", response, http.StatusOK)
	response = registerAgentAPI(server, codeB, nil)
	expectStatus(t, "register endpoint beyond limit", response, http.StatusForbidden)
	expectErrorCode(t, "register endpoint beyond limit", response, "license_endpoint_limit_exceeded")
	// The one-time registration code was not consumed by the denied attempt.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 50, 5, 2))
	expectStatus(t, "raise endpoint limit", response, http.StatusOK)
	response = registerAgentAPI(server, codeB, nil)
	expectStatus(t, "register endpoint after limit raised", response, http.StatusOK)

	// --- expired license restricts new tasks only ----------------------------
	response = activateLicense(t, server, adminToken, expiredLicenseWithLimits(t, 1, 1, 1))
	expectStatus(t, "activate expired restrictive license", response, http.StatusOK)
	data = decodeData(t, response)
	if data["status"] != "expired" || data["new_tasks_allowed"] != false {
		t.Fatalf("unexpected expired license payload: %v", data)
	}
	if limitsExceeded, _ := data["limits_exceeded"].([]any); len(limitsExceeded) != 0 {
		t.Fatalf("expired license must not enforce seat/agent/endpoint limits: %v", data["limits_exceeded"])
	}
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "blocked by expired license"}), adminToken)
	expectStatus(t, "task with expired license", response, http.StatusForbidden)
	expectErrorCode(t, "task with expired license", response, "license_expired")
	// Creating a user and an agent is still allowed while expired.
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "expireduser", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user with expired license", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/agents",
		mustJSON(t, map[string]any{"name": "expired-agent"}), adminToken)
	expectStatus(t, "create agent with expired license", response, http.StatusOK)
}

func TestSelfRegistrationRespectsSeatLimit(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AllowSelfRegistration = true
	})
	response := activateLicense(t, server, adminToken, licenseWithLimits(t, 1, 10, 10))
	expectStatus(t, "activate seats=1 license", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register beyond seat limit", response, http.StatusForbidden)
	expectErrorCode(t, "self-register beyond seat limit", response, "license_seat_limit_exceeded")
	if _, exists := backend.users["selfreg"]; exists {
		t.Fatal("self-registration must not create an account beyond the seat limit")
	}
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 2, 10, 10))
	expectStatus(t, "raise seat limit", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register within seat limit", response, http.StatusOK)
}

/* ------------------------------ backup restore ---------------------------- */

func TestBackupRestoreConfirmationAndRollbackSafety(t *testing.T) {
	backupDir := t.TempDir()
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.BackupDir = backupDir
	})
	_, operatorToken := addUserAndLogin(t, server, backend, "restoreop", RoleOperator)
	_, auditorToken := addUserAndLogin(t, server, backend, "restoreaud", RoleAuditor)

	// Create a backup, then mutate state so the restore has something to undo.
	response := performRequest(server, http.MethodPost, "/api/v1/backups",
		mustJSON(t, map[string]any{"label": "before change"}), adminToken)
	expectStatus(t, "create backup", response, http.StatusOK)
	backup := decodeData(t, response)["backup"].(map[string]any)
	backupID := backup["id"].(string)
	backupSHA := backup["sha256"].(string)
	if backup["filename"] == "" || backupSHA == "" {
		t.Fatalf("incomplete backup payload: %v", backup)
	}
	// Add a user after the backup.
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "afterbackup", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user after backup", response, http.StatusOK)
	if _, exists := backend.users["afterbackup"]; !exists {
		t.Fatal("user should exist before restore")
	}

	// --- authorization and confirmation --------------------------------------
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore", `{}`, adminToken)
	expectStatus(t, "restore without confirmation", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "restore without confirmation", response, "confirmation_required")
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": strings.Repeat("0", 64)}), adminToken)
	expectStatus(t, "restore with wrong checksum confirmation", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "restore with wrong checksum confirmation", response, "confirmation_mismatch")
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), operatorToken)
	expectStatus(t, "operator restore", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), auditorToken)
	expectStatus(t, "auditor restore", response, http.StatusForbidden)

	// --- admin + second confirmation ----------------------------------------
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA, "confirm_backup_id": backupID}), adminToken)
	expectStatus(t, "admin confirmed restore", response, http.StatusOK)
	data := decodeData(t, response)
	if data["restored"] != true || data["mode"] != "admin_confirmation" ||
		data["audit_chain_preserved"] != true || data["audit_chain_valid"] != true {
		t.Fatalf("unexpected restore payload: %v", data)
	}
	if data["preserved_session"] != true {
		t.Fatalf("the restoring admin session should be preserved: %v", data)
	}
	safety := data["safety_backup"].(map[string]any)
	if safety["id"] == "" || safety["id"] == backupID {
		t.Fatalf("expected an automatic pre-restore safety backup: %v", safety)
	}
	tables := data["tables"].(map[string]any)
	if tables["users"].(float64) != 3 {
		t.Fatalf("expected 3 restored users (admin + 2 pre-backup users), got %v", tables["users"])
	}
	if _, exists := backend.users["afterbackup"]; exists {
		t.Fatal("post-backup user should have been removed by the restore")
	}
	if _, exists := backend.users["restoreop"]; !exists {
		t.Fatal("pre-backup user should have been restored")
	}
	// The admin remains logged in after the restore.
	expectStatus(t, "admin session after restore", performRequest(server, http.MethodGet, "/api/v1/auth/me", "", adminToken), http.StatusOK)
	// Audit chain stays valid and records the restore.
	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify after restore", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain invalid after restore: %s", verify.Body.String())
	}
	if !auditContainsEvent(backend, "backup_restored") {
		t.Fatal("missing backup_restored audit event")
	}
	// The restore cleared other sessions; log the operator back in for the
	// approval-based restore below.
	operatorToken, reLogin := loginAs(t, server, "restoreop", "test-password")
	expectStatus(t, "operator login after restore", reLogin, http.StatusOK)
	// Safety backup is listed and verifies on disk.
	response = performRequest(server, http.MethodGet, "/api/v1/backups", "", adminToken)
	expectStatus(t, "list backups after restore", response, http.StatusOK)
	if items := decodeData(t, response)["backups"].([]any); len(items) != 2 {
		t.Fatalf("expected original + safety backup, got %d", len(items))
	}
	response = performRequest(server, http.MethodGet, "/api/v1/backups/"+safety["id"].(string)+"/verify", "", adminToken)
	expectStatus(t, "verify safety backup", response, http.StatusOK)
	if verifyData := decodeData(t, response); verifyData["sha256_match"] != true || verifyData["exists"] != true {
		t.Fatalf("safety backup did not verify: %v", verifyData)
	}

	// --- approval-based restore ----------------------------------------------
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "afterbackup2", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user before approval restore", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "backup_restore", "target_id": backupID, "payload": map[string]any{"backup_id": backupID}, "reason": "restore drill"}), adminToken)
	expectStatus(t, "request restore approval", response, http.StatusOK)
	approvalID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	// Cannot self-approve.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), adminToken)
	expectStatus(t, "self approve restore", response, http.StatusForbidden)
	expectErrorCode(t, "self approve restore", response, "self_approval_forbidden")
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), operatorToken)
	expectStatus(t, "operator approves restore", response, http.StatusOK)
	// An approval bound to a different backup is rejected.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "backup_restore", "target_id": "bkp_other", "payload": map[string]any{"backup_id": "bkp_other"}, "reason": "other"}), adminToken)
	expectStatus(t, "request other restore approval", response, http.StatusOK)
	otherApprovalID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+otherApprovalID+"/decide",
		mustJSON(t, map[string]any{"decision": "approved"}), operatorToken)
	expectStatus(t, "approve other restore", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"approval_id": otherApprovalID}), adminToken)
	expectStatus(t, "restore with mismatched approval", response, http.StatusConflict)
	expectErrorCode(t, "restore with mismatched approval", response, "approval_plan_mismatch")
	// Matching approval succeeds and is consumed.
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"approval_id": approvalID}), adminToken)
	expectStatus(t, "approval restore", response, http.StatusOK)
	if decodeData(t, response)["mode"] != "approval" {
		t.Fatalf("expected approval mode: %s", response.Body.String())
	}
	if _, exists := backend.users["afterbackup2"]; exists {
		t.Fatal("approval restore did not remove the post-backup user")
	}
	response = performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"approval_id": approvalID}), adminToken)
	expectStatus(t, "reuse restore approval", response, http.StatusConflict)
	expectErrorCode(t, "reuse restore approval", response, "approval_already_used")
}

func TestBackupRestoreRejectsCorruptIncompatibleAndMissingFiles(t *testing.T) {
	backupDir := t.TempDir()
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.BackupDir = backupDir
	})
	// Add a non-admin user so the rewritten backup below still has users but
	// no administrator.
	_, _ = addUserAndLogin(t, server, backend, "backupop", RoleOperator)
	createBackupAPI := func(label string) (string, string) {
		response := performRequest(server, http.MethodPost, "/api/v1/backups",
			mustJSON(t, map[string]any{"label": label}), adminToken)
		expectStatus(t, "create backup "+label, response, http.StatusOK)
		backup := decodeData(t, response)["backup"].(map[string]any)
		return backup["id"].(string), backup["filename"].(string)
	}
	restore := func(backupID, sha string) *httptest.ResponseRecorder {
		response := performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
			mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": sha}), adminToken)
		return response
	}

	// 1) Tampered file: checksum no longer matches the recorded sha256.
	backupID, filename := createBackupAPI("tamper")
	path := filepath.Join(backupDir, filename)
	content, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read backup file: %v", err)
	}
	if err := os.WriteFile(path, append(content, ' '), 0o600); err != nil {
		t.Fatalf("tamper backup file: %v", err)
	}
	record, _ := backend.FindBackup(nil, backupID)
	result := restore(backupID, record.SHA256)
	expectStatus(t, "restore tampered file", result, http.StatusUnprocessableEntity)
	expectErrorCode(t, "restore tampered file", result, "backup_checksum_mismatch")
	if err := os.WriteFile(path, content, 0o600); err != nil {
		t.Fatalf("restore backup file: %v", err)
	}

	// 2) Structurally invalid backup (no administrator account). Rewrite the
	// file and update the recorded checksum/size so the checksum check passes
	// and the structure check is what rejects it.
	noAdminID, noAdminFile := createBackupAPI("no-admin")
	noAdminPath := filepath.Join(backupDir, noAdminFile)
	noAdminContent, err := os.ReadFile(noAdminPath)
	if err != nil {
		t.Fatalf("read no-admin backup: %v", err)
	}
	var document map[string]any
	if err := json.Unmarshal(noAdminContent, &document); err != nil {
		t.Fatalf("decode backup: %v", err)
	}
	tables := document["tables"].(map[string]any)
	users := tables["users"].([]any)
	filtered := make([]any, 0, len(users))
	for _, item := range users {
		user := item.(map[string]any)
		if user["role"] == RoleAdmin {
			continue
		}
		filtered = append(filtered, user)
	}
	tables["users"] = filtered
	document["table_counts"].(map[string]any)["users"] = float64(len(filtered))
	rewritten, _ := json.Marshal(document)
	if err := os.WriteFile(noAdminPath, rewritten, 0o600); err != nil {
		t.Fatalf("write no-admin backup: %v", err)
	}
	noAdminRecord, _ := backend.FindBackup(nil, noAdminID)
	noAdminRecord.SHA256 = sha256Hex(rewritten)
	noAdminRecord.SizeBytes = int64(len(rewritten))
	backend.backups[noAdminID] = noAdminRecord
	result = restore(noAdminID, noAdminRecord.SHA256)
	expectStatus(t, "restore backup without admin", result, http.StatusUnprocessableEntity)
	expectErrorCode(t, "restore backup without admin", result, "backup_invalid")
	if !strings.Contains(result.Body.String(), "administrator") {
		t.Fatalf("expected administrator error detail: %s", result.Body.String())
	}

	// 3) Unknown table name in the backup document.
	unknownID, unknownFile := createBackupAPI("unknown-table")
	unknownPath := filepath.Join(backupDir, unknownFile)
	unknownContent, _ := os.ReadFile(unknownPath)
	var unknownDocument map[string]any
	_ = json.Unmarshal(unknownContent, &unknownDocument)
	unknownDocument["tables"].(map[string]any)["evil_table"] = []any{}
	unknownDocument["table_counts"].(map[string]any)["evil_table"] = float64(0)
	unknownRewritten, _ := json.Marshal(unknownDocument)
	_ = os.WriteFile(unknownPath, unknownRewritten, 0o600)
	unknownRecord, _ := backend.FindBackup(nil, unknownID)
	unknownRecord.SHA256 = sha256Hex(unknownRewritten)
	unknownRecord.SizeBytes = int64(len(unknownRewritten))
	backend.backups[unknownID] = unknownRecord
	result = restore(unknownID, unknownRecord.SHA256)
	expectStatus(t, "restore backup with unknown table", result, http.StatusUnprocessableEntity)
	expectErrorCode(t, "restore backup with unknown table", result, "backup_invalid")

	// 4) Missing file.
	missingID, missingFile := createBackupAPI("missing")
	if err := os.Remove(filepath.Join(backupDir, missingFile)); err != nil {
		t.Fatalf("remove backup file: %v", err)
	}
	missingRecord, _ := backend.FindBackup(nil, missingID)
	result = restore(missingID, missingRecord.SHA256)
	expectStatus(t, "restore missing file", result, http.StatusConflict)
	expectErrorCode(t, "restore missing file", result, "backup_unavailable")

	// 5) Nonexistent backup id.
	result = restore("bkp_does_not_exist", strings.Repeat("a", 64))
	expectStatus(t, "restore unknown backup", result, http.StatusNotFound)
	expectErrorCode(t, "restore unknown backup", result, "not_found")

	// The failed restores must not have changed the user table.
	if _, exists := backend.users["admin"]; !exists {
		t.Fatal("failed restores corrupted the admin account")
	}
}

func sha256Hex(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}

/* ------------------------ organization rename / delete --------------------- */

func TestOrganizationRenameAndSafeDelete(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operator, operatorToken := addUserAndLogin(t, server, backend, "orgop", RoleOperator)
	_, auditorToken := addUserAndLogin(t, server, backend, "orgaud", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Acme A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Beta B", "company")
	orgC := createOrganizationAPI(t, server, adminToken, "Child C", "department")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	orgBSlug := orgB["slug"].(string)
	orgCID := orgC["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operator.ID, store.OrgRoleMember)
	// Move org C under org A (parent update via rename endpoint).
	response := performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgCID,
		mustJSON(t, map[string]any{"parent_id": orgAID}), adminToken)
	expectStatus(t, "reparent org C", response, http.StatusOK)
	if org := decodeData(t, response)["organization"].(map[string]any); org["parent_id"] != orgAID {
		t.Fatalf("parent not updated: %v", org)
	}

	// --- rename --------------------------------------------------------------
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"name": "Renamed by operator"}), operatorToken)
	expectStatus(t, "operator renames org", response, http.StatusForbidden)
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"name": "Acme Renamed", "description": "renamed", "slug": "acme-renamed"}), adminToken)
	expectStatus(t, "admin renames org", response, http.StatusOK)
	renamed := decodeData(t, response)["organization"].(map[string]any)
	if renamed["name"] != "Acme Renamed" || renamed["slug"] != "acme-renamed" || renamed["description"] != "renamed" {
		t.Fatalf("rename did not apply: %v", renamed)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID, "", adminToken)
	expectStatus(t, "read renamed org", response, http.StatusOK)
	if decodeData(t, response)["organization"].(map[string]any)["name"] != "Acme Renamed" {
		t.Fatal("rename not persisted")
	}
	// Duplicate name/slug conflicts.
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"name": "Beta B"}), adminToken)
	expectStatus(t, "rename to duplicate name", response, http.StatusConflict)
	expectErrorCode(t, "rename to duplicate name", response, "organization_exists")
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"slug": orgBSlug}), adminToken)
	expectStatus(t, "rename to duplicate slug", response, http.StatusConflict)
	expectErrorCode(t, "rename to duplicate slug", response, "organization_exists")
	// Parent cycles and unknown parents are rejected.
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"parent_id": orgAID}), adminToken)
	expectStatus(t, "self parent", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "self parent", response, "invalid_parent")
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"parent_id": orgCID}), adminToken)
	expectStatus(t, "descendant parent", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "descendant parent", response, "invalid_parent")
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{"parent_id": "org_missing"}), adminToken)
	expectStatus(t, "missing parent", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "missing parent", response, "invalid_parent")
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgAID,
		mustJSON(t, map[string]any{}), adminToken)
	expectStatus(t, "empty update", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "empty update", response, "invalid_organization")

	// --- delete safety policy -------------------------------------------------
	// Add a rule, a task and a pending approval to org A.
	response = performRequest(server, http.MethodPost, "/api/v1/rules",
		mustJSON(t, map[string]any{"name": "Org A Rule", "organization_id": orgAID, "definition": map[string]any{"pattern": "x"}}), operatorToken)
	expectStatus(t, "create org A rule", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/tasks",
		mustJSON(t, map[string]any{"title": "Org A task", "organization_id": orgAID}), operatorToken)
	expectStatus(t, "create org A task", response, http.StatusOK)
	taskID := decodeData(t, response)["task"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "high_risk_task", "organization_id": orgAID, "reason": "org A approval"}), adminToken)
	expectStatus(t, "create org A approval", response, http.StatusOK)
	approvalID := decodeData(t, response)["approval"].(map[string]any)["id"].(string)

	// Operators/auditors cannot delete.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID, "", operatorToken)
	expectStatus(t, "operator deletes org", response, http.StatusForbidden)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID, "", auditorToken)
	expectStatus(t, "auditor deletes org", response, http.StatusForbidden)

	// Without force: blocked with resource references.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID, "", adminToken)
	expectStatus(t, "delete org in use", response, http.StatusConflict)
	expectErrorCode(t, "delete org in use", response, "organization_in_use")
	references, _ := decodeResponse(t, response)["references"].(map[string]any)
	if references["members"].(float64) != 1 || references["rules"].(float64) != 1 ||
		references["tasks"].(float64) != 1 || references["approvals"].(float64) != 1 ||
		references["children"].(float64) != 1 {
		t.Fatalf("unexpected delete references: %v", references)
	}
	// Child organizations always block deletion.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"?force=true&confirm=Acme%20Renamed", "", adminToken)
	expectStatus(t, "force delete org with children", response, http.StatusConflict)
	expectErrorCode(t, "force delete org with children", response, "organization_has_children")
	// A childless org in use still requires explicit name confirmation.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgBID, "", adminToken)
	expectStatus(t, "delete empty org B", response, http.StatusOK)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgCID+"?force=true", "", adminToken)
	expectStatus(t, "force delete without confirmation", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "force delete without confirmation", response, "confirmation_required")
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgCID+"?force=true&confirm=Wrong%20Name", "", adminToken)
	expectStatus(t, "force delete with wrong confirmation", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "force delete with wrong confirmation", response, "confirmation_required")

	// Reparent C to root so A no longer has children.
	response = performRequest(server, http.MethodPut, "/api/v1/organizations/"+orgCID,
		mustJSON(t, map[string]any{"parent_id": ""}), adminToken)
	expectStatus(t, "reparent C to root", response, http.StatusOK)

	// Active tasks block even a forced delete.
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"?force=true&confirm=Acme%20Renamed", "", adminToken)
	expectStatus(t, "force delete with active task", response, http.StatusConflict)
	expectErrorCode(t, "force delete with active task", response, "organization_has_active_tasks")
	// Cancel the task; pending approvals now block.
	response = performRequest(server, http.MethodPost, "/api/v1/tasks/"+taskID+"/cancel", "{}", operatorToken)
	expectStatus(t, "cancel org A task", response, http.StatusOK)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"?force=true&confirm=Acme%20Renamed", "", adminToken)
	expectStatus(t, "force delete with pending approval", response, http.StatusConflict)
	expectErrorCode(t, "force delete with pending approval", response, "organization_has_pending_approvals")
	// Reject the approval; forced delete now succeeds.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals/"+approvalID+"/decide",
		mustJSON(t, map[string]any{"decision": "rejected", "comment": "not needed"}), operatorToken)
	expectStatus(t, "reject org A approval", response, http.StatusOK)
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgAID+"?force=true&confirm=Acme%20Renamed", "", adminToken)
	expectStatus(t, "force delete org A", response, http.StatusOK)
	deleted := decodeData(t, response)
	if deleted["deleted"] != true || deleted["force"] != true {
		t.Fatalf("unexpected delete payload: %v", deleted)
	}
	removed := deleted["removed"].(map[string]any)
	if removed["members_deleted"].(float64) != 1 || removed["rules_deleted"].(float64) != 1 {
		t.Fatalf("unexpected removed counts: %v", removed)
	}
	if _, exists := backend.orgs[orgAID]; exists {
		t.Fatal("organization still exists after delete")
	}
	if _, exists := backend.orgMembers[orgAID]; exists {
		t.Fatal("organization members were not removed")
	}
	// Historical tasks and audit events are retained.
	response = performRequest(server, http.MethodGet, "/api/v1/tasks/"+taskID, "", adminToken)
	expectStatus(t, "historical task retained after org delete", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/organizations/"+orgAID, "", adminToken)
	expectStatus(t, "deleted org lookup", response, http.StatusNotFound)
	if !auditContainsEvent(backend, "organization_updated") || !auditContainsEvent(backend, "organization_deleted") {
		t.Fatal("missing organization audit events")
	}
	// Deleting a clean organization without force works.
	orgD := createOrganizationAPI(t, server, adminToken, "Empty D", "project")
	response = performRequest(server, http.MethodDelete, "/api/v1/organizations/"+orgD["id"].(string), "", adminToken)
	expectStatus(t, "delete empty org", response, http.StatusOK)
}

/* ------------------------------ approvals GET ------------------------------ */

func TestApprovalGetAndAuditExportByOrganization(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	operator, operatorToken := addUserAndLogin(t, server, backend, "approp", RoleOperator)
	_, otherOperatorToken := addUserAndLogin(t, server, backend, "approp2", RoleOperator)
	auditor, auditorToken := addUserAndLogin(t, server, backend, "appraud", RoleAuditor)
	orgA := createOrganizationAPI(t, server, adminToken, "Approval Org A", "company")
	orgB := createOrganizationAPI(t, server, adminToken, "Approval Org B", "company")
	orgAID := orgA["id"].(string)
	orgBID := orgB["id"].(string)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, operator.ID, store.OrgRoleMember)
	addOrganizationMemberAPI(t, server, adminToken, orgAID, auditor.ID, store.OrgRoleViewer)

	// Org A approval requested by admin.
	response := performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "high_risk_task", "organization_id": orgAID, "reason": "org A"}), adminToken)
	expectStatus(t, "create org A approval", response, http.StatusOK)
	approvalA := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	// Org B approval.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "high_risk_task", "organization_id": orgBID, "reason": "org B"}), adminToken)
	expectStatus(t, "create org B approval", response, http.StatusOK)
	approvalB := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	// Global approval.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "high_risk_task", "reason": "global"}), adminToken)
	expectStatus(t, "create global approval", response, http.StatusOK)
	approvalGlobal := decodeData(t, response)["approval"].(map[string]any)["id"].(string)

	// Single GET visibility.
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalA, "", adminToken)
	expectStatus(t, "admin gets org A approval", response, http.StatusOK)
	if approval := decodeData(t, response)["approval"].(map[string]any); approval["id"] != approvalA || approval["organization_id"] != orgAID {
		t.Fatalf("unexpected approval payload: %v", approval)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalA, "", operatorToken)
	expectStatus(t, "org A operator gets org A approval", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalA, "", otherOperatorToken)
	expectStatus(t, "non-member operator gets org A approval", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalB, "", otherOperatorToken)
	expectStatus(t, "non-member operator gets org B approval", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalA, "", auditorToken)
	expectStatus(t, "org A auditor gets org A approval", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalB, "", auditorToken)
	expectStatus(t, "org A auditor gets org B approval", response, http.StatusNotFound)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalGlobal, "", otherOperatorToken)
	expectStatus(t, "operator gets global approval", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/approval_missing", "", adminToken)
	expectStatus(t, "missing approval", response, http.StatusNotFound)
	expectErrorCode(t, "missing approval", response, "approval_not_found")
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+approvalA, "", "")
	expectStatus(t, "unauthenticated approval get", response, http.StatusUnauthorized)

	// An operator's own approval in an organization they belong to is visible
	// to the requester and to admins, but not to unrelated operators.
	response = performRequest(server, http.MethodPost, "/api/v1/approvals",
		mustJSON(t, map[string]any{"action": "other", "organization_id": orgAID, "reason": "own"}), operatorToken)
	expectStatus(t, "operator creates own approval", response, http.StatusOK)
	ownApproval := decodeData(t, response)["approval"].(map[string]any)["id"].(string)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+ownApproval, "", operatorToken)
	expectStatus(t, "operator gets own approval", response, http.StatusOK)
	response = performRequest(server, http.MethodGet, "/api/v1/approvals/"+ownApproval, "", otherOperatorToken)
	expectStatus(t, "unrelated operator gets own approval", response, http.StatusNotFound)

	// Audit export by organization: auditor sees org A + global events only.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json&organization_id="+orgAID, "", auditorToken)
	expectStatus(t, "auditor audit export org A", response, http.StatusOK)
	data := decodeData(t, response)
	rows := data["rows"].([]any)
	if len(rows) == 0 {
		t.Fatal("expected audit events for org A")
	}
	for _, item := range rows {
		row := item.(map[string]any)
		if row["organization_id"] != orgAID {
			t.Fatalf("org A export leaked an event from %v", row["organization_id"])
		}
	}
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json", "", auditorToken)
	expectStatus(t, "auditor audit export unfiltered", response, http.StatusOK)
	for _, item := range decodeData(t, response)["rows"].([]any) {
		row := item.(map[string]any)
		if row["organization_id"] == orgBID {
			t.Fatalf("auditor must not see org B audit events: %v", row)
		}
	}
	// Org B filter is invisible to the org A auditor.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=json&organization_id="+orgBID, "", auditorToken)
	expectStatus(t, "auditor audit export foreign org", response, http.StatusNotFound)
	// CSV export contains the organization column header.
	response = performRequest(server, http.MethodGet, "/api/v1/reports/export?kind=audit&format=csv&organization_id="+orgAID, "", auditorToken)
	expectStatus(t, "auditor audit csv export", response, http.StatusOK)
	if !strings.Contains(response.Body.String(), "organization_id") {
		t.Fatalf("audit CSV export missing organization_id column: %s", response.Body.String())
	}
	_ = operator
}

/* -------------------------------- WebAuthn -------------------------------- */

func TestWebAuthnDisabledByDefault(t *testing.T) {
	server, _, adminToken := enterpriseServer(t, nil)
	response := performRequest(server, http.MethodGet, "/api/v1/auth/webauthn", "", adminToken)
	expectStatus(t, "webauthn status", response, http.StatusOK)
	data := decodeData(t, response)
	if data["available"] != false || data["enabled"] != false || data["supported"] != false {
		t.Fatalf("WebAuthn must be reported as disabled by default: %v", data)
	}
	if credentials, ok := data["credentials"].([]any); !ok || len(credentials) != 0 {
		t.Fatalf("expected empty credential list: %v", data["credentials"])
	}
	if note, _ := data["note"].(string); note == "" || !strings.Contains(strings.ToLower(note), "disabled") {
		t.Fatalf("webauthn note should state that the feature is disabled: %q", note)
	}
	// Every ceremony endpoint returns an explicit webauthn_disabled error.
	for _, path := range []string{
		"/api/v1/auth/webauthn/register",
		"/api/v1/auth/webauthn/register/options",
		"/api/v1/auth/webauthn/register/verify",
		"/api/v1/auth/webauthn/login/options",
		"/api/v1/auth/webauthn/login/verify",
	} {
		response = performRequest(server, http.MethodPost, path, "{}", adminToken)
		expectStatus(t, "webauthn disabled "+path, response, http.StatusForbidden)
		expectErrorCode(t, "webauthn disabled "+path, response, "webauthn_disabled")
	}
	// Login options are anonymous; when disabled they still fail explicitly.
	response = performRequest(server, http.MethodPost, "/api/v1/auth/webauthn/login/options", "{}", "")
	expectStatus(t, "anonymous disabled login options", response, http.StatusForbidden)
	expectErrorCode(t, "anonymous disabled login options", response, "webauthn_disabled")
	// The status endpoint still requires authentication.
	response = performRequest(server, http.MethodGet, "/api/v1/auth/webauthn", "", "")
	expectStatus(t, "anonymous webauthn status", response, http.StatusUnauthorized)
	// SSO status advertises WebAuthn availability.
	response = performRequest(server, http.MethodGet, "/api/v1/auth/sso/status", "", "")
	expectStatus(t, "sso status", response, http.StatusOK)
	if decodeData(t, response)["webauthn_available"] != false {
		t.Fatalf("sso status must report webauthn_available=false when disabled")
	}
}
