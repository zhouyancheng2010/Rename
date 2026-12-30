package auth

import (
	"strings"
	"testing"
)

func TestPasswordHashAndVerify(t *testing.T) {
	hash, err := HashPassword("correct-horse-battery")
	if err != nil {
		t.Fatalf("HashPassword returned error: %v", err)
	}
	if !VerifyPassword(hash, "correct-horse-battery") {
		t.Fatal("expected password to verify")
	}
	if VerifyPassword(hash, "wrong-password") {
		t.Fatal("wrong password must not verify")
	}
}

func TestPasswordPolicy(t *testing.T) {
	if _, err := HashPassword("short"); err == nil {
		t.Fatal("short password must be rejected")
	}
	if _, err := HashPassword(strings.Repeat("a", 73)); err == nil {
		t.Fatal("password over bcrypt limit must be rejected")
	}
}

func TestSessionTokenIsHashed(t *testing.T) {
	raw, digest, err := NewSessionToken()
	if err != nil {
		t.Fatalf("NewSessionToken returned error: %v", err)
	}
	if raw == "" || digest == "" {
		t.Fatal("token and digest must not be empty")
	}
	if raw == digest {
		t.Fatal("raw token and stored digest must differ")
	}
	if HashToken(raw) != digest {
		t.Fatal("stored digest must match token hash")
	}
}

func TestAgentSecretsAreHashedAndPrefixed(t *testing.T) {
	rawToken, tokenDigest, tokenPrefix, err := NewAgentToken()
	if err != nil {
		t.Fatalf("NewAgentToken returned error: %v", err)
	}
	if !strings.HasPrefix(rawToken, AgentTokenScheme) {
		t.Fatalf("agent token %q lacks scheme prefix", rawToken)
	}
	if !strings.HasPrefix(rawToken, tokenPrefix) || tokenPrefix == rawToken {
		t.Fatalf("token prefix %q must be a strict prefix of the raw token", tokenPrefix)
	}
	if tokenDigest != HashToken(rawToken) {
		t.Fatal("stored agent token digest must match token hash")
	}
	if tokenDigest == rawToken {
		t.Fatal("agent token digest must not equal the raw token")
	}

	rawCode, codeDigest, codePrefix, err := NewAgentRegistrationCode()
	if err != nil {
		t.Fatalf("NewAgentRegistrationCode returned error: %v", err)
	}
	if !strings.HasPrefix(rawCode, RegistrationCodeScheme) {
		t.Fatalf("registration code %q lacks scheme prefix", rawCode)
	}
	if !strings.HasPrefix(rawCode, codePrefix) || codePrefix == rawCode {
		t.Fatalf("registration prefix %q must be a strict prefix of the raw code", codePrefix)
	}
	if codeDigest != HashToken(rawCode) {
		t.Fatal("stored registration code digest must match code hash")
	}
	if codeDigest == rawCode {
		t.Fatal("registration code digest must not equal the raw code")
	}

	secondToken, _, _, err := NewAgentToken()
	if err != nil {
		t.Fatalf("second NewAgentToken returned error: %v", err)
	}
	if secondToken == rawToken {
		t.Fatal("two generated agent tokens must differ")
	}
}

func TestPrefixedID(t *testing.T) {
	first, err := NewPrefixedID("agt_")
	if err != nil {
		t.Fatalf("NewPrefixedID returned error: %v", err)
	}
	second, err := NewPrefixedID("agt_")
	if err != nil {
		t.Fatalf("NewPrefixedID returned error: %v", err)
	}
	if !strings.HasPrefix(first, "agt_") || len(first) <= len("agt_") {
		t.Fatalf("unexpected prefixed id: %q", first)
	}
	if first == second {
		t.Fatal("prefixed ids must be random")
	}
}

func TestDummyPasswordHashNeverMatches(t *testing.T) {
	dummy := DummyPasswordHash()
	if dummy == "" {
		t.Fatal("dummy hash must not be empty")
	}
	if VerifyPassword(dummy, "renamehub-timing-equalizer") {
		t.Fatal("dummy hash must not verify any password")
	}
	if VerifyPassword(dummy, "test-password") {
		t.Fatal("dummy hash must not verify a real password")
	}
}
