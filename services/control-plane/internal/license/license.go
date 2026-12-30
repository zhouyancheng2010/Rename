// Package license implements offline license document parsing, canonical
// payload encoding and signature verification for RenameHub. Two algorithms are
// supported: HMAC-SHA256 with a shared secret (suitable for on-premise
// deployments that distribute a license file and a secret out of band) and
// Ed25519 with a public key embedded in the server configuration.
package license

import (
	"crypto/ed25519"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"sort"
	"strings"
	"time"
)

const (
	// AlgorithmHMAC is the default license signature algorithm.
	AlgorithmHMAC = "hmac-sha256"
	// AlgorithmEd25519 is the asymmetric license signature algorithm.
	AlgorithmEd25519 = "ed25519"
	// DocumentVersion is the only supported license document version.
	DocumentVersion = 1
)

var (
	// ErrInvalidDocument means the license document is malformed or missing
	// required fields.
	ErrInvalidDocument = errors.New("invalid license document")
	// ErrUnsupportedAlgorithm means the document names an unknown algorithm.
	ErrUnsupportedAlgorithm = errors.New("unsupported license signature algorithm")
	// ErrSignatureMismatch means the signature does not match the payload.
	ErrSignatureMismatch = errors.New("license signature mismatch")
	// ErrMissingKey means no verification key is configured for the algorithm.
	ErrMissingKey = errors.New("license verification key is not configured")
)

// Limits bounds a license's usage. Zero means unlimited for that dimension.
type Limits struct {
	Seats     int `json:"seats"`
	Agents    int `json:"agents"`
	Endpoints int `json:"endpoints"`
}

// Document is a signed offline license. Signature covers the canonical payload
// (all fields except Signature).
type Document struct {
	Version   int      `json:"version"`
	LicenseID string   `json:"license_id"`
	Tenant    string   `json:"tenant"`
	IssuedAt  string   `json:"issued_at"`
	ExpiresAt string   `json:"expires_at"`
	Features  []string `json:"features"`
	Limits    Limits   `json:"limits"`
	GraceDays int      `json:"grace_days"`
	Alg       string   `json:"alg"`
	Signature string   `json:"signature"`
}

// canonicalPayload is the exact byte-level material that is signed. Field
// order is fixed by the struct definition and JSON marshalling.
type canonicalPayload struct {
	Version   int      `json:"version"`
	LicenseID string   `json:"license_id"`
	Tenant    string   `json:"tenant"`
	IssuedAt  string   `json:"issued_at"`
	ExpiresAt string   `json:"expires_at"`
	Features  []string `json:"features"`
	Limits    Limits   `json:"limits"`
	GraceDays int      `json:"grace_days"`
	Alg       string   `json:"alg"`
}

// Normalize validates the document fields and returns a copy with timestamps
// in UTC RFC3339, sorted/deduplicated features and a normalized algorithm.
func Normalize(doc Document) (Document, error) {
	if doc.Version != DocumentVersion {
		return Document{}, fmt.Errorf("%w: unsupported version %d", ErrInvalidDocument, doc.Version)
	}
	doc.LicenseID = strings.TrimSpace(doc.LicenseID)
	doc.Tenant = strings.TrimSpace(doc.Tenant)
	if doc.LicenseID == "" || len(doc.LicenseID) > 128 {
		return Document{}, fmt.Errorf("%w: license_id is required", ErrInvalidDocument)
	}
	if doc.Tenant == "" || len(doc.Tenant) > 128 {
		return Document{}, fmt.Errorf("%w: tenant is required", ErrInvalidDocument)
	}
	issuedAt, err := parseTime(doc.IssuedAt)
	if err != nil {
		return Document{}, fmt.Errorf("%w: issued_at: %v", ErrInvalidDocument, err)
	}
	expiresAt, err := parseTime(doc.ExpiresAt)
	if err != nil {
		return Document{}, fmt.Errorf("%w: expires_at: %v", ErrInvalidDocument, err)
	}
	if !expiresAt.After(issuedAt) {
		return Document{}, fmt.Errorf("%w: expires_at must be after issued_at", ErrInvalidDocument)
	}
	if doc.Limits.Seats < 0 || doc.Limits.Agents < 0 || doc.Limits.Endpoints < 0 {
		return Document{}, fmt.Errorf("%w: limits must not be negative", ErrInvalidDocument)
	}
	if doc.GraceDays < 0 || doc.GraceDays > 365 {
		return Document{}, fmt.Errorf("%w: grace_days must be between 0 and 365", ErrInvalidDocument)
	}
	features := make([]string, 0, len(doc.Features))
	seen := make(map[string]struct{}, len(doc.Features))
	for _, feature := range doc.Features {
		trimmed := strings.ToLower(strings.TrimSpace(feature))
		if trimmed == "" || len(trimmed) > 64 {
			continue
		}
		if _, exists := seen[trimmed]; exists {
			continue
		}
		seen[trimmed] = struct{}{}
		features = append(features, trimmed)
	}
	sort.Strings(features)
	algorithm := strings.ToLower(strings.TrimSpace(doc.Alg))
	if algorithm == "" {
		algorithm = AlgorithmHMAC
	}
	if algorithm != AlgorithmHMAC && algorithm != AlgorithmEd25519 {
		return Document{}, fmt.Errorf("%w: %s", ErrUnsupportedAlgorithm, algorithm)
	}
	doc.IssuedAt = issuedAt.UTC().Format(time.RFC3339)
	doc.ExpiresAt = expiresAt.UTC().Format(time.RFC3339)
	doc.Features = features
	doc.Alg = algorithm
	doc.Signature = strings.TrimSpace(doc.Signature)
	return doc, nil
}

