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
	return cfg, nil
}
