package saml

import (
	"bytes"
	"compress/flate"
	"crypto"
	"crypto/ecdsa"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/pem"
	"encoding/xml"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net/url"
	"strings"
	"time"
)

// SAML 2.0 protocol constants.
const (
	BindingHTTPRedirect = "urn:oasis:names:tc:SAML:2.0:bindings:HTTP-Redirect"
	BindingHTTPPost     = "urn:oasis:names:tc:SAML:2.0:bindings:HTTP-POST"
	StatusSuccess       = "urn:oasis:names:tc:SAML:2.0:status:Success"
	NameIDFormatEmail   = "urn:oasis:names:tc:SAML:1.1:nameid-format:emailAddress"
	NameIDFormatUnspec  = "urn:oasis:names:tc:SAML:1.1:nameid-format:unspecified"
	// DefaultNameIDFormat is requested in AuthnRequests.
	DefaultNameIDFormat = NameIDFormatEmail

	algRSASHA256      = "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256"
	algECDSASHA256    = "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha256"
	algSHA256         = "http://www.w3.org/2001/04/xmlenc#sha256"
	transformEnvelope = "http://www.w3.org/2000/09/xmldsig#enveloped-signature"
	c14nExc           = "http://www.w3.org/2001/10/xml-exc-c14n#"
	c14nExcComments   = "http://www.w3.org/2001/10/xml-exc-c14n#WithComments"
	c14nIncl          = "http://www.w3.org/TR/2001/REC-xml-c14n-20010315"
	c14nInclComments  = "http://www.w3.org/TR/2001/REC-xml-c14n-20010315#WithComments"

	// Legacy / stronger algorithms that are recognised only so they can be
	// rejected with an explicit, actionable error instead of a generic one.
	algRSASHA1    = "http://www.w3.org/2000/09/xmldsig#rsa-sha1"
	algDSASHA1    = "http://www.w3.org/2000/09/xmldsig#dsa-sha1"
	algECDSASHA1  = "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha1"
	algSHA1       = "http://www.w3.org/2000/09/xmldsig#sha1"
	algSHA384     = "http://www.w3.org/2001/04/xmldsig-more#sha384"
	algSHA512     = "http://www.w3.org/2001/04/xmlenc#sha512"
	algRSASHA384  = "http://www.w3.org/2001/04/xmldsig-more#rsa-sha384"
	algRSASHA512  = "http://www.w3.org/2001/04/xmldsig-more#rsa-sha512"
	algECDSASHA384 = "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha384"
	algECDSASHA512 = "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha512"
)

// ReferenceInfo describes one verified Reference inside SignedInfo. A
// signature may carry several references (for example one covering the
// assertion and another covering an attribute statement); every reference is
// verified and at least one must cover the signed element itself.
type ReferenceInfo struct {
	URI                 string   `json:"uri"`
	DigestMethod        string   `json:"digest_method"`
	Canonicalization    string   `json:"canonicalization"`
	Transforms          []string `json:"transforms"`
	CoversSignedElement bool     `json:"covers_signed_element"`
}

// SignatureInfo describes a verified XML signature.
type SignatureInfo struct {
	SignedElement   string `json:"signed_element"`
	ReferenceURI    string `json:"reference_uri"`
	SignatureMethod string `json:"signature_method"`
	DigestMethod    string `json:"digest_method"`
	Canonicalization string `json:"canonicalization"`
	VerifiedAt      string `json:"verified_at"`
	ReferenceCount  int    `json:"reference_count"`
	References      []ReferenceInfo `json:"references"`
}

// Metadata is the subset of SAML IdP metadata used for SP-initiated SSO.
type Metadata struct {
	EntityID     string
	SSOURL       string
	SSOBinding   string
	Certificates []string
	// Certificate is the preferred signing certificate (base64 DER).
	Certificate string
}

// ParseCertificate accepts a PEM certificate, base64 DER or raw base64 with
// line breaks and returns the parsed X.509 certificate.
func ParseCertificate(value string) (*x509.Certificate, error) {
	trimmed := strings.TrimSpace(value)
	if trimmed == "" {
		return nil, errors.New("saml certificate is empty")
	}
	if block, _ := pem.Decode([]byte(trimmed)); block != nil {
		if block.Type != "CERTIFICATE" {
			return nil, fmt.Errorf("unexpected PEM block type %q", block.Type)
		}
		certificate, err := x509.ParseCertificate(block.Bytes)
		if err != nil {
			return nil, fmt.Errorf("parse PEM certificate: %w", err)
		}
		return certificate, nil
	}
	compact := strings.Map(func(character rune) rune {
		switch character {
		case ' ', '\t', '\r', '\n':
			return -1
		}
		return character
	}, trimmed)
	der, err := base64.StdEncoding.DecodeString(compact)
	if err != nil {
		return nil, fmt.Errorf("saml certificate is neither PEM nor base64 DER: %w", err)
	}
	certificate, err := x509.ParseCertificate(der)
	if err != nil {
		return nil, fmt.Errorf("parse DER certificate: %w", err)
	}
	return certificate, nil
}