func parseTime(raw string) (time.Time, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return time.Time{}, errors.New("timestamp is required")
	}
	if parsed, err := time.Parse(time.RFC3339, value); err == nil {
		return parsed, nil
	}
	parsed, err := time.Parse(time.RFC3339Nano, value)
	if err != nil {
		return time.Time{}, errors.New("timestamp must be RFC3339")
	}
	return parsed, nil
}

// CanonicalPayload returns the exact bytes covered by the signature.
func CanonicalPayload(doc Document) ([]byte, error) {
	normalized, err := Normalize(doc)
	if err != nil {
		return nil, err
	}
	payload := canonicalPayload{
		Version:   normalized.Version,
		LicenseID: normalized.LicenseID,
		Tenant:    normalized.Tenant,
		IssuedAt:  normalized.IssuedAt,
		ExpiresAt: normalized.ExpiresAt,
		Features:  normalized.Features,
		Limits:    normalized.Limits,
		GraceDays: normalized.GraceDays,
		Alg:       normalized.Alg,
	}
	encoded, err := json.Marshal(payload)
	if err != nil {
		return nil, fmt.Errorf("encode license payload: %w", err)
	}
	return encoded, nil
}

// SignHMAC fills Alg and Signature using HMAC-SHA256 with secret.
func SignHMAC(doc *Document, secret string) error {
	if len(secret) == 0 {
		return ErrMissingKey
	}
	doc.Alg = AlgorithmHMAC
	normalized, err := Normalize(*doc)
	if err != nil {
		return err
	}
	payload, err := CanonicalPayload(normalized)
	if err != nil {
		return err
	}
	mac := hmac.New(sha256.New, []byte(secret))
	_, _ = mac.Write(payload)
	normalized.Signature = hex.EncodeToString(mac.Sum(nil))
	*doc = normalized
	return nil
}

// SignEd25519 fills Alg and Signature using an Ed25519 private key.
func SignEd25519(doc *Document, privateKey ed25519.PrivateKey) error {
	if len(privateKey) != ed25519.PrivateKeySize {
		return ErrMissingKey
	}
	doc.Alg = AlgorithmEd25519
	normalized, err := Normalize(*doc)
	if err != nil {
		return err
	}
	payload, err := CanonicalPayload(normalized)
	if err != nil {
		return err
	}
	normalized.Signature = base64.StdEncoding.EncodeToString(ed25519.Sign(privateKey, payload))
	*doc = normalized
	return nil
}

// Verifier checks license signatures against configured keys.
type Verifier struct {
	HMACSecret       string
	Ed25519PublicKey ed25519.PublicKey
}

