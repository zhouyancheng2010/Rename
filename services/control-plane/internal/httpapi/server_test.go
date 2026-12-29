package httpapi

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

type fakeStore struct {
	users    map[string]store.User
	sessions map[string]fakeSession
	events   []store.LoginEvent
	pingErr  error
}

type fakeSession struct {
	userID    string
	expiresAt time.Time
	createdAt time.Time
	lastSeen  time.Time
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

func (s *fakeStore) CreateSession(_ context.Context, userID, tokenHash string, expiresAt time.Time) error {
	now := time.Now()
	s.sessions[tokenHash] = fakeSession{userID: userID, expiresAt: expiresAt, createdAt: now, lastSeen: now}
	return nil
}

func (s *fakeStore) FindSessionUser(_ context.Context, tokenHash string) (store.User, error) {
	session, ok := s.sessions[tokenHash]
	if !ok || !session.expiresAt.After(time.Now()) {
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
		session.lastSeen = time.Now()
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
	sessions := make([]store.SessionInfo, 0, len(s.sessions))
	for tokenHash, session := range s.sessions {
		if !session.expiresAt.After(time.Now()) {
			continue
		}
		info := store.SessionInfo{
			PublicID:  auth.SessionPublicID(tokenHash),
			TokenHash: tokenHash,
			CreatedAt: session.createdAt,
			ExpiresAt: session.expiresAt,
			LastSeenAt: session.lastSeen,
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

func (s *fakeStore) RecordLoginEvent(_ context.Context, userName, event, ip string) error {
	s.events = append(s.events, store.LoginEvent{
		ID:        int64(len(s.events) + 1),
		UserName:  userName,
		Event:     event,
		IP:        ip,
		CreatedAt: time.Now(),
	})
	return nil
}

func (s *fakeStore) ListLoginEvents(_ context.Context, limit int) ([]store.LoginEvent, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	events := make([]store.LoginEvent, 0, limit)
	for index := len(s.events) - 1; index >= 0 && len(events) < limit; index-- {
		events = append(events, s.events[index])
	}
	return events, nil
}

func newTestServer(t *testing.T) (*Server, *fakeStore) {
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
				Role:         "admin",
				PasswordHash: hash,
			},
		},
		sessions: map[string]fakeSession{},
	}
	server := New(backend, Config{
		WebRoot:    t.TempDir(),
		Version:    "test-version",
		BuildID:    "test-build",
		SessionTTL: time.Hour,
	})
	return server, backend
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
