package httpapi

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

type fakeStore struct {
	users      map[string]store.User
	sessions   map[string]fakeSession
	events     []store.AuditEvent
	attempts   map[string]fakeAttempt
	agents     map[string]*fakeAgent
	agentOrder []string
	pingErr    error
	now        func() time.Time

	// Enterprise state used by the round-1 handler tests (see
	// enterprise_fake_test.go). Maps are lazily initialised.
	orgs            map[string]store.Organization
	orgOrder        []string
	orgMembers      map[string]map[string]store.OrganizationMember
	scopes          map[string][]string
	approvals       map[string]*store.Approval
	approvalOrder   []string
	license         *store.StoredLicense
	catalog         map[string]store.CatalogItem
	catalogOrder    []string
	catalogVersions map[string][]store.CatalogVersion
	tasks           map[string]*store.Task
	taskOrder       []string
	backups         map[string]store.BackupRecord
	backupOrder     []string
	retention       *store.RetentionSettings
	cleanupCounts   store.CleanupCounts
	cleanupBackups  []store.BackupRecord
	mfa             map[string]store.MFACredential
	mfaChallenges   map[string]store.MFAChallenge
	providers       map[string]store.AuthProvider
	ssoStates       map[string]store.SSOState
	ssoCodes        map[string]store.SSOExchangeCode
	recoveryCodes   map[string][]fakeRecoveryCode
	webauthn        map[string][]store.WebAuthnCredential
	webauthnChallenges map[string]store.WebAuthnChallenge
	webauthnSeq     int
	restoredTables  map[string]int
	// restoreEntered/restoreRelease let tests hold a restore open to observe
	// the maintenance window (nil in all other tests).
	restoreEntered chan struct{}
	restoreRelease chan struct{}
	restoreErr     error
}

type fakeSession struct {
	userID    string
	expiresAt time.Time
	createdAt time.Time
	lastSeen  time.Time
	ip        string
	userAgent string
	organizationID string
}

type fakeAttempt struct {
	failedCount int
	lockedUntil time.Time
}

type fakeAgent struct {
	agent     store.Agent
	regHash   string
	tokenHash string
}

func (s *fakeStore) currentTime() time.Time {
	if s.now != nil {
		return s.now().UTC()
	}
	return time.Now().UTC()
}

func (s *fakeStore) Ping(context.Context) error {
	return s.pingErr
}

func (s *fakeStore) FindUserByName(_ context.Context, name string) (store.User, error) {
	user, ok := s.users[name]
	if !ok {
		return store.User{}, store.ErrUserNotFound
	}
	return user, nil
}

func (s *fakeStore) CreateSession(_ context.Context, userID, tokenHash string, expiresAt time.Time, ip, userAgent string) error {
	now := s.currentTime()
	s.sessions[tokenHash] = fakeSession{userID: userID, expiresAt: expiresAt, createdAt: now, lastSeen: now, ip: ip, userAgent: userAgent}
	return nil
}

func (s *fakeStore) FindUserByID(_ context.Context, userID string) (store.User, error) {
	for _, user := range s.users {
		if user.ID == userID {
			return user, nil
		}
	}
	return store.User{}, store.ErrUserNotFound
}

func (s *fakeStore) CreateUser(_ context.Context, name, displayName, role, passwordHash string) (store.User, error) {
	if _, exists := s.users[name]; exists {
		return store.User{}, errors.New("user exists")
	}
	user := store.User{
		ID:           "user-" + name,
		Name:         name,
		DisplayName:  displayName,
		Role:         role,
		PasswordHash: passwordHash,
		CreatedAt:    s.currentTime(),
	}
	s.users[name] = user
	return user, nil
}

func (s *fakeStore) UpdateUserPassword(_ context.Context, userID, passwordHash string) error {
	for name, user := range s.users {
		if user.ID == userID {
			user.PasswordHash = passwordHash
			s.users[name] = user
			return nil
		}
	}
	return store.ErrUserNotFound
}

func (s *fakeStore) DeleteUserSessions(_ context.Context, userID string) error {
	for tokenHash, session := range s.sessions {
		if session.userID == userID {
			delete(s.sessions, tokenHash)
		}
	}
	return nil
}

func (s *fakeStore) FindSessionUser(_ context.Context, tokenHash string) (store.User, error) {
	session, ok := s.sessions[tokenHash]
	if !ok || !session.expiresAt.After(s.currentTime()) {
		return store.User{}, store.ErrSessionNotFound
	}
	for _, user := range s.users {
		if user.ID == session.userID {
			return user, nil
		}
	}
	return store.User{}, store.ErrSessionNotFound
}

func (s *fakeStore) DeleteSession(_ context.Context, tokenHash string) error {
	delete(s.sessions, tokenHash)
	return nil
}

func (s *fakeStore) TouchSession(_ context.Context, tokenHash string) error {
	if session, ok := s.sessions[tokenHash]; ok {
		session.lastSeen = s.currentTime()
		s.sessions[tokenHash] = session
	}
	return nil
}

func (s *fakeStore) ListUsers(context.Context) ([]store.User, error) {
	users := make([]store.User, 0, len(s.users))
	for _, user := range s.users {
		users = append(users, user)
	}
	return users, nil
}

func (s *fakeStore) ListSessions(context.Context) ([]store.SessionInfo, error) {
	now := s.currentTime()
	sessions := make([]store.SessionInfo, 0, len(s.sessions))
	for tokenHash, session := range s.sessions {
		if !session.expiresAt.After(now) {
			continue
		}
		info := store.SessionInfo{
			PublicID:   auth.SessionPublicID(tokenHash),
			TokenHash:  tokenHash,
			CreatedAt:  session.createdAt,
			ExpiresAt:  session.expiresAt,
			LastSeenAt: session.lastSeen,
			IP:         session.ip,
			UserAgent:  session.userAgent,
			OrganizationID: session.organizationID,
		}
		for _, user := range s.users {
			if user.ID == session.userID {
				info.UserName = user.Name
				info.DisplayName = user.DisplayName
				info.Role = user.Role
				break
			}
		}
		sessions = append(sessions, info)
	}
	return sessions, nil
}

func (s *fakeStore) RecordAuditEvent(_ context.Context, input store.AuditEventInput) (store.AuditEvent, error) {
	prev := store.GenesisAuditHash
	if len(s.events) > 0 {
		prev = s.events[len(s.events)-1].Hash
	}
	createdAt := s.currentTime().Truncate(time.Microsecond)
	hash := store.ComputeAuditHash(prev, createdAt, input.UserName, input.Event, input.Target, input.IP)
	event := store.AuditEvent{
		ID:        int64(len(s.events) + 1),
		UserName:       input.UserName,
		Event:          input.Event,
		Target:         input.Target,
		IP:             input.IP,
		OrganizationID: input.OrganizationID,
		PrevHash:       prev,
		Hash:           hash,
		CreatedAt:      createdAt,
	}
	s.events = append(s.events, event)
	return event, nil
}

func (s *fakeStore) ListAuditEvents(_ context.Context, limit int) ([]store.AuditEvent, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	events := make([]store.AuditEvent, 0, limit)
	for index := len(s.events) - 1; index >= 0 && len(events) < limit; index-- {
		events = append(events, s.events[index])
	}
	return events, nil
}

