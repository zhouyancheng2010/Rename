package httpapi

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/store"
)

// Store is the persistence surface used by the HTTP API.
type Store interface {
	Ping(ctx context.Context) error
	FindUserByName(ctx context.Context, name string) (store.User, error)
	FindUserByID(ctx context.Context, userID string) (store.User, error)
	CreateUser(ctx context.Context, name, displayName, role, passwordHash string) (store.User, error)
	UpdateUserPassword(ctx context.Context, userID, passwordHash string) error
	CreateSession(ctx context.Context, userID, tokenHash string, expiresAt time.Time, ip, userAgent string) error
	FindSessionUser(ctx context.Context, tokenHash string) (store.User, error)
	DeleteSession(ctx context.Context, tokenHash string) error
	TouchSession(ctx context.Context, tokenHash string) error
	ListUsers(ctx context.Context) ([]store.User, error)
	ListSessions(ctx context.Context) ([]store.SessionInfo, error)
	RecordLoginEvent(ctx context.Context, userName, event, ip string) error
	ListLoginEvents(ctx context.Context, limit int) ([]store.LoginEvent, error)
}

// Config is the HTTP server configuration.
type Config struct {
	WebRoot    string
	Version    string
	BuildID    string
	SessionTTL time.Duration
}

// Server implements the M0 control-plane HTTP API.
type Server struct {
	store     Store
	cfg       Config
	startedAt time.Time
	handler   http.Handler
}

// New builds the HTTP handler tree.
func New(backend Store, cfg Config) *Server {
	server := &Server{
		store:     backend,
		cfg:       cfg,
		startedAt: time.Now(),
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/health", server.handleHealth)
	mux.HandleFunc("POST /api/v1/auth/login", server.handleLogin)
	mux.HandleFunc("GET /api/v1/auth/me", server.handleMe)
	mux.HandleFunc("POST /api/v1/auth/logout", server.handleLogout)
	mux.HandleFunc("GET /api/v1/users", server.handleUsers)
	mux.HandleFunc("POST /api/v1/users", server.handleCreateUser)
	mux.HandleFunc("POST /api/v1/users/{id}/password", server.handleResetPassword)
	mux.HandleFunc("GET /api/v1/sessions", server.handleSessions)
	mux.HandleFunc("DELETE /api/v1/sessions/{id}", server.handleRevokeSession)
	mux.HandleFunc("GET /api/v1/audit", server.handleAudit)
	mux.HandleFunc("GET /api/", server.handleAPINotFound)
	mux.HandleFunc("POST /api/", server.handleAPINotFound)
	mux.HandleFunc("GET /", server.handleStatic)
	server.handler = recoveryMiddleware(securityHeaders(mux))
	return server
}

// ServeHTTP implements http.Handler.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	s.handler.ServeHTTP(w, r)
}

func securityHeaders(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("X-Frame-Options", "DENY")
		w.Header().Set("Referrer-Policy", "no-referrer")
		w.Header().Set("Permissions-Policy", "camera=(), microphone=(), geolocation=()")
		w.Header().Set("Content-Security-Policy",
			"default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "+
				"img-src 'self' data: http://127.0.0.1:18420 http://localhost:18420; "+
				"font-src 'self' data:; "+
				"connect-src 'self' http://127.0.0.1:18420 http://localhost:18420; "+
				"frame-ancestors 'none'; base-uri 'self'; form-action 'self'")
		next.ServeHTTP(w, r)
	})
}

func recoveryMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			if recovered := recover(); recovered != nil {
				slog.Error("panic while handling request", "method", r.Method,
					"path", r.URL.Path, "panic", fmt.Sprint(recovered))
				writeError(w, http.StatusInternalServerError, "internal_error",
					"internal server error")
			}
		}()
		next.ServeHTTP(w, r)
	})
}

func writeJSON(w http.ResponseWriter, status int, payload any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(payload)
}

