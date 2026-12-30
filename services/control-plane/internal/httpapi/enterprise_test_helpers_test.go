package httpapi

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/license"
	"renamehub.local/control-plane/internal/store"
)

const testLicenseSecret = "round1-test-license-secret"

// enterpriseServer builds a test server with a temp backup directory and a
// configured HMAC license verification secret.
func enterpriseServer(t *testing.T, configure func(*Config, *fakeStore)) (*Server, *fakeStore, string) {
	t.Helper()
	server, backend := newTestServerWith(t, func(cfg *Config, backend *fakeStore) {
		cfg.BackupDir = t.TempDir()
		cfg.LicenseHMACSecret = testLicenseSecret
		if configure != nil {
			configure(cfg, backend)
		}
	})
	adminToken, response := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "admin login", response, http.StatusOK)
	if adminToken == "" {
		t.Fatal("admin login did not return a token")
	}
	return server, backend, adminToken
}

func addUserAndLogin(t *testing.T, server *Server, backend *fakeStore, name, role string) (store.User, string) {
	t.Helper()
	user := addTestUserWithHash(backend, name, role, backend.users["admin"].PasswordHash)
	token, response := loginAs(t, server, name, "test-password")
	expectStatus(t, name+" login", response, http.StatusOK)
	if token == "" {
		t.Fatalf("%s login did not return a token", name)
	}
	return user, token
}

func mustJSON(t *testing.T, value any) string {
	t.Helper()
	encoded, err := json.Marshal(value)
	if err != nil {
		t.Fatalf("marshal request: %v", err)
	}
	return string(encoded)
}

func createOrganizationAPI(t *testing.T, server *Server, token, name, kind string) map[string]any {
	t.Helper()
	body := map[string]any{"name": name}
	if kind != "" {
		body["kind"] = kind
	}
	response := performRequest(server, http.MethodPost, "/api/v1/organizations", mustJSON(t, body), token)
	expectStatus(t, "create organization "+name, response, http.StatusOK)
	org, _ := decodeData(t, response)["organization"].(map[string]any)
	if org == nil || org["id"] == "" {
		t.Fatalf("organization payload missing: %s", response.Body.String())
	}
	return org
}

func addOrganizationMemberAPI(t *testing.T, server *Server, token, orgID, userID, orgRole string) map[string]any {
	t.Helper()
	body := map[string]any{"user_id": userID}
	if orgRole != "" {
		body["org_role"] = orgRole
	}
	response := performRequest(server, http.MethodPost, "/api/v1/organizations/"+orgID+"/members",
		mustJSON(t, body), token)
	expectStatus(t, "add organization member", response, http.StatusOK)
	member, _ := decodeData(t, response)["member"].(map[string]any)
	return member
}

// createAgentWithOptions issues a registration code for an agent owned by
// ownerID (or the creating admin when ownerID is empty).
func createAgentWithOptions(t *testing.T, server *Server, adminToken, name, ownerID string, pathScopes []string) (agentID, code string) {
	t.Helper()
	body := map[string]any{"name": name}
	if ownerID != "" {
		body["owner_user_id"] = ownerID
	}
	if pathScopes != nil {
		body["path_scopes"] = pathScopes
	}
	response := performRequest(server, http.MethodPost, "/api/v1/agents", mustJSON(t, body), adminToken)
	expectStatus(t, "create agent "+name, response, http.StatusOK)
	data := decodeData(t, response)
	agent, _ := data["agent"].(map[string]any)
	code, _ = data["registration_code"].(string)
	agentID, _ = agent["id"].(string)
	if agentID == "" || code == "" {
		t.Fatalf("agent creation payload incomplete: %s", response.Body.String())
	}
	return agentID, code
}

func registerAgentAPI(server *Server, code string, roots []string) *httptest.ResponseRecorder {
	body := map[string]any{"code": code}
	if roots != nil {
		body["roots"] = roots
	}
	encoded, _ := json.Marshal(body)
	return performRequest(server, http.MethodPost, "/api/v1/agents/register", string(encoded), "")
}

func createAndRegisterAgent(t *testing.T, server *Server, adminToken, name, ownerID string, pathScopes, roots []string) (agentID, agentToken string) {
	t.Helper()
	agentID, code := createAgentWithOptions(t, server, adminToken, name, ownerID, pathScopes)
	response := registerAgentAPI(server, code, roots)
	expectStatus(t, "register agent "+name, response, http.StatusOK)
	data := decodeData(t, response)
	agentToken, _ = data["token"].(string)
	if agentToken == "" {
		t.Fatalf("agent registration did not return a token: %s", response.Body.String())
	}
	return agentID, agentToken
}

func signedLicenseJSON(t *testing.T, doc license.Document) string {
	t.Helper()
	if err := license.SignHMAC(&doc, testLicenseSecret); err != nil {
		t.Fatalf("sign license: %v", err)
	}
	encoded, err := json.Marshal(doc)
	if err != nil {
		t.Fatalf("encode license: %v", err)
	}
	return string(encoded)
}

func testLicenseDocument(features ...string) license.Document {
	if len(features) == 0 {
		features = []string{"core", "audit", "approvals", "rules", "templates", "tasks", "reports", "backups", "sso", "mfa"}
	}
	return license.Document{
		Version:   license.DocumentVersion,
		LicenseID: "lic-test-001",
		Tenant:    "Test Tenant",
		IssuedAt:  "2026-01-01T00:00:00Z",
		ExpiresAt: "2030-01-01T00:00:00Z",
		Features:  features,
		Limits:    license.Limits{Seats: 50, Agents: 10, Endpoints: 5},
		Alg:       license.AlgorithmHMAC,
	}
}

func activateLicense(t *testing.T, server *Server, adminToken, document string) *httptest.ResponseRecorder {
	t.Helper()
	return performRequest(server, http.MethodPost, "/api/v1/license/activate",
		mustJSON(t, map[string]any{"license": document}), adminToken)
}

func currentTOTP(t *testing.T, secret string) string {
	t.Helper()
	code, err := auth.TOTPCode(secret, time.Now().UTC())
	if err != nil {
		t.Fatalf("generate TOTP: %v", err)
	}
	return code
}
