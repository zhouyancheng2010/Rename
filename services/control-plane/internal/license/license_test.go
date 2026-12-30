package license

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"testing"
	"time"
)

func baseDocument() Document {
	return Document{
		Version:   DocumentVersion,
		LicenseID: "lic-test-001",
		Tenant:    "Example University",
		IssuedAt:  "2026-01-01T00:00:00Z",
		ExpiresAt: "2027-01-01T00:00:00Z",
		Features:  []string{"Reports", "core", "core"},
		Limits:    Limits{Seats: 50, Agents: 10, Endpoints: 5},
		GraceDays: 7,
	}
}

func TestHMACSignAndVerify(t *testing.T) {
	secret := "test-hmac-secret"
	doc := baseDocument()
	if err := SignHMAC(&doc, secret); err != nil {
		t.Fatalf("SignHMAC: %v", err)
	}
	if doc.Alg != AlgorithmHMAC || doc.Signature == "" {
		t.Fatalf("signature not populated: %+v", doc)
	}
	// Features are normalized (lower-cased, sorted, deduplicated).
	if len(doc.Features) != 2 || doc.Features[0] != "core" || doc.Features[1] != "reports" {
		t.Fatalf("unexpected normalized features: %v", doc.Features)
	}
	verifier := Verifier{HMACSecret: secret}
	if err := verifier.Verify(doc); err != nil {
		t.Fatalf("Verify: %v", err)
	}
	// Wrong secret must fail.
	if err := (Verifier{HMACSecret: "other"}).Verify(doc); !errors.Is(err, ErrSignatureMismatch) {
		t.Fatalf("expected signature mismatch with wrong secret, got %v", err)
	}
	// Tampering with any signed field must fail.
	tampered := doc
	tampered.Limits.Seats = 5000
	if err := verifier.Verify(tampered); !errors.Is(err, ErrSignatureMismatch) {
		t.Fatalf("expected tampered limits to fail, got %v", err)
	}
	tampered = doc
	tampered.ExpiresAt = "2030-01-01T00:00:00Z"
	if err := verifier.Verify(tampered); !errors.Is(err, ErrSignatureMismatch) {
		t.Fatalf("expected tampered expiry to fail, got %v", err)
	}
	// Missing key is reported distinctly so the API can return 503.
	if err := (Verifier{}).Verify(doc); !errors.Is(err, ErrMissingKey) {
		t.Fatalf("expected ErrMissingKey, got %v", err)
	}
}

func TestHMACSignatureFormatStable(t *testing.T) {
	doc := baseDocument()
	if err := SignHMAC(&doc, "secret"); err != nil {
		t.Fatalf("SignHMAC: %v", err)
	}
	// HMAC signatures are lowercase hex (64 chars).
	if len(doc.Signature) != 64 {
		t.Fatalf("unexpected signature length: %d", len(doc.Signature))
	}
	if _, err := hex.DecodeString(doc.Signature); err != nil {
		t.Fatalf("signature is not hex: %v", err)
	}
	// Re-signing the same document must produce the same signature.
	again := baseDocument()
	if err := SignHMAC(&again, "secret"); err != nil {
		t.Fatalf("SignHMAC again: %v", err)
	}
	if again.Signature != doc.Signature {
		t.Fatalf("signature is not deterministic: %s != %s", again.Signature, doc.Signature)
	}
	// Equivalent timestamp offsets normalize to UTC and still verify.
	offset := baseDocument()
	offset.IssuedAt = "2026-01-01T08:00:00+08:00"
	offset.ExpiresAt = "2027-01-01T08:00:00+08:00"
	if err := SignHMAC(&offset, "secret"); err != nil {
		t.Fatalf("SignHMAC offset: %v", err)
	}
	if offset.Signature != doc.Signature {
		t.Fatalf("offset timestamps should canonicalize identically")
	}
}

