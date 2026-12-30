package auth

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"strings"
)

// SecretCipherPrefix marks values that were encrypted at rest with
// SecretCipher. Plain values without the prefix are treated as legacy
// plaintext so existing enrollments keep working after an upgrade.
const SecretCipherPrefix = "enc:v1:"

// ErrSecretCipherNotConfigured is returned when an encrypted secret is read
// but no encryption key was configured (RH_MFA_ENCRYPTION_KEY).
var ErrSecretCipherNotConfigured = errors.New("secret encryption key is not configured")

// SecretCipher encrypts and decrypts small secrets (TOTP seeds) at rest using
// AES-256-GCM. The key is derived from the RH_MFA_ENCRYPTION_KEY environment
// value; when it is empty the server falls back to storing plaintext and
// reports that fact through the API (see mfa_credentials encryption state).
type SecretCipher struct {
	aead cipher.AEAD
}

// NewSecretCipher builds a cipher from a configured key. An empty key returns
// (nil, nil): callers then run without encryption. Accepted key encodings:
//   - 32 raw bytes (used directly),
//   - 64 hex characters (32 bytes),
//   - base64 of 32 bytes,
//   - any other string of at least 16 characters (SHA-256 derived).
func NewSecretCipher(rawKey string) (*SecretCipher, error) {
	key, err := deriveSecretKey(rawKey)
	if err != nil {
		return nil, err
	}
	if key == nil {
		return nil, nil
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return nil, fmt.Errorf("create secret cipher: %w", err)
	}
	aead, err := cipher.NewGCM(block)
	if err != nil {
		return nil, fmt.Errorf("create secret cipher: %w", err)
	}
	return &SecretCipher{aead: aead}, nil
}

func deriveSecretKey(rawKey string) ([]byte, error) {
	trimmed := strings.TrimSpace(rawKey)
	if trimmed == "" {
		return nil, nil
	}
	if len(trimmed) == 64 {
		if decoded, err := hex.DecodeString(trimmed); err == nil && len(decoded) == 32 {
			return decoded, nil
		}
	}
	if decoded, err := base64.StdEncoding.DecodeString(trimmed); err == nil && len(decoded) == 32 {
		return decoded, nil
	}
	if len(trimmed) == 32 {
		return []byte(trimmed), nil
	}
	if len(trimmed) < 16 {
		return nil, errors.New("secret encryption key must be at least 16 characters (32 random bytes recommended)")
	}
	digest := sha256.Sum256([]byte(trimmed))
	return digest[:], nil
}

// Configured reports whether a key was provided.
func (c *SecretCipher) Configured() bool {
	return c != nil && c.aead != nil
}

// Encrypt seals plaintext and returns the prefixed, base64 encoded value. A
// nil cipher passes the plaintext through unchanged so callers can always
// call Encrypt without branching.
func (c *SecretCipher) Encrypt(plaintext string) (string, error) {
	if !c.Configured() {
		return plaintext, nil
	}
	nonce := make([]byte, c.aead.NonceSize())
	if _, err := rand.Read(nonce); err != nil {
		return "", fmt.Errorf("generate secret nonce: %w", err)
	}
	sealed := c.aead.Seal(nil, nonce, []byte(plaintext), nil)
	payload := append(nonce, sealed...)
	return SecretCipherPrefix + base64.StdEncoding.EncodeToString(payload), nil
}

// Decrypt opens a value produced by Encrypt. Legacy plaintext values (without
// the enc:v1: prefix) are returned unchanged so pre-upgrade enrollments keep
// working. Encrypted values cannot be read without the matching key.
func (c *SecretCipher) Decrypt(value string) (string, error) {
	if !IsEncryptedSecret(value) {
		return value, nil
	}
	if !c.Configured() {
		return "", ErrSecretCipherNotConfigured
	}
	encoded := strings.TrimPrefix(value, SecretCipherPrefix)
	payload, err := base64.StdEncoding.DecodeString(encoded)
	if err != nil {
		return "", errors.New("encrypted secret is malformed")
	}
	nonceSize := c.aead.NonceSize()
	if len(payload) <= nonceSize {
		return "", errors.New("encrypted secret is truncated")
	}
	plaintext, err := c.aead.Open(nil, payload[:nonceSize], payload[nonceSize:], nil)
	if err != nil {
		return "", errors.New("encrypted secret could not be decrypted with the configured key")
	}
	return string(plaintext), nil
}

// IsEncryptedSecret reports whether value carries the encrypted-at-rest prefix.
func IsEncryptedSecret(value string) bool {
	return strings.HasPrefix(value, SecretCipherPrefix)
}
