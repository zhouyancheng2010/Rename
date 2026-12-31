package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/config"
	"renamehub.local/control-plane/internal/httpapi"
	"renamehub.local/control-plane/internal/store"
)

var (
	version = "0.1.0"
	buildID = "dev"
)

func runHealthcheck(url string) int {
	client := http.Client{Timeout: 5 * time.Second}
	response, err := client.Get(url)
	if err != nil {
		fmt.Fprintln(os.Stderr, "healthcheck failed:", err)
		return 1
	}
	defer response.Body.Close()
	if response.StatusCode < 200 || response.StatusCode >= 300 {
		fmt.Fprintf(os.Stderr, "healthcheck failed: HTTP %d\n", response.StatusCode)
		return 1
	}
	return 0
}

func openStoreWithRetry(ctx context.Context, logger *slog.Logger, databaseURL string) (*store.Store, error) {
	deadline := time.Now().Add(30 * time.Second)
	for {
		attemptCtx, cancel := context.WithTimeout(ctx, 5*time.Second)
		database, err := store.Open(attemptCtx, databaseURL)
		cancel()
		if err == nil {
			return database, nil
		}
		if time.Now().After(deadline) {
			return nil, err
		}
		logger.Warn("database is not ready; retrying", "error", err, "retry_in", "1s")
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-time.After(time.Second):
		}
	}
}

