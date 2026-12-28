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
	pingErr  error
}

type fakeSession struct {
	userID    string
	expiresAt time.Time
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
	s.sessions[tokenHash] = fakeSession{userID: userID, expiresAt: expiresAt}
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