// ParseMetadata extracts the IdP entity id, SSO endpoint and signing
// certificate(s) from a SAML metadata document.
func ParseMetadata(data []byte) (Metadata, error) {
	doc, err := ParseDocument(data)
	if err != nil {
		return Metadata{}, err
	}
	root := doc.Root
	if root.Local != "EntityDescriptor" || (root.URI != "" && root.URI != NSMetadata) {
		return Metadata{}, errors.New("saml metadata root is not md:EntityDescriptor")
	}
	metadata := Metadata{}
	metadata.EntityID, _ = root.AttrValue("entityID")
	if metadata.EntityID == "" {
		return Metadata{}, errors.New("saml metadata is missing entityID")
	}
	descriptor := root
	if root.Local != "IDPSSODescriptor" {
		descriptor = root.FindDescendant(NSMetadata, "IDPSSODescriptor")
	}
	if descriptor == nil {
		return Metadata{}, errors.New("saml metadata does not contain an IDPSSODescriptor")
	}
	redirectURL := ""
	fallbackURL := ""
	fallbackBinding := ""
	for _, service := range descriptor.ChildrenBy(NSMetadata, "SingleSignOnService") {
		binding, _ := service.AttrValue("Binding")
		location, _ := service.AttrValue("Location")
		if location == "" {
			continue
		}
		if fallbackURL == "" {
			fallbackURL = location
			fallbackBinding = binding
		}
		if binding == BindingHTTPRedirect && redirectURL == "" {
			redirectURL = location
		}
	}
	if redirectURL != "" {
		metadata.SSOURL = redirectURL
		metadata.SSOBinding = BindingHTTPRedirect
	} else if fallbackURL != "" {
		metadata.SSOURL = fallbackURL
		metadata.SSOBinding = fallbackBinding
	}
	if metadata.SSOURL == "" {
		return Metadata{}, errors.New("saml metadata does not contain a SingleSignOnService")
	}
	signing := make([]string, 0, 2)
	other := make([]string, 0, 2)
	for _, keyDescriptor := range descriptor.ChildrenBy(NSMetadata, "KeyDescriptor") {
		use, _ := keyDescriptor.AttrValue("use")
		certificates := make([]string, 0, 2)
		for _, keyInfo := range keyDescriptor.ChildrenBy(NSDSig, "KeyInfo") {
			for _, x509Data := range keyInfo.ChildrenBy(NSDSig, "X509Data") {
				for _, certificate := range x509Data.ChildrenBy(NSDSig, "X509Certificate") {
					compact := strings.Join(strings.Fields(certificate.TextContent()), "")
					if compact != "" {
						certificates = append(certificates, compact)
					}
				}
			}
		}
		if use == "signing" || use == "" {
			signing = append(signing, certificates...)
		} else {
			other = append(other, certificates...)
		}
	}
	metadata.Certificates = append(append([]string{}, signing...), other...)
	if len(signing) > 0 {
		metadata.Certificate = signing[0]
	} else if len(other) > 0 {
		metadata.Certificate = other[0]
	}
	return metadata, nil
}

// AuthnRequestOptions configures AuthnRequest generation.
type AuthnRequestOptions struct {
	SPEntityID   string
	ACSURL       string
	Destination  string
	NameIDFormat string
	Now          time.Time
}

// BuildAuthnRequest creates an SP-initiated SAML 2.0 AuthnRequest and returns
// its request id and XML document.
func BuildAuthnRequest(options AuthnRequestOptions) (string, string, error) {
	if strings.TrimSpace(options.SPEntityID) == "" {
		return "", "", errors.New("sp entity id is required")
	}
	if strings.TrimSpace(options.ACSURL) == "" {
		return "", "", errors.New("assertion consumer service url is required")
	}
	if strings.TrimSpace(options.Destination) == "" {
		return "", "", errors.New("idp sso url is required")
	}
	now := options.Now
	if now.IsZero() {
		now = time.Now()
	}
	random := make([]byte, 16)
	if _, err := rand.Read(random); err != nil {
		return "", "", fmt.Errorf("generate authn request id: %w", err)
	}
	requestID := "_" + hex.EncodeToString(random)
	nameIDFormat := strings.TrimSpace(options.NameIDFormat)
	if nameIDFormat == "" {
		nameIDFormat = DefaultNameIDFormat
	}
	var builder strings.Builder
	builder.WriteString(`<samlp:AuthnRequest xmlns:samlp="`)
	builder.WriteString(NSProtocol)
	builder.WriteString(`" xmlns:saml="`)
	builder.WriteString(NSAssertion)
	builder.WriteString(`" ID="`)
	builder.WriteString(requestID)
	builder.WriteString(`" Version="2.0" IssueInstant="`)
	builder.WriteString(now.UTC().Format(time.RFC3339))
	builder.WriteString(`" Destination="`)
	builder.WriteString(escapeXMLAttribute(options.Destination))
	builder.WriteString(`" AssertionConsumerServiceURL="`)
	builder.WriteString(escapeXMLAttribute(options.ACSURL))
	builder.WriteString(`" ProtocolBinding="`)
	builder.WriteString(BindingHTTPPost)
	builder.WriteString(`"><saml:Issuer>`)
	builder.WriteString(escapeXMLText(options.SPEntityID))
	builder.WriteString(`</saml:Issuer><samlp:NameIDPolicy Format="`)
	builder.WriteString(escapeXMLAttribute(nameIDFormat))
	builder.WriteString(`" AllowCreate="true"/></samlp:AuthnRequest>`)
	return requestID, builder.String(), nil
}

// EncodeAuthnRequest applies the HTTP-Redirect binding encoding: raw DEFLATE,
// base64 and URL escaping.
func EncodeAuthnRequest(document string) (string, error) {
	var compressed bytes.Buffer
	writer, err := flate.NewWriter(&compressed, flate.DefaultCompression)
	if err != nil {
		return "", fmt.Errorf("create deflate writer: %w", err)
	}
	if _, err := writer.Write([]byte(document)); err != nil {
		_ = writer.Close()
		return "", fmt.Errorf("deflate authn request: %w", err)
	}
	if err := writer.Close(); err != nil {
		return "", fmt.Errorf("finish deflate authn request: %w", err)
	}
	return url.QueryEscape(base64.StdEncoding.EncodeToString(compressed.Bytes())), nil
}

