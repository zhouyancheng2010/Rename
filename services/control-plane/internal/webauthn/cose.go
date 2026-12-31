package webauthn

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rsa"
	"crypto/sha256"
	"fmt"
	"math/big"
)

// COSE algorithm identifiers (IANA COSE Algorithms registry).
const (
	AlgES256 int64 = -7
	AlgRS256 int64 = -257

	// COSE key type / curve identifiers.
	coseKeyTypeEC2 = 2
	coseKeyTypeRSA = 3
	coseCurveP256  = 1
)

// AlgorithmName returns the JOSE/COSE algorithm name used in API responses and
// stored credential metadata.
func AlgorithmName(alg int64) string {
	switch alg {
	case AlgES256:
		return "ES256"
	case AlgRS256:
		return "RS256"
	default:
		return fmt.Sprintf("alg:%d", alg)
	}
}

// CredentialPublicKey is a parsed COSE credential public key. Raw holds the
// original COSE key bytes exactly as received in authenticatorData; the HTTP
// layer stores those bytes (base64url) in webauthn_credentials.public_key.
type CredentialPublicKey struct {
	Alg int64
	EC  *ecdsa.PublicKey
	RSA *rsa.PublicKey
	Raw []byte
}

// ParseCredentialPublicKey parses a COSE_Key structure (RFC 8152 section 7).
// Only ES256 (EC2 / P-256) and RS256 (RSA, >= 2048 bits) keys are accepted;
// every other key type or algorithm is rejected with an explicit
// webauthn_unsupported_algorithm error.
func ParseCredentialPublicKey(coseBytes []byte) (*CredentialPublicKey, error) {
	if len(coseBytes) == 0 {
		return nil, newError(ErrCodeInvalidPublicKey, "credential public key is empty")
	}
	decoded, consumed, err := decodeCBOR(coseBytes)
	if err != nil {
		return nil, newError(ErrCodeInvalidPublicKey, "credential public key is not valid CBOR: "+err.Error())
	}
	if consumed != len(coseBytes) {
		return nil, newError(ErrCodeInvalidPublicKey, "credential public key has trailing bytes")
	}
	fields, ok := decoded.(map[any]any)
	if !ok {
		return nil, newError(ErrCodeInvalidPublicKey, "credential public key is not a COSE_Key map")
	}
	keyType, ok := coseInt(fields, 1)
	if !ok {
		return nil, newError(ErrCodeInvalidPublicKey, "COSE key is missing kty")
	}
	algorithm, ok := coseInt(fields, 3)
	if !ok {
		return nil, newError(ErrCodeInvalidPublicKey, "COSE key is missing alg")
	}
	key := &CredentialPublicKey{Alg: algorithm, Raw: append([]byte(nil), coseBytes...)}
	switch algorithm {
	case AlgES256:
		if keyType != coseKeyTypeEC2 {
			return nil, newError(ErrCodeInvalidPublicKey, "ES256 key must be an EC2 key")
		}
		curve, ok := coseInt(fields, -1)
		if !ok || curve != coseCurveP256 {
			return nil, newError(ErrCodeUnsupportedAlgorithm,
				"only the P-256 curve is supported for ES256 credentials")
		}
		xBytes, okX := coseBytesValue(fields, -2)
		yBytes, okY := coseBytesValue(fields, -3)
		if !okX || !okY || len(xBytes) != 32 || len(yBytes) != 32 {
			return nil, newError(ErrCodeInvalidPublicKey, "ES256 key must contain 32-byte x and y coordinates")
		}
		x := new(big.Int).SetBytes(xBytes)
		y := new(big.Int).SetBytes(yBytes)
		if !elliptic.P256().IsOnCurve(x, y) {
			return nil, newError(ErrCodeInvalidPublicKey, "ES256 public key is not on the P-256 curve")
		}
		key.EC = &ecdsa.PublicKey{Curve: elliptic.P256(), X: x, Y: y}
	case AlgRS256:
		if keyType != coseKeyTypeRSA {
			return nil, newError(ErrCodeInvalidPublicKey, "RS256 key must be an RSA key")
		}
		modulusBytes, okN := coseBytesValue(fields, -1)
		exponentBytes, okE := coseBytesValue(fields, -2)
		if !okN || !okE || len(modulusBytes) == 0 || len(exponentBytes) == 0 {
			return nil, newError(ErrCodeInvalidPublicKey, "RS256 key must contain modulus and exponent")
		}
		modulus := new(big.Int).SetBytes(modulusBytes)
		if modulus.BitLen() < 2048 {
			return nil, newError(ErrCodeInvalidPublicKey, "RS256 public key must be at least 2048 bits")
		}
		if len(exponentBytes) > 4 {
			return nil, newError(ErrCodeInvalidPublicKey, "RS256 public exponent is too large")
		}
		exponent := new(big.Int).SetBytes(exponentBytes)
		if !exponent.IsInt64() || exponent.Int64() < 3 || exponent.Int64() > (1<<31)-1 {
			return nil, newError(ErrCodeInvalidPublicKey, "RS256 public exponent is invalid")
		}
		key.RSA = &rsa.PublicKey{N: modulus, E: int(exponent.Int64())}
	default:
		return nil, newError(ErrCodeUnsupportedAlgorithm,
			fmt.Sprintf("unsupported credential algorithm %d (supported: ES256 -7, RS256 -257)", algorithm))
	}
	return key, nil
}