func (s *fakeStore) VerifyAuditChain(context.Context) (store.AuditVerifyResult, error) {
	return store.VerifyAuditEntries(s.events), nil
}

func (s *fakeStore) LoginLockStatus(_ context.Context, account string, now time.Time) (store.LoginLockStatus, error) {
	attempt, ok := s.attempts[account]
	if !ok {
		return store.LoginLockStatus{}, nil
	}
	status := store.LoginLockStatus{FailedCount: attempt.failedCount}
	now = now.UTC()
	if !attempt.lockedUntil.IsZero() && attempt.lockedUntil.After(now) {
		status.Locked = true
		status.LockedUntil = attempt.lockedUntil
		status.RetryAfter = attempt.lockedUntil.Sub(now)
	}
	return status, nil
}

func (s *fakeStore) RecordLoginFailure(_ context.Context, account string, now time.Time, maxFailures int, lockDuration time.Duration) (store.LoginFailureResult, error) {
	if maxFailures < 1 {
		maxFailures = 1
	}
	now = now.UTC()
	attempt := s.attempts[account]
	if !attempt.lockedUntil.IsZero() && attempt.lockedUntil.After(now) {
		return store.LoginFailureResult{
			FailedCount: attempt.failedCount,
			Locked:      true,
			LockedUntil: attempt.lockedUntil,
			RetryAfter:  attempt.lockedUntil.Sub(now),
		}, nil
	}
	if !attempt.lockedUntil.IsZero() {
		attempt.failedCount = 0
		attempt.lockedUntil = time.Time{}
	}
	attempt.failedCount++
	result := store.LoginFailureResult{FailedCount: attempt.failedCount}
	if attempt.failedCount >= maxFailures {
		attempt.lockedUntil = now.Add(lockDuration)
		result.Locked = true
		result.LockedUntil = attempt.lockedUntil
		result.RetryAfter = lockDuration
	}
	s.attempts[account] = attempt
	return result, nil
}

func (s *fakeStore) ClearLoginFailures(_ context.Context, account string) error {
	delete(s.attempts, account)
	return nil
}

func (s *fakeStore) CreateAgent(_ context.Context, name, description, createdBy, registrationCodeHash, registrationCodePrefix string, registrationExpiresAt time.Time) (store.Agent, error) {
	for _, existing := range s.agents {
		if existing.agent.Name == name {
			return store.Agent{}, store.ErrAgentNameExists
		}
	}
	agent := store.Agent{
		ID:                        fmt.Sprintf("agt_%04d", len(s.agentOrder)+1),
		Name:                      name,
		Description:               description,
		Status:                    store.AgentStatusPending,
		RegistrationCodePrefix:    registrationCodePrefix,
		RegistrationCodeExpiresAt: registrationExpiresAt.UTC(),
		CreatedBy:                 createdBy,
		CreatedAt:                 s.currentTime(),
	}
	s.agents[agent.ID] = &fakeAgent{agent: agent, regHash: registrationCodeHash}
	s.agentOrder = append(s.agentOrder, agent.ID)
	return agent, nil
}

func (s *fakeStore) FindAgentByName(_ context.Context, name string) (store.Agent, error) {
	for _, existing := range s.agents {
		if existing.agent.Name == name {
			return existing.agent, nil
		}
	}
	return store.Agent{}, store.ErrAgentNotFound
}

func (s *fakeStore) ListAgents(context.Context) ([]store.Agent, error) {
	agents := make([]store.Agent, 0, len(s.agentOrder))
	for _, id := range s.agentOrder {
		agents = append(agents, s.agents[id].agent)
	}
	return agents, nil
}

func (s *fakeStore) RegisterAgent(_ context.Context, registrationCodeHash, tokenHash, tokenPrefix string, now time.Time) (store.Agent, error) {
	now = now.UTC()
	for _, stored := range s.agents {
		if stored.regHash != registrationCodeHash {
			continue
		}
		agent := stored.agent
		if agent.Status != store.AgentStatusPending || agent.RegistrationCodeUsedAt != nil ||
			agent.RevokedAt != nil || !agent.RegistrationCodeExpiresAt.After(now) {
			return store.Agent{}, store.ErrRegistrationCodeInvalid
		}
		usedAt := now
		registeredAt := now
		agent.Status = store.AgentStatusActive
		agent.RegistrationCodeUsedAt = &usedAt
		agent.RegisteredAt = &registeredAt
		agent.TokenPrefix = tokenPrefix
		stored.agent = agent
		stored.tokenHash = tokenHash
		return agent, nil
	}
	return store.Agent{}, store.ErrRegistrationCodeInvalid
}

func (s *fakeStore) FindAgentByTokenHash(_ context.Context, tokenHash string) (store.Agent, error) {
	if tokenHash == "" {
		return store.Agent{}, store.ErrAgentNotFound
	}
	for _, stored := range s.agents {
		if stored.tokenHash != "" && stored.tokenHash == tokenHash {
			return stored.agent, nil
		}
	}
	return store.Agent{}, store.ErrAgentNotFound
}

func (s *fakeStore) TouchAgentLastSeen(_ context.Context, agentID string, now time.Time) error {
	stored, ok := s.agents[agentID]
	if !ok {
		return store.ErrAgentNotFound
	}
	seen := now.UTC()
	stored.agent.LastSeenAt = &seen
	return nil
}

func (s *fakeStore) RevokeAgent(_ context.Context, agentID, revokedBy string, now time.Time) (store.Agent, bool, error) {
	stored, ok := s.agents[agentID]
	if !ok {
		return store.Agent{}, false, store.ErrAgentNotFound
	}
	if stored.agent.Status == store.AgentStatusRevoked || stored.agent.RevokedAt != nil {
		return stored.agent, false, nil
	}
	revokedAt := now.UTC()
	stored.agent.Status = store.AgentStatusRevoked
	stored.agent.RevokedAt = &revokedAt
	stored.agent.RevokedBy = revokedBy
	return stored.agent, true, nil
}

func newTestServer(t *testing.T) (*Server, *fakeStore) {
	t.Helper()
	return newTestServerWith(t, nil)
}

func newTestServerWith(t *testing.T, configure func(*Config, *fakeStore)) (*Server, *fakeStore) {
	t.Helper()
	hash, err := auth.HashPassword("test-password")
	if err != nil {
		t.Fatalf("hash password: %v", err)
	}
	backend := &fakeStore{
		users: map[string]store.User{
			"admin": {
				ID:           "user-1",
				Name:         "admin",
				DisplayName:  "Test Admin",
				Role:         RoleAdmin,
				PasswordHash: hash,
				CreatedAt:    time.Now(),
			},
		},
		sessions: map[string]fakeSession{},
		attempts: map[string]fakeAttempt{},
		agents:   map[string]*fakeAgent{},
		now:      time.Now,
	}
	cfg := Config{
		WebRoot:    t.TempDir(),
		Version:    "test-version",
		BuildID:    "test-build",
		SessionTTL: time.Hour,
	}
	if configure != nil {
		configure(&cfg, backend)
	}
	server := New(backend, cfg)
	return server, backend
}

func addTestUserWithHash(backend *fakeStore, name, role, passwordHash string) store.User {
	user := store.User{
		ID:           "user-" + name,
		Name:         name,
		DisplayName:  name,
		Role:         role,
		PasswordHash: passwordHash,
		CreatedAt:    time.Now(),
	}
	backend.users[name] = user
	return user
}

