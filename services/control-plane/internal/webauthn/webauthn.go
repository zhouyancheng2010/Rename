package webauthn

import (
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"strings"
	"time"
)

// Stable error codes returned by the verification layer. The HTTP layer maps
// them directly onto the API error codes documented in API_ENTERPRISE.md.
const (
	ErrCodeInvalidClientData      = "webauthn_invalid_client_data"
	ErrCodeChallengeMismatch      = "webauthn_challenge_mismatch"
	ErrCodeOriginMismatch         = "webauthn_origin_mismatch"
	ErrCodeTypeMismatch           = "webauthn_type_mismatch"
	ErrCodeRPIDMismatch           = "webauthn_rp_id_mismatch"
	ErrCodeInvalidAttestation     = "webauthn_invalid_attestation"
	ErrCodeAttestationUnsupported = "webauthn_attestation_unsupported"
	ErrCodeUnsupportedAlgorithm   = "webauthn_unsupported_algorithm"
	ErrCodeInvalidAssertion       = "webauthn_invalid_assertion"
	ErrCodeSignatureInvalid       = "webauthn_signature_invalid"
	ErrCodeSignCountRegression    = "webauthn_sign_count_regression"
	ErrCodeUserNotPresent         = "webauthn_user_not_present"
	ErrCodeInvalidPublicKey       = "webauthn_invalid_public_key"
	ErrCodeUserHandleMismatch     = "webauthn_user_handle_mismatch"
)

// Authenticator data flags (WebAuthn Level 2 section 6.1).
const (
	FlagUserPresent            byte = 0x01
	FlagUserVerified           byte = 0x04
	FlagBackupEligible         byte = 0x08
	FlagBackupState            byte = 0x10
	FlagAttestedCredentialData byte = 0x40
	FlagExtensionData          byte = 0x80
)

// Supported attestation statement formats.
const (
	AttestationNone   = "none"
	AttestationPacked = "packed"
)

// Credential types and transports.
const (
	CredentialTypePublicKey = "public-key"
)

const (
	challengeBytes  = 32
	challengeMaxTTL = 30 * time.Minute
)

// Error is a verification failure carrying a stable machine-readable code.
type Error struct {
	Code    string
	Message string
}

func (e *Error) Error() string {
	if e == nil {
		return ""
	}
	return e.Message
}

func newError(code, message string) *Error {
	return &Error{Code: code, Message: message}
}

// CodeOf extracts the stable error code from an error, or "" when the error
// did not originate from this package.
func CodeOf(err error) string {
	if err == nil {
		return ""
	}
	var verificationError *Error
	if errors.As(err, &verificationError) {
		return verificationError.Code
	}
	return ""
}

// MessageOf extracts the human-readable message from a verification error.
func MessageOf(err error) string {
	if err == nil {
		return ""
	}
	var verificationError *Error
	if errors.As(err, &verificationError) {
		return verificationError.Message
	}
	return err.Error()
}

/* ------------------------------ base64url -------------------------------- */

// RandomChallenge generates a 32-byte random challenge encoded as unpadded
// base64url, which is the WebAuthn wire format.
func RandomChallenge() (string, error) {
	raw := make([]byte, challengeBytes)
	if _, err := rand.Read(raw); err != nil {
		return "", fmt.Errorf("generate webauthn challenge: %w", err)
	}
	return base64.RawURLEncoding.EncodeToString(raw), nil
}

// EncodeBase64URL encodes bytes in the WebAuthn base64url (unpadded) format.
func EncodeBase64URL(raw []byte) string {
	return base64.RawURLEncoding.EncodeToString(raw)
}

// DecodeBase64URL decodes a WebAuthn base64url value. Unpadded base64url is
// canonical; padded base64url, standard base64 and missing padding are
// accepted for interoperability with browsers and test clients.
func DecodeBase64URL(value string) ([]byte, error) {
	trimmed := strings.TrimSpace(value)
	if trimmed == "" {
		return nil, errors.New("value is empty")
	}
	compact := strings.Map(func(character rune) rune {
		switch character {
		case ' ', '\t', '\r', '\n':
			return -1
		}
		return character
	}, trimmed)
	if decoded, err := base64.RawURLEncoding.DecodeString(compact); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.URLEncoding.DecodeString(compact); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.RawStdEncoding.DecodeString(compact); err == nil {
		return decoded, nil
	}
	if decoded, err := base64.StdEncoding.DecodeString(compact); err == nil {
		return decoded, nil
	}
	return nil, errors.New("value is not valid base64url")
}

