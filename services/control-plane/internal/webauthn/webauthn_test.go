package webauthn

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"testing"
)

const (
	testRPID   = "localhost"
	testOrigin = "http://localhost:18084"
)

func b64(value []byte) string { return EncodeBase64URL(value) }

func TestCBORRoundTripAndLimits(t *testing.T) {
	value := map[string]any{
		"fmt":      "none",
		"attStmt":  map[string]any{},
		"authData": []byte{1, 2, 3, 4},
		"nested":   []any{uint64(1), int64(-7), "text", true, nil, 1.5},
	}
	encoded, err := EncodeCBOR(value)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	decoded, err := DecodeCBOR(encoded)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	fields, ok := decoded.(map[any]any)
	if !ok {
		t.Fatalf("expected map, got %T", decoded)
	}
	if fields["fmt"] != "none" {
		t.Fatalf("unexpected fmt: %v", fields["fmt"])
	}
	if string(fields["authData"].([]byte)) != string([]byte{1, 2, 3, 4}) {
		t.Fatalf("unexpected authData: %v", fields["authData"])
	}
	nested, ok := fields["nested"].([]any)
	if !ok || len(nested) != 6 {
		t.Fatalf("unexpected nested: %v", fields["nested"])
	}
	if nested[1].(int64) != -7 {
		t.Fatalf("unexpected negative int: %v", nested[1])
	}
	if nested[5].(float64) != 1.5 {
		t.Fatalf("unexpected float: %v", nested[5])
	}

	// Duplicate map keys must be rejected (hand-crafted: {1: 2, 1: 3}).
	duplicate := []byte{0xa2, 0x01, 0x02, 0x01, 0x03}
	if _, err := DecodeCBOR(duplicate); err == nil {
		t.Fatal("duplicate map keys must be rejected")
	}
	// Truncated input.
	if _, err := DecodeCBOR([]byte{0x45, 0x01, 0x02}); err == nil {
		t.Fatal("truncated byte string must be rejected")
	}
	// Trailing bytes.
	if _, err := DecodeCBOR([]byte{0x01, 0x02}); err == nil {
		t.Fatal("trailing bytes must be rejected")
	}
	// Indefinite-length map: {_ "a": 1, "b": [2]}.
	indefinite := []byte{0xbf, 0x61, 'a', 0x01, 0x61, 'b', 0x81, 0x02, 0xff}
	decoded, err = DecodeCBOR(indefinite)
	if err != nil {
		t.Fatalf("indefinite map: %v", err)
	}
	indefiniteFields := decoded.(map[any]any)
	if indefiniteFields["a"].(uint64) != 1 {
		t.Fatalf("unexpected indefinite map: %v", indefiniteFields)
	}
	// Indefinite byte string: (_ h'0102', h'03').
	indefiniteBytes := []byte{0x5f, 0x42, 0x01, 0x02, 0x41, 0x03, 0xff}
	decoded, err = DecodeCBOR(indefiniteBytes)
	if err != nil {
		t.Fatalf("indefinite bytes: %v", err)
	}
	if string(decoded.([]byte)) != "\x01\x02\x03" {
		t.Fatalf("unexpected indefinite bytes: %v", decoded)
	}
}

