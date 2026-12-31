package httpapi

import (
	"errors"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"
)

/* ------------------- backup restore maintenance window ------------------- */

func TestBackupRestoreMaintenanceWindow(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	backend.restoreEntered = make(chan struct{}, 1)
	backend.restoreRelease = make(chan struct{})

	// Create a backup, then add an account so the restore has something to undo.
	response := performRequest(server, http.MethodPost, "/api/v1/backups",
		mustJSON(t, map[string]any{"label": "maintenance window"}), adminToken)
	expectStatus(t, "create backup", response, http.StatusOK)
	backup := decodeData(t, response)["backup"].(map[string]any)
	backupID := backup["id"].(string)
	backupSHA := backup["sha256"].(string)
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "afterbackup", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user after backup", response, http.StatusOK)
	eventsBefore := len(backend.events)

	// Start the restore; it blocks inside the store transaction so the
	// maintenance window can be observed.
	done := make(chan *httptest.ResponseRecorder, 1)
	go func() {
		done <- performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
			mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), adminToken)
	}()
	select {
	case <-backend.restoreEntered:
	case <-time.After(10 * time.Second):
		t.Fatal("restore never reached the store")
	}

	// Health exposes the maintenance window.
	health := performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	expectStatus(t, "health during maintenance", health, http.StatusOK)
	maintenance := decodeData(t, health)["maintenance"].(map[string]any)
	if maintenance["active"] != true {
		t.Fatalf("health must report maintenance active during restore: %v", maintenance)
	}
	if reason, _ := maintenance["reason"].(string); !strings.Contains(reason, "backup_restore") {
		t.Fatalf("unexpected maintenance reason: %v", maintenance["reason"])
	}

	// Mutating requests are rejected with 503 maintenance_mode + Retry-After.
	for _, attempt := range []struct {
		label string
		path  string
		body  string
		token string
	}{
		{"create user", "/api/v1/users", mustJSON(t, map[string]any{"name": "blocked", "role": "operator", "password": "test-password"}), adminToken},
		{"create task", "/api/v1/tasks", mustJSON(t, map[string]any{"title": "blocked task"}), adminToken},
		{"login", "/api/v1/auth/login", mustJSON(t, map[string]any{"name": "admin", "pass": "test-password"}), ""},
		{"create backup", "/api/v1/backups", "{}", adminToken},
	} {
		blocked := performRequest(server, http.MethodPost, attempt.path, attempt.body, attempt.token)
		expectStatus(t, attempt.label+" during maintenance", blocked, http.StatusServiceUnavailable)
		expectErrorCode(t, attempt.label+" during maintenance", blocked, "maintenance_mode")
		if retryAfter := blocked.Header().Get("Retry-After"); retryAfter != "5" {
			t.Fatalf("%s: expected Retry-After: 5, got %q", attempt.label, retryAfter)
		}
		if info, ok := decodeResponse(t, blocked)["maintenance"].(map[string]any); !ok || info["active"] != true {
			t.Fatalf("%s: maintenance_mode response missing maintenance details: %s", attempt.label, blocked.Body.String())
		}
	}
	if _, exists := backend.users["blocked"]; exists {
		t.Fatal("a user must not be created while the maintenance window is open")
	}

	// Read-only endpoints stay available for monitoring.
	verify := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify during maintenance", verify, http.StatusOK)
	listUsers := performRequest(server, http.MethodGet, "/api/v1/users", "", adminToken)
	expectStatus(t, "list users during maintenance", listUsers, http.StatusOK)

	// A second restore cannot start while the first is in progress.
	second := performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), adminToken)
	expectStatus(t, "concurrent restore", second, http.StatusConflict)
	expectErrorCode(t, "concurrent restore", second, "restore_in_progress")

	// Release the restore and inspect the result.
	close(backend.restoreRelease)
	var restoreResponse *httptest.ResponseRecorder
	select {
	case restoreResponse = <-done:
	case <-time.After(10 * time.Second):
		t.Fatal("restore did not finish")
	}
	expectStatus(t, "restore", restoreResponse, http.StatusOK)
	data := decodeData(t, restoreResponse)
	if data["restored"] != true || data["audit_chain_preserved"] != true || data["audit_chain_valid"] != true {
		t.Fatalf("unexpected restore payload: %s", restoreResponse.Body.String())
	}
	maintenanceInfo, ok := data["maintenance"].(map[string]any)
	if !ok {
		t.Fatalf("restore response missing maintenance window info: %s", restoreResponse.Body.String())
	}
	if maintenanceInfo["window"] != "backup_restore" || maintenanceInfo["writes_blocked"] != true ||
		maintenanceInfo["active"] != false || maintenanceInfo["started_at"] == "" || maintenanceInfo["ended_at"] == "" {
		t.Fatalf("unexpected maintenance window payload: %v", maintenanceInfo)
	}
	if _, exists := backend.users["afterbackup"]; exists {
		t.Fatal("restore should have rolled the account back")
	}

	// The window is closed and mutations work again.
	health = performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	expectStatus(t, "health after restore", health, http.StatusOK)
	if decodeData(t, health)["maintenance"].(map[string]any)["active"] != false {
		t.Fatalf("maintenance must be inactive after restore: %s", health.Body.String())
	}
	after := performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "afterrestore", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user after restore", after, http.StatusOK)

	// Audit chain: the restore never rewrites login_events; pre-restore events
	// are still present and the maintenance window is audited.
	for _, event := range []string{"maintenance_window_started", "maintenance_window_ended", "backup_restored"} {
		if !hasAuditEvent(backend, event) {
			t.Fatalf("expected audit event %q", event)
		}
	}
	if len(backend.events) <= eventsBefore {
		t.Fatalf("audit events must only be appended (before=%d, after=%d)", eventsBefore, len(backend.events))
	}
	verify = performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify after restore", verify, http.StatusOK)
	if decodeData(t, verify)["valid"] != true {
		t.Fatalf("audit chain must stay valid after restore: %s", verify.Body.String())
	}
	audit := performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "audit list after restore", audit, http.StatusOK)
	events := decodeData(t, audit)["events"].([]any)
	foundPreRestoreLogin := false
	for _, item := range events {
		if item.(map[string]any)["event"] == "login_success" {
			foundPreRestoreLogin = true
			break
		}
	}
	if !foundPreRestoreLogin {
		t.Fatal("pre-restore audit events must survive the restore")
	}
}

