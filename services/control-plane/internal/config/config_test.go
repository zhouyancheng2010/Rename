package config

import (
	"testing"
	"time"
)

func TestLoadDefaults(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	for _, name := range []string{
		"RH_SESSION_TTL_HOURS",
		"RH_LOGIN_MAX_FAILURES",
		"RH_LOGIN_LOCK_MINUTES",
		"RH_AGENT_REGISTRATION_TTL_HOURS",
		"RH_ALLOW_SELF_REGISTRATION",
		"RH_MFA_ENCRYPTION_KEY",
		"RH_MFA_REQUIRED_ROLES",
		"RH_SSO_EXCHANGE_TTL_SECONDS",
	} {
		t.Setenv(name, "")
	}
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load returned error: %v", err)
	}
	if cfg.SessionTTL != 168*time.Hour {
		t.Fatalf("unexpected session TTL: %v", cfg.SessionTTL)
	}
	if cfg.LoginMaxFailures != 5 {
		t.Fatalf("unexpected login max failures: %d", cfg.LoginMaxFailures)
	}
	if cfg.LoginLockDuration != 15*time.Minute {
		t.Fatalf("unexpected login lock duration: %v", cfg.LoginLockDuration)
	}
	if cfg.AgentRegistrationTTL != 24*time.Hour {
		t.Fatalf("unexpected agent registration TTL: %v", cfg.AgentRegistrationTTL)
	}
	if cfg.AllowSelfRegistration {
		t.Fatal("self-registration should be disabled by default")
	}
}

func TestLoadCustomSecuritySettings(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	t.Setenv("RH_LOGIN_MAX_FAILURES", "7")
	t.Setenv("RH_LOGIN_LOCK_MINUTES", "30")
	t.Setenv("RH_AGENT_REGISTRATION_TTL_HOURS", "48")
	t.Setenv("RH_ALLOW_SELF_REGISTRATION", "true")
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load returned error: %v", err)
	}
	if cfg.LoginMaxFailures != 7 {
		t.Fatalf("unexpected login max failures: %d", cfg.LoginMaxFailures)
	}
	if cfg.LoginLockDuration != 30*time.Minute {
		t.Fatalf("unexpected login lock duration: %v", cfg.LoginLockDuration)
	}
	if cfg.AgentRegistrationTTL != 48*time.Hour {
		t.Fatalf("unexpected agent registration TTL: %v", cfg.AgentRegistrationTTL)
	}
	if !cfg.AllowSelfRegistration {
		t.Fatal("RH_ALLOW_SELF_REGISTRATION=true should enable self-registration")
	}
}

func TestLoadRejectsInvalidSecuritySettings(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	cases := []struct {
		name  string
		value string
	}{
		{"RH_LOGIN_MAX_FAILURES", "0"},
		{"RH_LOGIN_MAX_FAILURES", "abc"},
		{"RH_LOGIN_MAX_FAILURES", "101"},
		{"RH_LOGIN_LOCK_MINUTES", "0"},
		{"RH_LOGIN_LOCK_MINUTES", "-5"},
		{"RH_AGENT_REGISTRATION_TTL_HOURS", "0"},
		{"RH_AGENT_REGISTRATION_TTL_HOURS", "9000"},
	}
	for _, testCase := range cases {
		t.Run(testCase.name+"="+testCase.value, func(t *testing.T) {
			t.Setenv(testCase.name, testCase.value)
			if _, err := Load(); err == nil {
				t.Fatalf("expected %s=%s to be rejected", testCase.name, testCase.value)
			}
		})
	}
}

func TestLoadRequiresDatabaseURL(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "")
	if _, err := Load(); err == nil {
		t.Fatal("expected missing database URL to be rejected")
	}
}

