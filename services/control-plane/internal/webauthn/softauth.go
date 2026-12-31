package webauthn

import (
	"crypto"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"math/big"
	"time"
)

// SoftwareAuthenticator is a pure-Go software WebAuthn authenticator. It is
// used by the unit tests, the integration tests and the rh-security-smoke
// tool to exercise the real HTTP registration and login ceremonies without a
// browser or hardware security key. It is never used by the server itself.
//
// The authenticator implements the "none" and "packed self-attestation"
// formats and ES256 / RS256 credentials, matching exactly the algorithms the
// control plane accepts.
type SoftwareAuthenticator struct {
	Alg          int64
	RPID         string
	Origin       string
	UserID       []byte
	CredentialID []byte
	ECKey        *ecdsa.PrivateKey
	RSAKey       *rsa.PrivateKey
	SignCount    uint32
}

// NewSoftwareAuthenticator creates an authenticator with a freshly generated
// ES256 (P-256) or RS256 (2048-bit) key and a random 32-byte credential id.
func NewSoftwareAuthenticator(alg int64, rpID, origin, userID string) (*SoftwareAuthenticator, error) {
	authenticator := &SoftwareAuthenticator{
		Alg:    alg,
		RPID:   rpID,
		Origin: origin,
		UserID: []byte(userID),
	}
	switch alg {
	case AlgES256:
		key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
		if err != nil {
			return nil, fmt.Errorf("generate ES256 key: %w", err)
		}
		authenticator.ECKey = key
	case AlgRS256:
		key, err := rsa.GenerateKey(rand.Reader, 2048)
		if err != nil {
			return nil, fmt.Errorf("generate RS256 key: %w", err)
		}
		authenticator.RSAKey = key
	default:
		return nil, fmt.Errorf("unsupported software authenticator algorithm %d", alg)
	}
	credentialID := make([]byte, 32)
	if _, err := rand.Read(credentialID); err != nil {
		return nil, fmt.Errorf("generate credential id: %w", err)
	}
	authenticator.CredentialID = credentialID
	return authenticator, nil
}

// PublicKeyCOSE returns the credential public key encoded as a COSE_Key.
func (a *SoftwareAuthenticator) PublicKeyCOSE() ([]byte, error) {
	switch a.Alg {
	case AlgES256:
		if a.ECKey == nil {
			return nil, fmt.Errorf("ES256 key is missing")
		}
		x := make([]byte, 32)
		y := make([]byte, 32)
		a.ECKey.X.FillBytes(x)
		a.ECKey.Y.FillBytes(y)
		return EncodeCBOR(map[int64]any{
			1:  int64(coseKeyTypeEC2),
			3:  AlgES256,
			-1: int64(coseCurveP256),
			-2: x,
			-3: y,
		})
	case AlgRS256:
		if a.RSAKey == nil {
			return nil, fmt.Errorf("RS256 key is missing")
		}
		modulus := a.RSAKey.N.Bytes()
		exponent := big.NewInt(int64(a.RSAKey.E)).Bytes()
		return EncodeCBOR(map[int64]any{
			1:  int64(coseKeyTypeRSA),
			3:  AlgRS256,
			-1: modulus,
			-2: exponent,
		})
	default:
		return nil, fmt.Errorf("unsupported algorithm %d", a.Alg)
	}
}

// AttestationResponse mirrors the JSON shape of a browser
// PublicKeyCredential<AuthenticatorAttestationResponse>.
type AttestationResponse struct {
	ID                string   `json:"id"`
	RawID             string   `json:"rawId"`
	Type              string   `json:"type"`
	ClientDataJSON    string   `json:"clientDataJSON"`
	AttestationObject string   `json:"attestationObject"`
	Transports        []string `json:"transports,omitempty"`
	ClientDataRaw     []byte   `json:"-"`
	AttestationRaw    []byte   `json:"-"`
}

// CreateOptions overrides defaults for a registration ceremony. Zero values
// fall back to the authenticator's configuration.
type CreateOptions struct {
	Challenge    string
	RPID         string
	Origin       string
	Type         string
	UserID       []byte
	Format       string
	SignCount    uint32
	Flags        byte
	CredentialID []byte
}