// DecodeAuthnRequest inflates an HTTP-Redirect SAMLRequest value. It is
// primarily used by tests and tooling.
func DecodeAuthnRequest(encoded string) (string, error) {
	unescaped, err := url.QueryUnescape(encoded)
	if err != nil {
		return "", fmt.Errorf("unescape authn request: %w", err)
	}
	raw, err := base64.StdEncoding.DecodeString(unescaped)
	if err != nil {
		return "", fmt.Errorf("decode authn request: %w", err)
	}
	reader := flate.NewReader(bytes.NewReader(raw))
	defer reader.Close()
	inflated, err := io.ReadAll(reader)
	if err != nil {
		return "", fmt.Errorf("inflate authn request: %w", err)
	}
	return string(inflated), nil
}

// DecodeSAMLResponse decodes a POST-binding SAMLResponse (base64 XML).
func DecodeSAMLResponse(encoded string) ([]byte, error) {
	compact := strings.Map(func(character rune) rune {
		switch character {
		case ' ', '\t', '\r', '\n':
			return -1
		}
		return character
	}, encoded)
	if compact == "" {
		return nil, errors.New("saml response is empty")
	}
	decoded, err := base64.StdEncoding.DecodeString(compact)
	if err != nil {
		decoded, err = base64.RawStdEncoding.DecodeString(strings.TrimRight(compact, "="))
		if err != nil {
			return nil, errors.New("saml response is not valid base64")
		}
	}
	if len(decoded) == 0 {
		return nil, errors.New("saml response is empty")
	}
	return decoded, nil
}

// Assertion is the subset of a SAML assertion we map onto local accounts.
type Assertion struct {
	ID                            string
	IssueInstant                  time.Time
	Issuer                        string
	NameID                        string
	NameIDFormat                  string
	NotBefore                     time.Time
	NotOnOrAfter                  time.Time
	Audience                      []string
	AuthnInstant                  time.Time
	SessionIndex                  string
	SubjectConfirmationInResponseTo string
	SubjectConfirmationRecipient  string
	SubjectConfirmationNotOnOrAfter time.Time
	Attributes                    map[string][]string
	FriendlyNames                 map[string][]string
	HasSignature                  bool
}

// Response is a parsed SAML Response.
type Response struct {
	ID             string
	InResponseTo   string
	IssueInstant   time.Time
	Destination    string
	Issuer         string
	StatusCode     string
	StatusMessage  string
	Assertion      *Assertion
	HasSignature   bool
	HasAssertionSignature bool
}

// ParseResponse parses a SAML Response XML document.
func ParseResponse(data []byte) (*Response, error) {
	doc, err := ParseDocument(data)
	if err != nil {
		return nil, err
	}
	return parseResponseDocument(doc)
}

func parseResponseDocument(doc *Document) (*Response, error) {
	root := doc.Root
	if root == nil || root.Local != "Response" || root.URI != NSProtocol {
		return nil, errors.New("saml document root is not a Response")
	}
	if err := rejectEncryptedAssertion(root); err != nil {
		return nil, err
	}
	response := &Response{}
	response.ID, _ = root.AttrValue("ID")
	response.InResponseTo, _ = root.AttrValue("InResponseTo")
	response.Destination, _ = root.AttrValue("Destination")
	if raw, ok := root.AttrValue("IssueInstant"); ok {
		if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
			response.IssueInstant = parsed.UTC()
		}
	}
	if issuer := root.FirstChild(NSAssertion, "Issuer"); issuer != nil {
		response.Issuer = strings.TrimSpace(issuer.TextContent())
	}
	if status := root.FirstChild(NSProtocol, "Status"); status != nil {
		if code := status.FirstChild(NSProtocol, "StatusCode"); code != nil {
			response.StatusCode, _ = code.AttrValue("Value")
		}
		if message := status.FirstChild(NSProtocol, "StatusMessage"); message != nil {
			response.StatusMessage = strings.TrimSpace(message.TextContent())
		}
	}
	response.HasSignature = root.FirstChild(NSDSig, "Signature") != nil
	assertions := root.ChildrenBy(NSAssertion, "Assertion")
	if len(assertions) != 1 {
		return nil, fmt.Errorf("saml response must contain exactly one assertion (found %d)", len(assertions))
	}
	assertion, err := parseAssertion(assertions[0])
	if err != nil {
		return nil, err
	}
	response.Assertion = assertion
	response.HasAssertionSignature = assertion.HasSignature
	return response, nil
}