func writeOK(w http.ResponseWriter, data any) {
	writeJSON(w, http.StatusOK, map[string]any{"ok": true, "data": data})
}

func writeError(w http.ResponseWriter, status int, code, message string) {
	writeJSON(w, status, map[string]any{
		"ok":      false,
		"code":    code,
		"message": message,
	})
}

func userPayload(user store.User) map[string]any {
	return map[string]any{
		"id":           user.ID,
		"name":         user.Name,
		"display_name": user.DisplayName,
		"role":         user.Role,
	}
}

func (s *Server) handleHealth(w http.ResponseWriter, r *http.Request) {
	ctx, cancel := context.WithTimeout(r.Context(), 2*time.Second)
	defer cancel()
	if err := s.store.Ping(ctx); err != nil {
		slog.Error("health check database ping failed", "error", err)
		writeError(w, http.StatusServiceUnavailable, "db_unavailable",
			"database is not available")
		return
	}
	writeOK(w, map[string]any{
		"status":    "ok",
		"component": "control-plane",
		"version":   s.cfg.Version,
		"build_id":  s.cfg.BuildID,
		"db":        "ok",
		"uptime_s":  int64(time.Since(s.startedAt).Seconds()),
		"session_ttl_hours": int64(s.cfg.SessionTTL.Hours()),
	})
}

type loginRequest struct {
	Name string `json:"name"`
	Pass string `json:"pass"`
}

