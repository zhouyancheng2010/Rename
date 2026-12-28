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