func TestLoadMFAAndSSOSettings(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	for _, name := range []string{"RH_MFA_ENCRYPTION_KEY", "RH_MFA_REQUIRED_ROLES", "RH_SSO_EXCHANGE_TTL_SECONDS"} {
		t.Setenv(name, "")
	}
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load defaults: %v", err)
	}
	if cfg.MFAEncryptionKey != "" || len(cfg.MFARequiredRoles) != 0 {
		t.Fatalf("MFA encryption/enforcement must default to off: %+v", cfg)
	}
	if cfg.SSOExchangeTTL != 120*time.Second {
		t.Fatalf("unexpected default SSO exchange TTL: %v", cfg.SSOExchangeTTL)
	}

	t.Setenv("RH_MFA_ENCRYPTION_KEY", "0123456789abcdef0123456789abcdef")
	t.Setenv("RH_MFA_REQUIRED_ROLES", "admin, auditor")
	t.Setenv("RH_SSO_EXCHANGE_TTL_SECONDS", "60")
	cfg, err = Load()
	if err != nil {
		t.Fatalf("Load custom: %v", err)
	}
	if cfg.MFAEncryptionKey == "" || len(cfg.MFARequiredRoles) != 2 ||
		cfg.MFARequiredRoles[0] != "admin" || cfg.MFARequiredRoles[1] != "auditor" {
		t.Fatalf("unexpected MFA settings: %+v", cfg)
	}
	if cfg.SSOExchangeTTL != 60*time.Second {
		t.Fatalf("unexpected SSO exchange TTL: %v", cfg.SSOExchangeTTL)
	}

	t.Setenv("RH_MFA_REQUIRED_ROLES", "superuser")
	if _, err := Load(); err == nil {
		t.Fatal("unsupported MFA role should be rejected")
	}
	t.Setenv("RH_MFA_REQUIRED_ROLES", "all")
	t.Setenv("RH_MFA_ENCRYPTION_KEY", "short")
	if _, err := Load(); err == nil {
		t.Fatal("short MFA encryption key should be rejected")
	}
	t.Setenv("RH_MFA_ENCRYPTION_KEY", "")
	t.Setenv("RH_SSO_EXCHANGE_TTL_SECONDS", "5")
	if _, err := Load(); err == nil {
		t.Fatal("out-of-range SSO exchange TTL should be rejected")
	}
}

// clearRound3Env resets every environment variable introduced for WebAuthn,
// agent mTLS, clock skew and the TLS listener so tests are order independent.
func clearRound3Env(t *testing.T) {
	t.Helper()
	for _, name := range []string{
		"RH_WEBAUTHN_ENABLED", "RH_WEBAUTHN_RP_ID", "RH_WEBAUTHN_RP_NAME",
		"RH_WEBAUTHN_ORIGINS", "RH_WEBAUTHN_CHALLENGE_TTL_SECONDS",
		"RH_AGENT_MTLS_REQUIRED", "RH_AGENT_MTLS_CA_FILE", "RH_AGENT_MTLS_PROXY_HEADER",
		"RH_AGENT_MTLS_TRUSTED_PROXIES", "RH_AGENT_CLOCK_SKEW_SECONDS",
		"RH_AGENT_HEARTBEAT_INTERVAL_SECONDS", "RH_TLS_CERT", "RH_TLS_KEY", "RH_TLS_CLIENT_CA",
	} {
		t.Setenv(name, "")
	}
}

func TestLoadRound3SecurityDefaults(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	clearRound3Env(t)
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load defaults: %v", err)
	}
	if cfg.WebAuthnEnabled {
		t.Fatal("WebAuthn must be disabled by default")
	}
	if cfg.WebAuthnRPID != "" || cfg.WebAuthnRPName != "RenameHub" || len(cfg.WebAuthnOrigins) != 0 {
		t.Fatalf("unexpected WebAuthn defaults: %+v", cfg)
	}
	if cfg.WebAuthnChallengeTTL != 300*time.Second {
		t.Fatalf("unexpected WebAuthn challenge TTL: %v", cfg.WebAuthnChallengeTTL)
	}
	if cfg.AgentMTLSRequired || cfg.AgentMTLSProxyHeader != "" || cfg.AgentMTLSClientCAFile != "" {
		t.Fatalf("agent mTLS must be optional and unconfigured by default: %+v", cfg)
	}
	if cfg.AgentClockSkew != 300*time.Second || cfg.AgentHeartbeatInterval != 30*time.Second {
		t.Fatalf("unexpected agent clock defaults: skew=%v heartbeat=%v", cfg.AgentClockSkew, cfg.AgentHeartbeatInterval)
	}
	if cfg.TLSCertFile != "" || cfg.TLSKeyFile != "" || cfg.TLSClientCAFile != "" {
		t.Fatalf("TLS listener must be disabled by default: %+v", cfg)
	}
}