// Create performs a registration ceremony and returns the attestation
// response. Supported formats: "" / "none" (default) and "packed" (self
// attestation, no x5c).
func (a *SoftwareAuthenticator) Create(options CreateOptions) (AttestationResponse, error) {
	rpID := options.RPID
	if rpID == "" {
		rpID = a.RPID
	}
	origin := options.Origin
	if origin == "" {
		origin = a.Origin
	}
	credentialType := options.Type
	if credentialType == "" {
		credentialType = "webauthn.create"
	}
	format := options.Format
	if format == "" {
		format = AttestationNone
	}
	userID := options.UserID
	if len(userID) == 0 {
		userID = a.UserID
	}
	credentialID := options.CredentialID
	if len(credentialID) == 0 {
		credentialID = a.CredentialID
	}
	flags := options.Flags
	if flags == 0 {
		flags = FlagUserPresent | FlagUserVerified | FlagAttestedCredentialData
	} else {
		flags |= FlagAttestedCredentialData
	}
	clientDataRaw, err := json.Marshal(map[string]any{
		"type":        credentialType,
		"challenge":   options.Challenge,
		"origin":      origin,
		"crossOrigin": false,
	})
	if err != nil {
		return AttestationResponse{}, fmt.Errorf("encode client data: %w", err)
	}
	coseKey, err := a.PublicKeyCOSE()
	if err != nil {
		return AttestationResponse{}, err
	}
	rpIDHash := sha256.Sum256([]byte(rpID))
	authData := make([]byte, 0, 37+16+2+len(credentialID)+len(coseKey))
	authData = append(authData, rpIDHash[:]...)
	authData = append(authData, flags)
	counter := make([]byte, 4)
	binary.BigEndian.PutUint32(counter, options.SignCount)
	authData = append(authData, counter...)
	authData = append(authData, make([]byte, 16)...) // AAGUID: all zero for a software authenticator
	length := make([]byte, 2)
	binary.BigEndian.PutUint16(length, uint16(len(credentialID)))
	authData = append(authData, length...)
	authData = append(authData, credentialID...)
	authData = append(authData, coseKey...)

	var statement map[string]any
	switch format {
	case AttestationNone:
		statement = map[string]any{}
	case AttestationPacked:
		clientDataHash := sha256.Sum256(clientDataRaw)
		signed := append(append([]byte(nil), authData...), clientDataHash[:]...)
		signature, signErr := a.sign(signed)
		if signErr != nil {
			return AttestationResponse{}, signErr
		}
		statement = map[string]any{"alg": a.Alg, "sig": signature}
	default:
		statement = map[string]any{}
	}
	attestationRaw, err := EncodeCBOR(map[string]any{
		"fmt":      format,
		"attStmt":  statement,
		"authData": authData,
	})
	if err != nil {
		return AttestationResponse{}, fmt.Errorf("encode attestation object: %w", err)
	}
	return AttestationResponse{
		ID:                EncodeBase64URL(credentialID),
		RawID:             EncodeBase64URL(credentialID),
		Type:              CredentialTypePublicKey,
		ClientDataJSON:    EncodeBase64URL(clientDataRaw),
		AttestationObject: EncodeBase64URL(attestationRaw),
		Transports:        []string{"internal"},
		ClientDataRaw:     clientDataRaw,
		AttestationRaw:    attestationRaw,
	}, nil
}

// AssertionResponse mirrors the JSON shape of a browser
// PublicKeyCredential<AuthenticatorAssertionResponse>.
type AssertionResponse struct {
	ID                    string `json:"id"`
	RawID                 string `json:"rawId"`
	Type                  string `json:"type"`
	ClientDataJSON        string `json:"clientDataJSON"`
	AuthenticatorData     string `json:"authenticatorData"`
	Signature             string `json:"signature"`
	UserHandle            string `json:"userHandle,omitempty"`
	CredentialIDRaw       []byte `json:"-"`
	ClientDataRaw         []byte `json:"-"`
	AuthenticatorDataRaw  []byte `json:"-"`
	SignatureRaw          []byte `json:"-"`
	UserHandleRaw         []byte `json:"-"`
}