func (s *Server) handleLogin(w http.ResponseWriter, r *http.Request) {
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request loginRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	if request.Name == "" || request.Pass == "" {
		s.recordAudit(r.Context(), request.Name, "login_failed", clientIP(r))
		writeError(w, http.StatusUnauthorized, "invalid_credentials",
			"invalid name or password")
		return
	}
	user, err := s.store.FindUserByName(r.Context(), request.Name)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			s.recordAudit(r.Context(), request.Name, "login_failed", clientIP(r))
			writeError(w, http.StatusUnauthorized, "invalid_credentials",
				"invalid name or password")
			return
		}
		slog.Error("login lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not complete login")
		return
	}
	if !auth.VerifyPassword(user.PasswordHash, request.Pass) {
		s.recordAudit(r.Context(), user.Name, "login_failed", clientIP(r))
		writeError(w, http.StatusUnauthorized, "invalid_credentials",
			"invalid name or password")
		return
	}
	rawToken, tokenHash, err := auth.NewSessionToken()
	if err != nil {
		slog.Error("session token generation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create session")
		return
	}
	expiresAt := time.Now().UTC().Add(s.cfg.SessionTTL)
	if err := s.store.CreateSession(r.Context(), user.ID, tokenHash, expiresAt, clientIP(r), r.UserAgent()); err != nil {
		slog.Error("session creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "login_success", clientIP(r))
	writeOK(w, map[string]any{
		"token":      rawToken,
		"token_type": "Bearer",
		"expires_at": expiresAt.Format(time.RFC3339),
		"user":       userPayload(user),
	})
}

func (s *Server) authenticate(w http.ResponseWriter, r *http.Request) (store.User, string, bool) {
	header := r.Header.Get("Authorization")
	if !strings.HasPrefix(header, "Bearer ") {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid bearer token")
		return store.User{}, "", false
	}
	rawToken := strings.TrimSpace(strings.TrimPrefix(header, "Bearer "))
	if rawToken == "" {
		writeError(w, http.StatusUnauthorized, "unauthorized",
			"missing or invalid bearer token")
		return store.User{}, "", false
	}
	tokenHash := auth.HashToken(rawToken)
	user, err := s.store.FindSessionUser(r.Context(), tokenHash)
	if err != nil {
		if errors.Is(err, store.ErrSessionNotFound) {
			writeError(w, http.StatusUnauthorized, "unauthorized",
				"session is invalid or expired")
			return store.User{}, "", false
		}
		slog.Error("session lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not verify session")
		return store.User{}, "", false
	}
	if err := s.store.TouchSession(r.Context(), tokenHash); err != nil {
		slog.Warn("could not refresh session activity", "error", err)
	}
	return user, tokenHash, true
}

func (s *Server) handleMe(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	writeOK(w, userPayload(user))
}

func (s *Server) handleLogout(w http.ResponseWriter, r *http.Request) {
	user, tokenHash, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if err := s.store.DeleteSession(r.Context(), tokenHash); err != nil {
		slog.Error("session deletion failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not close session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "logout", clientIP(r))
	writeOK(w, map[string]any{"revoked": true})
}

func clientIP(r *http.Request) string {
	if forwarded := strings.TrimSpace(r.Header.Get("X-Forwarded-For")); forwarded != "" {
		if comma := strings.IndexByte(forwarded, ','); comma >= 0 {
			forwarded = strings.TrimSpace(forwarded[:comma])
		}
		if forwarded != "" {
			return forwarded
		}
	}
	host := r.RemoteAddr
	if colon := strings.LastIndexByte(host, ':'); colon > 0 {
		host = host[:colon]
	}
	return host
}

func (s *Server) recordAudit(ctx context.Context, userName, event, ip string) {
	if err := s.store.RecordLoginEvent(ctx, userName, event, ip); err != nil {
		slog.Warn("could not record audit event", "event", event, "error", err)
	}
}

func (s *Server) handleUsers(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.authenticate(w, r); !ok {
		return
	}
	users, err := s.store.ListUsers(r.Context())
	if err != nil {
		slog.Error("listing users failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list users")
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list sessions")
		return
	}
	active := make(map[string]int, len(users))
	for _, session := range sessions {
		active[session.UserName]++
	}
	payload := make([]map[string]any, 0, len(users))
	for _, user := range users {
		payload = append(payload, map[string]any{
			"id":              user.ID,
			"name":            user.Name,
			"display_name":    user.DisplayName,
			"role":            user.Role,
			"created_at":      user.CreatedAt.Format(time.RFC3339),
			"active_sessions": active[user.Name],
		})
	}
	writeOK(w, map[string]any{"users": payload})
}

type createUserRequest struct {
	Name        string `json:"name"`
	DisplayName string `json:"display_name"`
	Role        string `json:"role"`
	Password    string `json:"password"`
}

func validUserName(name string) bool {
	if len(name) < 2 || len(name) > 32 {
		return false
	}
	for _, character := range name {
		switch {
		case character >= 'a' && character <= 'z',
			character >= 'A' && character <= 'Z',
			character >= '0' && character <= '9',
			character == '.', character == '_', character == '-':
		default:
			return false
		}
	}
	return true
}

func (s *Server) handleCreateUser(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request createUserRequest
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	request.Name = strings.TrimSpace(request.Name)
	request.DisplayName = strings.TrimSpace(request.DisplayName)
	request.Role = strings.TrimSpace(request.Role)
	if !validUserName(request.Name) {
		writeError(w, http.StatusUnprocessableEntity, "invalid_name",
			"account name must be 2-32 characters of letters, digits, dot, underscore or hyphen")
		return
	}
	if request.DisplayName == "" {
		request.DisplayName = request.Name
	}
	if len([]rune(request.DisplayName)) > 40 {
		writeError(w, http.StatusUnprocessableEntity, "invalid_display_name",
			"display name must be at most 40 characters")
		return
	}
	if request.Role == "" {
		request.Role = "admin"
	}
	if request.Role != "admin" {
		writeError(w, http.StatusUnprocessableEntity, "invalid_role",
			"only the admin role is supported in this version")
		return
	}
	if _, err := s.store.FindUserByName(r.Context(), request.Name); err == nil {
		writeError(w, http.StatusConflict, "user_exists",
			"an account with this name already exists")
		return
	} else if !errors.Is(err, store.ErrUserNotFound) {
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create user")
		return
	}
	hash, err := auth.HashPassword(request.Password)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "weak_password",
			"password must be 8-72 characters")
		return
	}
	user, err := s.store.CreateUser(r.Context(), request.Name, request.DisplayName, request.Role, hash)
	if err != nil {
		slog.Error("user creation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not create user")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "user_created", clientIP(r))
	writeOK(w, map[string]any{
		"id":           user.ID,
		"name":         user.Name,
		"display_name": user.DisplayName,
		"role":         user.Role,
		"created_at":   user.CreatedAt.Format(time.RFC3339),
	})
}

func (s *Server) handleResetPassword(w http.ResponseWriter, r *http.Request) {
	actor, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	userID := path.Base(r.PathValue("id"))
	if userID == "" || userID == "." || userID == "/" {
		writeError(w, http.StatusBadRequest, "invalid_request", "user id is required")
		return
	}
	target, err := s.store.FindUserByID(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			writeError(w, http.StatusNotFound, "not_found", "user not found")
			return
		}
		slog.Error("user lookup failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not reset password")
		return
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64*1024)
	var request struct {
		Password string `json:"password"`
	}
	if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
		writeError(w, http.StatusBadRequest, "invalid_json",
			"request body must be valid JSON")
		return
	}
	hash, err := auth.HashPassword(request.Password)
	if err != nil {
		writeError(w, http.StatusUnprocessableEntity, "weak_password",
			"password must be 8-72 characters")
		return
	}
	if err := s.store.UpdateUserPassword(r.Context(), target.ID, hash); err != nil {
		slog.Error("password reset failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not reset password")
		return
	}
	s.recordAudit(r.Context(), actor.Name, "password_reset", clientIP(r))
	writeOK(w, map[string]any{"reset": true, "user": target.Name})
}