func parseAssertion(node *Node) (*Assertion, error) {
	assertion := &Assertion{
		Attributes:    map[string][]string{},
		FriendlyNames: map[string][]string{},
	}
	assertion.ID, _ = node.AttrValue("ID")
	if raw, ok := node.AttrValue("IssueInstant"); ok {
		if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
			assertion.IssueInstant = parsed.UTC()
		}
	}
	if issuer := node.FirstChild(NSAssertion, "Issuer"); issuer != nil {
		assertion.Issuer = strings.TrimSpace(issuer.TextContent())
	}
	if subject := node.FirstChild(NSAssertion, "Subject"); subject != nil {
		if nameID := subject.FirstChild(NSAssertion, "NameID"); nameID != nil {
			assertion.NameID = strings.TrimSpace(nameID.TextContent())
			assertion.NameIDFormat, _ = nameID.AttrValue("Format")
		}
		if confirmation := subject.FirstChild(NSAssertion, "SubjectConfirmation"); confirmation != nil {
			if data := confirmation.FirstChild(NSAssertion, "SubjectConfirmationData"); data != nil {
				assertion.SubjectConfirmationInResponseTo, _ = data.AttrValue("InResponseTo")
				assertion.SubjectConfirmationRecipient, _ = data.AttrValue("Recipient")
				if raw, ok := data.AttrValue("NotOnOrAfter"); ok {
					if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
						assertion.SubjectConfirmationNotOnOrAfter = parsed.UTC()
					}
				}
			}
		}
	}
	if conditions := node.FirstChild(NSAssertion, "Conditions"); conditions != nil {
		if raw, ok := conditions.AttrValue("NotBefore"); ok {
			if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
				assertion.NotBefore = parsed.UTC()
			}
		}
		if raw, ok := conditions.AttrValue("NotOnOrAfter"); ok {
			if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
				assertion.NotOnOrAfter = parsed.UTC()
			}
		}
		for _, restriction := range conditions.ChildrenBy(NSAssertion, "AudienceRestriction") {
			for _, audience := range restriction.ChildrenBy(NSAssertion, "Audience") {
				if value := strings.TrimSpace(audience.TextContent()); value != "" {
					assertion.Audience = append(assertion.Audience, value)
				}
			}
		}
	}
	if statement := node.FirstChild(NSAssertion, "AuthnStatement"); statement != nil {
		if raw, ok := statement.AttrValue("AuthnInstant"); ok {
			if parsed, err := time.Parse(time.RFC3339, raw); err == nil {
				assertion.AuthnInstant = parsed.UTC()
			}
		}
		assertion.SessionIndex, _ = statement.AttrValue("SessionIndex")
	}
	for _, statement := range node.ChildrenBy(NSAssertion, "AttributeStatement") {
		for _, attribute := range statement.ChildrenBy(NSAssertion, "Attribute") {
			name, _ := attribute.AttrValue("Name")
			friendly, _ := attribute.AttrValue("FriendlyName")
			values := make([]string, 0, 2)
			for _, value := range attribute.ChildrenBy(NSAssertion, "AttributeValue") {
				values = append(values, strings.TrimSpace(value.TextContent()))
			}
			if name != "" {
				assertion.Attributes[name] = append(assertion.Attributes[name], values...)
			}
			if friendly != "" {
				assertion.FriendlyNames[friendly] = append(assertion.FriendlyNames[friendly], values...)
			}
		}
	}
	assertion.HasSignature = node.FirstChild(NSDSig, "Signature") != nil
	return assertion, nil
}

// AttributeValues looks up an attribute by exact name (case-insensitive),
// then by friendly name, then by local name of a URI-style attribute name.
func (a *Assertion) AttributeValues(name string) []string {
	if a == nil || strings.TrimSpace(name) == "" {
		return nil
	}
	wanted := strings.ToLower(strings.TrimSpace(name))
	for key, values := range a.Attributes {
		if strings.ToLower(strings.TrimSpace(key)) == wanted {
			return values
		}
	}
	for key, values := range a.FriendlyNames {
		if strings.ToLower(strings.TrimSpace(key)) == wanted {
			return values
		}
	}
	for key, values := range a.Attributes {
		lowered := strings.ToLower(strings.TrimSpace(key))
		if index := strings.LastIndexAny(lowered, "/#"); index >= 0 && lowered[index+1:] == wanted {
			return values
		}
	}
	for key, values := range a.FriendlyNames {
		lowered := strings.ToLower(strings.TrimSpace(key))
		if index := strings.LastIndexAny(lowered, "/#"); index >= 0 && lowered[index+1:] == wanted {
			return values
		}
	}
	return nil
}

// ValidateOptions configures response validation.
type ValidateOptions struct {
	IdPEntityID  string
	SPEntityID   string
	ACSURL       string
	InResponseTo string
	Now          time.Time
	ClockSkew    time.Duration
	MaxIssueAge  time.Duration
}