func performRequest(server *Server, method, path, body, token string) *httptest.ResponseRecorder {
	request := httptest.NewRequest(method, path, strings.NewReader(body))
	if body != "" {
		request.Header.Set("Content-Type", "application/json")
	}
	if token != "" {
		request.Header.Set("Authorization", "Bearer "+token)
	}
	recorder := httptest.NewRecorder()
	server.ServeHTTP(recorder, request)
	return recorder
}

func decodeResponse(t *testing.T, recorder *httptest.ResponseRecorder) map[string]any {
	t.Helper()
	var payload map[string]any
	if err := json.Unmarshal(recorder.Body.Bytes(), &payload); err != nil {
		t.Fatalf("decode response: %v; body=%s", err, recorder.Body.String())
	}
	return payload
}

func decodeData(t *testing.T, recorder *httptest.ResponseRecorder) map[string]any {
	t.Helper()
	payload := decodeResponse(t, recorder)
	data, ok := payload["data"].(map[string]any)
	if !ok {
		t.Fatalf("response has no object data: %s", recorder.Body.String())
	}
	return data
}

func expectStatus(t *testing.T, label string, recorder *httptest.ResponseRecorder, want int) {
	t.Helper()
	if recorder.Code != want {
		t.Fatalf("%s: expected status %d, got %d; body=%s", label, want, recorder.Code, recorder.Body.String())
	}
}

func expectErrorCode(t *testing.T, label string, recorder *httptest.ResponseRecorder, wantCode string) {
	t.Helper()
	payload := decodeResponse(t, recorder)
	if payload["ok"] != false {
		t.Fatalf("%s: expected ok=false, got %v", label, payload["ok"])
	}
	if payload["code"] != wantCode {
		t.Fatalf("%s: expected code %q, got %v; body=%s", label, wantCode, payload["code"], recorder.Body.String())
	}
}

func loginAs(t *testing.T, server *Server, name, password string) (string, *httptest.ResponseRecorder) {
	t.Helper()
	body := fmt.Sprintf(`{"name":%q,"pass":%q}`, name, password)
	response := performRequest(server, http.MethodPost, "/api/v1/auth/login", body, "")
	token := ""
	if response.Code == http.StatusOK {
		data := decodeData(t, response)
		token, _ = data["token"].(string)
	}
	return token, response
}

func TestHealthReportsDatabaseStatus(t *testing.T) {
	server, backend := newTestServer(t)
	response := performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	if response.Code != http.StatusOK {
		t.Fatalf("unexpected status: %d", response.Code)
	}
	payload := decodeResponse(t, response)
	data := payload["data"].(map[string]any)
	if data["db"] != "ok" {
		t.Fatalf("unexpected db status: %v", data["db"])
	}

	backend.pingErr = errors.New("database unavailable")
	response = performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	if response.Code != http.StatusServiceUnavailable {
		t.Fatalf("expected 503, got %d", response.Code)
	}
}

func TestLoginMeAndLogout(t *testing.T) {
	server, _ := newTestServer(t)
	response := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"admin","pass":"test-password"}`, "")
	if response.Code != http.StatusOK {
		t.Fatalf("login status: %d; body=%s", response.Code, response.Body.String())
	}
	payload := decodeResponse(t, response)
	data := payload["data"].(map[string]any)
	token, _ := data["token"].(string)
	if token == "" {
		t.Fatal("login did not return a token")
	}

	response = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("me status: %d", response.Code)
	}

	response = performRequest(server, http.MethodPost, "/api/v1/auth/logout", "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("logout status: %d", response.Code)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", token)
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 after logout, got %d", response.Code)
	}
}

func TestLoginRejectsBadCredentials(t *testing.T) {
	server, _ := newTestServer(t)
	response := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"admin","pass":"wrong-password"}`, "")
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401, got %d", response.Code)
	}
	expectErrorCode(t, "bad credentials", response, "invalid_credentials")
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login", `{bad json`, "")
	if response.Code != http.StatusBadRequest {
		t.Fatalf("expected 400, got %d", response.Code)
	}
}

func TestAuthIsRequired(t *testing.T) {
	server, _ := newTestServer(t)
	response := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", "")
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401, got %d", response.Code)
	}
	response = performRequest(server, http.MethodGet, "/api/v1/does-not-exist", "", "")
	if response.Code != http.StatusNotFound {
		t.Fatalf("expected 404, got %d", response.Code)
	}
}

func TestConsoleListsUsersSessionsAndAudit(t *testing.T) {
	server, _ := newTestServer(t)
	login := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"admin","pass":"test-password"}`, "")
	if login.Code != http.StatusOK {
		t.Fatalf("login status: %d", login.Code)
	}
	token := decodeResponse(t, login)["data"].(map[string]any)["token"].(string)

	response := performRequest(server, http.MethodGet, "/api/v1/sessions", "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("sessions status: %d; body=%s", response.Code, response.Body.String())
	}
	sessions := decodeResponse(t, response)["data"].(map[string]any)["sessions"].([]any)
	if len(sessions) != 1 {
		t.Fatalf("expected 1 session, got %d", len(sessions))
	}
	current := sessions[0].(map[string]any)
	if current["current"] != true {
		t.Fatal("current session was not flagged")
	}
	sessionID := current["id"].(string)
	if sessionID == "" || len(sessionID) != 16 {
		t.Fatalf("unexpected public session id: %q", sessionID)
	}
	if _, leaked := current["token_hash"]; leaked {
		t.Fatal("session payload leaked token hash")
	}

	response = performRequest(server, http.MethodGet, "/api/v1/users", "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("users status: %d", response.Code)
	}
	users := decodeResponse(t, response)["data"].(map[string]any)["users"].([]any)
	if len(users) != 1 || users[0].(map[string]any)["name"] != "admin" {
		t.Fatalf("unexpected users payload: %v", users)
	}
	if users[0].(map[string]any)["active_sessions"].(float64) != 1 {
		t.Fatalf("expected active_sessions=1, got %v", users[0].(map[string]any)["active_sessions"])
	}

	response = performRequest(server, http.MethodGet, "/api/v1/audit", "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("audit status: %d", response.Code)
	}
	events := decodeResponse(t, response)["data"].(map[string]any)["events"].([]any)
	if len(events) < 1 || events[0].(map[string]any)["event"] != "login_success" {
		t.Fatalf("unexpected audit payload: %v", events)
	}
	firstEvent := events[0].(map[string]any)
	for _, field := range []string{"id", "user_name", "event", "target", "ip", "prev_hash", "hash", "created_at"} {
		if _, ok := firstEvent[field]; !ok {
			t.Fatalf("audit payload missing %q: %v", field, firstEvent)
		}
	}

	// A second session can be revoked without touching the caller's session.
	second := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"admin","pass":"test-password"}`, "")
	if second.Code != http.StatusOK {
		t.Fatalf("second login status: %d", second.Code)
	}
	secondToken := decodeResponse(t, second)["data"].(map[string]any)["token"].(string)
	response = performRequest(server, http.MethodGet, "/api/v1/sessions", "", token)
	sessions = decodeResponse(t, response)["data"].(map[string]any)["sessions"].([]any)
	if len(sessions) != 2 {
		t.Fatalf("expected 2 sessions, got %d", len(sessions))
	}
	var otherID string
	for _, item := range sessions {
		entry := item.(map[string]any)
		if entry["current"] != true {
			otherID = entry["id"].(string)
		}
	}
	if otherID == "" {
		t.Fatal("did not find the second session")
	}
	response = performRequest(server, http.MethodDelete, "/api/v1/sessions/"+otherID, "", token)
	if response.Code != http.StatusOK {
		t.Fatalf("revoke status: %d; body=%s", response.Code, response.Body.String())
	}
	response = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", secondToken)
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("revoked session still valid: %d", response.Code)
	}

	response = performRequest(server, http.MethodGet, "/api/v1/sessions", "", "")
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("expected 401 without token, got %d", response.Code)
	}
}