func TestCOSEKeyParsing(t *testing.T) {
	ecKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate key: %v", err)
	}
	x := make([]byte, 32)
	y := make([]byte, 32)
	ecKey.X.FillBytes(x)
	ecKey.Y.FillBytes(y)
	validEC, err := EncodeCBOR(map[int64]any{1: int64(2), 3: AlgES256, -1: int64(1), -2: x, -3: y})
	if err != nil {
		t.Fatalf("encode EC key: %v", err)
	}
	parsed, err := ParseCredentialPublicKey(validEC)
	if err != nil {
		t.Fatalf("parse EC key: %v", err)
	}
	if parsed.Alg != AlgES256 || parsed.EC == nil || AlgorithmName(parsed.Alg) != "ES256" {
		t.Fatalf("unexpected parsed EC key: %+v", parsed)
	}

	// Unsupported algorithm (EdDSA -8) must be rejected with a stable code.
	unsupported, _ := EncodeCBOR(map[int64]any{1: int64(1), 3: int64(-8), -1: int64(6), -2: []byte{1, 2, 3}})
	if _, err := ParseCredentialPublicKey(unsupported); CodeOf(err) != ErrCodeUnsupportedAlgorithm {
		t.Fatalf("expected unsupported algorithm, got %v (%s)", err, CodeOf(err))
	}
	// Wrong curve for ES256.
	wrongCurve, _ := EncodeCBOR(map[int64]any{1: int64(2), 3: AlgES256, -1: int64(2), -2: x, -3: y})
	if _, err := ParseCredentialPublicKey(wrongCurve); CodeOf(err) != ErrCodeUnsupportedAlgorithm {
		t.Fatalf("expected unsupported curve, got %v (%s)", err, CodeOf(err))
	}
	// Point not on the curve.
	badPoint, _ := EncodeCBOR(map[int64]any{1: int64(2), 3: AlgES256, -1: int64(1), -2: x, -3: make([]byte, 32)})
	if _, err := ParseCredentialPublicKey(badPoint); CodeOf(err) != ErrCodeInvalidPublicKey {
		t.Fatalf("expected invalid public key, got %v (%s)", err, CodeOf(err))
	}
	// RSA key below 2048 bits must be rejected.
	smallN := make([]byte, 128)
	smallN[0] = 1
	smallRSA, _ := EncodeCBOR(map[int64]any{1: int64(3), 3: AlgRS256, -1: smallN, -2: []byte{1, 0, 1}})
	if _, err := ParseCredentialPublicKey(smallRSA); CodeOf(err) != ErrCodeInvalidPublicKey {
		t.Fatalf("expected invalid RSA key, got %v (%s)", err, CodeOf(err))
	}
	// Not a map.
	if _, err := ParseCredentialPublicKey([]byte{0x01}); CodeOf(err) != ErrCodeInvalidPublicKey {
		t.Fatalf("expected invalid public key for non-map, got %v", err)
	}
}

func TestOriginValidation(t *testing.T) {
	cases := []struct {
		origin   string
		expected string
		allowed  []string
		want     bool
	}{
		{testOrigin, testOrigin, nil, true},
		{"http://localhost:18084/", testOrigin, nil, true},
		{"HTTP://LOCALHOST:18084", testOrigin, nil, true},
		{"http://localhost:18085", testOrigin, nil, false},
		{"https://localhost:18084", testOrigin, nil, false},
		{"http://localhost:18084/path", testOrigin, nil, false},
		{"http://localhost:18084?x=1", testOrigin, nil, false},
		{"http://localhost:18084", testOrigin, []string{"http://localhost:18084", "https://cp.example.com"}, true},
		{"https://cp.example.com", testOrigin, []string{"https://cp.example.com"}, true},
		{"https://evil.example.com", testOrigin, []string{"https://cp.example.com"}, false},
		{"null", testOrigin, nil, false},
		{"", testOrigin, nil, false},
	}
	for _, tc := range cases {
		if got := originAllowed(tc.origin, tc.expected, tc.allowed); got != tc.want {
			t.Errorf("originAllowed(%q, %q, %v) = %v, want %v", tc.origin, tc.expected, tc.allowed, got, tc.want)
		}
	}
}

func TestChallengeHashToleratesPadding(t *testing.T) {
	challenge, err := RandomChallenge()
	if err != nil {
		t.Fatalf("random challenge: %v", err)
	}
	hash, err := ChallengeHash(challenge)
	if err != nil {
		t.Fatalf("challenge hash: %v", err)
	}
	raw, _ := DecodeBase64URL(challenge)
	padded := base64.URLEncoding.EncodeToString(raw)
	paddedHash, err := ChallengeHash(padded)
	if err != nil {
		t.Fatalf("padded challenge hash: %v", err)
	}
	if hash != paddedHash {
		t.Fatalf("challenge hash must be stable across padding: %s vs %s", hash, paddedHash)
	}
	if hash == challenge {
		t.Fatal("challenge hash must not equal the raw challenge")
	}
}

func registerWith(t *testing.T, alg int64, format string) (*SoftwareAuthenticator, *RegisteredCredential, string) {
	t.Helper()
	authenticator, err := NewSoftwareAuthenticator(alg, testRPID, testOrigin, "user-1")
	if err != nil {
		t.Fatalf("new authenticator: %v", err)
	}
	challenge, err := RandomChallenge()
	if err != nil {
		t.Fatalf("challenge: %v", err)
	}
	response, err := authenticator.Create(CreateOptions{Challenge: challenge, Format: format})
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	credential, err := VerifyRegistration(RegistrationInput{
		ClientDataJSON:    response.ClientDataRaw,
		AttestationObject: response.AttestationRaw,
		ExpectedChallenge: challenge,
		ExpectedRPID:      testRPID,
		ExpectedOrigin:    testOrigin,
	})
	if err != nil {
		t.Fatalf("verify registration: %v", err)
	}
	return authenticator, credential, challenge
}

