package auth

import (
	"strings"
	"testing"
	"time"
)

func TestTOTPKnownVectors(t *testing.T) {
	// RFC 6238 SHA-1 test secret "12345678901234567890" in base32.
	secret := "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"
	cases := []struct {
		unix int64
		want string
	}{
		{59, "287082"},
		{1111111109, "081804"},
		{1111111111, "050471"},
		{1234567890, "005924"},
		{2000000000, "279037"},
	}
	for _, testCase := range cases {
		code, err := TOTPCode(secret, time.Unix(testCase.unix, 0).UTC())
		if err != nil {
			t.Fatalf("TOTPCode(%d): %v", testCase.unix, err)
		}
		if code != testCase.want {
			t.Errorf("TOTPCode(%d) = %s, want %s", testCase.unix, code, testCase.want)
		}
	}
}

func TestVerifyTOTPWindow(t *testing.T) {
	secret, err := NewTOTPSecret()
	if err != nil {
		t.Fatalf("NewTOTPSecret: %v", err)
	}
	if len(secret) != 32 {
		t.Fatalf("expected 32-char base32 secret (160 bits), got %d", len(secret))
	}
	now := time.Unix(1_700_000_000, 0).UTC()
	code, err := TOTPCode(secret, now)
	if err != nil {
		t.Fatalf("TOTPCode: %v", err)
	}
	if !VerifyTOTP(secret, code, now) {
		t.Fatal("current code should verify")
	}
	if !VerifyTOTP(secret, code, now.Add(30*time.Second)) {
		t.Fatal("code from the previous step should verify within +/-1 window")
	}
	if VerifyTOTP(secret, code, now.Add(90*time.Second)) {
		t.Fatal("code from two steps ago must be rejected")
	}
	if VerifyTOTP(secret, "000000", now) && code != "000000" {
		t.Fatal("wrong code must be rejected")
	}
	if VerifyTOTP(secret, "abcdef", now) {
		t.Fatal("non-numeric code must be rejected")
	}
	if VerifyTOTP(secret, code[:5], now) {
		t.Fatal("short code must be rejected")
	}
	// Different secret must not accept the code.
	other, _ := NewTOTPSecret()
	if other != secret && VerifyTOTP(other, code, now) {
		t.Fatal("code must not verify against another secret")
	}
}

func TestTOTPUri(t *testing.T) {
	uri := TOTPUri("RenameHub", "alice@example.com", "JBSWY3DPEHPK3PXP")
	for _, fragment := range []string{
		"otpauth://totp/", "RenameHub", "alice", "secret=JBSWY3DPEHPK3PXP",
		"issuer=RenameHub", "algorithm=SHA1", "digits=6", "period=30",
	} {
		if !strings.Contains(uri, fragment) {
			t.Errorf("otpauth URI %q missing %q", uri, fragment)
		}
	}
}
