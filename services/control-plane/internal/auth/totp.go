package auth

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha1"
	"crypto/subtle"
	"encoding/base32"
	"encoding/binary"
	"errors"
	"fmt"
	"net/url"
	"strings"
	"time"
)

const (
	// TOTPPeriod is the time step for TOTP codes.
	TOTPPeriod = 30 * time.Second
	// TOTPDigits is the number of decimal digits in a TOTP code.
	TOTPDigits = 6
	// TOTPSecretBytes is the entropy of a generated TOTP secret.
	TOTPSecretBytes = 20
)

// NewTOTPSecret returns a fresh base32-encoded TOTP secret (160 bits).
func NewTOTPSecret() (string, error) {
	buffer := make([]byte, TOTPSecretBytes)
	if _, err := rand.Read(buffer); err != nil {
		return "", fmt.Errorf("generate totp secret: %w", err)
	}
	return base32.StdEncoding.WithPadding(base32.NoPadding).EncodeToString(buffer), nil
}

func decodeTOTPSecret(secret string) ([]byte, error) {
	normalized := strings.ToUpper(strings.TrimSpace(secret))
	normalized = strings.ReplaceAll(normalized, " ", "")
	if normalized == "" {
		return nil, errors.New("totp secret is empty")
	}
	if remainder := len(normalized) % 8; remainder != 0 {
		normalized += strings.Repeat("=", 8-remainder)
	}
	decoded, err := base32.StdEncoding.DecodeString(normalized)
	if err != nil {
		return nil, fmt.Errorf("decode totp secret: %w", err)
	}
	return decoded, nil
}

func totpCodeAt(key []byte, counter uint64) string {
	var message [8]byte
	binary.BigEndian.PutUint64(message[:], counter)
	mac := hmac.New(sha1.New, key)
	_, _ = mac.Write(message[:])
	sum := mac.Sum(nil)
	offset := sum[len(sum)-1] & 0x0f
	truncated := (uint32(sum[offset]&0x7f) << 24) |
		(uint32(sum[offset+1]) << 16) |
		(uint32(sum[offset+2]) << 8) |
		uint32(sum[offset+3])
	code := truncated % 1_000_000
	return fmt.Sprintf("%06d", code)
}

// TOTPCode computes the TOTP code for secret at the given time (RFC 6238,
// HMAC-SHA1, 6 digits, 30 second step).
func TOTPCode(secret string, at time.Time) (string, error) {
	key, err := decodeTOTPSecret(secret)
	if err != nil {
		return "", err
	}
	counter := uint64(at.UTC().Unix()) / uint64(TOTPPeriod/time.Second)
	return totpCodeAt(key, counter), nil
}

// VerifyTOTP checks a submitted code against secret with a +/-1 step window
// to tolerate clock skew. Comparison is constant-time.
func VerifyTOTP(secret, code string, at time.Time) bool {
	submitted := strings.TrimSpace(code)
	if len(submitted) != TOTPDigits {
		return false
	}
	for _, character := range submitted {
		if character < '0' || character > '9' {
			return false
		}
	}
	key, err := decodeTOTPSecret(secret)
	if err != nil {
		return false
	}
	baseCounter := uint64(at.UTC().Unix()) / uint64(TOTPPeriod/time.Second)
	for offset := int64(-1); offset <= 1; offset++ {
		counter := int64(baseCounter) + offset
		if counter < 0 {
			continue
		}
		expected := totpCodeAt(key, uint64(counter))
		if subtle.ConstantTimeCompare([]byte(expected), []byte(submitted)) == 1 {
			return true
		}
	}
	return false
}

// TOTPUri builds an otpauth:// provisioning URI for authenticator apps.
func TOTPUri(issuer, account, secret string) string {
	if strings.TrimSpace(issuer) == "" {
		issuer = "RenameHub"
	}
	label := url.PathEscape(issuer) + ":" + url.PathEscape(account)
	query := url.Values{}
	query.Set("secret", strings.ToUpper(strings.TrimSpace(secret)))
	query.Set("issuer", issuer)
	query.Set("algorithm", "SHA1")
	query.Set("digits", fmt.Sprintf("%d", TOTPDigits))
	query.Set("period", fmt.Sprintf("%d", int(TOTPPeriod/time.Second)))
	return "otpauth://totp/" + label + "?" + query.Encode()
}