// ChallengeHash returns the hex SHA-256 digest used as the database key for a
// challenge. Hashing the decoded challenge bytes makes the lookup tolerant of
// base64url padding differences while remaining one-to-one for real challenges.
func ChallengeHash(challenge string) (string, error) {
	decoded, err := DecodeBase64URL(challenge)
	if err != nil {
		return "", err
	}
	digest := sha256.Sum256(decoded)
	return hex.EncodeToString(digest[:]), nil
}

/* ----------------------------- clientDataJSON ---------------------------- */

// ClientData is the subset of the collected client data inspected by WebAuthn.
type ClientData struct {
	Type         string `json:"type"`
	Challenge    string `json:"challenge"`
	Origin       string `json:"origin"`
	CrossOrigin  bool   `json:"crossOrigin"`
	TokenBinding any    `json:"tokenBinding,omitempty"`
}

// ParseClientData decodes and validates the JSON structure of clientDataJSON.
func ParseClientData(raw []byte) (ClientData, error) {
	if len(raw) == 0 {
		return ClientData{}, newError(ErrCodeInvalidClientData, "clientDataJSON is empty")
	}
	if len(raw) > 64*1024 {
		return ClientData{}, newError(ErrCodeInvalidClientData, "clientDataJSON is too large")
	}
	var data ClientData
	decoder := json.NewDecoder(strings.NewReader(string(raw)))
	if err := decoder.Decode(&data); err != nil {
		return ClientData{}, newError(ErrCodeInvalidClientData, "clientDataJSON is not valid JSON")
	}
	if data.Type == "" || data.Challenge == "" || data.Origin == "" {
		return ClientData{}, newError(ErrCodeInvalidClientData,
			"clientDataJSON must contain type, challenge and origin")
	}
	return data, nil
}

func validateClientData(data ClientData, expectedType, expectedChallenge, expectedOrigin string, allowedOrigins []string) error {
	if data.Type != expectedType {
		return newError(ErrCodeTypeMismatch,
			fmt.Sprintf("clientDataJSON type %q does not match expected %q", data.Type, expectedType))
	}
	if data.CrossOrigin {
		return newError(ErrCodeOriginMismatch, "cross-origin WebAuthn ceremonies are not accepted")
	}
	expectedChallengeBytes, err := DecodeBase64URL(expectedChallenge)
	if err != nil || len(expectedChallengeBytes) == 0 {
		return newError(ErrCodeChallengeMismatch, "expected challenge is not valid base64url")
	}
	actualChallengeBytes, err := DecodeBase64URL(data.Challenge)
	if err != nil || len(actualChallengeBytes) == 0 {
		return newError(ErrCodeChallengeMismatch, "clientDataJSON challenge is not valid base64url")
	}
	if subtle.ConstantTimeCompare(expectedChallengeBytes, actualChallengeBytes) != 1 {
		return newError(ErrCodeChallengeMismatch, "clientDataJSON challenge does not match the expected challenge")
	}
	if !originAllowed(data.Origin, expectedOrigin, allowedOrigins) {
		return newError(ErrCodeOriginMismatch,
			fmt.Sprintf("clientDataJSON origin %q is not an allowed origin", data.Origin))
	}
	return nil
}

// originAllowed compares an origin reported by the client with the expected
// origin and an optional allow-list. Scheme and host are compared
// case-insensitively; the origin must not carry a path, query or fragment.
func originAllowed(origin, expected string, allowed []string) bool {
	candidates := make([]string, 0, len(allowed)+1)
	if strings.TrimSpace(expected) != "" {
		candidates = append(candidates, expected)
	}
	candidates = append(candidates, allowed...)
	for _, candidate := range candidates {
		if sameOrigin(origin, candidate) {
			return true
		}
	}
	return false
}

func sameOrigin(actual, expected string) bool {
	actualURL, err := url.Parse(strings.TrimSpace(actual))
	if err != nil || actualURL.Scheme == "" || actualURL.Host == "" {
		return false
	}
	expectedURL, err := url.Parse(strings.TrimSpace(expected))
	if err != nil || expectedURL.Scheme == "" || expectedURL.Host == "" {
		return false
	}
	if actualURL.Path != "" && actualURL.Path != "/" {
		return false
	}
	if expectedURL.Path != "" && expectedURL.Path != "/" {
		return false
	}
	if actualURL.RawQuery != "" || actualURL.Fragment != "" {
		return false
	}
	return strings.EqualFold(actualURL.Scheme, expectedURL.Scheme) &&
		strings.EqualFold(actualURL.Host, expectedURL.Host)
}

