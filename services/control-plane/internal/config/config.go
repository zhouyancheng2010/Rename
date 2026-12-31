package config

import (
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/url"
	"os"
	"strconv"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/auth"
)

// Config contains the environment-driven server configuration.
type Config struct {
	HTTPAddr               string
	DatabaseURL            string
	WebRoot                string
	BootstrapAdminName     string
	BootstrapAdminDisplay  string
	BootstrapAdminPassword string
	SessionTTL             time.Duration
	LoginMaxFailures       int
	LoginLockDuration      time.Duration
	AgentRegistrationTTL   time.Duration
	AllowSelfRegistration  bool
	// BackupDir is the directory where metadata consistency backups are written.
	BackupDir string
	// LicenseHMACSecret / LicenseEd25519PublicKey configure offline license
	// verification. Both are optional; without a key license activation is
	// rejected while the rest of the control plane keeps working.
	LicenseHMACSecret       string
	LicenseEd25519PublicKey string
	// MFAIssuer is the issuer label shown in authenticator apps.
	MFAIssuer string
	// MFAChallengeTTL is how long a password-verified MFA challenge stays valid.
	MFAChallengeTTL time.Duration
	// MFAEncryptionKey encrypts TOTP seeds at rest (RH_MFA_ENCRYPTION_KEY).
	// Empty means plaintext storage, reported through the MFA API.
	MFAEncryptionKey string
	// MFARequiredRoles lists roles that must enroll MFA (RH_MFA_REQUIRED_ROLES;
	// "all" enforces it for every account). Empty disables enforcement.
	MFARequiredRoles []string
	// SSOExchangeTTL bounds the one-time SSO exchange code lifetime.
	SSOExchangeTTL time.Duration
	// WebAuthnEnabled turns on the WebAuthn/passkey registration and login
	// ceremonies (RH_WEBAUTHN_ENABLED). Disabled by default; when disabled the
	// WebAuthn endpoints return an explicit webauthn_disabled error.
	WebAuthnEnabled bool
	// WebAuthnRPID / WebAuthnRPName configure the relying party shown to
	// authenticators. An empty RP ID is derived from the request host.
	WebAuthnRPID   string
	WebAuthnRPName string
	// WebAuthnOrigins is the allow-list of expected origins (scheme://host[:port]).
	// Empty means the origin is derived from the request.
	WebAuthnOrigins []string
	// WebAuthnChallengeTTL bounds a registration/login challenge lifetime.
	WebAuthnChallengeTTL time.Duration
	// AgentMTLSRequired rejects agent API calls that do not present a verified
	// client certificate bound to the agent (RH_AGENT_MTLS_REQUIRED).
	AgentMTLSRequired bool
	// AgentMTLSClientCAFile is a PEM CA bundle used to verify client
	// certificates forwarded by a reverse proxy (RH_AGENT_MTLS_CA_FILE). The
	// TLS listener client CA (RH_TLS_CLIENT_CA) is used as a fallback.
	AgentMTLSClientCAFile string
	// AgentMTLSProxyHeader names the header a trusted reverse proxy uses to
	// forward the URL-encoded/PEM client certificate (e.g. X-SSL-Client-Cert).
	// Empty disables proxy-header certificate extraction.
	AgentMTLSProxyHeader string
	// AgentMTLSTrustedProxies restricts which peer IPs may supply the proxy
	// header (IP or CIDR, comma separated). Empty accepts any peer and logs a
	// warning at startup (only safe when the server is reachable exclusively
	// through the trusted proxy).
	AgentMTLSTrustedProxies []string
	// AgentClockSkew is the tolerated difference between an agent-supplied
	// timestamp and the server clock (RH_AGENT_CLOCK_SKEW_SECONDS). Zero
	// disables clock-skew validation.
	AgentClockSkew time.Duration
	// AgentHeartbeatInterval is the heartbeat cadence advertised to agents.
	AgentHeartbeatInterval time.Duration
	// TLS listener configuration (optional). TLSCertFile and TLSKeyFile enable
	// HTTPS; TLSClientCAFile enables optional client-certificate verification
	// on the TLS listener (RH_TLS_CERT / RH_TLS_KEY / RH_TLS_CLIENT_CA).
	TLSCertFile     string
	TLSKeyFile      string
	TLSClientCAFile string
}

func envOrDefault(name, fallback string) string {
	value := strings.TrimSpace(os.Getenv(name))
	if value == "" {
		return fallback
	}
	return value
}