func TestAdminCanCreateUserAndResetPassword(t *testing.T) {
	server, _ := newTestServer(t)
	login := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"admin","pass":"test-password"}`, "")
	token := decodeResponse(t, login)["data"].(map[string]any)["token"].(string)

	response := performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"ops","display_name":"运维账号","role":"admin","password":"ops-password-1"}`, token)
	if response.Code != http.StatusOK {
		t.Fatalf("create user status: %d; body=%s", response.Code, response.Body.String())
	}
	created := decodeResponse(t, response)["data"].(map[string]any)
	if created["name"] != "ops" || created["display_name"] != "运维账号" {
		t.Fatalf("unexpected created user: %v", created)
	}

	// Every supported role can be created; an omitted role defaults to operator.
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"op1","role":"operator","password":"operator-password-1"}`, token)
	expectStatus(t, "create operator", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"aud1","role":"auditor","password":"auditor-password-1"}`, token)
	expectStatus(t, "create auditor", response, http.StatusOK)
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"def1","password":"default-password-1"}`, token)
	expectStatus(t, "create default-role user", response, http.StatusOK)
	if role := decodeData(t, response)["role"]; role != RoleOperator {
		t.Fatalf("omitted role should default to operator, got %v", role)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"badrole","role":"root","password":"bad-role-password"}`, token)
	expectStatus(t, "create invalid role", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "invalid role", response, "invalid_role")

	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"ops","password":"another-password"}`, token)
	if response.Code != http.StatusConflict {
		t.Fatalf("expected 409 for duplicate user, got %d", response.Code)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"bad name!","password":"another-password"}`, token)
	if response.Code != http.StatusUnprocessableEntity {
		t.Fatalf("expected 422 for invalid name, got %d", response.Code)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"shortpw","password":"123"}`, token)
	if response.Code != http.StatusUnprocessableEntity {
		t.Fatalf("expected 422 for weak password, got %d", response.Code)
	}

	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"ops","pass":"ops-password-1"}`, "")
	if response.Code != http.StatusOK {
		t.Fatalf("new user could not log in: %d", response.Code)
	}
	opsLogin := decodeResponse(t, response)["data"].(map[string]any)
	opsToken, _ := opsLogin["token"].(string)
	if opsToken == "" {
		t.Fatal("ops login did not return a session token")
	}

	response = performRequest(server, http.MethodGet, "/api/v1/users", "", token)
	users := decodeResponse(t, response)["data"].(map[string]any)["users"].([]any)
	var opsID string
	for _, item := range users {
		entry := item.(map[string]any)
		if entry["name"] == "ops" {
			opsID = entry["id"].(string)
		}
	}
	if opsID == "" {
		t.Fatal("created user missing from list")
	}
	response = performRequest(server, http.MethodPost, "/api/v1/users/"+opsID+"/password",
		`{"password":"reset-password-2"}`, token)
	if response.Code != http.StatusOK {
		t.Fatalf("reset password status: %d; body=%s", response.Code, response.Body.String())
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"ops","pass":"ops-password-1"}`, "")
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("old password should be rejected, got %d", response.Code)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"ops","pass":"reset-password-2"}`, "")
	if response.Code != http.StatusOK {
		t.Fatalf("new password should work, got %d", response.Code)
	}
	// An administrator password reset must invalidate the target's old sessions.
	response = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", opsToken)
	if response.Code != http.StatusUnauthorized {
		t.Fatalf("old session should be revoked after password reset, got %d", response.Code)
	}
}

func TestSelfRegistration(t *testing.T) {
	server, backend := newTestServerWith(t, func(cfg *Config, _ *fakeStore) {
		cfg.AllowSelfRegistration = true
	})
	health := performRequest(server, http.MethodGet, "/api/v1/health", "", "")
	expectStatus(t, "health", health, http.StatusOK)
	if enabled, _ := decodeData(t, health)["registration_enabled"].(bool); !enabled {
		t.Fatalf("health should report registration_enabled=true, got %v", decodeData(t, health)["registration_enabled"])
	}

	response := performRequest(server, http.MethodPost, "/api/v1/auth/register",
		`{"name":"newuser","display_name":"新用户","role":"admin","password":"293930"}`, "")
	expectStatus(t, "self register", response, http.StatusOK)
	created := decodeData(t, response)
	if created["name"] != "newuser" || created["role"] != RoleOperator {
		t.Fatalf("self-registered account must be operator, got %v", created)
	}
	stored, ok := backend.users["newuser"]
	if !ok || stored.Role != RoleOperator {
		t.Fatalf("self-registered account not persisted as operator: %+v", stored)
	}

	// New accounts can log in, including with a 6-character password.
	login := performRequest(server, http.MethodPost, "/api/v1/auth/login",
		`{"name":"newuser","pass":"293930"}`, "")
	expectStatus(t, "self-registered login", login, http.StatusOK)

	response = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		`{"name":"newuser","password":"another-password"}`, "")
	if response.Code != http.StatusConflict {
		t.Fatalf("expected 409 for duplicate self-registration, got %d", response.Code)
	}
	response = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		`{"name":"weakuser","password":"123"}`, "")
	expectStatus(t, "weak self-registration password", response, http.StatusUnprocessableEntity)
	expectErrorCode(t, "weak self-registration password", response, "weak_password")
	response = performRequest(server, http.MethodPost, "/api/v1/auth/register",
		`{"name":"bad name!","password":"another-password"}`, "")
	expectStatus(t, "invalid self-registration name", response, http.StatusUnprocessableEntity)

	foundRegistered := false
	for _, event := range backend.events {
		if event.Event == "user_registered" && event.Target == "newuser" {
			foundRegistered = true
			break
		}
	}
	if !foundRegistered {
		t.Fatal("self-registration did not write a user_registered audit event")
	}

	// With the opt-in switch off, registration is rejected.
	disabledServer, _ := newTestServer(t)
	response = performRequest(disabledServer, http.MethodPost, "/api/v1/auth/register",
		`{"name":"blocked","password":"another-password"}`, "")
	if response.Code != http.StatusForbidden {
		t.Fatalf("expected 403 when registration is disabled, got %d", response.Code)
	}
	expectErrorCode(t, "registration disabled", response, "registration_disabled")
}

