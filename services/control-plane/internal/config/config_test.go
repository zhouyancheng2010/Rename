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