func (s *Server) handleSessions(w http.ResponseWriter, r *http.Request) {
	_, tokenHash, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list sessions")
		return
	}
	currentID := auth.SessionPublicID(tokenHash)
	payload := make([]map[string]any, 0, len(sessions))
	current := make(map[string]any)
	for _, session := range sessions {
		entry := map[string]any{
			"id":           session.PublicID,
			"user_name":    session.UserName,
			"display_name": session.DisplayName,
			"role":         session.Role,
			"ip":           session.IP,
			"user_agent":   session.UserAgent,
			"created_at":   session.CreatedAt.Format(time.RFC3339),
			"expires_at":   session.ExpiresAt.Format(time.RFC3339),
			"last_seen_at": session.LastSeenAt.Format(time.RFC3339),
			"current":      session.PublicID == currentID,
		}
		if session.PublicID == currentID {
			current = entry
		} else {
			payload = append(payload, entry)
		}
	}
	if len(current) > 0 {
		payload = append([]map[string]any{current}, payload...)
	}
	writeOK(w, map[string]any{"sessions": payload})
}

func (s *Server) handleRevokeSession(w http.ResponseWriter, r *http.Request) {
	user, _, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	publicID := path.Base(r.PathValue("id"))
	if publicID == "" || publicID == "." || publicID == "/" {
		writeError(w, http.StatusBadRequest, "invalid_request", "session id is required")
		return
	}
	sessions, err := s.store.ListSessions(r.Context())
	if err != nil {
		slog.Error("listing sessions failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not revoke session")
		return
	}
	target := ""
	for _, session := range sessions {
		if session.PublicID == publicID {
			target = session.TokenHash
			break
		}
	}
	if target == "" {
		writeError(w, http.StatusNotFound, "not_found", "session not found")
		return
	}
	if err := s.store.DeleteSession(r.Context(), target); err != nil {
		slog.Error("session revoke failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not revoke session")
		return
	}
	s.recordAudit(r.Context(), user.Name, "session_revoked", clientIP(r))
	writeOK(w, map[string]any{"revoked": true, "id": publicID})
}

