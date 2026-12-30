package auth

import (
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"fmt"
	"strings"
)

const (
	// RecoveryCodeCount is how many one-time recovery codes are generated per
	// batch.
	RecoveryCodeCount = 10
	// RecoveryCodeLength is the number of symbols per recovery code (the
	// displayed form adds a hyphen every five symbols).
	RecoveryCodeLength = 10
	// RecoveryCodeScheme prefixes the one-time SSO exchange codes.
	SSOExchangeCodeScheme = "rhsso_"
)

// recoveryCodeAlphabet omits visually ambiguous characters (0/O, 1/I/L).
const recoveryCodeAlphabet = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"

// NewRecoveryCodes generates count one-time recovery codes in the displayed
// XXXXX-XXXXX form. The raw codes are returned exactly once; callers must
// store only HashRecoveryCode outputs.
func NewRecoveryCodes(count int) ([]string, error) {
	if count <= 0 {
		count = RecoveryCodeCount
	}
	if count > 50 {
		count = 50
	}
	codes := make([]string, 0, count)
	for index := 0; index < count; index++ {
		raw := make([]byte, RecoveryCodeLength)
		if _, err := rand.Read(raw); err != nil {
			return nil, fmt.Errorf("generate recovery code: %w", err)
		}
		symbols := make([]byte, RecoveryCodeLength)
		for position, value := range raw {
			symbols[position] = recoveryCodeAlphabet[int(value)%len(recoveryCodeAlphabet)]
		}
		codes = append(codes, string(symbols[:5])+"-"+string(symbols[5:]))
	}
	return codes, nil
}

// NormalizeRecoveryCode uppercases a submitted code and strips spaces and
// hyphens so users can type codes with or without formatting.
func NormalizeRecoveryCode(code string) string {
	normalized := strings.ToUpper(strings.TrimSpace(code))
	normalized = strings.ReplaceAll(normalized, "-", "")
	normalized = strings.ReplaceAll(normalized, " ", "")
	return normalized
}

// IsRecoveryCodeFormat reports whether the submitted value looks like a
// recovery code rather than a 6 digit TOTP code.
func IsRecoveryCodeFormat(code string) bool {
	normalized := NormalizeRecoveryCode(code)
	if len(normalized) != RecoveryCodeLength {
		return false
	}
	for _, character := range normalized {
		if !strings.ContainsRune(recoveryCodeAlphabet, character) {
			return false
		}
	}
	return true
}

// HashRecoveryCode returns a salted SHA-256 digest of a recovery code. The
// stored form is "<salt-hex>:<digest-hex>"; the raw code is never persisted.
func HashRecoveryCode(code string) (string, error) {
	normalized := NormalizeRecoveryCode(code)
	if normalized == "" {
		return "", fmt.Errorf("recovery code is empty")
	}
	salt := make([]byte, 16)
	if _, err := rand.Read(salt); err != nil {
		return "", fmt.Errorf("generate recovery code salt: %w", err)
	}
	digest := recoveryCodeDigest(salt, normalized)
	return hex.EncodeToString(salt) + ":" + hex.EncodeToString(digest), nil
}

// VerifyRecoveryCodeHash compares a submitted recovery code with a stored
// salted digest in constant time.
func VerifyRecoveryCodeHash(storedHash, code string) bool {
	parts := strings.SplitN(storedHash, ":", 2)
	if len(parts) != 2 {
		return false
	}
	salt, err := hex.DecodeString(parts[0])
	if err != nil {
		return false
	}
	expected, err := hex.DecodeString(parts[1])
	if err != nil {
		return false
	}
	actual := recoveryCodeDigest(salt, NormalizeRecoveryCode(code))
	return subtle.ConstantTimeCompare(expected, actual) == 1
}

func recoveryCodeDigest(salt []byte, normalizedCode string) []byte {
	hash := sha256.New()
	_, _ = hash.Write(salt)
	_, _ = hash.Write([]byte("renamehub-recovery-code:"))
	_, _ = hash.Write([]byte(normalizedCode))
	return hash.Sum(nil)
}

// NewSSOExchangeCode returns a raw one-time SSO exchange code and its stored
// SHA-256 digest. The raw code is placed in the post-callback redirect URL and
// exchanged for a session token exactly once.
func NewSSOExchangeCode() (raw, digest string, err error) {
	secret, err := randomHex(24)
	if err != nil {
		return "", "", fmt.Errorf("generate sso exchange code: %w", err)
	}
	raw = SSOExchangeCodeScheme + secret
	return raw, HashToken(raw), nil
}