func TestRoleBasedAccessControl(t *testing.T) {
	server, backend := newTestServer(t)
	sharedHash := backend.users["admin"].PasswordHash
	operator := addTestUserWithHash(backend, "operator1", RoleOperator, sharedHash)
	auditor := addTestUserWithHash(backend, "auditor1", RoleAuditor, sharedHash)

	adminToken, adminLogin := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "admin login", adminLogin, http.StatusOK)
	operatorToken, operatorLogin := loginAs(t, server, "operator1", "test-password")
	expectStatus(t, "operator login", operatorLogin, http.StatusOK)
	auditorToken, auditorLogin := loginAs(t, server, "auditor1", "test-password")
	expectStatus(t, "auditor login", auditorLogin, http.StatusOK)
	if token := operatorToken; token == "" || token == adminToken {
		t.Fatal("operator session token missing or not distinct")
	}

	me := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", operatorToken)
	expectStatus(t, "operator me", me, http.StatusOK)
	if role := decodeData(t, me)["role"]; role != RoleOperator {
		t.Fatalf("operator role mismatch: %v", role)
	}
	me = performRequest(server, http.MethodGet, "/api/v1/auth/me", "", auditorToken)
	expectStatus(t, "auditor me", me, http.StatusOK)
	if role := decodeData(t, me)["role"]; role != RoleAuditor {
		t.Fatalf("auditor role mismatch: %v", role)
	}

	cases := []struct {
		label  string
		method string
		path   string
		body   string
		token  string
		want   int
		code   string
	}{
		{"operator reads sessions", http.MethodGet, "/api/v1/sessions", "", operatorToken, http.StatusOK, ""},
		{"operator lists users", http.MethodGet, "/api/v1/users", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"operator creates user", http.MethodPost, "/api/v1/users", `{"name":"x1","role":"admin","password":"password-1"}`, operatorToken, http.StatusForbidden, "forbidden"},
		{"operator resets password", http.MethodPost, "/api/v1/users/" + operator.ID + "/password", `{"password":"new-password-1"}`, operatorToken, http.StatusForbidden, "forbidden"},
		{"operator revokes session", http.MethodDelete, "/api/v1/sessions/0123456789abcdef", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"operator reads audit", http.MethodGet, "/api/v1/audit", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"operator verifies audit", http.MethodGet, "/api/v1/audit/verify", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"operator lists agents", http.MethodGet, "/api/v1/agents", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"operator creates agent", http.MethodPost, "/api/v1/agents", `{"name":"agent-x"}`, operatorToken, http.StatusForbidden, "forbidden"},
		{"operator revokes agent", http.MethodPost, "/api/v1/agents/agt_0001/revoke", "", operatorToken, http.StatusForbidden, "forbidden"},
		{"auditor reads audit", http.MethodGet, "/api/v1/audit", "", auditorToken, http.StatusOK, ""},
		{"auditor verifies audit", http.MethodGet, "/api/v1/audit/verify", "", auditorToken, http.StatusOK, ""},
		{"auditor reads sessions", http.MethodGet, "/api/v1/sessions", "", auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor lists users", http.MethodGet, "/api/v1/users", "", auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor creates user", http.MethodPost, "/api/v1/users", `{"name":"x2","role":"operator","password":"password-1"}`, auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor resets password", http.MethodPost, "/api/v1/users/" + auditor.ID + "/password", `{"password":"new-password-1"}`, auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor revokes session", http.MethodDelete, "/api/v1/sessions/0123456789abcdef", "", auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor lists agents", http.MethodGet, "/api/v1/agents", "", auditorToken, http.StatusForbidden, "forbidden"},
		{"auditor creates agent", http.MethodPost, "/api/v1/agents", `{"name":"agent-y"}`, auditorToken, http.StatusForbidden, "forbidden"},
		{"admin lists users", http.MethodGet, "/api/v1/users", "", adminToken, http.StatusOK, ""},
		{"admin reads sessions", http.MethodGet, "/api/v1/sessions", "", adminToken, http.StatusOK, ""},
		{"admin reads audit", http.MethodGet, "/api/v1/audit", "", adminToken, http.StatusOK, ""},
		{"admin verifies audit", http.MethodGet, "/api/v1/audit/verify", "", adminToken, http.StatusOK, ""},
		{"admin lists agents", http.MethodGet, "/api/v1/agents", "", adminToken, http.StatusOK, ""},
		{"no token lists users", http.MethodGet, "/api/v1/users", "", "", http.StatusUnauthorized, "unauthorized"},
		{"no token reads audit", http.MethodGet, "/api/v1/audit", "", "", http.StatusUnauthorized, "unauthorized"},
		{"no token verifies audit", http.MethodGet, "/api/v1/audit/verify", "", "", http.StatusUnauthorized, "unauthorized"},
		{"no token lists agents", http.MethodGet, "/api/v1/agents", "", "", http.StatusUnauthorized, "unauthorized"},
		{"no token creates agent", http.MethodPost, "/api/v1/agents", `{"name":"agent-z"}`, "", http.StatusUnauthorized, "unauthorized"},
	}
	for _, testCase := range cases {
		t.Run(testCase.label, func(t *testing.T) {
			response := performRequest(server, testCase.method, testCase.path, testCase.body, testCase.token)
			expectStatus(t, testCase.label, response, testCase.want)
			if testCase.code != "" {
				expectErrorCode(t, testCase.label, response, testCase.code)
			}
		})
	}

	// Denied actions are recorded in the audit trail for admins/auditors.
	auditResponse := performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "admin audit", auditResponse, http.StatusOK)
	events := decodeData(t, auditResponse)["events"].([]any)
	foundDenied := false
	for _, item := range events {
		event := item.(map[string]any)
		if event["event"] == "access_denied" && event["user_name"] == "operator1" && event["target"] == "GET /api/v1/users" {
			foundDenied = true
			break
		}
	}
	if !foundDenied {
		t.Fatalf("expected an access_denied audit event for operator1, got %v", events)
	}

	// The audit chain must remain valid after denied requests were appended.
	verifyResponse := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify", verifyResponse, http.StatusOK)
	verifyData := decodeData(t, verifyResponse)
	if verifyData["valid"] != true {
		t.Fatalf("audit chain should be valid: %v", verifyData)
	}
}

type testClock struct {
	mu      sync.Mutex
	current time.Time
}

func (c *testClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.current
}

func (c *testClock) Advance(duration time.Duration) {
	c.mu.Lock()
	c.current = c.current.Add(duration)
	c.mu.Unlock()
}