func (s *Server) handleAudit(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.authenticate(w, r); !ok {
		return
	}
	limit := 50
	if raw := strings.TrimSpace(r.URL.Query().Get("limit")); raw != "" {
		if parsed, err := strconv.Atoi(raw); err == nil {
			limit = parsed
		}
	}
	events, err := s.store.ListLoginEvents(r.Context(), limit)
	if err != nil {
		slog.Error("listing audit events failed", "error", err)
		writeError(w, http.StatusInternalServerError, "internal_error",
			"could not list audit events")
		return
	}
	payload := make([]map[string]any, 0, len(events))
	for _, event := range events {
		payload = append(payload, map[string]any{
			"id":         event.ID,
			"user_name":  event.UserName,
			"event":      event.Event,
			"ip":         event.IP,
			"created_at": event.CreatedAt.Format(time.RFC3339),
		})
	}
	writeOK(w, map[string]any{"events": payload})
}

func (s *Server) handleAPINotFound(w http.ResponseWriter, r *http.Request) {
	writeError(w, http.StatusNotFound, "not_found", "API endpoint not found")
}

func (s *Server) handleStatic(w http.ResponseWriter, r *http.Request) {
	if strings.HasPrefix(r.URL.Path, "/assets/") {
		s.serveAsset(w, r)
		return
	}
	if r.URL.Path == "/" || r.URL.Path == "/index.html" ||
		!strings.Contains(path.Base(r.URL.Path), ".") {
		s.serveIndex(w, r)
		return
	}
	s.serveRootFileOrIndex(w, r)
}

func (s *Server) serveIndex(w http.ResponseWriter, _ *http.Request) {
	indexPath := filepath.Join(s.cfg.WebRoot, "index.html")
	content, err := os.ReadFile(indexPath)
	if err != nil {
		writeError(w, http.StatusNotFound, "web_not_found",
			"web/index.html is not available")
		return
	}
	// Static asset URLs are not content-hashed, so stamp the build id onto the
	// CSS/JS links. Browsers that cached an older deployment then fetch the new
	// bundle instead of pairing stale CSS/JS with fresh HTML.
	version := url.QueryEscape(s.cfg.BuildID)
	if version == "" {
		version = url.QueryEscape(s.cfg.Version)
	}
	if version != "" {
		html := string(content)
		html = strings.ReplaceAll(html, `"/assets/app.css"`, `"/assets/app.css?v=`+version+`"`)
		html = strings.ReplaceAll(html, `"/assets/app.js"`, `"/assets/app.js?v=`+version+`"`)
		content = []byte(html)
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(content)
}

func (s *Server) serveAsset(w http.ResponseWriter, r *http.Request) {
	relative := strings.TrimPrefix(r.URL.Path, "/assets/")
	if relative == "" || strings.Contains(relative, "..") ||
		strings.Contains(relative, "\\") || strings.HasPrefix(relative, "/") {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	clean := path.Clean(relative)
	if clean == "." || clean == ".." || strings.HasPrefix(clean, "../") {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	fullPath := filepath.Join(s.cfg.WebRoot, "assets", filepath.FromSlash(clean))
	info, err := os.Stat(fullPath)
	if err != nil || !info.Mode().IsRegular() {
		writeError(w, http.StatusNotFound, "not_found", "asset not found")
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	http.ServeFile(w, r, fullPath)
}

func (s *Server) serveRootFileOrIndex(w http.ResponseWriter, r *http.Request) {
	relative := strings.TrimPrefix(r.URL.Path, "/")
	if relative == "" || strings.Contains(relative, "..") ||
		strings.Contains(relative, "\\") || strings.HasPrefix(relative, "/") {
		writeError(w, http.StatusNotFound, "not_found", "file not found")
		return
	}
	fullPath := filepath.Join(s.cfg.WebRoot, filepath.FromSlash(relative))
	info, err := os.Stat(fullPath)
	if err == nil && info.Mode().IsRegular() {
		w.Header().Set("Cache-Control", "no-store")
		http.ServeFile(w, r, fullPath)
		return
	}
	s.serveIndex(w, r)
}
