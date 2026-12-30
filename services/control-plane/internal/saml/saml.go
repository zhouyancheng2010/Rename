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
)

// SignatureInfo describes a verified XML signature.
type SignatureInfo struct {
	SignedElement   string `json:"signed_element"`
	ReferenceURI    string `json:"reference_uri"`
	SignatureMethod string `json:"signature_method"`
	DigestMethod    string `json:"digest_method"`
	Canonicalization string `json:"canonicalization"`
	VerifiedAt      string `json:"verified_at"`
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
	canonicalization := signedInfo.FirstChild(NSDSig, "CanonicalizationMethod")
	if canonicalization == nil {
		return SignatureInfo{}, errors.New("SignedInfo is missing CanonicalizationMethod")
	}
	canonicalizationAlgorithm, _ := canonicalization.AttrValue("Algorithm")
	signedInfoMode, err := canonicalizationMode(canonicalizationAlgorithm)
	if err != nil {
		return SignatureInfo{}, err
	}
	references := signedInfo.ChildrenBy(NSDSig, "Reference")
	if len(references) != 1 {
		return SignatureInfo{}, fmt.Errorf("expected exactly one Reference, found %d", len(references))
	}
	reference := references[0]
	referenceURI, _ := reference.AttrValue("URI")
	if referenceURI == "" {
		return SignatureInfo{}, errors.New("same-document reference without a URI is not supported")
	}
	if !strings.HasPrefix(referenceURI, "#") {
		return SignatureInfo{}, errors.New("only same-document references are supported")
	}
	targetID := referenceURI[1:]
	target := FindByID(doc.Root, targetID)
	if target == nil {
		return SignatureInfo{}, errors.New("signature reference target was not found")
	}
	if target != owner {
		return SignatureInfo{}, errors.New("signature reference does not cover the signed element")
	}
	digestMethodNode := reference.FirstChild(NSDSig, "DigestMethod")
	if digestMethodNode == nil {
		return SignatureInfo{}, errors.New("Reference is missing DigestMethod")
	}
	digestAlgorithm, _ := digestMethodNode.AttrValue("Algorithm")
	if digestAlgorithm != algSHA256 {
		return SignatureInfo{}, fmt.Errorf("unsupported digest algorithm %q", digestAlgorithm)
	}
	digestValueNode := reference.FirstChild(NSDSig, "DigestValue")
	if digestValueNode == nil {
		return SignatureInfo{}, errors.New("Reference is missing DigestValue")
	}
	expectedDigest, err := base64.StdEncoding.DecodeString(strings.Join(strings.Fields(digestValueNode.TextContent()), ""))
	if err != nil || len(expectedDigest) == 0 {
		return SignatureInfo{}, errors.New("DigestValue is not valid base64")
	}
	enveloped := false
	referenceMode := InclC14N
	if transforms := reference.FirstChild(NSDSig, "Transforms"); transforms != nil {
		for _, transform := range transforms.ChildrenBy(NSDSig, "Transform") {
			algorithm, _ := transform.AttrValue("Algorithm")
			switch algorithm {
			case transformEnvelope:
				enveloped = true
			case c14nExc, c14nExcComments:
				referenceMode = ExcC14N
			case c14nIncl, c14nInclComments:
				referenceMode = InclC14N
			default:
				return SignatureInfo{}, fmt.Errorf("unsupported transform %q", algorithm)
			}
		}
	}
	var digestInput []byte
	if enveloped {
		path := childPath(owner, signature)
		if path == nil {
			return SignatureInfo{}, errors.New("enveloped signature is not inside the referenced element")
		}
		digestInput = Canonicalize(cloneWithoutSignature(owner, path), referenceMode)
	} else {
		digestInput = Canonicalize(owner, referenceMode)
	}
	digest := sha256.Sum256(digestInput)
	if subtle.ConstantTimeCompare(digest[:], expectedDigest) != 1 {
		return SignatureInfo{}, errors.New("reference digest does not match the signed content")
	}
	canonicalSignedInfo := Canonicalize(signedInfo, signedInfoMode)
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
	default:
		return SignatureInfo{}, fmt.Errorf("unsupported signature algorithm %q", signatureAlgorithm)
	}
	return SignatureInfo{
		SignedElement:    elementName,
		ReferenceURI:     referenceURI,
		SignatureMethod:  signatureAlgorithm,
		DigestMethod:     digestAlgorithm,
		Canonicalization: canonicalizationAlgorithm,
		VerifiedAt:       now.UTC().Format(time.RFC3339),
	}, nil
}

func canonicalizationMode(algorithm string) (CanonMode, error) {
	switch strings.TrimSpace(algorithm) {
	case c14nExc, c14nExcComments:
		return ExcC14N, nil
	case c14nIncl, c14nInclComments:
		return InclC14N, nil
	default:
		return ExcC14N, fmt.Errorf("unsupported canonicalization algorithm %q", algorithm)
	}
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
