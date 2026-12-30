package config

import (
	"errors"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"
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