// AssertOptions overrides defaults for an assertion ceremony.
type AssertOptions struct {
	Challenge    string
	RPID         string
	Origin       string
	Type         string
	SignCount    uint32
	// FixedCounter uses SignCount verbatim (including zero) instead of
	// auto-incrementing, so tests can exercise zero-counter authenticators.
	FixedCounter bool
	Flags        byte
	UserHandle   []byte
	CredentialID []byte
}

// Assert performs an authentication ceremony. When options.SignCount is zero
// the authenticator increments its own counter, starting at 1.
func (a *SoftwareAuthenticator) Assert(options AssertOptions) (AssertionResponse, error) {
	rpID := options.RPID
	if rpID == "" {
		rpID = a.RPID
	}
	origin := options.Origin
	if origin == "" {
		origin = a.Origin
	}
	credentialType := options.Type
	if credentialType == "" {
		credentialType = "webauthn.get"
	}
	flags := options.Flags
	if flags == 0 {
		flags = FlagUserPresent | FlagUserVerified
	}
	credentialID := options.CredentialID
	if len(credentialID) == 0 {
		credentialID = a.CredentialID
	}
	counter := options.SignCount
	if counter == 0 && !options.FixedCounter {
		a.SignCount++
		counter = a.SignCount
	}
	clientDataRaw, err := json.Marshal(map[string]any{
		"type":        credentialType,
		"challenge":   options.Challenge,
		"origin":      origin,
		"crossOrigin": false,
	})
	if err != nil {
		return AssertionResponse{}, fmt.Errorf("encode client data: %w", err)
	}
	rpIDHash := sha256.Sum256([]byte(rpID))
	authData := make([]byte, 0, 37)
	authData = append(authData, rpIDHash[:]...)
	authData = append(authData, flags)
	counterBytes := make([]byte, 4)
	binary.BigEndian.PutUint32(counterBytes, counter)
	authData = append(authData, counterBytes...)
	clientDataHash := sha256.Sum256(clientDataRaw)
	signed := append(append([]byte(nil), authData...), clientDataHash[:]...)
	signature, err := a.sign(signed)
	if err != nil {
		return AssertionResponse{}, err
	}
	userHandle := options.UserHandle
	if userHandle == nil {
		userHandle = a.UserID
	}
	response := AssertionResponse{
		ID:                   EncodeBase64URL(credentialID),
		RawID:                EncodeBase64URL(credentialID),
		Type:                 CredentialTypePublicKey,
		ClientDataJSON:       EncodeBase64URL(clientDataRaw),
		AuthenticatorData:    EncodeBase64URL(authData),
		Signature:            EncodeBase64URL(signature),
		ClientDataRaw:        clientDataRaw,
		AuthenticatorDataRaw: authData,
		SignatureRaw:         signature,
		UserHandleRaw:        userHandle,
		CredentialIDRaw:      credentialID,
	}
	if len(userHandle) > 0 {
		response.UserHandle = EncodeBase64URL(userHandle)
	}
	return response, nil
}

func (a *SoftwareAuthenticator) sign(message []byte) ([]byte, error) {
	digest := sha256.Sum256(message)
	switch a.Alg {
	case AlgES256:
		if a.ECKey == nil {
			return nil, fmt.Errorf("ES256 key is missing")
		}
		signature, err := ecdsa.SignASN1(rand.Reader, a.ECKey, digest[:])
		if err != nil {
			return nil, fmt.Errorf("sign ES256: %w", err)
		}
		return signature, nil
	case AlgRS256:
		if a.RSAKey == nil {
			return nil, fmt.Errorf("RS256 key is missing")
		}
		signature, err := rsa.SignPKCS1v15(rand.Reader, a.RSAKey, crypto.SHA256, digest[:])
		if err != nil {
			return nil, fmt.Errorf("sign RS256: %w", err)
		}
		return signature, nil
	default:
		return nil, fmt.Errorf("unsupported algorithm %d", a.Alg)
	}
}

// DefaultRegistrationTimeout is the timeout advertised in registration and
// assertion options.
const DefaultRegistrationTimeout = 60 * time.Second