func TestLoadRound3CustomSecuritySettings(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	clearRound3Env(t)
	t.Setenv("RH_WEBAUTHN_ENABLED", "true")
	t.Setenv("RH_WEBAUTHN_RP_ID", "cp.example.com")
	t.Setenv("RH_WEBAUTHN_RP_NAME", "RenameHub Console")
	t.Setenv("RH_WEBAUTHN_ORIGINS", "https://cp.example.com, https://console.example.com/")
	t.Setenv("RH_WEBAUTHN_CHALLENGE_TTL_SECONDS", "120")
	t.Setenv("RH_AGENT_MTLS_REQUIRED", "1")
	t.Setenv("RH_AGENT_MTLS_CA_FILE", "/etc/renamehub/agent-ca.pem")
	t.Setenv("RH_AGENT_MTLS_PROXY_HEADER", "X-SSL-Client-Cert")
	t.Setenv("RH_AGENT_MTLS_TRUSTED_PROXIES", "10.0.0.0/8, 127.0.0.1, ::1")
	t.Setenv("RH_AGENT_CLOCK_SKEW_SECONDS", "90")
	t.Setenv("RH_AGENT_HEARTBEAT_INTERVAL_SECONDS", "15")
	t.Setenv("RH_TLS_CERT", "/etc/renamehub/tls.crt")
	t.Setenv("RH_TLS_KEY", "/etc/renamehub/tls.key")
	t.Setenv("RH_TLS_CLIENT_CA", "/etc/renamehub/agent-ca.pem")
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load custom: %v", err)
	}
	if !cfg.WebAuthnEnabled || cfg.WebAuthnRPID != "cp.example.com" || cfg.WebAuthnRPName != "RenameHub Console" {
		t.Fatalf("unexpected WebAuthn settings: %+v", cfg)
	}
	if len(cfg.WebAuthnOrigins) != 2 || cfg.WebAuthnOrigins[0] != "https://cp.example.com" || cfg.WebAuthnOrigins[1] != "https://console.example.com" {
		t.Fatalf("origins must be normalised (trailing slash removed): %v", cfg.WebAuthnOrigins)
	}
	if cfg.WebAuthnChallengeTTL != 120*time.Second {
		t.Fatalf("unexpected challenge TTL: %v", cfg.WebAuthnChallengeTTL)
	}
	if !cfg.AgentMTLSRequired || cfg.AgentMTLSClientCAFile != "/etc/renamehub/agent-ca.pem" ||
		cfg.AgentMTLSProxyHeader != "X-SSL-Client-Cert" || len(cfg.AgentMTLSTrustedProxies) != 3 {
		t.Fatalf("unexpected agent mTLS settings: %+v", cfg)
	}
	if cfg.AgentClockSkew != 90*time.Second || cfg.AgentHeartbeatInterval != 15*time.Second {
		t.Fatalf("unexpected agent clock settings: skew=%v heartbeat=%v", cfg.AgentClockSkew, cfg.AgentHeartbeatInterval)
	}
	if cfg.TLSCertFile == "" || cfg.TLSKeyFile == "" || cfg.TLSClientCAFile == "" {
		t.Fatalf("TLS listener settings were not loaded: %+v", cfg)
	}
}