func assertWith(t *testing.T, authenticator *SoftwareAuthenticator, credential *RegisteredCredential, options AssertOptions) (*AssertionResult, error) {
	t.Helper()
	challenge, err := RandomChallenge()
	if err != nil {
		t.Fatalf("challenge: %v", err)
	}
	options.Challenge = challenge
	response, err := authenticator.Assert(options)
	if err != nil {
		t.Fatalf("assert: %v", err)
	}
	return VerifyAssertion(AssertionInput{
		CredentialID:       response.CredentialIDRaw,
		ClientDataJSON:     response.ClientDataRaw,
		AuthenticatorData:  response.AuthenticatorDataRaw,
		Signature:          response.SignatureRaw,
		UserHandle:         response.UserHandleRaw,
		ExpectedChallenge:  challenge,
		ExpectedRPID:       testRPID,
		ExpectedOrigin:     testOrigin,
		ExpectedUserHandle: []byte("user-1"),
		StoredPublicKey:    credential.PublicKey,
		StoredSignCount:    credential.SignCount,
	})
}

func TestRegistrationAndAssertionES256(t *testing.T) {
	authenticator, credential, _ := registerWith(t, AlgES256, AttestationNone)
	if credential.Alg != AlgES256 || credential.AlgName != "ES256" {
		t.Fatalf("unexpected credential alg: %+v", credential)
	}
	if credential.AttestationFormat != "none" || !credential.UserPresent || !credential.UserVerified {
		t.Fatalf("unexpected credential flags: %+v", credential)
	}
	if len(credential.CredentialID) != 32 || credential.CredentialIDBase64 != b64(credential.CredentialID) {
		t.Fatalf("unexpected credential id: %v", credential.CredentialID)
	}
	if credential.SignCount != 0 {
		t.Fatalf("unexpected initial sign count: %d", credential.SignCount)
	}

	// Assertion with counter 0 -> 0 is allowed (some authenticators do not
	// implement a counter); a later assertion with a higher counter works too.
	result, err := assertWith(t, authenticator, credential, AssertOptions{SignCount: 0, FixedCounter: true, Flags: FlagUserPresent | FlagUserVerified})
	if err != nil {
		t.Fatalf("assertion with zero counter: %v", err)
	}
	if result.SignCount != 0 || !result.UserVerified {
		t.Fatalf("unexpected assertion result: %+v", result)
	}
	result, err = assertWith(t, authenticator, credential, AssertOptions{SignCount: 7, Flags: FlagUserPresent | FlagUserVerified})
	if err != nil {
		t.Fatalf("assertion with counter 7: %v", err)
	}
	if result.SignCount != 7 {
		t.Fatalf("unexpected counter: %d", result.SignCount)
	}
	if string(result.UserHandle) != "user-1" {
		t.Fatalf("unexpected user handle: %q", result.UserHandle)
	}
}

func TestRegistrationAndAssertionRS256(t *testing.T) {
	authenticator, credential, _ := registerWith(t, AlgRS256, AttestationNone)
	if credential.Alg != AlgRS256 || credential.AlgName != "RS256" {
		t.Fatalf("unexpected credential alg: %+v", credential)
	}
	result, err := assertWith(t, authenticator, credential, AssertOptions{SignCount: 3})
	if err != nil {
		t.Fatalf("RS256 assertion: %v", err)
	}
	if result.SignCount != 3 {
		t.Fatalf("unexpected counter: %d", result.SignCount)
	}
}

func TestPackedSelfAttestationAccepted(t *testing.T) {
	authenticator, credential, _ := registerWith(t, AlgES256, AttestationPacked)
	if credential.AttestationFormat != "packed" {
		t.Fatalf("unexpected attestation format: %s", credential.AttestationFormat)
	}
	if _, err := assertWith(t, authenticator, credential, AssertOptions{SignCount: 1}); err != nil {
		t.Fatalf("assertion after packed registration: %v", err)
	}
}