// Verify checks a WebAuthn signature over message. For ES256 the signature is
// ASN.1 DER encoded (as required by WebAuthn); for RS256 it is PKCS#1 v1.5.
func (k *CredentialPublicKey) Verify(message, signature []byte) error {
	if k == nil {
		return newError(ErrCodeInvalidPublicKey, "credential public key is missing")
	}
	if len(signature) == 0 {
		return newError(ErrCodeSignatureInvalid, "signature is empty")
	}
	digest := sha256.Sum256(message)
	switch k.Alg {
	case AlgES256:
		if k.EC == nil {
			return newError(ErrCodeInvalidPublicKey, "ES256 public key is missing")
		}
		if !ecdsa.VerifyASN1(k.EC, digest[:], signature) {
			return newError(ErrCodeSignatureInvalid, "ES256 signature verification failed")
		}
		return nil
	case AlgRS256:
		if k.RSA == nil {
			return newError(ErrCodeInvalidPublicKey, "RS256 public key is missing")
		}
		if err := rsa.VerifyPKCS1v15(k.RSA, crypto.SHA256, digest[:], signature); err != nil {
			return newError(ErrCodeSignatureInvalid, "RS256 signature verification failed")
		}
		return nil
	default:
		return newError(ErrCodeUnsupportedAlgorithm, "unsupported credential algorithm")
	}
}

// VerifyMessageWithAlg verifies a signature produced with an explicitly
// declared algorithm (used for packed self-attestation, where attStmt.alg
// must match the credential key algorithm).
func (k *CredentialPublicKey) VerifyMessageWithAlg(alg int64, message, signature []byte) error {
	if alg != k.Alg {
		return newError(ErrCodeInvalidAttestation,
			fmt.Sprintf("attestation algorithm %s does not match credential key algorithm %s",
				AlgorithmName(alg), AlgorithmName(k.Alg)))
	}
	return k.Verify(message, signature)
}

func coseInt(fields map[any]any, key int64) (int64, bool) {
	value, ok := coseLookup(fields, key)
	if !ok {
		return 0, false
	}
	switch typed := value.(type) {
	case int64:
		return typed, true
	case uint64:
		if typed > 1<<62 {
			return 0, false
		}
		return int64(typed), true
	default:
		return 0, false
	}
}

func coseBytesValue(fields map[any]any, key int64) ([]byte, bool) {
	value, ok := coseLookup(fields, key)
	if !ok {
		return nil, false
	}
	bytes, ok := value.([]byte)
	return bytes, ok
}

// coseLookup resolves a COSE integer label. Positive labels decode as uint64
// and negative labels as int64; lookups accept either representation.
func coseLookup(fields map[any]any, key int64) (any, bool) {
	if key >= 0 {
		if value, ok := fields[uint64(key)]; ok {
			return value, true
		}
		if value, ok := fields[key]; ok {
			return value, true
		}
		return nil, false
	}
	if value, ok := fields[key]; ok {
		return value, true
	}
	return nil, false
}

// mapField returns a string-keyed field from a decoded CBOR map.
func mapField(fields map[any]any, name string) (any, bool) {
	value, ok := fields[name]
	return value, ok
}

// mapBytesField returns a byte-string field from a decoded CBOR map.
func mapBytesField(fields map[any]any, name string) ([]byte, bool) {
	value, ok := mapField(fields, name)
	if !ok {
		return nil, false
	}
	bytes, ok := value.([]byte)
	return bytes, ok
}

// mapStringField returns a text-string field from a decoded CBOR map.
func mapStringField(fields map[any]any, name string) (string, bool) {
	value, ok := mapField(fields, name)
	if !ok {
		return "", false
	}
	text, ok := value.(string)
	return text, ok
}

// mapIntField returns an integer field from a decoded CBOR map.
func mapIntField(fields map[any]any, name string) (int64, bool) {
	value, ok := mapField(fields, name)
	if !ok {
		return 0, false
	}
	switch typed := value.(type) {
	case int64:
		return typed, true
	case uint64:
		if typed > 1<<62 {
			return 0, false
		}
		return int64(typed), true
	default:
		return 0, false
	}
}