// loadClientCAPool reads a PEM CA bundle used to verify agent client
// certificates. An empty path returns (nil, nil).
func loadClientCAPool(path string) (*x509.CertPool, error) {
	trimmed := strings.TrimSpace(path)
	if trimmed == "" {
		return nil, nil
	}
	pemBytes, err := os.ReadFile(trimmed)
	if err != nil {
		return nil, fmt.Errorf("read client CA file %q: %w", trimmed, err)
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(pemBytes) {
		return nil, fmt.Errorf("client CA file %q does not contain a valid PEM certificate", trimmed)
	}
	return pool, nil
}

func runResetPassword(ctx context.Context, database *store.Store, name, password string) int {
	name = strings.TrimSpace(name)
	if name == "" {
		fmt.Fprintln(os.Stderr, "reset-password: account name is required")
		return 2
	}
	if password == "" {
		fmt.Fprintln(os.Stderr, "reset-password: provide -new-password or set RH_NEW_PASSWORD")
		return 2
	}
	user, err := database.FindUserByName(ctx, name)
	if err != nil {
		if errors.Is(err, store.ErrUserNotFound) {
			fmt.Fprintf(os.Stderr, "reset-password: account %q was not found\n", name)
			return 1
		}
		fmt.Fprintln(os.Stderr, "reset-password: could not look up account:", err)
		return 1
	}
	hash, err := auth.HashPassword(password)
	if err != nil {
		fmt.Fprintln(os.Stderr, "reset-password:", err)
		return 2
	}
	if err := database.UpdateUserPassword(ctx, user.ID, hash); err != nil {
		fmt.Fprintln(os.Stderr, "reset-password: could not update password:", err)
		return 1
	}
	if err := database.ClearLoginFailures(ctx, user.Name); err != nil {
		fmt.Fprintln(os.Stderr, "reset-password: could not clear login failures:", err)
	}
	if err := database.DeleteUserSessions(ctx, user.ID); err != nil {
		fmt.Fprintln(os.Stderr, "reset-password: could not revoke sessions:", err)
	}
	fmt.Printf("password reset for %s\n", user.Name)
	return 0
}

func run() int {
	healthcheckURL := flag.String("healthcheck", "", "check a URL and exit")
	showVersion := flag.Bool("version", false, "print the version and exit")
	resetPasswordUser := flag.String("reset-password", "", "reset the password for this account and exit")
	newPassword := flag.String("new-password", "", "new password for -reset-password (or RH_NEW_PASSWORD)")
	flag.Parse()

	if *showVersion {
		fmt.Printf("%s %s (%s)\n", "RenameHub Control Plane", version, buildID)
		return 0
	}
	if *healthcheckURL != "" {
		return runHealthcheck(*healthcheckURL)
	}

	logger := slog.New(slog.NewJSONHandler(os.Stdout, nil))
	slog.SetDefault(logger)

	cfg, err := config.Load()
	if err != nil {
		logger.Error("configuration error", "error", err)
		return 1
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	database, err := openStoreWithRetry(ctx, logger, cfg.DatabaseURL)
	if err != nil {
		logger.Error("database connection failed", "error", err)
		return 1
	}
	defer database.Close()

	migrationCtx, cancelMigration := context.WithTimeout(ctx, 20*time.Second)
	err = database.Migrate(migrationCtx)
	cancelMigration()
	if err != nil {
		logger.Error("database migration failed", "error", err)
		return 1
	}

	if *resetPasswordUser != "" {
		password := *newPassword
		if password == "" {
			password = os.Getenv("RH_NEW_PASSWORD")
		}
		return runResetPassword(ctx, database, *resetPasswordUser, password)
	}

	bootstrapCtx, cancelBootstrap := context.WithTimeout(ctx, 20*time.Second)
	userCount, countErr := database.CountUsers(bootstrapCtx)
	if countErr != nil {
		cancelBootstrap()
		logger.Error("could not count users", "error", countErr)
		return 1
	}
	adminCount, adminErr := database.CountAdmins(bootstrapCtx)
	if adminErr != nil {
		cancelBootstrap()
		logger.Error("could not count administrators", "error", adminErr)
		return 1
	}
	if adminCount == 0 && userCount > 0 {
		cancelBootstrap()
		logger.Error("no administrator account exists; restore an admin account or reset the database before starting")
		return 1
	}
	if adminCount == 0 {
		if cfg.BootstrapAdminPassword == "" {
			cancelBootstrap()
			logger.Error("no users exist and RH_BOOTSTRAP_ADMIN_PASSWORD is not set")
			return 1
		}
		passwordHash, hashErr := auth.HashPassword(cfg.BootstrapAdminPassword)
		if hashErr != nil {
			cancelBootstrap()
			logger.Error("bootstrap admin password is invalid", "error", hashErr)
			return 1
		}
		if _, createErr := database.CreateUser(
			bootstrapCtx,
			cfg.BootstrapAdminName,
			cfg.BootstrapAdminDisplay,
			"admin",
			passwordHash,
		); createErr != nil {
			cancelBootstrap()
			logger.Error("could not create bootstrap admin", "error", createErr)
			return 1
		}
		logger.Info("bootstrap admin created", "name", cfg.BootstrapAdminName)
	}
	cancelBootstrap()

	webRoot, err := filepath.Abs(cfg.WebRoot)
	if err != nil {
		logger.Error("web root path is invalid", "error", err)
		return 1
	}
	if _, statErr := os.Stat(filepath.Join(webRoot, "index.html")); statErr != nil {
		logger.Warn("web root does not contain index.html", "web_root", webRoot)
	}
	backupDir := cfg.BackupDir
	if absoluteBackupDir, absErr := filepath.Abs(backupDir); absErr == nil {
		backupDir = absoluteBackupDir
	}

	// --- agent mTLS: CA bundle + optional TLS listener ----------------------
	// RH_AGENT_MTLS_CA_FILE verifies certificates forwarded by a reverse proxy;
	// RH_TLS_CLIENT_CA verifies certificates on the Go TLS listener and is also
	// used as a fallback for the proxy header.
	agentCAFile := cfg.AgentMTLSClientCAFile
	if agentCAFile == "" {
		agentCAFile = cfg.TLSClientCAFile
	}
	agentClientCAs, caErr := loadClientCAPool(agentCAFile)
	if caErr != nil {
		logger.Error("could not load agent mTLS client CA", "error", caErr)
		return 1
	}
	var tlsConfig *tls.Config
	if cfg.TLSCertFile != "" && cfg.TLSKeyFile != "" {
		certificate, certErr := tls.LoadX509KeyPair(cfg.TLSCertFile, cfg.TLSKeyFile)
		if certErr != nil {
			logger.Error("could not load TLS certificate/key", "error", certErr)
			return 1
		}
		tlsConfig = &tls.Config{
			MinVersion:   tls.VersionTLS12,
			Certificates: []tls.Certificate{certificate},
		}
		if cfg.TLSClientCAFile != "" {
			listenerCAs, listenerErr := loadClientCAPool(cfg.TLSClientCAFile)
			if listenerErr != nil {
				logger.Error("could not load TLS client CA", "error", listenerErr)
				return 1
			}
			// Verify any client certificate that is presented; whether an agent
			// request must present one is enforced per request (agent binding /
			// RH_AGENT_MTLS_REQUIRED), so user sessions can still use HTTPS
			// without a client certificate.
			tlsConfig.ClientCAs = listenerCAs
			tlsConfig.ClientAuth = tls.VerifyClientCertIfGiven
		}
	}

	api := httpapi.New(database, httpapi.Config{
		WebRoot:               webRoot,
		Version:               version,
		BuildID:               buildID,
		SessionTTL:            cfg.SessionTTL,
		LoginMaxFailures:      cfg.LoginMaxFailures,
		LoginLockDuration:     cfg.LoginLockDuration,
		AgentRegistrationTTL:  cfg.AgentRegistrationTTL,
		AllowSelfRegistration: cfg.AllowSelfRegistration,
		BackupDir:             backupDir,
		LicenseHMACSecret:     cfg.LicenseHMACSecret,
		LicenseEd25519PublicKey: cfg.LicenseEd25519PublicKey,
		MFAIssuer:             cfg.MFAIssuer,
		MFAChallengeTTL:       cfg.MFAChallengeTTL,
		MFAEncryptionKey:      cfg.MFAEncryptionKey,
		MFARequiredRoles:      cfg.MFARequiredRoles,
		SSOExchangeTTL:        cfg.SSOExchangeTTL,
		WebAuthnEnabled:       cfg.WebAuthnEnabled,
		WebAuthnRPID:          cfg.WebAuthnRPID,
		WebAuthnRPName:        cfg.WebAuthnRPName,
		WebAuthnOrigins:       cfg.WebAuthnOrigins,
		WebAuthnChallengeTTL:  cfg.WebAuthnChallengeTTL,
		AgentMTLSRequired:     cfg.AgentMTLSRequired,
		AgentMTLSClientCAs:    agentClientCAs,
		AgentMTLSProxyHeader:  cfg.AgentMTLSProxyHeader,
		AgentMTLSTrustedProxies: cfg.AgentMTLSTrustedProxies,
		AgentClockSkew:        cfg.AgentClockSkew,
		AgentHeartbeatInterval: cfg.AgentHeartbeatInterval,
	})
	server := &http.Server{
		Addr:              cfg.HTTPAddr,
		Handler:           api,
		TLSConfig:         tlsConfig,
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Second,
		WriteTimeout:      30 * time.Second,
		IdleTimeout:       60 * time.Second,
	}

	errorChannel := make(chan error, 1)
	go func() {
		logger.Info("control plane listening", "addr", cfg.HTTPAddr, "version", version,
			"build_id", buildID, "login_max_failures", cfg.LoginMaxFailures,
			"login_lock_minutes", int(cfg.LoginLockDuration.Minutes()),
			"agent_registration_ttl_hours", int(cfg.AgentRegistrationTTL.Hours()),
			"registration_enabled", cfg.AllowSelfRegistration,
			"backup_dir", backupDir,
			"license_verification_configured", cfg.LicenseHMACSecret != "" || cfg.LicenseEd25519PublicKey != "",
			"mfa_secret_encryption_configured", cfg.MFAEncryptionKey != "",
			"mfa_required_roles", strings.Join(cfg.MFARequiredRoles, ","),
			"sso_exchange_ttl_seconds", int(cfg.SSOExchangeTTL.Seconds()),
			"webauthn_enabled", cfg.WebAuthnEnabled,
			"webauthn_rp_id", cfg.WebAuthnRPID,
			"webauthn_rp_name", cfg.WebAuthnRPName,
			"tls_enabled", tlsConfig != nil,
			"agent_mtls_required", cfg.AgentMTLSRequired,
			"agent_mtls_proxy_header", cfg.AgentMTLSProxyHeader,
			"agent_clock_skew_seconds", int(cfg.AgentClockSkew.Seconds()))
		if tlsConfig != nil {
			errorChannel <- server.ListenAndServeTLS(cfg.TLSCertFile, cfg.TLSKeyFile)
			return
		}
		errorChannel <- server.ListenAndServe()
	}()

	select {
	case serverErr := <-errorChannel:
		if serverErr != nil && !errors.Is(serverErr, http.ErrServerClosed) {
			logger.Error("http server failed", "error", serverErr)
			return 1
		}
	case <-ctx.Done():
		shutdownCtx, cancelShutdown := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancelShutdown()
		if shutdownErr := server.Shutdown(shutdownCtx); shutdownErr != nil {
			logger.Error("graceful shutdown failed", "error", shutdownErr)
			return 1
		}
	}
	return 0
}

func main() {
	os.Exit(run())
}