func TestLoginLockoutDoesNotLeakAccountExistence(t *testing.T) {
	clock := &testClock{current: time.Now().UTC().Truncate(time.Second)}
	server, _ := newTestServerWith(t, func(cfg *Config, backend *fakeStore) {
		cfg.Now = clock.Now
		cfg.LoginMaxFailures = 3
		cfg.LoginLockDuration = 15 * time.Minute
		cfg.SessionTTL = 24 * time.Hour
		backend.now = clock.Now
	})

	// Unknown account first: three failures lock it exactly like a real account.
	ghost1, ghostResp1 := loginAs(t, server, "ghost", "whatever-password")
	ghost2, ghostResp2 := loginAs(t, server, "ghost", "whatever-password")
	ghost3, ghostResp3 := loginAs(t, server, "ghost", "whatever-password")
	expectStatus(t, "ghost failure 1", ghostResp1, http.StatusUnauthorized)
	expectStatus(t, "ghost failure 2", ghostResp2, http.StatusUnauthorized)
	expectStatus(t, "ghost failure 3", ghostResp3, http.StatusTooManyRequests)
	if ghost1 != "" || ghost2 != "" || ghost3 != "" {
		t.Fatal("failed logins must not return a token")
	}
	expectErrorCode(t, "ghost failure 1", ghostResp1, "invalid_credentials")
	expectErrorCode(t, "ghost failure 3", ghostResp3, "login_locked")

	// Known account: identical statuses, codes, messages and retry hints.
	_, adminResp1 := loginAs(t, server, "admin", "wrong-password")
	_, adminResp2 := loginAs(t, server, "admin", "wrong-password")
	_, adminResp3 := loginAs(t, server, "admin", "wrong-password")
	expectStatus(t, "admin failure 1", adminResp1, http.StatusUnauthorized)
	expectStatus(t, "admin failure 2", adminResp2, http.StatusUnauthorized)
	expectStatus(t, "admin failure 3", adminResp3, http.StatusTooManyRequests)
	expectErrorCode(t, "admin failure 1", adminResp1, "invalid_credentials")
	expectErrorCode(t, "admin failure 3", adminResp3, "login_locked")

	for index, pair := range [][2]*httptest.ResponseRecorder{
		{ghostResp1, adminResp1},
		{ghostResp2, adminResp2},
		{ghostResp3, adminResp3},
	} {
		ghostPayload := decodeResponse(t, pair[0])
		adminPayload := decodeResponse(t, pair[1])
		if pair[0].Code != pair[1].Code {
			t.Fatalf("step %d: status differs between unknown and known account", index+1)
		}
		if ghostPayload["code"] != adminPayload["code"] || ghostPayload["message"] != adminPayload["message"] {
			t.Fatalf("step %d: error payload differs between unknown and known account: %v vs %v",
				index+1, ghostPayload, adminPayload)
		}
		if pair[0].Header().Get("Retry-After") != pair[1].Header().Get("Retry-After") {
			t.Fatalf("step %d: Retry-After differs: %q vs %q", index+1,
				pair[0].Header().Get("Retry-After"), pair[1].Header().Get("Retry-After"))
		}
	}
	lockedPayload := decodeResponse(t, adminResp3)
	if lockedPayload["retry_after_seconds"].(float64) != 900 {
		t.Fatalf("expected retry_after_seconds=900, got %v", lockedPayload["retry_after_seconds"])
	}
	if adminResp3.Header().Get("Retry-After") != "900" {
		t.Fatalf("expected Retry-After=900, got %q", adminResp3.Header().Get("Retry-After"))
	}
	message, _ := lockedPayload["message"].(string)
	lowerMessage := strings.ToLower(message)
	if strings.Contains(lowerMessage, "admin") || strings.Contains(lowerMessage, "ghost") {
		t.Fatalf("lockout message must not reveal the account: %q", message)
	}

	// A correct password is still rejected while the lock is active.
	lockedToken, lockedResp := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "correct password while locked", lockedResp, http.StatusTooManyRequests)
	expectErrorCode(t, "correct password while locked", lockedResp, "login_locked")
	if lockedToken != "" {
		t.Fatal("locked account must not receive a session token")
	}

	// After the lock expires, a correct login succeeds and clears the counter.
	clock.Advance(15*time.Minute + time.Second)
	token, successResp := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "login after lock expiry", successResp, http.StatusOK)
	if token == "" {
		t.Fatal("expected a session token after lock expiry")
	}
	me := performRequest(server, http.MethodGet, "/api/v1/auth/me", "", token)
	expectStatus(t, "session after lock expiry", me, http.StatusOK)

	// The counter was cleared by the successful login: two failures are not
	// enough to lock again.
	_, after1 := loginAs(t, server, "admin", "wrong-password")
	_, after2 := loginAs(t, server, "admin", "wrong-password")
	expectStatus(t, "post-success failure 1", after1, http.StatusUnauthorized)
	expectStatus(t, "post-success failure 2", after2, http.StatusUnauthorized)
	_, afterSuccess := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "post-success login", afterSuccess, http.StatusOK)

	// The unknown account's expired lock also resets its counter.
	_, ghostAfter := loginAs(t, server, "ghost", "whatever-password")
	expectStatus(t, "ghost after lock expiry", ghostAfter, http.StatusUnauthorized)

	// Lockout events are audited.
	auditResponse := performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", token)
	expectStatus(t, "audit after lockout", auditResponse, http.StatusOK)
	events := decodeData(t, auditResponse)["events"].([]any)
	var adminLocked, ghostLocked int
	for _, item := range events {
		event := item.(map[string]any)
		switch {
		case event["event"] == "login_locked" && event["user_name"] == "admin":
			adminLocked++
		case event["event"] == "login_locked" && event["user_name"] == "ghost":
			ghostLocked++
		}
	}
	if adminLocked == 0 || ghostLocked == 0 {
		t.Fatalf("expected login_locked audit events for both accounts, got admin=%d ghost=%d", adminLocked, ghostLocked)
	}
}

func TestAuditHashChainAndVerification(t *testing.T) {
	server, backend := newTestServer(t)
	adminToken, adminResp := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "admin login", adminResp, http.StatusOK)

	createResp := performRequest(server, http.MethodPost, "/api/v1/users",
		`{"name":"operator1","display_name":"运维","role":"operator","password":"operator-password-1"}`, adminToken)
	expectStatus(t, "create operator", createResp, http.StatusOK)
	operatorToken, operatorResp := loginAs(t, server, "operator1", "operator-password-1")
	expectStatus(t, "operator login", operatorResp, http.StatusOK)
	if operatorToken == "" {
		t.Fatal("operator token missing")
	}

	auditResp := performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "list audit", auditResp, http.StatusOK)
	events := decodeData(t, auditResp)["events"].([]any)
	if len(events) != 3 {
		t.Fatalf("expected 3 audit events, got %d: %v", len(events), events)
	}
	newest := events[0].(map[string]any)
	if newest["event"] != "login_success" || newest["user_name"] != "operator1" {
		t.Fatalf("unexpected newest audit event: %v", newest)
	}
	var userCreatedTarget string
	for _, item := range events {
		event := item.(map[string]any)
		if event["event"] == "user_created" {
			userCreatedTarget, _ = event["target"].(string)
		}
	}
	if userCreatedTarget != "operator1" {
		t.Fatalf("expected user_created target operator1, got %q", userCreatedTarget)
	}
	if len(newest["hash"].(string)) != 64 || len(newest["prev_hash"].(string)) != 64 {
		t.Fatalf("audit hashes must be 64 hex characters: %v", newest)
	}

	verify := func(label string) map[string]any {
		t.Helper()
		response := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
		expectStatus(t, label, response, http.StatusOK)
		return decodeData(t, response)
	}
	valid := verify("valid chain")
	if valid["valid"] != true || valid["total"].(float64) != 3 || valid["verified"].(float64) != 3 {
		t.Fatalf("unexpected valid verification result: %v", valid)
	}
	if valid["head_hash"] != newest["hash"] {
		t.Fatalf("head hash mismatch: %v vs %v", valid["head_hash"], newest["hash"])
	}
	if valid["first_invalid_id"].(float64) != 0 || valid["first_invalid_index"].(float64) != 0 {
		t.Fatalf("valid chain must not report invalid position: %v", valid)
	}
	if valid["algorithm"] != "sha256" || valid["genesis_hash"] != store.GenesisAuditHash {
		t.Fatalf("unexpected chain metadata: %v", valid)
	}

	// Tamper with an event field: verification points at that event.
	backend.events[1].Event = "tampered"
	tampered := verify("tampered field")
	if tampered["valid"] != false {
		t.Fatalf("tampered chain must be invalid: %v", tampered)
	}
	if int64(tampered["first_invalid_id"].(float64)) != backend.events[1].ID ||
		tampered["first_invalid_index"].(float64) != 2 || tampered["reason"] != "hash mismatch" {
		t.Fatalf("unexpected tampered result: %v", tampered)
	}
	backend.events[1].Event = "user_created"
	if result := verify("restored chain"); result["valid"] != true {
		t.Fatalf("restored chain should be valid: %v", result)
	}

	// Tamper with the link to the previous event.
	originalPrev := backend.events[2].PrevHash
	backend.events[2].PrevHash = strings.Repeat("a", 64)
	brokenLink := verify("broken prev hash")
	if brokenLink["valid"] != false || brokenLink["reason"] != "prev_hash mismatch" ||
		brokenLink["first_invalid_index"].(float64) != 3 {
		t.Fatalf("unexpected broken-link result: %v", brokenLink)
	}
	backend.events[2].PrevHash = originalPrev

	// Tamper with the hash itself.
	originalHash := backend.events[0].Hash
	backend.events[0].Hash = strings.Repeat("b", 64)
	brokenHash := verify("broken hash")
	if brokenHash["valid"] != false || brokenHash["reason"] != "hash mismatch" ||
		brokenHash["first_invalid_index"].(float64) != 1 {
		t.Fatalf("unexpected broken-hash result: %v", brokenHash)
	}
	backend.events[0].Hash = originalHash

	// Removing a middle event breaks the next event's prev_hash link.
	originalEvents := append([]store.AuditEvent(nil), backend.events...)
	backend.events = append(backend.events[:1], backend.events[2:]...)
	deleted := verify("deleted middle event")
	if deleted["valid"] != false || deleted["reason"] != "prev_hash mismatch" ||
		int64(deleted["first_invalid_id"].(float64)) != originalEvents[2].ID ||
		deleted["first_invalid_index"].(float64) != 2 {
		t.Fatalf("unexpected deleted-event result: %v", deleted)
	}
	backend.events = originalEvents
	if result := verify("fully restored chain"); result["valid"] != true {
		t.Fatalf("fully restored chain should be valid: %v", result)
	}
}