// ValidateResponse checks the protocol-level response properties: status,
// issuer, request correlation, destination, audience and assertion validity
// window. Signature verification is performed separately by
// VerifyResponseSignatures and must happen before trusting any claim.
func ValidateResponse(response *Response, options ValidateOptions) error {
	if response == nil || response.Assertion == nil {
		return errors.New("saml response has no assertion")
	}
	if response.StatusCode != StatusSuccess {
		return fmt.Errorf("saml response status is not success (%s)", response.StatusCode)
	}
	now := options.Now
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC()
	skew := options.ClockSkew
	if skew <= 0 {
		skew = 120 * time.Second
	}
	maxAge := options.MaxIssueAge
	if maxAge <= 0 {
		maxAge = 15 * time.Minute
	}
	if expected := strings.TrimSpace(options.IdPEntityID); expected != "" {
		if strings.TrimSpace(response.Issuer) != expected {
			return errors.New("saml response issuer does not match the configured IdP entity id")
		}
		if strings.TrimSpace(response.Assertion.Issuer) != expected {
			return errors.New("saml assertion issuer does not match the configured IdP entity id")
		}
	}
	if expected := strings.TrimSpace(options.InResponseTo); expected != "" {
		if response.InResponseTo != expected {
			return errors.New("saml response does not match the pending login request")
		}
	}
	if destination := strings.TrimSpace(response.Destination); destination != "" &&
		strings.TrimSpace(options.ACSURL) != "" && destination != strings.TrimSpace(options.ACSURL) {
		return errors.New("saml response destination does not match the assertion consumer service url")
	}
	if strings.TrimSpace(options.SPEntityID) != "" {
		matched := false
		for _, audience := range response.Assertion.Audience {
			if strings.TrimSpace(audience) == strings.TrimSpace(options.SPEntityID) {
				matched = true
				break
			}
		}
		if !matched {
			return errors.New("saml assertion audience does not match the service provider entity id")
		}
	}
	assertion := response.Assertion
	if assertion.NameID == "" {
		return errors.New("saml assertion has no NameID")
	}
	if !assertion.NotOnOrAfter.IsZero() {
		if !now.Before(assertion.NotOnOrAfter.Add(skew)) {
			return errors.New("saml assertion has expired")
		}
	}
	if !assertion.NotBefore.IsZero() && now.Add(skew).Before(assertion.NotBefore) {
		return errors.New("saml assertion is not yet valid")
	}
	if assertion.NotOnOrAfter.IsZero() && assertion.NotBefore.IsZero() {
		return errors.New("saml assertion is missing its validity conditions")
	}
	if expected := strings.TrimSpace(options.InResponseTo); expected != "" &&
		assertion.SubjectConfirmationInResponseTo != "" &&
		assertion.SubjectConfirmationInResponseTo != expected {
		return errors.New("saml subject confirmation does not match the pending login request")
	}
	if recipient := strings.TrimSpace(assertion.SubjectConfirmationRecipient); recipient != "" &&
		strings.TrimSpace(options.ACSURL) != "" && recipient != strings.TrimSpace(options.ACSURL) {
		return errors.New("saml subject confirmation recipient does not match the assertion consumer service url")
	}
	if !assertion.SubjectConfirmationNotOnOrAfter.IsZero() &&
		!now.Before(assertion.SubjectConfirmationNotOnOrAfter.Add(skew)) {
		return errors.New("saml subject confirmation has expired")
	}
	for label, instant := range map[string]time.Time{
		"response":  response.IssueInstant,
		"assertion": assertion.IssueInstant,
	} {
		if instant.IsZero() {
			continue
		}
		if instant.After(now.Add(skew)) {
			return fmt.Errorf("saml %s issue instant is in the future", label)
		}
		if now.Sub(instant) > maxAge+skew {
			return fmt.Errorf("saml %s issue instant is too old", label)
		}
	}
	return nil
}

// VerifyResponseSignatures verifies every XML signature present on the
// Response and its Assertion. At least one signature must be present; when
// both are signed, both must verify.
//
// Limitations (documented in API_ENTERPRISE.md): RSA-SHA256 and ECDSA-SHA256
// with SHA-256 digests; Exclusive or Inclusive XML Canonicalization 1.0
// without comments for documents without DTDs/entity references/QName-valued
// attributes; XML encryption, RSA-SHA1/SHA-1 digests, XPath transforms and
// multi-signature assertion wrapping are not supported.
func VerifyResponseSignatures(doc *Document, certificate *x509.Certificate, now time.Time) ([]SignatureInfo, error) {
	if doc == nil || doc.Root == nil {
		return nil, errors.New("saml document is empty")
	}
	if certificate == nil {
		return nil, errors.New("saml signing certificate is not configured")
	}
	if now.IsZero() {
		now = time.Now().UTC()
	}
	now = now.UTC()
	certificateSkew := 5 * time.Minute
	if now.Add(certificateSkew).Before(certificate.NotBefore) || now.Add(-certificateSkew).After(certificate.NotAfter) {
		return nil, errors.New("saml signing certificate is expired or not yet valid")
	}
	root := doc.Root
	if root.Local != "Response" || root.URI != NSProtocol {
		return nil, errors.New("saml document root is not a Response")
	}
	if err := rejectEncryptedAssertion(root); err != nil {
		return nil, err
	}
	assertions := root.ChildrenBy(NSAssertion, "Assertion")
	if len(assertions) != 1 {
		return nil, fmt.Errorf("saml response must contain exactly one assertion (found %d)", len(assertions))
	}
	assertion := assertions[0]
	infos := make([]SignatureInfo, 0, 2)
	if signature := root.FirstChild(NSDSig, "Signature"); signature != nil {
		info, err := verifySignatureNode(doc, root, signature, certificate, now, "response")
		if err != nil {
			return nil, fmt.Errorf("response signature: %w", err)
		}
		infos = append(infos, info)
	}
	if signature := assertion.FirstChild(NSDSig, "Signature"); signature != nil {
		info, err := verifySignatureNode(doc, assertion, signature, certificate, now, "assertion")
		if err != nil {
			return nil, fmt.Errorf("assertion signature: %w", err)
		}
		infos = append(infos, info)
	}
	if len(infos) == 0 {
		return nil, errors.New("saml response is not signed")
	}
	return infos, nil
}

// rejectEncryptedAssertion refuses SAML responses that use XML encryption.
// EncryptedAssertion / EncryptedData are deliberately unsupported: the server
// cannot decrypt them, and silently skipping them could be mistaken for an
// unsigned or empty response.
func rejectEncryptedAssertion(root *Node) error {
	if root == nil {
		return nil
	}
	if root.FindDescendant(NSAssertion, "EncryptedAssertion") != nil ||
		root.FindDescendant(NSXMLEnc, "EncryptedData") != nil ||
		root.FindDescendant(NSXMLEnc, "EncryptedKey") != nil {
		return errors.New("saml encrypted assertions are not supported; configure the IdP to send a plain (unencrypted) assertion")
	}
	return nil
}