func TestBackupRestoreFailureEndsMaintenanceWindow(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, nil)
	response := performRequest(server, http.MethodPost, "/api/v1/backups", "{}", adminToken)
	expectStatus(t, "create backup", response, http.StatusOK)
	backup := decodeData(t, response)["backup"].(map[string]any)
	backupID := backup["id"].(string)
	backupSHA := backup["sha256"].(string)

	// Simulate a cross-schema restore failure inside the store transaction.
	backend.restoreErr = errors.New("simulated cross-schema failure: column password_hash is null")
	failed := performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), adminToken)
	expectStatus(t, "failed restore", failed, http.StatusInternalServerError)
	expectErrorCode(t, "failed restore", failed, "restore_failed")
	if message, _ := decodeResponse(t, failed)["message"].(string); !strings.Contains(message, "rolled back") {
		t.Fatalf("failure message should state that the restore was rolled back: %q", message)
	}
	// The maintenance window must be closed on the error path as well.
	health := performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	expectStatus(t, "health after failed restore", health, http.StatusOK)
	if decodeData(t, health)["maintenance"].(map[string]any)["active"] != false {
		t.Fatalf("maintenance must be inactive after a failed restore: %s", health.Body.String())
	}
	// The existing accounts are untouched (nothing was committed).
	if _, exists := backend.users["admin"]; !exists {
		t.Fatal("admin account must survive a failed restore")
	}
	created := performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "afterfailure", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "create user after failed restore", created, http.StatusOK)
	for _, event := range []string{"backup_restore_failed", "maintenance_window_started", "maintenance_window_ended"} {
		if !hasAuditEvent(backend, event) {
			t.Fatalf("expected audit event %q after failed restore", event)
		}
	}

	// Once the failure cause is gone the restore succeeds.
	backend.restoreErr = nil
	ok := performRequest(server, http.MethodPost, "/api/v1/backups/"+backupID+"/restore",
		mustJSON(t, map[string]any{"confirm": true, "confirm_sha256": backupSHA}), adminToken)
	expectStatus(t, "restore after failure cleared", ok, http.StatusOK)
	if decodeData(t, ok)["restored"] != true {
		t.Fatalf("expected restored=true: %s", ok.Body.String())
	}
}