/* --------------------------- options (publicKey) ------------------------- */

// CredentialDescriptor is a WebAuthn PublicKeyCredentialDescriptor.
type CredentialDescriptor struct {
	Type       string   `json:"type"`
	ID         string   `json:"id"`
	Transports []string `json:"transports,omitempty"`
}

// RegistrationOptions describes the parameters for navigator.credentials.create.
type RegistrationOptions struct {
	RPID               string
	RPName             string
	Challenge          string
	UserID             string
	UserName           string
	UserDisplayName    string
	Timeout            time.Duration
	ExcludeCredentials []CredentialDescriptor
}

// PublicKey renders the options in the PublicKeyCredentialCreationOptions shape
// returned to browsers.
func (o RegistrationOptions) PublicKey() map[string]any {
	timeout := o.Timeout
	if timeout <= 0 {
		timeout = 60 * time.Second
	}
	exclude := o.ExcludeCredentials
	if exclude == nil {
		exclude = []CredentialDescriptor{}
	}
	return map[string]any{
		"rp":   map[string]any{"id": o.RPID, "name": o.RPName},
		"user": map[string]any{"id": EncodeBase64URL([]byte(o.UserID)), "name": o.UserName, "displayName": o.UserDisplayName},
		"challenge": o.Challenge,
		"pubKeyCredParams": []map[string]any{
			{"type": CredentialTypePublicKey, "alg": AlgES256},
			{"type": CredentialTypePublicKey, "alg": AlgRS256},
		},
		"timeout":     int64(timeout / time.Millisecond),
		"attestation": AttestationNone,
		"authenticatorSelection": map[string]any{
			"residentKey":      "preferred",
			"userVerification": "preferred",
		},
		"excludeCredentials": exclude,
	}
}

// AssertionOptions describes the parameters for navigator.credentials.get.
type AssertionOptions struct {
	RPID             string
	Challenge        string
	Timeout          time.Duration
	AllowCredentials []CredentialDescriptor
	UserVerification string
}

// PublicKey renders the options in the PublicKeyCredentialRequestOptions shape
// returned to browsers.
func (o AssertionOptions) PublicKey() map[string]any {
	timeout := o.Timeout
	if timeout <= 0 {
		timeout = 60 * time.Second
	}
	allow := o.AllowCredentials
	if allow == nil {
		allow = []CredentialDescriptor{}
	}
	verification := o.UserVerification
	if verification == "" {
		verification = "preferred"
	}
	return map[string]any{
		"challenge":        o.Challenge,
		"rpId":             o.RPID,
		"timeout":          int64(timeout / time.Millisecond),
		"allowCredentials": allow,
		"userVerification": verification,
	}
}

/* --------------------------- authenticatorData --------------------------- */

// AuthenticatorData is the parsed binary authenticator data structure.
type AuthenticatorData struct {
	RPIDHash        []byte
	Flags           byte
	SignCount       uint32
	AAGUID          []byte
	CredentialID    []byte
	CredentialKey   []byte
	ExtensionData   []byte
}

// UserPresent reports whether the UP flag is set.
func (d *AuthenticatorData) UserPresent() bool { return d.Flags&FlagUserPresent != 0 }

// UserVerified reports whether the UV flag is set.
func (d *AuthenticatorData) UserVerified() bool { return d.Flags&FlagUserVerified != 0 }

// BackupEligible reports whether the BE flag is set.
func (d *AuthenticatorData) BackupEligible() bool { return d.Flags&FlagBackupEligible != 0 }

// BackupState reports whether the BS flag is set.
func (d *AuthenticatorData) BackupState() bool { return d.Flags&FlagBackupState != 0 }

// AttestedCredentialData reports whether the AT flag is set.
func (d *AuthenticatorData) AttestedCredentialData() bool {
	return d.Flags&FlagAttestedCredentialData != 0
}