// validateDigestAlgorithm accepts only SHA-256 and reports legacy SHA-1 and
// stronger SHA-384/SHA-512 digests with explicit, actionable errors.
func validateDigestAlgorithm(algorithm string) error {
	switch strings.TrimSpace(algorithm) {
	case algSHA256:
		return nil
	case algSHA1:
		return fmt.Errorf("unsupported legacy SHA-1 digest algorithm %q: SHA-1 XML signatures are rejected as insecure; configure the IdP to use SHA-256", algorithm)
	case algSHA384, algSHA512:
		return fmt.Errorf("unsupported digest algorithm %q: only SHA-256 (http://www.w3.org/2001/04/xmlenc#sha256) is supported", algorithm)
	default:
		return fmt.Errorf("unsupported digest algorithm %q", algorithm)
	}
}

// signatureAlgorithmError returns an explicit error for unsupported signature
// algorithms, distinguishing legacy SHA-1 from stronger-than-SHA-256 and from
// unknown algorithms.
func signatureAlgorithmError(algorithm string) error {
	switch strings.TrimSpace(algorithm) {
	case algRSASHA1, algDSASHA1, algECDSASHA1:
		return fmt.Errorf("unsupported legacy SHA-1 signature algorithm %q: SHA-1 XML signatures are rejected as insecure; configure the IdP to sign with RSA-SHA256 or ECDSA-SHA256", algorithm)
	case algRSASHA384, algRSASHA512, algECDSASHA384, algECDSASHA512:
		return fmt.Errorf("unsupported signature algorithm %q: only RSA-SHA256 (http://www.w3.org/2001/04/xmldsig-more#rsa-sha256) and ECDSA-SHA256 are supported", algorithm)
	default:
		return fmt.Errorf("unsupported signature algorithm %q", algorithm)
	}
}

// canonicalizationMode resolves a canonicalization URI into the mode and the
// comment flag. Exclusive and Inclusive C14N 1.0, with and without comments,
// are supported; anything else (including C14N 1.1) is rejected explicitly.
func canonicalizationMode(algorithm string) (CanonMode, bool, error) {
	switch strings.TrimSpace(algorithm) {
	case c14nExc:
		return ExcC14N, false, nil
	case c14nExcComments:
		return ExcC14N, true, nil
	case c14nIncl:
		return InclC14N, false, nil
	case c14nInclComments:
		return InclC14N, true, nil
	default:
		return ExcC14N, false, fmt.Errorf("unsupported canonicalization algorithm %q (supported: Exclusive/Inclusive C14N 1.0 with or without comments)", algorithm)
	}
}

// samePublicKey compares the public keys of two certificates.
func samePublicKey(left, right *x509.Certificate) bool {
	if left == nil || right == nil {
		return false
	}
	leftDER, leftErr := x509.MarshalPKIXPublicKey(left.PublicKey)
	rightDER, rightErr := x509.MarshalPKIXPublicKey(right.PublicKey)
	if leftErr != nil || rightErr != nil {
		return false
	}
	return subtle.ConstantTimeCompare(leftDER, rightDER) == 1
}

// verifyKeyInfo cross-checks the optional ds:KeyInfo against the configured
// IdP signing certificate. Supported forms:
//   - absent KeyInfo: the configured certificate is used;
//   - X509Data/X509Certificate: at least one embedded certificate must match
//     the configured certificate's public key (supports certificate rollover);
//   - KeyValue/RSAKeyValue: modulus and exponent must match the configured RSA
//     certificate;
//   - KeyName / RetrievalMethod / other informational elements are ignored
//     (the signature is still verified with the configured certificate).
//
// KeyValue/ECKeyValue and PGPData/SPKIData are rejected explicitly because
// they cannot be cross-checked safely here.
func verifyKeyInfo(signature *Node, certificate *x509.Certificate) error {
	keyInfo := signature.FirstChild(NSDSig, "KeyInfo")
	if keyInfo == nil {
		return nil
	}
	sawConstraint := false
	matched := false
	for _, x509Data := range keyInfo.ChildrenBy(NSDSig, "X509Data") {
		for _, certNode := range x509Data.ChildrenBy(NSDSig, "X509Certificate") {
			compact := strings.Join(strings.Fields(certNode.TextContent()), "")
			if compact == "" {
				continue
			}
			der, err := base64.StdEncoding.DecodeString(compact)
			if err != nil {
				return errors.New("KeyInfo X509Certificate is not valid base64")
			}
			embedded, err := x509.ParseCertificate(der)
			if err != nil {
				return errors.New("KeyInfo X509Certificate is not a valid certificate")
			}
			sawConstraint = true
			if samePublicKey(embedded, certificate) {
				matched = true
			}
		}
	}
	for _, keyValue := range keyInfo.ChildrenBy(NSDSig, "KeyValue") {
		if ecKeyValue := keyValue.FirstChild(NSDSig, "ECKeyValue"); ecKeyValue != nil {
			return errors.New("KeyInfo ECKeyValue is not supported; configure the IdP X.509 certificate and use X509Data or no KeyInfo")
		}
		rsaKeyValue := keyValue.FirstChild(NSDSig, "RSAKeyValue")
		if rsaKeyValue == nil {
			continue
		}
		sawConstraint = true
		modulusNode := rsaKeyValue.FirstChild(NSDSig, "Modulus")
		exponentNode := rsaKeyValue.FirstChild(NSDSig, "Exponent")
		if modulusNode == nil || exponentNode == nil {
			return errors.New("KeyInfo RSAKeyValue is missing Modulus or Exponent")
		}
		modulusBytes, err := base64.StdEncoding.DecodeString(strings.Join(strings.Fields(modulusNode.TextContent()), ""))
		if err != nil || len(modulusBytes) == 0 {
			return errors.New("KeyInfo RSAKeyValue Modulus is not valid base64")
		}
		exponentBytes, err := base64.StdEncoding.DecodeString(strings.Join(strings.Fields(exponentNode.TextContent()), ""))
		if err != nil || len(exponentBytes) == 0 {
			return errors.New("KeyInfo RSAKeyValue Exponent is not valid base64")
		}
		publicKey, ok := certificate.PublicKey.(*rsa.PublicKey)
		if !ok {
			return errors.New("KeyInfo RSAKeyValue is present but the configured certificate is not RSA")
		}
		modulus := new(big.Int).SetBytes(modulusBytes)
		exponent := new(big.Int).SetBytes(exponentBytes)
		if modulus.Cmp(publicKey.N) == 0 && exponent.IsInt64() && int(exponent.Int64()) == publicKey.E {
			matched = true
		}
	}
	if keyInfo.FirstChild(NSDSig, "PGPData") != nil || keyInfo.FirstChild(NSDSig, "SPKIData") != nil {
		return errors.New("KeyInfo PGPData/SPKIData is not supported; configure the IdP X.509 certificate")
	}
	if sawConstraint && !matched {
		return errors.New("KeyInfo does not match the configured IdP signing certificate")
	}
	return nil
}