/* ---------------- license seat enforcement across all paths --------------- */

func TestLicenseSeatEnforcementConsistentAcrossProvisioning(t *testing.T) {
	server, backend, adminToken := enterpriseServer(t, func(cfg *Config, _ *fakeStore) {
		cfg.AllowSelfRegistration = true
	})

	// SSO/LDAP providers with auto-provisioning enabled.
	oidcIdP := newTestOIDCIdP(t)
	response := saveProviderAPI(t, server, adminToken, "oidc", oidcProviderConfig(oidcIdP.server.URL, true), true)
	expectStatus(t, "save oidc provider", response, http.StatusOK)
	samlIdP := newTestSAMLIdP(t)
	response = saveProviderAPI(t, server, adminToken, "saml", samlProviderConfig(samlIdP, true), true)
	expectStatus(t, "save saml provider", response, http.StatusOK)
	directory := newTestLDAPServer(t)
	response = saveProviderAPI(t, server, adminToken, "ldap", ldapProviderConfig(directory, true, "operator"), true)
	expectStatus(t, "save ldap provider", response, http.StatusOK)

	oidcLogin := func(username string) *httptest.ResponseRecorder {
		t.Helper()
		query := startOIDCLogin(t, server)
		oidcIdP.setIDToken(oidcIdP.signIDToken(t, query.Get("nonce"), map[string]any{
			"sub":                "subject-" + username,
			"preferred_username": username,
			"email":              username + "@example.com",
			"name":               strings.ToUpper(username[:1]) + username[1:],
		}))
		return performRequest(server, http.MethodGet,
			"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	}
	samlLogin := func(username string) *httptest.ResponseRecorder {
		t.Helper()
		requestID, relayState, _ := startSAMLLogin(t, server)
		samlResponse := buildTestSAMLResponse(t, samlIdP, testSAMLResponseOptions{
			ResponseID:    "_seat_resp_" + username,
			AssertionID:   "_seat_assert_" + username,
			IdPEntity:     testSAMLIdPEntity,
			SPEntity:      testSAMLSPEntity,
			ACSURL:        testSAMLACSURL,
			InResponseTo:  requestID,
			NameID:        username + "@example.com",
			Attributes:    map[string]string{"mail": username + "@example.com", "displayName": username, "uid": username},
			SignAssertion: true,
		})
		return postSAMLResponse(server, samlResponse, relayState)
	}
	ldapLogin := func(username, password string) *httptest.ResponseRecorder {
		t.Helper()
		return performRequest(server, http.MethodPost, "/api/v1/auth/ldap/login",
			mustJSON(t, map[string]any{"username": username, "password": password}), "")
	}
	expectSSOError := func(label string, recorder *httptest.ResponseRecorder, wantCode string) {
		t.Helper()
		location := redirectLocation(t, recorder, http.StatusFound)
		if got := location.Query().Get("sso_error"); got != wantCode {
			t.Fatalf("%s: expected sso_error=%s, got %q (%s)", label, wantCode, got, location.String())
		}
	}

	// seats=2: admin + one free seat. OIDC auto-provisioning takes it.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 2, 10, 10))
	expectStatus(t, "activate seats=2", response, http.StatusOK)
	// The successful callback redirects with a code, not an error.
	query := startOIDCLogin(t, server)
	oidcIdP.setIDToken(oidcIdP.signIDToken(t, query.Get("nonce"), map[string]any{
		"sub": "subject-alice", "preferred_username": "alice", "email": "alice@example.com",
	}))
	existing := performRequest(server, http.MethodGet,
		"/api/v1/auth/oidc/callback?state="+url.QueryEscape(query.Get("state"))+"&code=good-code", "", "")
	existingLocation := redirectLocation(t, existing, http.StatusFound)
	if existingLocation.Query().Get("sso_code") == "" {
		t.Fatalf("existing OIDC account must log in without consuming a seat: %s", existingLocation.String())
	}
	if _, ok := backend.users["alice"]; !ok {
		t.Fatal("alice should have been provisioned by OIDC")
	}

	// Seats are now full: every provisioning path must reject with the same
	// seat-limit outcome and must not create an account.
	expectSSOError("oidc bob beyond limit", oidcLogin("bob"), "sso_license_limit")
	expectSSOError("saml carol beyond limit", samlLogin("carol"), "sso_license_limit")
	ldapDenied := ldapLogin("bob", "bob-pass")
	expectStatus(t, "ldap bob beyond limit", ldapDenied, http.StatusForbidden)
	expectErrorCode(t, "ldap bob beyond limit", ldapDenied, "license_seat_limit_exceeded")
	selfDenied := performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register beyond limit", selfDenied, http.StatusForbidden)
	expectErrorCode(t, "self-register beyond limit", selfDenied, "license_seat_limit_exceeded")
	adminDenied := performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "newop", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "admin create user beyond limit", adminDenied, http.StatusForbidden)
	expectErrorCode(t, "admin create user beyond limit", adminDenied, "license_seat_limit_exceeded")
	for _, name := range []string{"bob", "carol", "selfreg", "newop"} {
		if _, exists := backend.users[name]; exists {
			t.Fatalf("account %q must not be created beyond the seat limit", name)
		}
	}

	// seats=3: LDAP bob can now be provisioned; the seat is then full again.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 3, 10, 10))
	expectStatus(t, "activate seats=3", response, http.StatusOK)
	ldapOK := ldapLogin("bob", "bob-pass")
	expectStatus(t, "ldap bob within limit", ldapOK, http.StatusOK)
	expectSSOError("oidc dave after seat used", oidcLogin("dave"), "sso_license_limit")
	if _, exists := backend.users["dave"]; exists {
		t.Fatal("dave must not be provisioned beyond the seat limit")
	}
	selfDenied = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register still beyond limit", selfDenied, http.StatusForbidden)

	// seats=4: SAML carol can be provisioned.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 4, 10, 10))
	expectStatus(t, "activate seats=4", response, http.StatusOK)
	expectSSOError("saml carol within limit", samlLogin("carol"), "")
	if _, ok := backend.users["carol"]; !ok {
		t.Fatal("carol should have been provisioned by SAML")
	}
	selfDenied = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register beyond limit after saml", selfDenied, http.StatusForbidden)

	// seats=5: self-registration succeeds, admin creation is still denied.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 5, 10, 10))
	expectStatus(t, "activate seats=5", response, http.StatusOK)
	selfOK := performRequest(server, http.MethodPost, "/api/v1/auth/register",
		mustJSON(t, map[string]any{"name": "selfreg", "password": "self-password"}), "")
	expectStatus(t, "self-register within limit", selfOK, http.StatusOK)
	adminDenied = performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "newop", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "admin create user beyond limit after self-register", adminDenied, http.StatusForbidden)

	// seats=6: the last path (admin POST /users) succeeds.
	response = activateLicense(t, server, adminToken, licenseWithLimits(t, 6, 10, 10))
	expectStatus(t, "activate seats=6", response, http.StatusOK)
	adminOK := performRequest(server, http.MethodPost, "/api/v1/users",
		mustJSON(t, map[string]any{"name": "newop", "role": "operator", "password": "test-password"}), adminToken)
	expectStatus(t, "admin create user within limit", adminOK, http.StatusOK)

	// Usage and audit trail are consistent: six accounts and one seat-limit
	// denial event per rejected path (the failed self-registrations included).
	response = performRequest(server, http.MethodGet, "/api/v1/license", "", adminToken)
	expectStatus(t, "license usage", response, http.StatusOK)
	data := decodeData(t, response)
	if data["usage"].(map[string]any)["seats"].(float64) != 6 {
		t.Fatalf("expected 6 seats in use: %v", data["usage"])
	}
	// At exactly 6/6 the seat limit is reported as reached (used >= limit),
	// which is the signal the console uses to disable "add account".
	if limitsExceeded, _ := data["limits_exceeded"].([]any); len(limitsExceeded) != 1 || limitsExceeded[0] != "seats" {
		t.Fatalf("expected limits_exceeded=[seats] at 6/6: %v", data["limits_exceeded"])
	}
	deniedEvents := 0
	for _, event := range backend.events {
		if event.Event == "license_limit_denied" {
			deniedEvents++
		}
	}
	if deniedEvents < 7 {
		t.Fatalf("expected license_limit_denied for every rejected provisioning path, got %d", deniedEvents)
	}
	if !hasAuditEvent(backend, "license_activated") {
		t.Fatal("license activation must be audited")
	}
}