func TestEd25519SignAndVerify(t *testing.T) {
	publicKey, privateKey, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("generate key: %v", err)
	}
	doc := baseDocument()
	if err := SignEd25519(&doc, privateKey); err != nil {
		t.Fatalf("SignEd25519: %v", err)
	}
	if doc.Alg != AlgorithmEd25519 {
		t.Fatalf("unexpected alg: %s", doc.Alg)
	}
	if _, err := base64.StdEncoding.DecodeString(doc.Signature); err != nil {
		t.Fatalf("ed25519 signature is not base64: %v", err)
	}
	verifier := Verifier{Ed25519PublicKey: publicKey}
	if err := verifier.Verify(doc); err != nil {
		t.Fatalf("Verify: %v", err)
	}
	// A different key must fail.
	otherPublic, _, _ := ed25519.GenerateKey(rand.Reader)
	if err := (Verifier{Ed25519PublicKey: otherPublic}).Verify(doc); !errors.Is(err, ErrSignatureMismatch) {
		t.Fatalf("expected mismatch with other key, got %v", err)
	}
	// An HMAC document cannot be verified with only an Ed25519 key.
	hmacDoc := baseDocument()
	if err := SignHMAC(&hmacDoc, "secret"); err != nil {
		t.Fatalf("SignHMAC: %v", err)
	}
	if err := verifier.Verify(hmacDoc); !errors.Is(err, ErrMissingKey) {
		t.Fatalf("expected ErrMissingKey for HMAC doc without secret, got %v", err)
	}
}

func TestParseDocumentValidation(t *testing.T) {
	valid := `{"version":1,"license_id":"lic-1","tenant":"Acme","issued_at":"2026-01-01T00:00:00Z","expires_at":"2027-01-01T00:00:00Z","features":["core"],"limits":{"seats":5,"agents":1,"endpoints":1},"alg":"hmac-sha256","signature":"abc"}`
	if _, err := ParseDocument([]byte(valid)); err != nil {
		t.Fatalf("ParseDocument valid: %v", err)
	}
	invalid := []string{
		`{bad json`,
		`{"version":2,"license_id":"x","tenant":"t","issued_at":"2026-01-01T00:00:00Z","expires_at":"2027-01-01T00:00:00Z"}`,
		`{"version":1,"license_id":"","tenant":"t","issued_at":"2026-01-01T00:00:00Z","expires_at":"2027-01-01T00:00:00Z"}`,
		`{"version":1,"license_id":"x","tenant":"t","issued_at":"2026-01-01T00:00:00Z","expires_at":"2025-01-01T00:00:00Z"}`,
		`{"version":1,"license_id":"x","tenant":"t","issued_at":"not-a-time","expires_at":"2027-01-01T00:00:00Z"}`,
		`{"version":1,"license_id":"x","tenant":"t","issued_at":"2026-01-01T00:00:00Z","expires_at":"2027-01-01T00:00:00Z","alg":"rsa"}`,
	}
	for _, raw := range invalid {
		if _, err := ParseDocument([]byte(raw)); err == nil {
			t.Errorf("expected ParseDocument to reject %s", raw)
		}
	}
}

func TestKeyParsing(t *testing.T) {
	publicKey, privateKey, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("generate key: %v", err)
	}
	parsedPublic, err := ParseEd25519PublicKey(base64.StdEncoding.EncodeToString(publicKey))
	if err != nil || string(parsedPublic) != string(publicKey) {
		t.Fatalf("base64 public key roundtrip failed: %v", err)
	}
	parsedPublic, err = ParseEd25519PublicKey(hex.EncodeToString(publicKey))
	if err != nil || string(parsedPublic) != string(publicKey) {
		t.Fatalf("hex public key roundtrip failed: %v", err)
	}
	parsedPrivate, err := ParseEd25519PrivateKey(base64.StdEncoding.EncodeToString(privateKey.Seed()))
	if err != nil || string(parsedPrivate) != string(privateKey) {
		t.Fatalf("seed private key roundtrip failed: %v", err)
	}
	if _, err := ParseEd25519PublicKey("not-a-key"); err == nil {
		t.Fatal("expected invalid key to be rejected")
	}
}

func TestExpiryEvaluationHelpers(t *testing.T) {
	doc := baseDocument()
	expiresAt, err := time.Parse(time.RFC3339, doc.ExpiresAt)
	if err != nil {
		t.Fatalf("parse expiry: %v", err)
	}
	graceUntil := expiresAt.Add(time.Duration(doc.GraceDays) * 24 * time.Hour)
	if !expiresAt.Before(graceUntil) {
		t.Fatal("grace period should extend past expiry")
	}
	if !expiresAt.Add(-time.Second).Before(expiresAt) {
		t.Fatal("time arithmetic sanity check failed")
	}
}