func TestRegistrationNegatives(t *testing.T) {
	authenticator, err := NewSoftwareAuthenticator(AlgES256, testRPID, testOrigin, "user-1")
	if err != nil {
		t.Fatalf("new authenticator: %v", err)
	}
	challenge, _ := RandomChallenge()
	valid, err := authenticator.Create(CreateOptions{Challenge: challenge})
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	base := RegistrationInput{
		ClientDataJSON:    valid.ClientDataRaw,
		AttestationObject: valid.AttestationRaw,
		ExpectedChallenge: challenge,
		ExpectedRPID:      testRPID,
		ExpectedOrigin:    testOrigin,
	}

	t.Run("wrong challenge", func(t *testing.T) {
		other, _ := RandomChallenge()
		response, _ := authenticator.Create(CreateOptions{Challenge: other})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeChallengeMismatch {
			t.Fatalf("expected challenge mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong origin", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Origin: "https://evil.example.com"})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeOriginMismatch {
			t.Fatalf("expected origin mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong rp id", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, RPID: "evil.example.com"})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeRPIDMismatch {
			t.Fatalf("expected rp id mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong type", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Type: "webauthn.get"})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeTypeMismatch {
			t.Fatalf("expected type mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("cross origin", func(t *testing.T) {
		raw, _ := json.Marshal(map[string]any{"type": "webauthn.create", "challenge": challenge, "origin": testOrigin, "crossOrigin": true})
		input := base
		input.ClientDataJSON = raw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeOriginMismatch {
			t.Fatalf("expected origin mismatch for crossOrigin, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("user not present", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Flags: FlagUserVerified})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeUserNotPresent {
			t.Fatalf("expected user not present, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("unsupported attestation format", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Format: "fido-u2f"})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeAttestationUnsupported {
			t.Fatalf("expected unsupported attestation, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("packed with x5c rejected", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Format: AttestationPacked})
		fields, err := DecodeCBOR(response.AttestationRaw)
		if err != nil {
			t.Fatalf("decode attestation: %v", err)
		}
		statement := fields.(map[any]any)["attStmt"].(map[any]any)
		statement["x5c"] = []any{[]byte{1, 2, 3}}
		tampered, err := EncodeCBOR(map[string]any{
			"fmt":      "packed",
			"attStmt":  map[string]any{"alg": statement["alg"], "sig": statement["sig"], "x5c": []any{[]byte{1, 2, 3}}},
			"authData": fields.(map[any]any)["authData"],
		})
		if err != nil {
			t.Fatalf("encode tampered attestation: %v", err)
		}
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = tampered
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeAttestationUnsupported {
			t.Fatalf("expected unsupported attestation for x5c, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("packed self attestation bad signature", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, Format: AttestationPacked})
		fields, _ := DecodeCBOR(response.AttestationRaw)
		statement := fields.(map[any]any)["attStmt"].(map[any]any)
		signature := append([]byte(nil), statement["sig"].([]byte)...)
		signature[len(signature)-1] ^= 0xff
		tampered, _ := EncodeCBOR(map[string]any{
			"fmt":      "packed",
			"attStmt":  map[string]any{"alg": statement["alg"], "sig": signature},
			"authData": fields.(map[any]any)["authData"],
		})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = tampered
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeSignatureInvalid {
			t.Fatalf("expected signature invalid, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("none with non-empty attStmt", func(t *testing.T) {
		fields, _ := DecodeCBOR(valid.AttestationRaw)
		tampered, _ := EncodeCBOR(map[string]any{
			"fmt":      "none",
			"attStmt":  map[string]any{"alg": AlgES256},
			"authData": fields.(map[any]any)["authData"],
		})
		input := base
		input.AttestationObject = tampered
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeInvalidAttestation {
			t.Fatalf("expected invalid attestation, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("malformed client data", func(t *testing.T) {
		input := base
		input.ClientDataJSON = []byte("{not json")
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeInvalidClientData {
			t.Fatalf("expected invalid client data, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("malformed attestation object", func(t *testing.T) {
		input := base
		input.AttestationObject = []byte{0xff, 0xff}
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeInvalidAttestation {
			t.Fatalf("expected invalid attestation, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("missing attested credential data", func(t *testing.T) {
		// Build an attestation object whose authData has no AT flag.
		rpHash := sha256.Sum256([]byte(testRPID))
		authData := append(append([]byte(nil), rpHash[:]...), FlagUserPresent, 0, 0, 0, 0)
		tampered, _ := EncodeCBOR(map[string]any{"fmt": "none", "attStmt": map[string]any{}, "authData": authData})
		input := base
		input.AttestationObject = tampered
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeInvalidAttestation {
			t.Fatalf("expected invalid attestation, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("credential id too short", func(t *testing.T) {
		response, _ := authenticator.Create(CreateOptions{Challenge: challenge, CredentialID: []byte{1, 2, 3}})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AttestationObject = response.AttestationRaw
		if _, err := VerifyRegistration(input); CodeOf(err) != ErrCodeInvalidAttestation {
			t.Fatalf("expected invalid attestation for short credential id, got %v (%s)", err, CodeOf(err))
		}
	})
}

func TestAssertionNegatives(t *testing.T) {
	authenticator, credential, _ := registerWith(t, AlgES256, AttestationNone)
	challenge, _ := RandomChallenge()
	valid, err := authenticator.Assert(AssertOptions{Challenge: challenge, SignCount: 5, Flags: FlagUserPresent | FlagUserVerified})
	if err != nil {
		t.Fatalf("assert: %v", err)
	}
	base := AssertionInput{
		CredentialID:       valid.CredentialIDRaw,
		ClientDataJSON:     valid.ClientDataRaw,
		AuthenticatorData:  valid.AuthenticatorDataRaw,
		Signature:          valid.SignatureRaw,
		UserHandle:         valid.UserHandleRaw,
		ExpectedChallenge:  challenge,
		ExpectedRPID:       testRPID,
		ExpectedOrigin:     testOrigin,
		ExpectedUserHandle: []byte("user-1"),
		StoredPublicKey:    credential.PublicKey,
		StoredSignCount:    4,
	}
	if _, err := VerifyAssertion(base); err != nil {
		t.Fatalf("baseline assertion should pass: %v", err)
	}

	t.Run("wrong challenge", func(t *testing.T) {
		other, _ := RandomChallenge()
		response, _ := authenticator.Assert(AssertOptions{Challenge: other, SignCount: 6})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeChallengeMismatch {
			t.Fatalf("expected challenge mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong origin", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, Origin: "https://evil.example.com", SignCount: 6})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeOriginMismatch {
			t.Fatalf("expected origin mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong rp id", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, RPID: "evil.example.com", SignCount: 6})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeRPIDMismatch {
			t.Fatalf("expected rp id mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("wrong type", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, Type: "webauthn.create", SignCount: 6})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeTypeMismatch {
			t.Fatalf("expected type mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("tampered signature", func(t *testing.T) {
		input := base
		tampered := append([]byte(nil), valid.SignatureRaw...)
		tampered[len(tampered)-1] ^= 0xff
		input.Signature = tampered
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeSignatureInvalid {
			t.Fatalf("expected signature invalid, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("signed by a different key", func(t *testing.T) {
		other, _ := NewSoftwareAuthenticator(AlgES256, testRPID, testOrigin, "user-1")
		response, _ := other.Assert(AssertOptions{Challenge: challenge, SignCount: 6, CredentialID: credential.CredentialID, UserHandle: []byte("user-1")})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeSignatureInvalid {
			t.Fatalf("expected signature invalid for foreign key, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("sign count rollback", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, SignCount: 3})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		input.StoredSignCount = 4
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeSignCountRegression {
			t.Fatalf("expected sign count regression, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("sign count replay equal", func(t *testing.T) {
		input := base
		input.StoredSignCount = 5 // same counter as the presented assertion
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeSignCountRegression {
			t.Fatalf("expected sign count regression for replay, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("user not present", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, SignCount: 6, Flags: FlagUserVerified})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeUserNotPresent {
			t.Fatalf("expected user not present, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("attested credential data in assertion", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, SignCount: 6, Flags: FlagUserPresent | FlagUserVerified | FlagAttestedCredentialData})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeInvalidAssertion {
			t.Fatalf("expected invalid assertion, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("user handle mismatch", func(t *testing.T) {
		response, _ := authenticator.Assert(AssertOptions{Challenge: challenge, SignCount: 6, UserHandle: []byte("user-2")})
		input := base
		input.ClientDataJSON = response.ClientDataRaw
		input.AuthenticatorData = response.AuthenticatorDataRaw
		input.Signature = response.SignatureRaw
		input.UserHandle = response.UserHandleRaw
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeUserHandleMismatch {
			t.Fatalf("expected user handle mismatch, got %v (%s)", err, CodeOf(err))
		}
	})
	t.Run("missing stored public key", func(t *testing.T) {
		input := base
		input.StoredPublicKey = nil
		if _, err := VerifyAssertion(input); CodeOf(err) != ErrCodeInvalidPublicKey {
			t.Fatalf("expected invalid public key, got %v (%s)", err, CodeOf(err))
		}
	})
}

func TestOptionsShapes(t *testing.T) {
	registration := RegistrationOptions{
		RPID:            testRPID,
		RPName:          "RenameHub",
		Challenge:       "abc",
		UserID:          "user-1",
		UserName:        "admin",
		UserDisplayName: "Administrator",
		Timeout:         DefaultRegistrationTimeout,
		ExcludeCredentials: []CredentialDescriptor{
			{Type: CredentialTypePublicKey, ID: "cred-1"},
		},
	}.PublicKey()
	params := registration["pubKeyCredParams"].([]map[string]any)
	if len(params) != 2 || params[0]["alg"] != AlgES256 || params[1]["alg"] != AlgRS256 {
		t.Fatalf("unexpected pubKeyCredParams: %v", params)
	}
	user := registration["user"].(map[string]any)
	if user["id"] != b64([]byte("user-1")) {
		t.Fatalf("user.id must be base64url: %v", user["id"])
	}
	if registration["attestation"] != AttestationNone {
		t.Fatalf("unexpected attestation preference: %v", registration["attestation"])
	}
	exclude := registration["excludeCredentials"].([]CredentialDescriptor)
	if len(exclude) != 1 || exclude[0].ID != "cred-1" {
		t.Fatalf("unexpected excludeCredentials: %v", exclude)
	}

	assertion := AssertionOptions{RPID: testRPID, Challenge: "abc", Timeout: DefaultRegistrationTimeout}.PublicKey()
	if assertion["rpId"] != testRPID || assertion["challenge"] != "abc" {
		t.Fatalf("unexpected assertion options: %v", assertion)
	}
	if assertion["userVerification"] != "preferred" {
		t.Fatalf("unexpected userVerification: %v", assertion["userVerification"])
	}
}

func TestAuthenticatorDataParsingBounds(t *testing.T) {
	// 37 bytes is the minimum; shorter data is rejected.
	if _, err := ParseAuthenticatorData(make([]byte, 36)); err == nil {
		t.Fatal("short authenticator data must be rejected")
	}
	// Trailing bytes without extension flag are rejected.
	raw := make([]byte, 40)
	raw[32] = FlagUserPresent
	if _, err := ParseAuthenticatorData(raw); err == nil {
		t.Fatal("trailing bytes must be rejected")
	}
	// A valid 37-byte assertion authData parses and exposes flags.
	raw = make([]byte, 37)
	raw[32] = FlagUserPresent | FlagUserVerified
	raw[33], raw[34], raw[35], raw[36] = 0, 0, 0, 9
	parsed, err := ParseAuthenticatorData(raw)
	if err != nil {
		t.Fatalf("parse auth data: %v", err)
	}
	if parsed.SignCount != 9 || !parsed.UserPresent() || !parsed.UserVerified() || parsed.AttestedCredentialData() {
		t.Fatalf("unexpected parsed auth data: %+v", parsed)
	}
	// Build an authData with an unsupported credential algorithm and make sure
	// registration reports the unsupported algorithm code.
	authData := make([]byte, 0, 64)
	rpHash := sha256.Sum256([]byte(testRPID))
	authData = append(authData, rpHash[:]...)
	authData = append(authData, FlagUserPresent|FlagAttestedCredentialData)
	authData = append(authData, 0, 0, 0, 0)
	authData = append(authData, make([]byte, 16)...)
	credID := make([]byte, 32)
	authData = append(authData, 0, 32)
	authData = append(authData, credID...)
	unsupportedKey, _ := EncodeCBOR(map[int64]any{1: int64(1), 3: int64(-8), -1: int64(6), -2: []byte{1, 2, 3}})
	authData = append(authData, unsupportedKey...)
	attestation, _ := EncodeCBOR(map[string]any{"fmt": "none", "attStmt": map[string]any{}, "authData": authData})
	challenge, _ := RandomChallenge()
	clientData, _ := json.Marshal(map[string]any{"type": "webauthn.create", "challenge": challenge, "origin": testOrigin})
	if _, err := VerifyRegistration(RegistrationInput{
		ClientDataJSON:    clientData,
		AttestationObject: attestation,
		ExpectedChallenge: challenge,
		ExpectedRPID:      testRPID,
		ExpectedOrigin:    testOrigin,
	}); CodeOf(err) != ErrCodeUnsupportedAlgorithm {
		t.Fatalf("expected unsupported algorithm, got %v (%s)", err, CodeOf(err))
	}
}