// ParseAuthenticatorData parses authenticatorData. For assertions the
// attested credential data section must be absent; for registration it is
// parsed from the remaining bytes.
func ParseAuthenticatorData(raw []byte) (*AuthenticatorData, error) {
	if len(raw) < 37 {
		return nil, newError(ErrCodeInvalidAssertion, "authenticator data is shorter than 37 bytes")
	}
	data := &AuthenticatorData{
		RPIDHash:  append([]byte(nil), raw[:32]...),
		Flags:     raw[32],
		SignCount: binary.BigEndian.Uint32(raw[33:37]),
	}
	offset := 37
	if data.AttestedCredentialData() {
		if len(raw) < offset+18 {
			return nil, newError(ErrCodeInvalidAttestation, "authenticator data is missing attested credential data")
		}
		data.AAGUID = append([]byte(nil), raw[offset:offset+16]...)
		offset += 16
		credentialLength := int(binary.BigEndian.Uint16(raw[offset : offset+2]))
		offset += 2
		if credentialLength <= 0 || credentialLength > 1023 {
			return nil, newError(ErrCodeInvalidAttestation,
				fmt.Sprintf("credential id length %d is outside the allowed range 16..1023", credentialLength))
		}
		if credentialLength < 16 {
			return nil, newError(ErrCodeInvalidAttestation,
				fmt.Sprintf("credential id length %d is below the required minimum of 16 bytes", credentialLength))
		}
		if len(raw) < offset+credentialLength {
			return nil, newError(ErrCodeInvalidAttestation, "authenticator data is truncated inside the credential id")
		}
		data.CredentialID = append([]byte(nil), raw[offset:offset+credentialLength]...)
		offset += credentialLength
		// The credential public key is a CBOR map; decode it to find its end.
		if offset >= len(raw) {
			return nil, newError(ErrCodeInvalidAttestation, "authenticator data is missing the credential public key")
		}
		_, consumed, err := decodeCBOR(raw[offset:])
		if err != nil {
			return nil, newError(ErrCodeInvalidAttestation,
				"credential public key in authenticator data is not valid CBOR: "+err.Error())
		}
		data.CredentialKey = append([]byte(nil), raw[offset:offset+consumed]...)
		offset += consumed
	}
	if data.Flags&FlagExtensionData != 0 {
		if offset >= len(raw) {
			return nil, newError(ErrCodeInvalidAssertion, "extension data flag is set but no extension data is present")
		}
		if _, consumed, err := decodeCBOR(raw[offset:]); err == nil {
			data.ExtensionData = append([]byte(nil), raw[offset:offset+consumed]...)
			offset += consumed
		} else {
			return nil, newError(ErrCodeInvalidAssertion, "extension data is not valid CBOR")
		}
	}
	if offset != len(raw) {
		return nil, newError(ErrCodeInvalidAssertion, "authenticator data has trailing bytes")
	}
	return data, nil
}

/* ------------------------------ registration ----------------------------- */

// RegistrationInput carries the browser response for a registration ceremony
// together with the server-side expectations.
type RegistrationInput struct {
	ClientDataJSON    []byte
	AttestationObject []byte
	ExpectedChallenge string
	ExpectedRPID      string
	ExpectedOrigin    string
	AllowedOrigins    []string
}

// RegisteredCredential is the outcome of a successful registration ceremony.
type RegisteredCredential struct {
	CredentialID      []byte
	CredentialIDBase64 string
	PublicKey         []byte
	Alg               int64
	AlgName           string
	SignCount         uint32
	AAGUID            string
	UserPresent       bool
	UserVerified      bool
	BackupEligible    bool
	BackupState       bool
	AttestationFormat string
}