// verifySignatureNode verifies one ds:Signature element. It supports one or
// more References (every reference is verified; at least one must cover the
// signed element itself), enveloped-signature removal, Exclusive/Inclusive
// C14N 1.0 with or without comments, SHA-256 digests and RSA-SHA256 /
// ECDSA-SHA256 signatures. SHA-1, SHA-384/512, XPath/XSLT transforms and
// encrypted assertions are rejected with explicit errors.
func verifySignatureNode(doc *Document, owner, signature *Node, certificate *x509.Certificate, now time.Time, elementName string) (SignatureInfo, error) {
	signedInfo := signature.FirstChild(NSDSig, "SignedInfo")
	if signedInfo == nil {
		return SignatureInfo{}, errors.New("signature is missing SignedInfo")
	}
	signatureValueNode := signature.FirstChild(NSDSig, "SignatureValue")
	if signatureValueNode == nil {
		return SignatureInfo{}, errors.New("signature is missing SignatureValue")
	}
	signatureMethod := signedInfo.FirstChild(NSDSig, "SignatureMethod")
	if signatureMethod == nil {
		return SignatureInfo{}, errors.New("SignedInfo is missing SignatureMethod")
	}
	signatureAlgorithm, _ := signatureMethod.AttrValue("Algorithm")
	if signatureAlgorithm != algRSASHA256 && signatureAlgorithm != algECDSASHA256 {
		return SignatureInfo{}, signatureAlgorithmError(signatureAlgorithm)
	}
	canonicalization := signedInfo.FirstChild(NSDSig, "CanonicalizationMethod")
	if canonicalization == nil {
		return SignatureInfo{}, errors.New("SignedInfo is missing CanonicalizationMethod")
	}
	canonicalizationAlgorithm, _ := canonicalization.AttrValue("Algorithm")
	signedInfoMode, signedInfoComments, err := canonicalizationMode(canonicalizationAlgorithm)
	if err != nil {
		return SignatureInfo{}, err
	}
	if err := verifyKeyInfo(signature, certificate); err != nil {
		return SignatureInfo{}, err
	}
	references := signedInfo.ChildrenBy(NSDSig, "Reference")
	if len(references) == 0 {
		return SignatureInfo{}, errors.New("SignedInfo is missing Reference")
	}
	infos := make([]ReferenceInfo, 0, len(references))
	ownerCovered := false
	ownerURI := ""
	ownerDigest := ""
	for index, reference := range references {
		referenceURI, _ := reference.AttrValue("URI")
		var target *Node
		if referenceURI == "" {
			// An empty URI is a same-document reference to the whole document;
			// it only covers the signed element when that element is the root.
			target = doc.Root
		} else if strings.HasPrefix(referenceURI, "#") {
			targetID := referenceURI[1:]
			target = FindByID(doc.Root, targetID)
			if target == nil {
				return SignatureInfo{}, fmt.Errorf("signature reference #%d target %q was not found", index+1, targetID)
			}
		} else {
			return SignatureInfo{}, fmt.Errorf("signature reference #%d uses unsupported URI %q: only same-document references are supported", index+1, referenceURI)
		}
		if !isDescendantOrSelf(owner, target) {
			return SignatureInfo{}, fmt.Errorf("signature reference #%d (%q) does not cover the signed %s element or a descendant", index+1, referenceURI, elementName)
		}
		digestMethodNode := reference.FirstChild(NSDSig, "DigestMethod")
		if digestMethodNode == nil {
			return SignatureInfo{}, errors.New("Reference is missing DigestMethod")
		}
		digestAlgorithm, _ := digestMethodNode.AttrValue("Algorithm")
		if err := validateDigestAlgorithm(digestAlgorithm); err != nil {
			return SignatureInfo{}, err
		}
		digestValueNode := reference.FirstChild(NSDSig, "DigestValue")
		if digestValueNode == nil {
			return SignatureInfo{}, errors.New("Reference is missing DigestValue")
		}
		expectedDigest, decodeErr := base64.StdEncoding.DecodeString(strings.Join(strings.Fields(digestValueNode.TextContent()), ""))
		if decodeErr != nil || len(expectedDigest) == 0 {
			return SignatureInfo{}, errors.New("DigestValue is not valid base64")
		}
		enveloped := false
		referenceMode := InclC14N
		referenceComments := false
		transformsList := make([]string, 0, 2)
		if transforms := reference.FirstChild(NSDSig, "Transforms"); transforms != nil {
			for _, transform := range transforms.ChildrenBy(NSDSig, "Transform") {
				algorithm, _ := transform.AttrValue("Algorithm")
				transformsList = append(transformsList, algorithm)
				switch algorithm {
				case transformEnvelope:
					enveloped = true
				case c14nExc:
					referenceMode, referenceComments = ExcC14N, false
				case c14nExcComments:
					referenceMode, referenceComments = ExcC14N, true
				case c14nIncl:
					referenceMode, referenceComments = InclC14N, false
				case c14nInclComments:
					referenceMode, referenceComments = InclC14N, true
				default:
					return SignatureInfo{}, fmt.Errorf("unsupported transform %q (supported: enveloped-signature, Exclusive/Inclusive C14N 1.0 with or without comments)", algorithm)
				}
			}
		}
		var digestInput []byte
		if enveloped {
			if path := childPath(target, signature); path != nil {
				digestInput = CanonicalizeWithComments(cloneWithoutSignature(target, path), referenceMode, referenceComments)
			} else {
				digestInput = CanonicalizeWithComments(target, referenceMode, referenceComments)
			}
		} else {
			digestInput = CanonicalizeWithComments(target, referenceMode, referenceComments)
		}
		digest := sha256.Sum256(digestInput)
		if subtle.ConstantTimeCompare(digest[:], expectedDigest) != 1 {
			return SignatureInfo{}, fmt.Errorf("reference %q digest does not match the signed content", referenceURI)
		}
		covers := target == owner
		if covers {
			ownerCovered = true
			ownerURI = referenceURI
			ownerDigest = digestAlgorithm
		}
		infos = append(infos, ReferenceInfo{
			URI:                 referenceURI,
			DigestMethod:        digestAlgorithm,
			Canonicalization:    canonicalizationAlgorithm,
			Transforms:          transformsList,
			CoversSignedElement: covers,
		})
	}
	if !ownerCovered {
		return SignatureInfo{}, fmt.Errorf("signature does not cover the signed %s element; at least one reference must target the signed element itself", elementName)
	}
	canonicalSignedInfo := CanonicalizeWithComments(signedInfo, signedInfoMode, signedInfoComments)
	signedInfoDigest := sha256.Sum256(canonicalSignedInfo)
	signatureValue, err := base64.StdEncoding.DecodeString(strings.Join(strings.Fields(signatureValueNode.TextContent()), ""))
	if err != nil || len(signatureValue) == 0 {
		return SignatureInfo{}, errors.New("SignatureValue is not valid base64")
	}
	switch signatureAlgorithm {
	case algRSASHA256:
		publicKey, ok := certificate.PublicKey.(*rsa.PublicKey)
		if !ok {
			return SignatureInfo{}, errors.New("signature method is RSA-SHA256 but the configured certificate is not RSA")
		}
		if err := rsa.VerifyPKCS1v15(publicKey, crypto.SHA256, signedInfoDigest[:], signatureValue); err != nil {
			return SignatureInfo{}, errors.New("RSA-SHA256 signature verification failed")
		}
	case algECDSASHA256:
		publicKey, ok := certificate.PublicKey.(*ecdsa.PublicKey)
		if !ok {
			return SignatureInfo{}, errors.New("signature method is ECDSA-SHA256 but the configured certificate is not ECDSA")
		}
		if !ecdsa.VerifyASN1(publicKey, signedInfoDigest[:], signatureValue) {
			return SignatureInfo{}, errors.New("ECDSA-SHA256 signature verification failed")
		}
	}
	return SignatureInfo{
		SignedElement:    elementName,
		ReferenceURI:     ownerURI,
		SignatureMethod:  signatureAlgorithm,
		DigestMethod:     ownerDigest,
		Canonicalization: canonicalizationAlgorithm,
		VerifiedAt:       now.UTC().Format(time.RFC3339),
		ReferenceCount:   len(infos),
		References:       infos,
	}, nil
}

// ValidateResponseXML parses, signature-verifies and protocol-validates a
// POST-binding SAML response. Signature verification happens before claims
// are accepted.
func ValidateResponseXML(data []byte, certificate *x509.Certificate, options ValidateOptions) (*Response, []SignatureInfo, error) {
	doc, err := ParseDocument(data)
	if err != nil {
		return nil, nil, err
	}
	now := options.Now
	if now.IsZero() {
		now = time.Now().UTC()
	}
	infos, err := VerifyResponseSignatures(doc, certificate, now)
	if err != nil {
		return nil, nil, err
	}
	response, err := parseResponseDocument(doc)
	if err != nil {
		return nil, nil, err
	}
	if err := ValidateResponse(response, options); err != nil {
		return nil, infos, err
	}
	return response, infos, nil
}

func escapeXMLAttribute(value string) string {
	var builder strings.Builder
	_ = xml.EscapeText(&builder, []byte(value))
	return builder.String()
}

func escapeXMLText(value string) string {
	var builder strings.Builder
	_ = xml.EscapeText(&builder, []byte(value))
	return builder.String()
}
