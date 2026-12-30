package auth

import (
	"crypto/rand"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"strings"
	"testing"
)

func TestSecretCipherRoundTrip(t *testing.T) {
	key := make([]byte, 32)
	if _, err := rand.Read(key); err != nil {
		t.Fatalf("random key: %v", err)
	}
	cipher, err := NewSecretCipher(base64.StdEncoding.EncodeToString(key))
	if err != nil {
		t.Fatalf("NewSecretCipher: %v", err)
	}
	if !cipher.Configured() {
		t.Fatal("cipher should be configured")
	}
	secret := "JBSWY3DPEHPK3PXP"
	encrypted, err := cipher.Encrypt(secret)
	if err != nil {
		t.Fatalf("Encrypt: %v", err)
	}
	if !IsEncryptedSecret(encrypted) || strings.Contains(encrypted, secret) {
		t.Fatalf("encrypted value is not opaque: %q", encrypted)
	}
	decrypted, err := cipher.Decrypt(encrypted)
	if err != nil {
		t.Fatalf("Decrypt: %v", err)
	}
	if decrypted != secret {
		t.Fatalf("round trip mismatch: %q != %q", decrypted, secret)
	}
	// Encrypting twice must use a fresh nonce.
	again, err := cipher.Encrypt(secret)
	if err != nil {
		t.Fatalf("Encrypt again: %v", err)
	}
	if again == encrypted {
		t.Fatal("encryption reused a nonce")
	}
	// A different key must not decrypt the value.
	otherKey := make([]byte, 32)
	if _, err := rand.Read(otherKey); err != nil {
		t.Fatalf("random key: %v", err)
	}
	other, err := NewSecretCipher(hex.EncodeToString(otherKey))
	if err != nil {
		t.Fatalf("NewSecretCipher other: %v", err)
	}
	if _, err := other.Decrypt(encrypted); err == nil {
		t.Fatal("wrong key decrypted the secret")
	}
}

func TestSecretCipherKeyFormatsAndLegacyPlaintext(t *testing.T) {
	for name, key := range map[string]string{
		"hex":         strings.Repeat("ab", 32),
		"base64":      base64.StdEncoding.EncodeToString([]byte(strings.Repeat("k", 32))),
		"raw-32":      strings.Repeat("x", 32),
		"passphrase":  "a-long-passphrase-for-tests",
	} {
		t.Run(name, func(t *testing.T) {
			cipher, err := NewSecretCipher(key)
			if err != nil {
				t.Fatalf("NewSecretCipher(%s): %v", name, err)
			}
			encrypted, err := cipher.Encrypt("secret-value")
			if err != nil {
				t.Fatalf("Encrypt: %v", err)
			}
			plain, err := cipher.Decrypt(encrypted)
			if err != nil || plain != "secret-value" {
				t.Fatalf("round trip failed: %q, %v", plain, err)
			}
		})
	}
	// Empty key disables encryption and passes values through.
	disabled, err := NewSecretCipher("")
	if err != nil || disabled != nil {
		t.Fatalf("empty key should disable encryption: %v, %v", disabled, err)
	}
	if _, err := NewSecretCipher("short"); err == nil {
		t.Fatal("short key should be rejected")
	}
	// Legacy plaintext is readable without a key; encrypted values are not.
	var nilCipher *SecretCipher
	if plain, err := nilCipher.Decrypt("PLAINTEXTSEED"); err != nil || plain != "PLAINTEXTSEED" {
		t.Fatalf("legacy plaintext should pass through: %q, %v", plain, err)
	}
	if _, err := nilCipher.Decrypt(SecretCipherPrefix + "AAAA"); !errors.Is(err, ErrSecretCipherNotConfigured) {
		t.Fatalf("expected ErrSecretCipherNotConfigured, got %v", err)
	}
}

func TestRecoveryCodesGenerateHashAndVerify(t *testing.T) {
	codes, err := NewRecoveryCodes(RecoveryCodeCount)
	if err != nil {
		t.Fatalf("NewRecoveryCodes: %v", err)
	}
	if len(codes) != RecoveryCodeCount {
		t.Fatalf("expected %d codes, got %d", RecoveryCodeCount, len(codes))
	}
	seen := map[string]struct{}{}
	for _, code := range codes {
		if _, duplicate := seen[code]; duplicate {
			t.Fatalf("duplicate recovery code: %s", code)
		}
		seen[code] = struct{}{}
		if !IsRecoveryCodeFormat(code) {
			t.Fatalf("generated code does not match recovery format: %s", code)
		}
		hash, err := HashRecoveryCode(code)
		if err != nil {
			t.Fatalf("HashRecoveryCode: %v", err)
		}
		if strings.Contains(hash, NormalizeRecoveryCode(code)) {
			t.Fatalf("hash leaks the raw code: %s", hash)
		}
		if !VerifyRecoveryCodeHash(hash, code) {
			t.Fatalf("verify failed for %s", code)
		}
		// Formatting differences must still verify.
		normalized := NormalizeRecoveryCode(code)
		if !VerifyRecoveryCodeHash(hash, strings.ToLower(normalized[:5])+"-"+strings.ToLower(normalized[5:])) {
			t.Fatalf("verify failed for lower-case formatted code")
		}
		if VerifyRecoveryCodeHash(hash, "AAAAA-AAAAA") && NormalizeRecoveryCode(code) != "AAAAAAAAAA" {
			t.Fatalf("unrelated code verified")
		}
	}
	if IsRecoveryCodeFormat("123456") {
		t.Fatal("6 digit TOTP code must not be treated as a recovery code")
	}
	if IsRecoveryCodeFormat("not-a-code") {
		t.Fatal("garbage must not be treated as a recovery code")
	}
}

func TestNewSSOExchangeCode(t *testing.T) {
	raw, digest, err := NewSSOExchangeCode()
	if err != nil {
		t.Fatalf("NewSSOExchangeCode: %v", err)
	}
	if !strings.HasPrefix(raw, SSOExchangeCodeScheme) || len(raw) <= len(SSOExchangeCodeScheme) {
		t.Fatalf("unexpected raw code: %q", raw)
	}
	if digest != HashToken(raw) {
		t.Fatal("digest mismatch")
	}
	otherRaw, otherDigest, _ := NewSSOExchangeCode()
	if raw == otherRaw || digest == otherDigest {
		t.Fatal("exchange codes are not unique")
	}
}