// Verify checks the document signature. The document is normalized first, so
// equivalent timestamp/feature representations verify identically.
func (v Verifier) Verify(doc Document) error {
	normalized, err := Normalize(doc)
	if err != nil {
		return err
	}
	if normalized.Signature == "" {
		return fmt.Errorf("%w: missing signature", ErrSignatureMismatch)
	}
	payload, err := CanonicalPayload(normalized)
	if err != nil {
		return err
	}
	switch normalized.Alg {
	case AlgorithmHMAC:
		if v.HMACSecret == "" {
			return ErrMissingKey
		}
		mac := hmac.New(sha256.New, []byte(v.HMACSecret))
		_, _ = mac.Write(payload)
		expected := mac.Sum(nil)
		provided, decodeErr := decodeSignature(normalized.Signature)
		if decodeErr != nil {
			return fmt.Errorf("%w: %v", ErrSignatureMismatch, decodeErr)
		}
		if subtle.ConstantTimeCompare(expected, provided) != 1 {
			return ErrSignatureMismatch
		}
		return nil
	case AlgorithmEd25519:
		if len(v.Ed25519PublicKey) != ed25519.PublicKeySize {
			return ErrMissingKey
		}
		provided, decodeErr := decodeSignature(normalized.Signature)
		if decodeErr != nil {
			return fmt.Errorf("%w: %v", ErrSignatureMismatch, decodeErr)
		}
		if len(provided) != ed25519.SignatureSize || !ed25519.Verify(v.Ed25519PublicKey, payload, provided) {
			return ErrSignatureMismatch
		}
		return nil
	default:
		return ErrUnsupportedAlgorithm
	}
}

func decodeSignature(raw string) ([]byte, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return nil, errors.New("empty signature")
	}
	if decoded, err := hex.DecodeString(value); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.StdEncoding.DecodeString(value); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.RawStdEncoding.DecodeString(value); err == nil {
		return decoded, nil
	}
	return nil, errors.New("signature must be hex or base64")
}

// ParseDocument decodes a JSON license document and validates its structure.
// The signature itself is not verified here.
func ParseDocument(raw []byte) (Document, error) {
	var doc Document
	if err := json.Unmarshal(raw, &doc); err != nil {
		return Document{}, fmt.Errorf("%w: %v", ErrInvalidDocument, err)
	}
	normalized, err := Normalize(doc)
	if err != nil {
		return Document{}, err
	}
	return normalized, nil
}

// ParseEd25519PublicKey accepts a PEM PKIX public key, a hex-encoded 32-byte
// key, or a base64-encoded 32-byte key.
func ParseEd25519PublicKey(raw string) (ed25519.PublicKey, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return nil, ErrMissingKey
	}
	if block, _ := pem.Decode([]byte(value)); block != nil {
		parsed, err := x509.ParsePKIXPublicKey(block.Bytes)
		if err != nil {
			return nil, fmt.Errorf("parse ed25519 public key: %w", err)
		}
		publicKey, ok := parsed.(ed25519.PublicKey)
		if !ok {
			return nil, errors.New("public key is not Ed25519")
		}
		return publicKey, nil
	}
	decoded, err := decodeKeyMaterial(value)
	if err != nil {
		return nil, err
	}
	if len(decoded) != ed25519.PublicKeySize {
		return nil, errors.New("ed25519 public key must be 32 bytes")
	}
	return ed25519.PublicKey(decoded), nil
}

// ParseEd25519PrivateKey accepts a PEM PKCS8 private key, a hex-encoded 32-byte
// seed, or a base64-encoded 32-byte seed.
func ParseEd25519PrivateKey(raw string) (ed25519.PrivateKey, error) {
	value := strings.TrimSpace(raw)
	if value == "" {
		return nil, ErrMissingKey
	}
	if block, _ := pem.Decode([]byte(value)); block != nil {
		parsed, err := x509.ParsePKCS8PrivateKey(block.Bytes)
		if err != nil {
			return nil, fmt.Errorf("parse ed25519 private key: %w", err)
		}
		privateKey, ok := parsed.(ed25519.PrivateKey)
		if !ok {
			return nil, errors.New("private key is not Ed25519")
		}
		return privateKey, nil
	}
	decoded, err := decodeKeyMaterial(value)
	if err != nil {
		return nil, err
	}
	switch len(decoded) {
	case ed25519.SeedSize:
		return ed25519.NewKeyFromSeed(decoded), nil
	case ed25519.PrivateKeySize:
		return ed25519.PrivateKey(decoded), nil
	default:
		return nil, errors.New("ed25519 private key must be a 32-byte seed or 64-byte key")
	}
}

func decodeKeyMaterial(value string) ([]byte, error) {
	if decoded, err := hex.DecodeString(value); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.StdEncoding.DecodeString(value); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.RawStdEncoding.DecodeString(value); err == nil {
		return decoded, nil
	}
	return nil, errors.New("key must be hex or base64 encoded")
}
