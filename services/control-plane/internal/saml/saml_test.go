package saml

import (
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/pem"
	"math/big"
	"sort"
	"strings"
	"testing"
	"time"
)

type testIdP struct {
	cert    *x509.Certificate
	key     *rsa.PrivateKey
	certPEM string
}

func newTestIdP(t *testing.T) *testIdP {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate rsa key: %v", err)
	}
	now := time.Now().UTC()
	template := &x509.Certificate{
		SerialNumber:          big.NewInt(42),
		Subject:               pkix.Name{CommonName: "RenameHub Test IdP"},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageDigitalSignature,
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create certificate: %v", err)
	}
	certificate, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse certificate: %v", err)
	}
	pemText := string(pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}))
	return &testIdP{cert: certificate, key: key, certPEM: pemText}
}

const testIdPEntity = "https://idp.test.example.com/entity"
const testSPEntity = "https://cp.test.example.com/sp"
const testACS = "http://127.0.0.1:18082/api/v1/auth/saml/callback"

func testAssertionXML(id, issuer, nameID, inResponseTo, acsURL, audience string, now time.Time, attributes map[string]string) string {
	notBefore := now.Add(-time.Minute).UTC().Format(time.RFC3339)
	notOnOrAfter := now.Add(5 * time.Minute).UTC().Format(time.RFC3339)
	issueInstant := now.UTC().Format(time.RFC3339)
	keys := make([]string, 0, len(attributes))
	for key := range attributes {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	var attributesXML strings.Builder
	if len(keys) > 0 {
		attributesXML.WriteString("<saml:AttributeStatement>")
		for _, key := range keys {
			attributesXML.WriteString(`<saml:Attribute Name="` + key + `"><saml:AttributeValue>` + attributes[key] + `</saml:AttributeValue></saml:Attribute>`)
		}
		attributesXML.WriteString("</saml:AttributeStatement>")
	}
	return `<saml:Assertion xmlns:saml="` + NSAssertion + `" ID="` + id + `" Version="2.0" IssueInstant="` + issueInstant + `">` +
		`<saml:Issuer>` + issuer + `</saml:Issuer>` +
		`<saml:Subject><saml:NameID Format="` + NameIDFormatEmail + `">` + nameID + `</saml:NameID>` +
		`<saml:SubjectConfirmation Method="urn:oasis:names:tc:SAML:2.0:cm:bearer">` +
		`<saml:SubjectConfirmationData InResponseTo="` + inResponseTo + `" Recipient="` + acsURL + `" NotOnOrAfter="` + notOnOrAfter + `"/>` +
		`</saml:SubjectConfirmation></saml:Subject>` +
		`<saml:Conditions NotBefore="` + notBefore + `" NotOnOrAfter="` + notOnOrAfter + `">` +
		`<saml:AudienceRestriction><saml:Audience>` + audience + `</saml:Audience></saml:AudienceRestriction></saml:Conditions>` +
		`<saml:AuthnStatement AuthnInstant="` + issueInstant + `" SessionIndex="_session1"/>` +
		attributesXML.String() +
		`</saml:Assertion>`
}

func testResponseXML(id, issuer, inResponseTo, destination, statusCode, assertions string, now time.Time) string {
	return `<samlp:Response xmlns:samlp="` + NSProtocol + `" xmlns:saml="` + NSAssertion + `" ID="` + id + `" Version="2.0" IssueInstant="` + now.UTC().Format(time.RFC3339) + `" Destination="` + destination + `" InResponseTo="` + inResponseTo + `">` +
		`<saml:Issuer>` + issuer + `</saml:Issuer>` +
		`<samlp:Status><samlp:StatusCode Value="` + statusCode + `"/></samlp:Status>` +
		assertions +
		`</samlp:Response>`
}

// signElement computes a detached-enveloped RSA-SHA256 signature over the
// element identified by referenceID and inserts it at insertAt (the byte
// offset in xmlDocument where the signature element should be placed).
func signElement(t *testing.T, idp *testIdP, xmlDocument, referenceID string, insertAt int) string {
	t.Helper()
	doc, err := ParseDocument([]byte(xmlDocument))
	if err != nil {
		t.Fatalf("parse document for signing: %v", err)
	}
	target := FindByID(doc.Root, referenceID)
	if target == nil {
		t.Fatalf("reference target %q not found", referenceID)
	}
	digest := sha256.Sum256(Canonicalize(target, ExcC14N))
	digestValue := base64.StdEncoding.EncodeToString(digest[:])
	signedInfoInner := `<ds:CanonicalizationMethod Algorithm="` + c14nExc + `"/>` +
		`<ds:SignatureMethod Algorithm="` + algRSASHA256 + `"/>` +
		`<ds:Reference URI="#` + referenceID + `">` +
		`<ds:Transforms><ds:Transform Algorithm="` + transformEnvelope + `"/><ds:Transform Algorithm="` + c14nExc + `"/></ds:Transforms>` +
		`<ds:DigestMethod Algorithm="` + algSHA256 + `"/>` +
		`<ds:DigestValue>` + digestValue + `</ds:DigestValue>` +
		`</ds:Reference>`
	signedInfoXML := `<ds:SignedInfo xmlns:ds="` + NSDSig + `">` + signedInfoInner + `</ds:SignedInfo>`
	signedInfoDoc, err := ParseDocument([]byte(signedInfoXML))
	if err != nil {
		t.Fatalf("parse signed info: %v", err)
	}
	signedInfoCanonical := Canonicalize(signedInfoDoc.Root, ExcC14N)
	hashed := sha256.Sum256(signedInfoCanonical)
	signature, err := rsa.SignPKCS1v15(rand.Reader, idp.key, crypto.SHA256, hashed[:])
	if err != nil {
		t.Fatalf("sign signed info: %v", err)
	}
	signatureXML := `<ds:Signature xmlns:ds="` + NSDSig + `">` + signedInfoXML +
		`<ds:SignatureValue>` + base64.StdEncoding.EncodeToString(signature) + `</ds:SignatureValue></ds:Signature>`
	if insertAt < 0 || insertAt > len(xmlDocument) {
		t.Fatalf("invalid insertion offset %d", insertAt)
	}
	return xmlDocument[:insertAt] + signatureXML + xmlDocument[insertAt:]
}

func signAssertion(t *testing.T, idp *testIdP, responseXML, assertionID string) string {
	t.Helper()
	// Insert the enveloped signature immediately before the assertion's closing tag.
	doc, err := ParseDocument([]byte(responseXML))
	if err != nil {
		t.Fatalf("parse response: %v", err)
	}
	assertion := FindByID(doc.Root, assertionID)
	if assertion == nil {
		t.Fatalf("assertion %q not found", assertionID)
	}
	closing := "</saml:Assertion>"
	position := strings.LastIndex(responseXML, closing)
	if position < 0 {
		t.Fatalf("assertion closing tag not found")
	}
	// Determine the offset just before the closing tag of this specific assertion.
	offset := position
	if len(doc.Root.ChildrenBy(NSAssertion, "Assertion")) == 1 {
		offset = position
	}
	return signElement(t, idp, responseXML, assertionID, offset)
}

func signResponse(t *testing.T, idp *testIdP, responseXML, responseID string) string {
	t.Helper()
	// Insert the signature as the first child of the Response element.
	openEnd := strings.IndexByte(responseXML, '>')
	if openEnd < 0 {
		t.Fatalf("response opening tag not found")
	}
	return signElement(t, idp, responseXML, responseID, openEnd+1)
}

func validateOptions(now time.Time, inResponseTo string) ValidateOptions {
	return ValidateOptions{
		IdPEntityID:  testIdPEntity,
		SPEntityID:   testSPEntity,
		ACSURL:       testACS,
		InResponseTo: inResponseTo,
		Now:          now,
	}
}

func TestAuthnRequestRedirectBinding(t *testing.T) {
	now := time.Date(2026, 12, 30, 10, 0, 0, 0, time.UTC)
	requestID, document, err := BuildAuthnRequest(AuthnRequestOptions{
		SPEntityID:  testSPEntity,
		ACSURL:      testACS,
		Destination: "https://idp.test.example.com/sso",
		Now:         now,
	})
	if err != nil {
		t.Fatalf("BuildAuthnRequest: %v", err)
	}
	if !strings.HasPrefix(requestID, "_") || len(requestID) < 16 {
		t.Fatalf("unexpected request id: %q", requestID)
	}
	for _, fragment := range []string{
		`ID="` + requestID + `"`,
		`Destination="https://idp.test.example.com/sso"`,
		`AssertionConsumerServiceURL="` + testACS + `"`,
		`<saml:Issuer>` + testSPEntity + `</saml:Issuer>`,
		`ProtocolBinding="` + BindingHTTPPost + `"`,
	} {
		if !strings.Contains(document, fragment) {
			t.Fatalf("authn request missing %q: %s", fragment, document)
		}
	}
	encoded, err := EncodeAuthnRequest(document)
	if err != nil {
		t.Fatalf("EncodeAuthnRequest: %v", err)
	}
	if strings.ContainsAny(encoded, " +/=") && !strings.Contains(encoded, "%") {
		t.Fatalf("authn request was not URL escaped: %s", encoded)
	}
	decoded, err := DecodeAuthnRequest(encoded)
	if err != nil {
		t.Fatalf("DecodeAuthnRequest: %v", err)
	}
	if decoded != document {
		t.Fatalf("authn request round trip mismatch:\n%s\n%s", decoded, document)
	}
	if _, _, err := BuildAuthnRequest(AuthnRequestOptions{}); err == nil {
		t.Fatal("empty options should fail")
	}
}

func TestMetadataParsingAndCertificate(t *testing.T) {
	idp := newTestIdP(t)
	metadataXML := `<md:EntityDescriptor xmlns:md="` + NSMetadata + `" xmlns:ds="` + NSDSig + `" entityID="` + testIdPEntity + `">` +
		`<md:IDPSSODescriptor protocolSupportEnumeration="urn:oasis:names:tc:SAML:2.0:protocol">` +
		`<md:KeyDescriptor use="encryption"><ds:KeyInfo><ds:X509Data><ds:X509Certificate>AAAA</ds:X509Certificate></ds:X509Data></ds:KeyInfo></md:KeyDescriptor>` +
		`<md:KeyDescriptor use="signing"><ds:KeyInfo><ds:X509Data><ds:X509Certificate>` + base64.StdEncoding.EncodeToString(idp.cert.Raw) + `</ds:X509Certificate></ds:X509Data></ds:KeyInfo></md:KeyDescriptor>` +
		`<md:SingleSignOnService Binding="urn:oasis:names:tc:SAML:2.0:bindings:HTTP-POST" Location="https://idp.test.example.com/sso-post"/>` +
		`<md:SingleSignOnService Binding="` + BindingHTTPRedirect + `" Location="https://idp.test.example.com/sso"/>` +
		`</md:IDPSSODescriptor></md:EntityDescriptor>`
	metadata, err := ParseMetadata([]byte(metadataXML))
	if err != nil {
		t.Fatalf("ParseMetadata: %v", err)
	}
	if metadata.EntityID != testIdPEntity || metadata.SSOURL != "https://idp.test.example.com/sso" ||
		metadata.SSOBinding != BindingHTTPRedirect {
		t.Fatalf("unexpected metadata: %+v", metadata)
	}
	if metadata.Certificate != base64.StdEncoding.EncodeToString(idp.cert.Raw) {
		t.Fatalf("signing certificate was not preferred: %q", metadata.Certificate)
	}
	if len(metadata.Certificates) != 2 || metadata.Certificates[0] != metadata.Certificate {
		t.Fatalf("unexpected certificate list: %v", metadata.Certificates)
	}
	parsedPEM, err := ParseCertificate(idp.certPEM)
	if err != nil || !parsedPEM.Equal(idp.cert) {
		t.Fatalf("ParseCertificate(PEM): %v", err)
	}
	parsedBase64, err := ParseCertificate(metadata.Certificate)
	if err != nil || !parsedBase64.Equal(idp.cert) {
		t.Fatalf("ParseCertificate(base64): %v", err)
	}
	if _, err := ParseCertificate("not-a-certificate"); err == nil {
		t.Fatal("garbage certificate should fail")
	}
	if _, err := ParseMetadata([]byte(`<EntityDescriptor xmlns="` + NSMetadata + `"></EntityDescriptor>`)); err == nil {
		t.Fatal("metadata without entityID should fail")
	}
}

func buildSignedAssertionResponse(t *testing.T, idp *testIdP, now time.Time, inResponseTo string) string {
	t.Helper()
	assertion := testAssertionXML("_assert1", testIdPEntity, "alice@example.com", inResponseTo, testACS, testSPEntity, now,
		map[string]string{"mail": "alice@example.com", "displayName": "Alice Example", "uid": "alice"})
	response := testResponseXML("_resp1", testIdPEntity, inResponseTo, testACS, StatusSuccess, assertion, now)
	return signAssertion(t, idp, response, "_assert1")
}

func TestValidateSignedAssertionResponse(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	inResponseTo := "_request-1"
	responseXML := buildSignedAssertionResponse(t, idp, now, inResponseTo)

	response, infos, err := ValidateResponseXML([]byte(responseXML), idp.cert, validateOptions(now, inResponseTo))
	if err != nil {
		t.Fatalf("ValidateResponseXML: %v", err)
	}
	if len(infos) != 1 || infos[0].SignedElement != "assertion" || infos[0].SignatureMethod != algRSASHA256 {
		t.Fatalf("unexpected signature info: %+v", infos)
	}
	if response.StatusCode != StatusSuccess || response.Assertion.NameID != "alice@example.com" {
		t.Fatalf("unexpected response: %+v", response)
	}
	if values := response.Assertion.AttributeValues("mail"); len(values) != 1 || values[0] != "alice@example.com" {
		t.Fatalf("mail attribute mismatch: %v", values)
	}
	if values := response.Assertion.AttributeValues("displayname"); len(values) != 1 || values[0] != "Alice Example" {
		t.Fatalf("friendly/case-insensitive attribute lookup failed: %v", values)
	}
	if values := response.Assertion.AttributeValues("uid"); len(values) != 1 || values[0] != "alice" {
		t.Fatalf("uid attribute mismatch: %v", values)
	}
	if response.Assertion.SubjectConfirmationInResponseTo != inResponseTo {
		t.Fatalf("subject confirmation not parsed: %+v", response.Assertion)
	}
}

func TestValidateSignedResponseLevel(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	inResponseTo := "_request-2"
	assertion := testAssertionXML("_assert2", testIdPEntity, "bob@example.com", inResponseTo, testACS, testSPEntity, now,
		map[string]string{"mail": "bob@example.com"})
	response := testResponseXML("_resp2", testIdPEntity, inResponseTo, testACS, StatusSuccess, assertion, now)
	responseXML := signResponse(t, idp, response, "_resp2")
	parsed, infos, err := ValidateResponseXML([]byte(responseXML), idp.cert, validateOptions(now, inResponseTo))
	if err != nil {
		t.Fatalf("ValidateResponseXML: %v", err)
	}
	if len(infos) != 1 || infos[0].SignedElement != "response" {
		t.Fatalf("unexpected signature info: %+v", infos)
	}
	if parsed.Assertion.NameID != "bob@example.com" {
		t.Fatalf("unexpected assertion: %+v", parsed.Assertion)
	}
}

func TestValidateBothResponseAndAssertionSigned(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	inResponseTo := "_request-3"
	assertion := testAssertionXML("_assert3", testIdPEntity, "carol@example.com", inResponseTo, testACS, testSPEntity, now, nil)
	response := testResponseXML("_resp3", testIdPEntity, inResponseTo, testACS, StatusSuccess, assertion, now)
	responseXML := signAssertion(t, idp, response, "_assert3")
	responseXML = signResponse(t, idp, responseXML, "_resp3")
	_, infos, err := ValidateResponseXML([]byte(responseXML), idp.cert, validateOptions(now, inResponseTo))
	if err != nil {
		t.Fatalf("ValidateResponseXML: %v", err)
	}
	if len(infos) != 2 {
		t.Fatalf("expected 2 verified signatures, got %+v", infos)
	}
}

func TestRejectTamperedOrUnsignedResponses(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	inResponseTo := "_request-4"
	valid := buildSignedAssertionResponse(t, idp, now, inResponseTo)

	// Tampering with a signed attribute must invalidate the digest.
	tampered := strings.Replace(valid, "Alice Example", "Mallory Example", 1)
	if _, _, err := ValidateResponseXML([]byte(tampered), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("tampered assertion was accepted")
	}
	// Tampering with the signature value must fail RSA verification.
	idx := strings.Index(valid, "<ds:SignatureValue>")
	if idx < 0 {
		t.Fatal("signature value not found")
	}
	valueStart := idx + len("<ds:SignatureValue>")
	signatureValue := valid[valueStart : valueStart+20]
	flipped := "A"
	if signatureValue[0] == 'A' {
		flipped = "B"
	}
	tamperedSig := valid[:valueStart] + flipped + valid[valueStart+1:]
	if _, _, err := ValidateResponseXML([]byte(tamperedSig), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("tampered signature was accepted")
	}
	// A different certificate must fail.
	other := newTestIdP(t)
	if _, _, err := ValidateResponseXML([]byte(valid), other.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("wrong certificate was accepted")
	}
	// Unsigned responses are rejected.
	assertion := testAssertionXML("_assert4", testIdPEntity, "alice@example.com", inResponseTo, testACS, testSPEntity, now, nil)
	unsigned := testResponseXML("_resp4", testIdPEntity, inResponseTo, testACS, StatusSuccess, assertion, now)
	if _, _, err := ValidateResponseXML([]byte(unsigned), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("unsigned response was accepted")
	}
	// A signature placed on the Response but referencing the Assertion must be
	// rejected (the signature must cover the element it is attached to).
	response := testResponseXML("_resp5", testIdPEntity, inResponseTo, testACS, StatusSuccess, assertion, now)
	wrongRef := signElement(t, idp, response, "_assert4", strings.IndexByte(response, '>')+1)
	if _, _, err := ValidateResponseXML([]byte(wrongRef), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("response-level signature referencing the assertion was accepted")
	}
}

func TestRejectProtocolViolations(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	inResponseTo := "_request-5"
	valid := buildSignedAssertionResponse(t, idp, now, inResponseTo)

	cases := []struct {
		name    string
		options ValidateOptions
		xml     string
	}{
		{"wrong inResponseTo", validateOptions(now, "_other-request"), valid},
		{"wrong sp entity", func() ValidateOptions {
			options := validateOptions(now, inResponseTo)
			options.SPEntityID = "https://other-sp.example.com"
			return options
		}(), valid},
		{"wrong idp entity", func() ValidateOptions {
			options := validateOptions(now, inResponseTo)
			options.IdPEntityID = "https://other-idp.example.com"
			return options
		}(), valid},
		{"wrong destination", func() ValidateOptions {
			options := validateOptions(now, inResponseTo)
			options.ACSURL = "https://cp.test.example.com/other-acs"
			return options
		}(), valid},
		{"expired", func() ValidateOptions {
			options := validateOptions(now.Add(20*time.Minute), inResponseTo)
			return options
		}(), valid},
	}
	for _, testCase := range cases {
		t.Run(testCase.name, func(t *testing.T) {
			if _, _, err := ValidateResponseXML([]byte(testCase.xml), idp.cert, testCase.options); err == nil {
				t.Fatalf("%s: expected validation failure", testCase.name)
			}
		})
	}

	// Non-success status is rejected even when correctly signed.
	assertion := testAssertionXML("_assert6", testIdPEntity, "alice@example.com", inResponseTo, testACS, testSPEntity, now, nil)
	failed := testResponseXML("_resp6", testIdPEntity, inResponseTo, testACS, "urn:oasis:names:tc:SAML:2.0:status:Responder", assertion, now)
	failed = signAssertion(t, idp, failed, "_assert6")
	if _, _, err := ValidateResponseXML([]byte(failed), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("non-success status was accepted")
	}

	// Multiple assertions are rejected.
	first := testAssertionXML("_assertA", testIdPEntity, "alice@example.com", inResponseTo, testACS, testSPEntity, now, nil)
	second := testAssertionXML("_assertB", testIdPEntity, "mallory@example.com", inResponseTo, testACS, testSPEntity, now, nil)
	multiple := testResponseXML("_resp7", testIdPEntity, inResponseTo, testACS, StatusSuccess, first+second, now)
	multiple = signAssertion(t, idp, multiple, "_assertB")
	if _, _, err := ValidateResponseXML([]byte(multiple), idp.cert, validateOptions(now, inResponseTo)); err == nil {
		t.Fatal("response with two assertions was accepted")
	}
}

func TestRejectReplayOfAssertionAcrossRequests(t *testing.T) {
	idp := newTestIdP(t)
	now := time.Now().UTC()
	// The assertion was issued for _request-original; the response claims a
	// different InResponseTo. The signed subject confirmation must catch it.
	assertion := testAssertionXML("_assert8", testIdPEntity, "alice@example.com", "_request-original", testACS, testSPEntity, now, nil)
	response := testResponseXML("_resp8", testIdPEntity, "_request-other", testACS, StatusSuccess, assertion, now)
	signed := signAssertion(t, idp, response, "_assert8")
	if _, _, err := ValidateResponseXML([]byte(signed), idp.cert, validateOptions(now, "_request-other")); err == nil {
		t.Fatal("assertion replay across requests was accepted")
	}
}

func TestResponseParserDetails(t *testing.T) {
	now := time.Now().UTC()
	assertion := testAssertionXML("_assert9", testIdPEntity, "dave@example.com", "_req", testACS, testSPEntity, now,
		map[string]string{"mail": "dave@example.com"})
	responseXML := testResponseXML("_resp9", testIdPEntity, "_req", testACS, StatusSuccess, assertion, now)
	response, err := ParseResponse([]byte(responseXML))
	if err != nil {
		t.Fatalf("ParseResponse: %v", err)
	}
	if response.ID != "_resp9" || response.InResponseTo != "_req" || response.Destination != testACS {
		t.Fatalf("unexpected response fields: %+v", response)
	}
	if response.Assertion.ID != "_assert9" || response.Assertion.Issuer != testIdPEntity {
		t.Fatalf("unexpected assertion fields: %+v", response.Assertion)
	}
	if response.Assertion.SessionIndex != "_session1" {
		t.Fatalf("session index not parsed: %q", response.Assertion.SessionIndex)
	}
	if response.Assertion.NotOnOrAfter.IsZero() || response.Assertion.NotBefore.IsZero() {
		t.Fatalf("conditions not parsed: %+v", response.Assertion)
	}
	if _, err := ParseResponse([]byte("<not-saml/>")); err == nil {
		t.Fatal("non-response document should fail")
	}
	if _, err := DecodeSAMLResponse("!!!"); err == nil {
		t.Fatal("invalid base64 should fail")
	}
	encoded := base64.StdEncoding.EncodeToString([]byte(responseXML))
	decoded, err := DecodeSAMLResponse(encoded)
	if err != nil || string(decoded) != responseXML {
		t.Fatalf("DecodeSAMLResponse round trip failed: %v", err)
	}
}