func TestLoadRound3Validation(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	cases := []struct {
		name  string
		env   map[string]string
		label string
	}{
		{"invalid origin", map[string]string{"RH_WEBAUTHN_ORIGINS": "cp.example.com"}, "origin without scheme"},
		{"origin with path", map[string]string{"RH_WEBAUTHN_ORIGINS": "https://cp.example.com/app"}, "origin with path"},
		{"origin bad scheme", map[string]string{"RH_WEBAUTHN_ORIGINS": "ftp://cp.example.com"}, "non-http origin"},
		{"webauthn ttl too low", map[string]string{"RH_WEBAUTHN_CHALLENGE_TTL_SECONDS": "5"}, "challenge TTL below 30s"},
		{"webauthn ttl too high", map[string]string{"RH_WEBAUTHN_CHALLENGE_TTL_SECONDS": "99999"}, "challenge TTL above 1800s"},
		{"clock skew out of range", map[string]string{"RH_AGENT_CLOCK_SKEW_SECONDS": "4000"}, "clock skew above 3600s"},
		{"clock skew negative", map[string]string{"RH_AGENT_CLOCK_SKEW_SECONDS": "-1"}, "negative clock skew"},
		{"heartbeat too low", map[string]string{"RH_AGENT_HEARTBEAT_INTERVAL_SECONDS": "1"}, "heartbeat interval below 5s"},
		{"tls cert without key", map[string]string{"RH_TLS_CERT": "/etc/cert.pem"}, "cert without key"},
		{"tls key without cert", map[string]string{"RH_TLS_KEY": "/etc/key.pem"}, "key without cert"},
		{"mtls required without ca", map[string]string{"RH_AGENT_MTLS_REQUIRED": "1"}, "required mTLS without CA or proxy header"},
		{"proxy header without ca", map[string]string{"RH_AGENT_MTLS_PROXY_HEADER": "X-SSL-Client-Cert"}, "proxy header without CA"},
		{"trusted proxy invalid", map[string]string{"RH_AGENT_MTLS_TRUSTED_PROXIES": "not-an-ip"}, "invalid trusted proxy"},
	}
	for _, testCase := range cases {
		t.Run(testCase.label, func(t *testing.T) {
			clearRound3Env(t)
			for name, value := range testCase.env {
				t.Setenv(name, value)
			}
			if _, err := Load(); err == nil {
				t.Fatalf("expected %s to be rejected", testCase.label)
			}
		})
	}
}

func TestLoadRound3ClockSkewZeroDisablesValidation(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	clearRound3Env(t)
	t.Setenv("RH_AGENT_CLOCK_SKEW_SECONDS", "0")
	cfg, err := Load()
	if err != nil {
		t.Fatalf("Load: %v", err)
	}
	// Zero disables the check; the HTTP layer treats a negative duration as
	// "disabled" and a zero value as "use the 5m default".
	if cfg.AgentClockSkew >= 0 {
		t.Fatalf("RH_AGENT_CLOCK_SKEW_SECONDS=0 must map to a negative (disabled) duration, got %v", cfg.AgentClockSkew)
	}
}

func TestLoadRound3ProxyHeaderWithTLSClientCA(t *testing.T) {
	t.Setenv("RH_DATABASE_URL", "postgres://user:pass@127.0.0.1:5432/renamehub?sslmode=disable")
	clearRound3Env(t)
	t.Setenv("RH_AGENT_MTLS_REQUIRED", "true")
	t.Setenv("RH_AGENT_MTLS_PROXY_HEADER", "X-SSL-Client-Cert")
	t.Setenv("RH_TLS_CLIENT_CA", "/etc/renamehub/agent-ca.pem")
	cfg, err := Load()
	if err != nil {
		t.Fatalf("RH_TLS_CLIENT_CA should satisfy the proxy-header CA requirement: %v", err)
	}
	if !cfg.AgentMTLSRequired || cfg.AgentMTLSProxyHeader != "X-SSL-Client-Cert" {
		t.Fatalf("unexpected settings: %+v", cfg)
	}
}