// Load reads configuration from RH_* environment variables.
func Load() (Config, error) {
	cfg := Config{
		HTTPAddr:               envOrDefault("RH_HTTP_ADDR", "0.0.0.0:8080"),
		DatabaseURL:            strings.TrimSpace(os.Getenv("RH_DATABASE_URL")),
		WebRoot:                envOrDefault("RH_WEB_ROOT", "./web"),
		BootstrapAdminName:     envOrDefault("RH_BOOTSTRAP_ADMIN_NAME", "admin"),
		BootstrapAdminDisplay:  envOrDefault("RH_BOOTSTRAP_ADMIN_DISPLAY", "Administrator"),
		BootstrapAdminPassword: os.Getenv("RH_BOOTSTRAP_ADMIN_PASSWORD"),
		BackupDir:              envOrDefault("RH_BACKUP_DIR", "./backups"),
		LicenseHMACSecret:      strings.TrimSpace(os.Getenv("RH_LICENSE_HMAC_SECRET")),
		LicenseEd25519PublicKey: strings.TrimSpace(os.Getenv("RH_LICENSE_ED25519_PUBLIC_KEY")),
		MFAIssuer:              envOrDefault("RH_MFA_ISSUER", "RenameHub"),
		MFAEncryptionKey:       strings.TrimSpace(os.Getenv("RH_MFA_ENCRYPTION_KEY")),
		WebAuthnRPID:           strings.TrimSpace(os.Getenv("RH_WEBAUTHN_RP_ID")),
		WebAuthnRPName:         envOrDefault("RH_WEBAUTHN_RP_NAME", "RenameHub"),
		AgentMTLSClientCAFile:  strings.TrimSpace(os.Getenv("RH_AGENT_MTLS_CA_FILE")),
		AgentMTLSProxyHeader:   strings.TrimSpace(os.Getenv("RH_AGENT_MTLS_PROXY_HEADER")),
		TLSCertFile:            strings.TrimSpace(os.Getenv("RH_TLS_CERT")),
		TLSKeyFile:             strings.TrimSpace(os.Getenv("RH_TLS_KEY")),
		TLSClientCAFile:        strings.TrimSpace(os.Getenv("RH_TLS_CLIENT_CA")),
	}
	if cfg.DatabaseURL == "" {
		return Config{}, errors.New("RH_DATABASE_URL is required")
	}
	hoursValue := envOrDefault("RH_SESSION_TTL_HOURS", "168")
	hours, err := strconv.Atoi(hoursValue)
	if err != nil || hours <= 0 || hours > 24*366 {
		return Config{}, fmt.Errorf("RH_SESSION_TTL_HOURS must be a positive integer up to %d", 24*366)
	}
	cfg.SessionTTL = time.Duration(hours) * time.Hour

	maxFailures, err := envInt("RH_LOGIN_MAX_FAILURES", 5, 1, 100)
	if err != nil {
		return Config{}, err
	}
	cfg.LoginMaxFailures = maxFailures

	lockMinutes, err := envInt("RH_LOGIN_LOCK_MINUTES", 15, 1, 24*60)
	if err != nil {
		return Config{}, err
	}
	cfg.LoginLockDuration = time.Duration(lockMinutes) * time.Minute

	agentTTLHours, err := envInt("RH_AGENT_REGISTRATION_TTL_HOURS", 24, 1, 24*365)
	if err != nil {
		return Config{}, err
	}
	cfg.AgentRegistrationTTL = time.Duration(agentTTLHours) * time.Hour
	cfg.AllowSelfRegistration = envBool("RH_ALLOW_SELF_REGISTRATION", false)
	cfg.WebAuthnEnabled = envBool("RH_WEBAUTHN_ENABLED", false)
	cfg.AgentMTLSRequired = envBool("RH_AGENT_MTLS_REQUIRED", false)

	mfaChallengeSeconds, err := envInt("RH_MFA_CHALLENGE_TTL_SECONDS", 300, 30, 1800)
	if err != nil {
		return Config{}, err
	}
	cfg.MFAChallengeTTL = time.Duration(mfaChallengeSeconds) * time.Second

	ssoExchangeSeconds, err := envInt("RH_SSO_EXCHANGE_TTL_SECONDS", 120, 30, 600)
	if err != nil {
		return Config{}, err
	}
	cfg.SSOExchangeTTL = time.Duration(ssoExchangeSeconds) * time.Second

	webAuthnTTLSeconds, err := envInt("RH_WEBAUTHN_CHALLENGE_TTL_SECONDS", 300, 30, 1800)
	if err != nil {
		return Config{}, err
	}
	cfg.WebAuthnChallengeTTL = time.Duration(webAuthnTTLSeconds) * time.Second

	clockSkewSeconds, err := envInt("RH_AGENT_CLOCK_SKEW_SECONDS", 300, 0, 3600)
	if err != nil {
		return Config{}, err
	}
	if clockSkewSeconds == 0 {
		// Zero disables clock-skew validation; the HTTP layer treats a negative
		// duration as "disabled" and a zero value as "use the 5m default".
		cfg.AgentClockSkew = -time.Second
	} else {
		cfg.AgentClockSkew = time.Duration(clockSkewSeconds) * time.Second
	}

	heartbeatSeconds, err := envInt("RH_AGENT_HEARTBEAT_INTERVAL_SECONDS", 30, 5, 3600)
	if err != nil {
		return Config{}, err
	}
	cfg.AgentHeartbeatInterval = time.Duration(heartbeatSeconds) * time.Second

	if rawOrigins := strings.TrimSpace(os.Getenv("RH_WEBAUTHN_ORIGINS")); rawOrigins != "" {
		for _, item := range strings.Split(rawOrigins, ",") {
			origin := strings.TrimSpace(item)
			if origin == "" {
				continue
			}
			parsed, parseErr := url.Parse(origin)
			if parseErr != nil || (parsed.Scheme != "http" && parsed.Scheme != "https") || parsed.Host == "" ||
				(parsed.Path != "" && parsed.Path != "/") || parsed.RawQuery != "" || parsed.Fragment != "" {
				return Config{}, fmt.Errorf("RH_WEBAUTHN_ORIGINS entry %q must be an origin such as https://cp.example.com", origin)
			}
			cfg.WebAuthnOrigins = append(cfg.WebAuthnOrigins, parsed.Scheme+"://"+parsed.Host)
		}
	}
	if rawProxies := strings.TrimSpace(os.Getenv("RH_AGENT_MTLS_TRUSTED_PROXIES")); rawProxies != "" {
		for _, item := range strings.Split(rawProxies, ",") {
			proxy := strings.TrimSpace(item)
			if proxy == "" {
				continue
			}
			if _, _, parseErr := net.ParseCIDR(proxy); parseErr != nil {
				if net.ParseIP(proxy) == nil {
					return Config{}, fmt.Errorf("RH_AGENT_MTLS_TRUSTED_PROXIES entry %q must be an IP address or CIDR", proxy)
				}
			}
			cfg.AgentMTLSTrustedProxies = append(cfg.AgentMTLSTrustedProxies, proxy)
		}
	}
	if (cfg.TLSCertFile == "") != (cfg.TLSKeyFile == "") {
		return Config{}, errors.New("RH_TLS_CERT and RH_TLS_KEY must be configured together")
	}
	if cfg.AgentMTLSRequired && cfg.AgentMTLSClientCAFile == "" && cfg.TLSClientCAFile == "" && cfg.AgentMTLSProxyHeader == "" {
		return Config{}, errors.New("RH_AGENT_MTLS_REQUIRED requires RH_AGENT_MTLS_CA_FILE (or RH_TLS_CLIENT_CA) or RH_AGENT_MTLS_PROXY_HEADER")
	}
	if cfg.AgentMTLSProxyHeader != "" && cfg.AgentMTLSClientCAFile == "" && cfg.TLSClientCAFile == "" {
		return Config{}, errors.New("RH_AGENT_MTLS_PROXY_HEADER requires a CA bundle (RH_AGENT_MTLS_CA_FILE or RH_TLS_CLIENT_CA) to verify forwarded certificates")
	}
	if cfg.AgentMTLSProxyHeader != "" && len(cfg.AgentMTLSTrustedProxies) == 0 {
		slog.Warn("RH_AGENT_MTLS_PROXY_HEADER is set without RH_AGENT_MTLS_TRUSTED_PROXIES; " +
			"any peer can supply the client certificate header, which is only safe when the server is reachable exclusively through the trusted proxy")
	}

	if rawRoles := strings.TrimSpace(os.Getenv("RH_MFA_REQUIRED_ROLES")); rawRoles != "" {
		for _, item := range strings.Split(rawRoles, ",") {
			role := strings.ToLower(strings.TrimSpace(item))
			if role == "" {
				continue
			}
			switch role {
			case "all", "*", "admin", "operator", "auditor", "none", "off":
				cfg.MFARequiredRoles = append(cfg.MFARequiredRoles, role)
			default:
				return Config{}, fmt.Errorf("RH_MFA_REQUIRED_ROLES contains unsupported role %q (use all, admin, operator or auditor)", role)
			}
		}
	}
	if cfg.MFAEncryptionKey != "" {
		if _, keyErr := auth.NewSecretCipher(cfg.MFAEncryptionKey); keyErr != nil {
			return Config{}, fmt.Errorf("RH_MFA_ENCRYPTION_KEY is invalid: %w", keyErr)
		}
	}
	return cfg, nil
}

func envInt(name string, fallback, minimum, maximum int) (int, error) {
	raw := envOrDefault(name, strconv.Itoa(fallback))
	value, err := strconv.Atoi(raw)
	if err != nil || value < minimum || value > maximum {
		return 0, fmt.Errorf("%s must be an integer between %d and %d", name, minimum, maximum)
	}
	return value, nil
}

func envBool(name string, fallback bool) bool {
	raw := strings.ToLower(strings.TrimSpace(os.Getenv(name)))
	if raw == "" {
		return fallback
	}
	switch raw {
	case "1", "true", "yes", "on":
		return true
	case "0", "false", "no", "off":
		return false
	default:
		return fallback
	}
}