func TestAgentRegistrationLifecycle(t *testing.T) {
	clock := &testClock{current: time.Now().UTC().Truncate(time.Second)}
	server, backend := newTestServerWith(t, func(cfg *Config, backend *fakeStore) {
		cfg.Now = clock.Now
		cfg.AgentRegistrationTTL = time.Hour
		cfg.SessionTTL = 24 * time.Hour
		backend.now = clock.Now
	})
	adminToken, adminResp := loginAs(t, server, "admin", "test-password")
	expectStatus(t, "admin login", adminResp, http.StatusOK)

	createResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		`{"name":"agent-win-01","description":"Windows endpoint"}`, adminToken)
	expectStatus(t, "create agent", createResp, http.StatusOK)
	created := decodeData(t, createResp)
	agentMap := created["agent"].(map[string]any)
	agentID, _ := agentMap["id"].(string)
	registrationCode, _ := created["registration_code"].(string)
	registrationPrefix, _ := created["registration_code_prefix"].(string)
	if agentID == "" || !strings.HasPrefix(agentID, "agt_") {
		t.Fatalf("unexpected agent id: %q", agentID)
	}
	if !strings.HasPrefix(registrationCode, auth.RegistrationCodeScheme) {
		t.Fatalf("unexpected registration code scheme: %q", registrationCode)
	}
	if !strings.HasPrefix(registrationCode, registrationPrefix) || registrationPrefix == registrationCode {
		t.Fatalf("registration prefix %q must be a strict prefix of the raw code", registrationPrefix)
	}
	if agentMap["status"] != store.AgentStatusPending {
		t.Fatalf("new agent should be pending: %v", agentMap)
	}
	if agentMap["token_prefix"] != "" {
		t.Fatalf("pending agent must not have a token prefix: %v", agentMap)
	}
	if _, hasToken := created["token"]; hasToken {
		t.Fatal("create response must not include an agent token before registration")
	}
	if _, hasRawInAgent := agentMap["registration_code"]; hasRawInAgent {
		t.Fatal("agent payload must not embed the raw registration code")
	}
	stored := backend.agents[agentID]
	if stored.regHash == registrationCode || stored.regHash != auth.HashToken(registrationCode) {
		t.Fatal("registration code must be stored only as a digest")
	}
	if stored.tokenHash != "" {
		t.Fatal("pending agent must not have a token digest")
	}

	// Duplicate and invalid inputs.
	duplicateResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		`{"name":"agent-win-01"}`, adminToken)
	expectStatus(t, "duplicate agent", duplicateResp, http.StatusConflict)
	expectErrorCode(t, "duplicate agent", duplicateResp, "agent_exists")
	invalidNameResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		`{"name":"x"}`, adminToken)
	expectStatus(t, "short agent name", invalidNameResp, http.StatusUnprocessableEntity)
	invalidDescResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		fmt.Sprintf(`{"name":"agent-win-bad","description":%q}`, strings.Repeat("d", 201)), adminToken)
	expectStatus(t, "long agent description", invalidDescResp, http.StatusUnprocessableEntity)

	// List must never expose raw secrets or hashes.
	listResp := performRequest(server, http.MethodGet, "/api/v1/agents", "", adminToken)
	expectStatus(t, "list agents", listResp, http.StatusOK)
	listBody := listResp.Body.String()
	if strings.Contains(listBody, registrationCode) {
		t.Fatal("agent list leaked the raw registration code")
	}
	if strings.Contains(listBody, "registration_code_hash") || strings.Contains(listBody, "token_hash") {
		t.Fatal("agent list leaked secret digest fields")
	}
	agents := decodeData(t, listResp)["agents"].([]any)
	if len(agents) != 1 {
		t.Fatalf("expected 1 agent, got %d", len(agents))
	}
	listed := agents[0].(map[string]any)
	if listed["registration_code_prefix"] != registrationPrefix || listed["token_prefix"] != "" {
		t.Fatalf("unexpected listed agent: %v", listed)
	}
	for _, secretKey := range []string{"registration_code", "token", "registration_code_hash", "token_hash"} {
		if _, leaked := listed[secretKey]; leaked {
			t.Fatalf("agent list leaked %q", secretKey)
		}
	}

	// Registration: wrong code, then one-time code exchange.
	wrongCodeResp := performRequest(server, http.MethodPost, "/api/v1/agents/register",
		`{"code":"rhreg_wrong"}`, "")
	expectStatus(t, "wrong registration code", wrongCodeResp, http.StatusUnauthorized)
	expectErrorCode(t, "wrong registration code", wrongCodeResp, "invalid_registration_code")
	emptyCodeResp := performRequest(server, http.MethodPost, "/api/v1/agents/register",
		`{"code":"   "}`, "")
	expectStatus(t, "empty registration code", emptyCodeResp, http.StatusBadRequest)

	registerResp := performRequest(server, http.MethodPost, "/api/v1/agents/register",
		fmt.Sprintf(`{"code":%q}`, registrationCode), "")
	expectStatus(t, "register agent", registerResp, http.StatusOK)
	registered := decodeData(t, registerResp)
	token, _ := registered["token"].(string)
	tokenPrefix, _ := registered["token_prefix"].(string)
	registeredAgent := registered["agent"].(map[string]any)
	if !strings.HasPrefix(token, auth.AgentTokenScheme) || len(token) < 32 {
		t.Fatalf("unexpected agent token: %q", token)
	}
	if !strings.HasPrefix(token, tokenPrefix) || tokenPrefix == token {
		t.Fatalf("token prefix %q must be a strict prefix of the raw token", tokenPrefix)
	}
	if registeredAgent["status"] != store.AgentStatusActive || registeredAgent["token_prefix"] != tokenPrefix {
		t.Fatalf("unexpected registered agent: %v", registeredAgent)
	}
	if registeredAgent["registered_at"] == nil || registeredAgent["registration_code_used_at"] == nil {
		t.Fatalf("registered agent is missing lifecycle timestamps: %v", registeredAgent)
	}
	stored = backend.agents[agentID]
	if stored.tokenHash == token || stored.tokenHash != auth.HashToken(token) {
		t.Fatal("agent token must be stored only as a digest")
	}
	if stored.regHash != auth.HashToken(registrationCode) {
		t.Fatal("registration code digest changed unexpectedly")
	}
	reuseResp := performRequest(server, http.MethodPost, "/api/v1/agents/register",
		fmt.Sprintf(`{"code":%q}`, registrationCode), "")
	expectStatus(t, "reused registration code", reuseResp, http.StatusUnauthorized)
	expectErrorCode(t, "reused registration code", reuseResp, "invalid_registration_code")

	listResp = performRequest(server, http.MethodGet, "/api/v1/agents", "", adminToken)
	expectStatus(t, "list agents after register", listResp, http.StatusOK)
	listBody = listResp.Body.String()
	if strings.Contains(listBody, token) || strings.Contains(listBody, registrationCode) {
		t.Fatal("agent list leaked raw token or registration code")
	}

	// Heartbeat accepts only active agent tokens.
	heartbeatResp := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat", "", token)
	expectStatus(t, "agent heartbeat", heartbeatResp, http.StatusOK)
	heartbeatData := decodeData(t, heartbeatResp)
	if heartbeatData["agent_id"] != agentID || heartbeatData["status"] != store.AgentStatusActive {
		t.Fatalf("unexpected heartbeat payload: %v", heartbeatData)
	}
	if backend.agents[agentID].agent.LastSeenAt == nil {
		t.Fatal("heartbeat must update last_seen_at")
	}
	for _, invalidToken := range []string{"", "rha_invalid", adminToken} {
		response := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat", "", invalidToken)
		expectStatus(t, "invalid heartbeat token", response, http.StatusUnauthorized)
	}
	// Agent tokens are not user sessions.
	userEndpointResp := performRequest(server, http.MethodGet, "/api/v1/users", "", token)
	expectStatus(t, "agent token on user endpoint", userEndpointResp, http.StatusUnauthorized)

	// Revocation invalidates the token immediately and is idempotent.
	revokeResp := performRequest(server, http.MethodPost, "/api/v1/agents/"+agentID+"/revoke", "", adminToken)
	expectStatus(t, "revoke agent", revokeResp, http.StatusOK)
	revokedData := decodeData(t, revokeResp)
	if revokedData["revoked"] != true || revokedData["already_revoked"] != false {
		t.Fatalf("unexpected revoke payload: %v", revokedData)
	}
	revokedAgent := revokedData["agent"].(map[string]any)
	if revokedAgent["status"] != store.AgentStatusRevoked || revokedAgent["revoked_at"] == nil || revokedAgent["revoked_by"] != "admin" {
		t.Fatalf("unexpected revoked agent: %v", revokedAgent)
	}
	againResp := performRequest(server, http.MethodPost, "/api/v1/agents/"+agentID+"/revoke", "", adminToken)
	expectStatus(t, "revoke agent again", againResp, http.StatusOK)
	if decodeData(t, againResp)["already_revoked"] != true {
		t.Fatal("second revoke should report already_revoked=true")
	}
	revokedHeartbeat := performRequest(server, http.MethodPost, "/api/v1/agents/heartbeat", "", token)
	expectStatus(t, "heartbeat after revoke", revokedHeartbeat, http.StatusUnauthorized)
	missingRevoke := performRequest(server, http.MethodPost, "/api/v1/agents/agt_missing/revoke", "", adminToken)
	expectStatus(t, "revoke missing agent", missingRevoke, http.StatusNotFound)

	// An agent revoked before registration cannot consume its code.
	secondResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		`{"name":"agent-win-02"}`, adminToken)
	expectStatus(t, "create second agent", secondResp, http.StatusOK)
	secondData := decodeData(t, secondResp)
	secondID := secondData["agent"].(map[string]any)["id"].(string)
	secondCode := secondData["registration_code"].(string)
	expectStatus(t, "revoke second agent",
		performRequest(server, http.MethodPost, "/api/v1/agents/"+secondID+"/revoke", "", adminToken), http.StatusOK)
	expectStatus(t, "register revoked agent",
		performRequest(server, http.MethodPost, "/api/v1/agents/register", fmt.Sprintf(`{"code":%q}`, secondCode), ""),
		http.StatusUnauthorized)

	// Registration codes expire.
	thirdResp := performRequest(server, http.MethodPost, "/api/v1/agents",
		`{"name":"agent-win-03"}`, adminToken)
	expectStatus(t, "create third agent", thirdResp, http.StatusOK)
	thirdCode := decodeData(t, thirdResp)["registration_code"].(string)
	clock.Advance(2 * time.Hour)
	expectStatus(t, "register expired code",
		performRequest(server, http.MethodPost, "/api/v1/agents/register", fmt.Sprintf(`{"code":%q}`, thirdCode), ""),
		http.StatusUnauthorized)

	// Agent lifecycle events are audited and contain no raw secrets.
	auditResp := performRequest(server, http.MethodGet, "/api/v1/audit?limit=200", "", adminToken)
	expectStatus(t, "audit after agent lifecycle", auditResp, http.StatusOK)
	auditBody := auditResp.Body.String()
	if strings.Contains(auditBody, token) || strings.Contains(auditBody, registrationCode) || strings.Contains(auditBody, secondCode) {
		t.Fatal("audit trail leaked an agent secret")
	}
	events := decodeData(t, auditResp)["events"].([]any)
	seen := map[string]bool{}
	for _, item := range events {
		event := item.(map[string]any)
		eventName, _ := event["event"].(string)
		target, _ := event["target"].(string)
		if eventName == "agent_created" && target == agentID {
			seen["agent_created"] = true
		}
		if eventName == "agent_registered" && target == agentID && event["user_name"] == "agent:agent-win-01" {
			seen["agent_registered"] = true
		}
		if eventName == "agent_revoked" && target == agentID {
			seen["agent_revoked"] = true
		}
	}
	for _, name := range []string{"agent_created", "agent_registered", "agent_revoked"} {
		if !seen[name] {
			t.Fatalf("missing audit event %q; events=%v", name, events)
		}
	}
	verifyResp := performRequest(server, http.MethodGet, "/api/v1/audit/verify", "", adminToken)
	expectStatus(t, "audit verify after agents", verifyResp, http.StatusOK)
	if decodeData(t, verifyResp)["valid"] != true {
		t.Fatal("audit chain should remain valid after agent lifecycle")
	}
}
