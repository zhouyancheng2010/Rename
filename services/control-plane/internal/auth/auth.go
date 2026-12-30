package auth

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"sync"

	"golang.org/x/crypto/bcrypt"
)

const bcryptCost = 12

const (
	// AgentTokenScheme prefixes agent bearer tokens so they are easy to tell
	// apart from user session tokens in logs and secret scanners.
	AgentTokenScheme = "rha_"
	// RegistrationCodeScheme prefixes one-time agent registration codes.
	RegistrationCodeScheme = "rhreg_"
	// agentSecretPrefixChars is how much of a secret prefix is kept for display.
	agentSecretPrefixChars = 8
)

// HashPassword validates and hashes a password for storage.
func HashPassword(password string) (string, error) {
	if len(password) < 8 {
		return "", errors.New("password must be at least 8 characters")
	}
	if len(password) > 72 {
		return "", errors.New("password must be at most 72 bytes")
	}
	hashed, err := bcrypt.GenerateFromPassword([]byte(password), bcryptCost)
	if err != nil {
		return "", fmt.Errorf("hash password: %w", err)
	}
	return string(hashed), nil
}

// VerifyPassword compares a password with a stored bcrypt hash.
func VerifyPassword(hash, password string) bool {
	return bcrypt.CompareHashAndPassword([]byte(hash), []byte(password)) == nil
}

var (
	dummyHashOnce  sync.Once
	dummyHashValue string
)

// DummyPasswordHash returns a bcrypt hash that no request password is expected
// to match. Callers verify against it when an account does not exist so the
// response time of unknown and known accounts stays comparable.
func DummyPasswordHash() string {
	dummyHashOnce.Do(func() {
		// Hash an unguessable random value so no request password can match it.
		random, err := randomHex(32)
		if err != nil {
			return
		}
		hashed, err := bcrypt.GenerateFromPassword([]byte(random), bcryptCost)
		if err == nil {
			dummyHashValue = string(hashed)
		}
	})
	return dummyHashValue
}

// NewSessionToken returns the raw token and the digest that is stored server-side.
func NewSessionToken() (string, string, error) {
	raw, err := randomHex(32)
	if err != nil {
		return "", "", fmt.Errorf("generate session token: %w", err)
	}
	return raw, HashToken(raw), nil
}

// HashToken returns the hex encoded SHA-256 digest of a session token.
func HashToken(raw string) string {
	digest := sha256.Sum256([]byte(raw))
	return hex.EncodeToString(digest[:])
}

// SessionPublicID derives a non-reversible identifier for a stored session
// digest. It is safe to show in the admin console; the token digest itself is
// never exposed.
func SessionPublicID(tokenHash string) string {
	digest := sha256.Sum256([]byte("renamehub-session:" + tokenHash))
	return hex.EncodeToString(digest[:8])
}

// NewID returns a random opaque identifier.
func NewID() (string, error) {
	return randomHex(16)
}

// NewPrefixedID returns a random opaque identifier with a readable scheme
// prefix, used for entities such as agents that appear in URLs.
func NewPrefixedID(scheme string) (string, error) {
	value, err := randomHex(12)
	if err != nil {
		return "", err
	}
	return scheme + value, nil
}

// NewAgentToken returns a raw agent bearer token, its stored digest and a short
// display prefix. Only the digest and prefix are persisted; the raw token is
// returned to the caller exactly once.
func NewAgentToken() (raw, digest, prefix string, err error) {
	secret, err := randomHex(32)
	if err != nil {
		return "", "", "", fmt.Errorf("generate agent token: %w", err)
	}
	raw = AgentTokenScheme + secret
	return raw, HashToken(raw), secretPrefix(raw, AgentTokenScheme), nil
}

// NewAgentRegistrationCode returns a raw one-time registration code, its
// stored digest and a short display prefix.
func NewAgentRegistrationCode() (raw, digest, prefix string, err error) {
	secret, err := randomHex(24)
	if err != nil {
		return "", "", "", fmt.Errorf("generate agent registration code: %w", err)
	}
	raw = RegistrationCodeScheme + secret
	return raw, HashToken(raw), secretPrefix(raw, RegistrationCodeScheme), nil
}

func secretPrefix(raw, scheme string) string {
	end := len(scheme) + agentSecretPrefixChars
	if end > len(raw) {
		end = len(raw)
	}
	return raw[:end]
}

func randomHex(byteCount int) (string, error) {
	buffer := make([]byte, byteCount)
	if _, err := rand.Read(buffer); err != nil {
		return "", fmt.Errorf("read random bytes: %w", err)
	}
	return hex.EncodeToString(buffer), nil
}