// VerifyRegistration validates an attestation response against the expected
// challenge, origin and RP id, parses the credential public key and checks the
// attestation statement ("none" or packed self-attestation).
func VerifyRegistration(input RegistrationInput) (*RegisteredCredential, error) {
	clientData, err := ParseClientData(input.ClientDataJSON)
	if err != nil {
		return nil, err
	}
	if err := validateClientData(clientData, "webauthn.create", input.ExpectedChallenge,
		input.ExpectedOrigin, input.AllowedOrigins); err != nil {
		return nil, err
	}
	if strings.TrimSpace(input.ExpectedRPID) == "" {
		return nil, newError(ErrCodeRPIDMismatch, "relying party id is not configured")
	}
	if len(input.AttestationObject) == 0 {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is empty")
	}
	if len(input.AttestationObject) > 2<<20 {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is too large")
	}
	decoded, consumed, err := decodeCBOR(input.AttestationObject)
	if err != nil {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is not valid CBOR: "+err.Error())
	}
	if consumed != len(input.AttestationObject) {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject has trailing bytes")
	}
	attestation, ok := decoded.(map[any]any)
	if !ok {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is not a CBOR map")
	}
	format, ok := mapStringField(attestation, "fmt")
	if !ok || format == "" {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is missing fmt")
	}
	authDataRaw, ok := mapBytesField(attestation, "authData")
	if !ok || len(authDataRaw) == 0 {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is missing authData")
	}
	statement, ok := mapField(attestation, "attStmt")
	if !ok {
		return nil, newError(ErrCodeInvalidAttestation, "attestationObject is missing attStmt")
	}
	statementFields, ok := statement.(map[any]any)
	if !ok {
		return nil, newError(ErrCodeInvalidAttestation, "attStmt is not a CBOR map")
	}
	authData, err := ParseAuthenticatorData(authDataRaw)
	if err != nil {
		return nil, err
	}
	if !authData.AttestedCredentialData() {
		return nil, newError(ErrCodeInvalidAttestation,
			"authenticator data does not contain attested credential data (AT flag not set)")
	}
	if !authData.UserPresent() {
		return nil, newError(ErrCodeUserNotPresent, "user presence flag (UP) is not set")
	}
	expectedRPIDHash := sha256.Sum256([]byte(strings.ToLower(strings.TrimSpace(input.ExpectedRPID))))
	if subtle.ConstantTimeCompare(authData.RPIDHash, expectedRPIDHash[:]) != 1 {
		return nil, newError(ErrCodeRPIDMismatch, "authenticator data rpIdHash does not match the configured RP id")
	}
	credentialKey, err := ParseCredentialPublicKey(authData.CredentialKey)
	if err != nil {
		return nil, err
	}
	clientDataHash := sha256.Sum256(input.ClientDataJSON)
	switch format {
	case AttestationNone:
		if len(statementFields) != 0 {
			return nil, newError(ErrCodeInvalidAttestation, "attestation format \"none\" must have an empty attStmt")
		}
	case AttestationPacked:
		attestationAlg, ok := mapIntField(statementFields, "alg")
		if !ok {
			return nil, newError(ErrCodeInvalidAttestation, "packed attestation is missing alg")
		}
		signature, ok := mapBytesField(statementFields, "sig")
		if !ok || len(signature) == 0 {
			return nil, newError(ErrCodeInvalidAttestation, "packed attestation is missing sig")
		}
		if _, hasX5C := mapField(statementFields, "x5c"); hasX5C {
			return nil, newError(ErrCodeAttestationUnsupported,
				"packed attestation with an x5c certificate chain is not supported; register with attestation=none or self-attestation")
		}
		if _, hasECDAA := mapField(statementFields, "ecdaaKeyId"); hasECDAA {
			return nil, newError(ErrCodeAttestationUnsupported, "ECDAA attestation is not supported")
		}
		signed := make([]byte, 0, len(authDataRaw)+len(clientDataHash))
		signed = append(signed, authDataRaw...)
		signed = append(signed, clientDataHash[:]...)
		if err := credentialKey.VerifyMessageWithAlg(attestationAlg, signed, signature); err != nil {
			return nil, err
		}
	default:
		return nil, newError(ErrCodeAttestationUnsupported,
			fmt.Sprintf("attestation format %q is not supported (supported: none, packed self-attestation)", format))
	}
	return &RegisteredCredential{
		CredentialID:       authData.CredentialID,
		CredentialIDBase64: EncodeBase64URL(authData.CredentialID),
		PublicKey:          credentialKey.Raw,
		Alg:                credentialKey.Alg,
		AlgName:            AlgorithmName(credentialKey.Alg),
		SignCount:          authData.SignCount,
		AAGUID:             formatAAGUID(authData.AAGUID),
		UserPresent:        authData.UserPresent(),
		UserVerified:       authData.UserVerified(),
		BackupEligible:     authData.BackupEligible(),
		BackupState:        authData.BackupState(),
		AttestationFormat:  format,
	}, nil
}

func formatAAGUID(raw []byte) string {
	if len(raw) != 16 {
		return ""
	}
	hexValue := hex.EncodeToString(raw)
	return hexValue[0:8] + "-" + hexValue[8:12] + "-" + hexValue[12:16] + "-" + hexValue[16:20] + "-" + hexValue[20:32]
}

/* ------------------------------- assertion ------------------------------- */

// AssertionInput carries the browser response for an assertion ceremony and
// the stored credential state it must be verified against.
type AssertionInput struct {
	CredentialID       []byte
	ClientDataJSON     []byte
	AuthenticatorData  []byte
	Signature          []byte
	UserHandle         []byte
	ExpectedChallenge  string
	ExpectedRPID       string
	ExpectedOrigin     string
	AllowedOrigins     []string
	ExpectedUserHandle []byte
	StoredPublicKey    []byte
	StoredSignCount    uint32
}

// AssertionResult is the outcome of a successful assertion ceremony.
type AssertionResult struct {
	SignCount      uint32
	UserPresent    bool
	UserVerified   bool
	BackupEligible bool
	BackupState    bool
	UserHandle     []byte
}

// VerifyAssertion validates an assertion signature, challenge, origin, RP id
// and signature counter. A non-zero stored or presented counter must strictly
// increase, which rejects replayed assertions and counter rollback.
func VerifyAssertion(input AssertionInput) (*AssertionResult, error) {
	clientData, err := ParseClientData(input.ClientDataJSON)
	if err != nil {
		return nil, err
	}
	if err := validateClientData(clientData, "webauthn.get", input.ExpectedChallenge,
		input.ExpectedOrigin, input.AllowedOrigins); err != nil {
		return nil, err
	}
	if strings.TrimSpace(input.ExpectedRPID) == "" {
		return nil, newError(ErrCodeRPIDMismatch, "relying party id is not configured")
	}
	if len(input.CredentialID) == 0 {
		return nil, newError(ErrCodeInvalidAssertion, "credential id is required")
	}
	if len(input.AuthenticatorData) == 0 {
		return nil, newError(ErrCodeInvalidAssertion, "authenticatorData is empty")
	}
	if len(input.Signature) == 0 {
		return nil, newError(ErrCodeSignatureInvalid, "signature is empty")
	}
	if len(input.AuthenticatorData) >= 37 && input.AuthenticatorData[32]&FlagAttestedCredentialData != 0 {
		return nil, newError(ErrCodeInvalidAssertion,
			"assertion authenticator data must not contain attested credential data")
	}
	authData, err := ParseAuthenticatorData(input.AuthenticatorData)
	if err != nil {
		return nil, err
	}
	if authData.AttestedCredentialData() {
		return nil, newError(ErrCodeInvalidAssertion,
			"assertion authenticator data must not contain attested credential data")
	}
	if !authData.UserPresent() {
		return nil, newError(ErrCodeUserNotPresent, "user presence flag (UP) is not set")
	}
	expectedRPIDHash := sha256.Sum256([]byte(strings.ToLower(strings.TrimSpace(input.ExpectedRPID))))
	if subtle.ConstantTimeCompare(authData.RPIDHash, expectedRPIDHash[:]) != 1 {
		return nil, newError(ErrCodeRPIDMismatch, "authenticator data rpIdHash does not match the configured RP id")
	}
	credentialKey, err := ParseCredentialPublicKey(input.StoredPublicKey)
	if err != nil {
		return nil, err
	}
	clientDataHash := sha256.Sum256(input.ClientDataJSON)
	signed := make([]byte, 0, len(input.AuthenticatorData)+len(clientDataHash))
	signed = append(signed, input.AuthenticatorData...)
	signed = append(signed, clientDataHash[:]...)
	if err := credentialKey.Verify(signed, input.Signature); err != nil {
		return nil, err
	}
	if len(input.ExpectedUserHandle) > 0 && len(input.UserHandle) > 0 &&
		subtle.ConstantTimeCompare(input.ExpectedUserHandle, input.UserHandle) != 1 {
		return nil, newError(ErrCodeUserHandleMismatch, "assertion user handle does not match the account")
	}
	if input.StoredSignCount > 0 || authData.SignCount > 0 {
		if authData.SignCount <= input.StoredSignCount {
			return nil, newError(ErrCodeSignCountRegression,
				fmt.Sprintf("signature counter did not increase (stored %d, presented %d); the assertion may be replayed",
					input.StoredSignCount, authData.SignCount))
		}
	}
	return &AssertionResult{
		SignCount:      authData.SignCount,
		UserPresent:    authData.UserPresent(),
		UserVerified:   authData.UserVerified(),
		BackupEligible: authData.BackupEligible(),
		BackupState:    authData.BackupState(),
		UserHandle:     append([]byte(nil), input.UserHandle...),
	}, nil
}
