package saml

import (
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha1"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/base64"
	"hash"
	"math/big"
	"strings"
	"testing"
	"time"
)

/* --------------------------- C14N standard vectors ------------------------- */

func TestCanonicalizationStandardVectors(t *testing.T) {
	// Exclusive C14N: only visibly utilised namespaces are rendered. Canonicalizing
	// n1:elem2 drops the unused n0 and n3 declarations; n3:stuff declares its own.
	exclusiveInput := `<n0:local xmlns:n0="foo:bar" xmlns:n3="ftp://example.org"><n1:elem2 xmlns:n1="http://example.net" xml:lang="en"><n3:stuff xmlns:n3="ftp://example.org"/></n1:elem2></n0:local>`
	doc, err := ParseDocument([]byte(exclusiveInput))
	if err != nil {
		t.Fatalf("parse exclusive input: %v", err)
	}
	// Locate n1:elem2 through namespace-aware traversal.
	var found *Node
	var walk func(*Node)
	walk = func(node *Node) {
		if node.Local == "elem2" {
			found = node
		}
		for _, child := range node.Children {
			walk(child)
		}
	}
	walk(doc.Root)
	if found == nil {
		t.Fatal("elem2 not found")
	}
	wantExclusive := `<n1:elem2 xmlns:n1="http://example.net" xml:lang="en"><n3:stuff xmlns:n3="ftp://example.org"></n3:stuff></n1:elem2>`
	if got := string(Canonicalize(found, ExcC14N)); got != wantExclusive {
		t.Fatalf("exclusive C14N mismatch:\n got: %s\nwant: %s", got, wantExclusive)
	}
	wantInclusive := `<n1:elem2 xmlns:n0="foo:bar" xmlns:n1="http://example.net" xmlns:n3="ftp://example.org" xml:lang="en"><n3:stuff></n3:stuff></n1:elem2>`
	if got := string(Canonicalize(found, InclC14N)); got != wantInclusive {
		t.Fatalf("inclusive C14N mismatch:\n got: %s\nwant: %s", got, wantInclusive)
	}

	// Default namespace reset: inclusive C14N emits xmlns="" whenever the
	// in-scope default namespace differs from the one already rendered.
	resetInput := `<doc xmlns="http://example.org"><e6 xmlns=""><e7 xmlns="http://www.ietf.org"><e8 xmlns=""><e9 xmlns:a="http://www.w3.org" a:attr="v"/></e8></e7></e6></doc>`
	resetDoc, err := ParseDocument([]byte(resetInput))
	if err != nil {
		t.Fatalf("parse reset input: %v", err)
	}
	wantReset := `<doc xmlns="http://example.org"><e6 xmlns=""><e7 xmlns="http://www.ietf.org"><e8 xmlns=""><e9 xmlns:a="http://www.w3.org" a:attr="v"></e9></e8></e7></e6></doc>`
	if got := string(Canonicalize(resetDoc.Root, InclC14N)); got != wantReset {
		t.Fatalf("inclusive namespace reset mismatch:\n got: %s\nwant: %s", got, wantReset)
	}
	// Exclusive C14N renders only the visible prefixes; the empty default
	// namespace reset is visible on e6/e8.
	wantResetExclusive := `<doc xmlns="http://example.org"><e6 xmlns=""><e7 xmlns="http://www.ietf.org"><e8 xmlns=""><e9 xmlns:a="http://www.w3.org" a:attr="v"></e9></e8></e7></e6></doc>`
	if got := string(Canonicalize(resetDoc.Root, ExcC14N)); got != wantResetExclusive {
		t.Fatalf("exclusive namespace reset mismatch:\n got: %s\nwant: %s", got, wantResetExclusive)
	}

	// Attribute ordering: unprefixed attributes first (by local name), then
	// namespaced attributes ordered by namespace URI.
	attrInput := `<e5 xmlns:b="http://www.ietf.org" xmlns:a="http://www.w3.org" xmlns="http://example.org" b:attr="sorted" attr2="all" attr="I'm" a:attr="out"/>`
	attrDoc, err := ParseDocument([]byte(attrInput))
	if err != nil {
		t.Fatalf("parse attribute input: %v", err)
	}
	// Namespaced attributes sort by namespace URI: http://www.ietf.org (b)
	// sorts before http://www.w3.org (a).
	wantAttrs := `<e5 xmlns="http://example.org" xmlns:a="http://www.w3.org" xmlns:b="http://www.ietf.org" attr="I'm" attr2="all" b:attr="sorted" a:attr="out"></e5>`
	if got := string(Canonicalize(attrDoc.Root, ExcC14N)); got != wantAttrs {
		t.Fatalf("attribute ordering mismatch:\n got: %s\nwant: %s", got, wantAttrs)
	}

	// Comments: omitted by the default C14N modes, retained by #WithComments.
	commentInput := `<a><!-- c1 --><b>x</b><!-- c2 --></a>`
	commentDoc, err := ParseDocument([]byte(commentInput))
	if err != nil {
		t.Fatalf("parse comment input: %v", err)
	}
	if got := string(Canonicalize(commentDoc.Root, ExcC14N)); got != `<a><b>x</b></a>` {
		t.Fatalf("comments must be omitted by default C14N: %s", got)
	}
	if got := string(CanonicalizeWithComments(commentDoc.Root, ExcC14N, true)); got != commentInput {
		t.Fatalf("comments must be retained with #WithComments: %s", got)
	}
	if got := string(CanonicalizeWithComments(commentDoc.Root, InclC14N, true)); got != commentInput {
		t.Fatalf("inclusive #WithComments mismatch: %s", got)
	}

	// QName-valued xsi:type: the prefix used in the value must be declared for
	// exclusive C14N even though it is not used as an element/attribute prefix.
	qnameInput := `<saml:Assertion xmlns:saml="urn:oasis:names:tc:SAML:2.0:assertion" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" ID="_a"><saml:AttributeValue xmlns:xs="http://www.w3.org/2001/XMLSchema" xsi:type="xs:string">v</saml:AttributeValue></saml:Assertion>`
	qnameDoc, err := ParseDocument([]byte(qnameInput))
	if err != nil {
		t.Fatalf("parse qname input: %v", err)
	}
	// At the assertion only saml is visible; at the attribute value the xsi
	// attribute prefix and the xs prefix used in the QName value are rendered.
	wantQName := `<saml:Assertion xmlns:saml="urn:oasis:names:tc:SAML:2.0:assertion" ID="_a"><saml:AttributeValue xmlns:xs="http://www.w3.org/2001/XMLSchema" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xsi:type="xs:string">v</saml:AttributeValue></saml:Assertion>`
	if got := string(Canonicalize(qnameDoc.Root, ExcC14N)); got != wantQName {
		t.Fatalf("QName xsi:type namespace propagation mismatch:\n got: %s\nwant: %s", got, wantQName)
	}

	// Text escaping and CDATA normalization.
	escapeInput := `<a attr="&quot;x&quot; &amp; &lt;y&gt;">1 &lt; 2 &amp; 3</a>`
	escapeDoc, err := ParseDocument([]byte(escapeInput))
	if err != nil {
		t.Fatalf("parse escape input: %v", err)
	}
	// C14N escapes ">" in text nodes but not in attribute values.
	wantEscape := `<a attr="&quot;x&quot; &amp; &lt;y>">1 &lt; 2 &amp; 3</a>`
	if got := string(Canonicalize(escapeDoc.Root, ExcC14N)); got != wantEscape {
		t.Fatalf("escaping mismatch:\n got: %s\nwant: %s", got, wantEscape)
	}
}

/* ------------------------- configurable test signer ------------------------ */

type round3Reference struct {
	URI       string // "#id" or "" (whole document)
	Enveloped bool
	Transform string // C14N transform URI; "" omits the transform
	Corrupt   bool   // deliberately sign a wrong digest
}

type round3SignOptions struct {
	References      []round3Reference
	SignatureAlg    string // rsa-sha256 (default), rsa-sha1, rsa-sha384, rsa-sha512
	DigestAlg       string // sha256 (default), sha1, sha384, sha512
	SignedInfoC14N  string // default Exclusive C14N without comments
	SignedInfoNotes bool   // include a comment inside SignedInfo
	KeyInfoXML      string
	InsertAt        int
	RootLevel       bool // insert the signature into the Response root (InsertAt 0)
}

func round3SignatureAlgURI(name string) string {
	switch name {
	case "", "rsa-sha256":
		return algRSASHA256
	case "rsa-sha1":
		return algRSASHA1
	case "rsa-sha384":
		return algRSASHA384
	case "rsa-sha512":
		return algRSASHA512
	default:
		return name
	}
}

func round3DigestAlgURI(name string) string {
	switch name {
	case "", "sha256":
		return algSHA256
	case "sha1":
		return algSHA1
	case "sha384":
		return algSHA384
	case "sha512":
		return algSHA512
	default:
		return name
	}
}

func round3Hash(name string) (crypto.Hash, hash.Hash) {
	switch name {
	case "sha1":
		return crypto.SHA1, sha1.New()
	case "sha384":
		return crypto.SHA384, sha512.New384()
	case "sha512":
		return crypto.SHA512, sha512.New()
	default:
		return crypto.SHA256, sha256.New()
	}
}

func round3HashBytes(name string, data []byte) []byte {
	_, hasher := round3Hash(name)
	hasher.Write(data)
	return hasher.Sum(nil)
}

func round3TransformMode(uri string) (CanonMode, bool) {
	switch uri {
	case c14nExc:
		return ExcC14N, false
	case c14nExcComments:
		return ExcC14N, true
	case c14nIncl:
		return InclC14N, false
	case c14nInclComments:
		return InclC14N, true
	default:
		return ExcC14N, false
	}
}

// openTagEnd returns the byte offset just after the opening tag of the first
// element whose start tag begins with marker.
func openTagEnd(t *testing.T, document, marker string) int {
	t.Helper()
	index := strings.Index(document, marker)
	if index < 0 {
		t.Fatalf("marker %q not found in document", marker)
	}
	end := strings.IndexByte(document[index:], '>')
	if end < 0 {
		t.Fatalf("unterminated opening tag for %q", marker)
	}
	return index + end + 1
}

// signRound3Document computes a detached-enveloped XML signature with fully
// configurable algorithms, transforms, KeyInfo and multiple references. The
// document must not yet contain the signature.
func signRound3Document(t *testing.T, idp *testIdP, document string, options round3SignOptions) string {
	t.Helper()
	if options.InsertAt == 0 {
		options.InsertAt = openTagEnd(t, document, "<")
	}
	if len(options.References) == 0 {
		t.Fatalf("signRound3Document requires at least one reference")
	}
	doc, err := ParseDocument([]byte(document))
	if err != nil {
		t.Fatalf("parse document for signing: %v", err)
	}
	digestAlgName := options.DigestAlg
	if digestAlgName == "" {
		digestAlgName = "sha256"
	}
	signatureAlgName := options.SignatureAlg
	if signatureAlgName == "" {
		signatureAlgName = "rsa-sha256"
	}
	signatureC14N := options.SignedInfoC14N
	if signatureC14N == "" {
		signatureC14N = c14nExc
	}
	signedInfoMode, signedInfoComments := round3TransformMode(signatureC14N)
	if !signedInfoComments {
		// A comment inside SignedInfo is only retained when the declared
		// canonicalization algorithm includes comments.
		signedInfoComments = false
	}

	var referencesXML strings.Builder
	for _, reference := range options.References {
		var target *Node
		if reference.URI == "" {
			target = doc.Root
		} else {
			target = FindByID(doc.Root, strings.TrimPrefix(reference.URI, "#"))
		}
		if target == nil {
			t.Fatalf("signing reference target %q not found", reference.URI)
		}
		var digest []byte
		if reference.Corrupt {
			digest = round3HashBytes(digestAlgName, []byte("deliberately wrong digest input"))
		} else {
			mode, withComments := round3TransformMode(reference.Transform)
			if reference.Transform == "" {
				mode, withComments = InclC14N, false
			}
			digest = round3HashBytes(digestAlgName, CanonicalizeWithComments(target, mode, withComments))
		}
		referencesXML.WriteString(`<ds:Reference URI="` + reference.URI + `">`)
		if reference.Enveloped || reference.Transform != "" {
			referencesXML.WriteString(`<ds:Transforms>`)
			if reference.Enveloped {
				referencesXML.WriteString(`<ds:Transform Algorithm="` + transformEnvelope + `"/>`)
			}
			if reference.Transform != "" {
				referencesXML.WriteString(`<ds:Transform Algorithm="` + reference.Transform + `"/>`)
			}
			referencesXML.WriteString(`</ds:Transforms>`)
		}
		referencesXML.WriteString(`<ds:DigestMethod Algorithm="` + round3DigestAlgURI(digestAlgName) + `"/>`)
		referencesXML.WriteString(`<ds:DigestValue>` + base64.StdEncoding.EncodeToString(digest) + `</ds:DigestValue>`)
		referencesXML.WriteString(`</ds:Reference>`)
	}

	signedInfoComment := ""
	if options.SignedInfoNotes {
		signedInfoComment = `<!-- signed info comment -->`
	}
	signedInfoXML := `<ds:SignedInfo xmlns:ds="` + NSDSig + `">` + signedInfoComment +
		`<ds:CanonicalizationMethod Algorithm="` + signatureC14N + `"/>` +
		`<ds:SignatureMethod Algorithm="` + round3SignatureAlgURI(signatureAlgName) + `"/>` +
		referencesXML.String() +
		`</ds:SignedInfo>`
	signedInfoDoc, err := ParseDocument([]byte(signedInfoXML))
	if err != nil {
		t.Fatalf("parse SignedInfo: %v", err)
	}
	canonicalSignedInfo := CanonicalizeWithComments(signedInfoDoc.Root, signedInfoMode, signedInfoComments)
	signHash, _ := round3Hash(signatureAlgNameToHash(signatureAlgName))
	signedInfoDigest := round3HashBytes(signatureAlgNameToHash(signatureAlgName), canonicalSignedInfo)
	signatureValue, err := rsa.SignPKCS1v15(rand.Reader, idp.key, signHash, signedInfoDigest)
	if err != nil {
		t.Fatalf("sign SignedInfo: %v", err)
	}
	signatureXML := `<ds:Signature xmlns:ds="` + NSDSig + `">` + signedInfoXML +
		`<ds:SignatureValue>` + base64.StdEncoding.EncodeToString(signatureValue) + `</ds:SignatureValue>` +
		options.KeyInfoXML +
		`</ds:Signature>`
	return document[:options.InsertAt] + signatureXML + document[options.InsertAt:]
}

func signatureAlgNameToHash(name string) string {
	switch name {
	case "rsa-sha1":
		return "sha1"
	case "rsa-sha384":
		return "sha384"
	case "rsa-sha512":
		return "sha512"
	default:
		return "sha256"
	}
}

/* --------------------------- response fixtures ----------------------------- */

func round3ResponseXML(now time.Time, inResponseTo, assertionXML string) string {
	issue := now.UTC().Format(time.RFC3339)
	return `<samlp:Response xmlns:samlp="` + NSProtocol + `" xmlns:saml="` + NSAssertion + `" ID="_r3resp" Version="2.0" IssueInstant="` + issue + `" Destination="` + testACS + `" InResponseTo="` + inResponseTo + `">` +
		`<saml:Issuer>` + testIdPEntity + `</saml:Issuer>` +
		`<samlp:Status><samlp:StatusCode Value="` + StatusSuccess + `"/></samlp:Status>` +
		assertionXML +
		`</samlp:Response>`
}

func round3AssertionXML(now time.Time, inResponseTo string, withComments, withQName bool) string {
	notBefore := now.Add(-time.Minute).UTC().Format(time.RFC3339)
	notOnOrAfter := now.Add(5 * time.Minute).UTC().Format(time.RFC3339)
	issue := now.UTC().Format(time.RFC3339)
	comment := ""
	if withComments {
		comment = `<!-- assertion comment -->`
	}
	attributeValue := `<saml:AttributeValue>alice</saml:AttributeValue>`
	if withQName {
		attributeValue = `<saml:AttributeValue xmlns:xs="http://www.w3.org/2001/XMLSchema" xsi:type="xs:string">alice</saml:AttributeValue>`
	}
	return `<saml:Assertion xmlns:saml="` + NSAssertion + `" xmlns:xsi="` + NSXSI + `" ID="_r3assert" Version="2.0" IssueInstant="` + issue + `" xsi:type="saml:AssertionType">` +
		comment +
		`<saml:Issuer>` + testIdPEntity + `</saml:Issuer>` +
		`<saml:Subject ID="_r3subject"><saml:NameID Format="` + NameIDFormatEmail + `">alice@example.com</saml:NameID>` +
		`<saml:SubjectConfirmation Method="urn:oasis:names:tc:SAML:2.0:cm:bearer">` +
		`<saml:SubjectConfirmationData InResponseTo="` + inResponseTo + `" Recipient="` + testACS + `" NotOnOrAfter="` + notOnOrAfter + `"/>` +
		`</saml:SubjectConfirmation></saml:Subject>` +
		`<saml:Conditions NotBefore="` + notBefore + `" NotOnOrAfter="` + notOnOrAfter + `">` +
		`<saml:AudienceRestriction><saml:Audience>` + testSPEntity + `</saml:Audience></saml:AudienceRestriction></saml:Conditions>` +
		`<saml:AuthnStatement AuthnInstant="` + issue + `" SessionIndex="_session-r3"/>` +
		`<saml:AttributeStatement>` +
		`<saml:Attribute Name="mail"><saml:AttributeValue>alice@example.com</saml:AttributeValue></saml:Attribute>` +
		`<saml:Attribute Name="uid">` + attributeValue + `</saml:Attribute>` +
		`</saml:AttributeStatement>` +
		`</saml:Assertion>`
}

// verifyRound3Response signs the assertion of a round-3 response and validates
// it end to end, returning the parsed response and signature infos.
func verifyRound3Response(t *testing.T, idp *testIdP, now time.Time, inResponseTo string, withComments, withQName bool, options round3SignOptions, wantError string) (*Response, []SignatureInfo, error) {
	t.Helper()
	assertion := round3AssertionXML(now, inResponseTo, withComments, withQName)
	document := round3ResponseXML(now, inResponseTo, assertion)
	if options.InsertAt == 0 {
		if options.RootLevel {
			options.InsertAt = openTagEnd(t, document, "<samlp:Response")
		} else {
			options.InsertAt = openTagEnd(t, document, "<saml:Assertion")
		}
	}
	signed := signRound3Document(t, idp, document, options)
	response, infos, err := ValidateResponseXML([]byte(signed), idp.cert, validateOptions(now, inResponseTo))
	if wantError != "" {
		if err == nil {
			t.Fatalf("expected validation error containing %q, got success", wantError)
		}
		if !strings.Contains(err.Error(), wantError) {
			t.Fatalf("expected error containing %q, got: %v", wantError, err)
		}
		return response, infos, err
	}
	if err != nil {
		t.Fatalf("expected valid response, got error: %v", err)
	}
	return response, infos, nil
}

func round3AssertionSignOptions() round3SignOptions {
	return round3SignOptions{References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExc}}}
}

// expectRound3Error signs a round-3 response and asserts that validation fails
// with an error containing wantError. The returned error from
// verifyRound3Response is the expected failure and is intentionally ignored.
func expectRound3Error(t *testing.T, idp *testIdP, now time.Time, inResponseTo string, withComments, withQName bool, options round3SignOptions, wantError string) {
	t.Helper()
	_, _, _ = verifyRound3Response(t, idp, now, inResponseTo, withComments, withQName, options, wantError)
}

/* --------------------------------- tests ---------------------------------- */

func TestSAMLStandardCompatibilityFeatures(t *testing.T) {
	now := time.Now().UTC().Truncate(time.Second)
	idp := newTestIdP(t)
	const inResponseTo = "_req-round3"

	// Baseline: exclusive C14N, SHA-256, RSA-SHA256, xsi:type QName in the
	// assertion (the prefix must be propagated by the canonicalizer).
	response, infos, err := verifyRound3Response(t, idp, now, inResponseTo, false, true, round3AssertionSignOptions(), "")
	if err != nil {
		t.Fatalf("baseline: %v", err)
	}
	if response.Assertion.NameID != "alice@example.com" || len(infos) != 1 || infos[0].ReferenceCount != 1 {
		t.Fatalf("unexpected baseline result: assertion=%+v infos=%+v", response.Assertion, infos)
	}

	// Comments: signed with #WithComments transforms and a comment inside
	// SignedInfo.
	commentOptions := round3SignOptions{
		References:      []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExcComments}},
		SignedInfoC14N:  c14nExcComments,
		SignedInfoNotes: true,
	}
	if _, _, err := verifyRound3Response(t, idp, now, inResponseTo, true, false, commentOptions, ""); err != nil {
		t.Fatalf("comments (#WithComments) must verify: %v", err)
	}
	// A comment-less transform ignores comments on both sides of the signature:
	// comments are not part of the signed bytes when the transform omits them.
	commentNoTransform := round3SignOptions{
		References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExc}},
	}
	if _, _, err := verifyRound3Response(t, idp, now, inResponseTo, true, false, commentNoTransform, ""); err != nil {
		t.Fatalf("unexpected: %v", err)
	}

	// Inclusive C14N transform.
	inclusiveOptions := round3SignOptions{
		References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nIncl}},
	}
	if _, _, err := verifyRound3Response(t, idp, now, inResponseTo, false, true, inclusiveOptions, ""); err != nil {
		t.Fatalf("inclusive C14N transform must verify: %v", err)
	}

	// Multi-Reference: assertion + subject, both verified; only the assertion
	// reference covers the signed element.
	multiOptions := round3SignOptions{
		References: []round3Reference{
			{URI: "#_r3assert", Enveloped: true, Transform: c14nExc},
			{URI: "#_r3subject", Enveloped: false, Transform: c14nExc},
		},
	}
	_, infos, err = verifyRound3Response(t, idp, now, inResponseTo, false, false, multiOptions, "")
	if err != nil {
		t.Fatalf("multi-reference signature must verify: %v", err)
	}
	if len(infos) != 1 || infos[0].ReferenceCount != 2 || len(infos[0].References) != 2 {
		t.Fatalf("expected two verified references: %+v", infos)
	}
	if !infos[0].References[0].CoversSignedElement || infos[0].References[1].CoversSignedElement {
		t.Fatalf("unexpected reference coverage flags: %+v", infos[0].References)
	}
	if infos[0].ReferenceURI != "#_r3assert" {
		t.Fatalf("owner reference URI should be #_r3assert, got %q", infos[0].ReferenceURI)
	}

	// Multi-Reference with one corrupted digest is rejected.
	corruptOptions := round3SignOptions{
		References: []round3Reference{
			{URI: "#_r3assert", Enveloped: true, Transform: c14nExc},
			{URI: "#_r3subject", Enveloped: false, Transform: c14nExc, Corrupt: true},
		},
	}
	expectRound3Error(t, idp, now, inResponseTo, false, false, corruptOptions, "digest does not match")

	// A signature that references only a descendant of the signed element does
	// not cover the signed element itself and is rejected.
	descendantOnly := round3SignOptions{
		References: []round3Reference{{URI: "#_r3subject", Enveloped: false, Transform: c14nExc}},
	}
	expectRound3Error(t, idp, now, inResponseTo, false, false, descendantOnly, "does not cover the signed assertion")

	// A reference pointing outside the signed element (the parent Response) is
	// rejected for an assertion signature.
	outsideOptions := round3SignOptions{
		References: []round3Reference{{URI: "#_r3resp", Enveloped: false, Transform: c14nExc}},
	}
	expectRound3Error(t, idp, now, inResponseTo, false, false, outsideOptions, "does not cover the signed assertion")

	// A response-level signature must reference the Response itself; signing
	// only the assertion leaves the Response uncovered and is rejected.
	responseSignedOptions := round3SignOptions{
		References: []round3Reference{{URI: "#_r3resp", Enveloped: true, Transform: c14nExc}},
		RootLevel:  true,
	}
	response, infos, err = verifyRound3Response(t, idp, now, inResponseTo, false, false, responseSignedOptions, "")
	if err != nil {
		t.Fatalf("response-level signature must verify: %v", err)
	}
	if response.HasSignature != true || len(infos) != 1 || infos[0].SignedElement != "response" {
		t.Fatalf("unexpected response signature result: %+v %+v", response, infos)
	}
	responseCoveringAssertion := round3SignOptions{
		References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExc}},
		RootLevel:  true,
	}
	expectRound3Error(t, idp, now, inResponseTo, false, false, responseCoveringAssertion, "does not cover the signed response")

	// A same-document reference without a URI (URI="") covers the whole
	// document, which is valid for a response-level signature.
	wholeDocumentOptions := round3SignOptions{
		References: []round3Reference{{URI: "", Enveloped: true, Transform: c14nExc}},
		RootLevel:  true,
	}
	if _, infos, err := verifyRound3Response(t, idp, now, inResponseTo, false, false, wholeDocumentOptions, ""); err != nil {
		t.Fatalf("whole-document reference must verify: %v", err)
	} else if infos[0].ReferenceURI != "" || infos[0].SignedElement != "response" {
		t.Fatalf("unexpected whole-document reference info: %+v", infos[0])
	}

	// An empty-URI reference for an assertion signature does not cover the
	// assertion (it targets the document root) and is rejected.
	assertionWholeDocument := round3SignOptions{
		References: []round3Reference{{URI: "", Enveloped: true, Transform: c14nExc}},
	}
	expectRound3Error(t, idp, now, inResponseTo, false, false, assertionWholeDocument, "does not cover the signed assertion")
}

func TestSAMLKeyInfoForms(t *testing.T) {
	now := time.Now().UTC().Truncate(time.Second)
	idp := newTestIdP(t)
	const inResponseTo = "_req-keyinfo"
	otherIdP := newTestIdP(t)

	matchingCert := `<ds:KeyInfo><ds:X509Data><ds:X509Certificate>` + base64.StdEncoding.EncodeToString(idp.cert.Raw) + `</ds:X509Certificate></ds:X509Data></ds:KeyInfo>`
	otherCert := `<ds:KeyInfo><ds:X509Data><ds:X509Certificate>` + base64.StdEncoding.EncodeToString(otherIdP.cert.Raw) + `</ds:X509Certificate></ds:X509Data></ds:KeyInfo>`
	rolloverCerts := `<ds:KeyInfo><ds:X509Data>` +
		`<ds:X509Certificate>` + base64.StdEncoding.EncodeToString(otherIdP.cert.Raw) + `</ds:X509Certificate>` +
		`<ds:X509Certificate>` + base64.StdEncoding.EncodeToString(idp.cert.Raw) + `</ds:X509Certificate>` +
		`</ds:X509Data></ds:KeyInfo>`
	rsaKeyValue := func(key *rsa.PublicKey) string {
		return `<ds:KeyInfo><ds:KeyValue><ds:RSAKeyValue><ds:Modulus>` +
			base64.StdEncoding.EncodeToString(key.N.Bytes()) +
			`</ds:Modulus><ds:Exponent>` +
			base64.StdEncoding.EncodeToString(big.NewInt(int64(key.E)).Bytes()) +
			`</ds:Exponent></ds:RSAKeyValue></ds:KeyValue></ds:KeyInfo>`
	}
	matchingKeyValue := rsaKeyValue(&idp.key.PublicKey)
	otherKeyValue := rsaKeyValue(&otherIdP.key.PublicKey)
	keyNameOnly := `<ds:KeyInfo><ds:KeyName>idp-signing-key-1</ds:KeyName></ds:KeyInfo>`
	ecKeyValue := `<ds:KeyInfo><ds:KeyValue><ds:ECKeyValue/></ds:KeyValue></ds:KeyInfo>`
	pgpData := `<ds:KeyInfo><ds:PGPData/></ds:KeyInfo>`

	cases := []struct {
		label   string
		keyInfo string
		wantErr string
	}{
		{"no KeyInfo", "", ""},
		{"matching X509Certificate", matchingCert, ""},
		{"matching certificate during rollover", rolloverCerts, ""},
		{"X509Certificate for a different key", otherCert, "KeyInfo does not match"},
		{"matching RSAKeyValue", matchingKeyValue, ""},
		{"RSAKeyValue for a different key", otherKeyValue, "KeyInfo does not match"},
		{"KeyName only", keyNameOnly, ""},
		{"ECKeyValue unsupported", ecKeyValue, "ECKeyValue is not supported"},
		{"PGPData unsupported", pgpData, "PGPData"},
	}
	for _, testCase := range cases {
		t.Run(testCase.label, func(t *testing.T) {
			options := round3AssertionSignOptions()
			options.KeyInfoXML = testCase.keyInfo
			if testCase.wantErr != "" {
				expectRound3Error(t, idp, now, inResponseTo, false, false, options, testCase.wantErr)
				return
			}
			if _, _, err := verifyRound3Response(t, idp, now, inResponseTo, false, false, options, ""); err != nil {
				t.Fatalf("unexpected: %v", err)
			}
		})
	}
}

func TestSAMLExplicitRejections(t *testing.T) {
	now := time.Now().UTC().Truncate(time.Second)
	idp := newTestIdP(t)
	const inResponseTo = "_req-reject"

	// SHA-1 signature algorithm (a real SHA-1 signature, not just a label).
	sha1Options := round3AssertionSignOptions()
	sha1Options.SignatureAlg = "rsa-sha1"
	_, _, sha1Err := verifyRound3Response(t, idp, now, inResponseTo, false, false, sha1Options, "SHA-1")
	if sha1Err == nil || !strings.Contains(sha1Err.Error(), "rejected") {
		t.Fatalf("SHA-1 signature must be rejected with an explicit message, got %v", sha1Err)
	}
	// SHA-1 digest.
	sha1DigestOptions := round3AssertionSignOptions()
	sha1DigestOptions.DigestAlg = "sha1"
	expectRound3Error(t, idp, now, inResponseTo, false, false, sha1DigestOptions, "SHA-1 digest")
	// SHA-384 / SHA-512 are stronger than supported and rejected explicitly.
	sha384Options := round3AssertionSignOptions()
	sha384Options.SignatureAlg = "rsa-sha384"
	expectRound3Error(t, idp, now, inResponseTo, false, false, sha384Options, "only RSA-SHA256")
	sha512DigestOptions := round3AssertionSignOptions()
	sha512DigestOptions.DigestAlg = "sha512"
	expectRound3Error(t, idp, now, inResponseTo, false, false, sha512DigestOptions, "only SHA-256")
	// Unknown / XPath transforms.
	for _, transform := range []string{
		"http://www.w3.org/TR/1999/REC-xpath-19991116",
		"http://www.w3.org/2000/09/xmldsig#base64",
	} {
		xpathOptions := round3AssertionSignOptions()
		xpathOptions.References = []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: transform}}
		expectRound3Error(t, idp, now, inResponseTo, false, false, xpathOptions, "unsupported transform")
	}
	// Unsupported canonicalization algorithm.
	c14n11Options := round3AssertionSignOptions()
	c14n11Options.SignedInfoC14N = "http://www.w3.org/2006/12/xml-c14n11"
	expectRound3Error(t, idp, now, inResponseTo, false, false, c14n11Options, "unsupported canonicalization")
	// A signature that is not enveloped but still carries the signature inside
	// the referenced element fails the digest check.
	notEnveloped := round3SignOptions{References: []round3Reference{{URI: "#_r3assert", Transform: c14nExc}}}
	expectRound3Error(t, idp, now, inResponseTo, false, false, notEnveloped, "digest does not match")
}

func TestSAMLEncryptedAssertionRejected(t *testing.T) {
	now := time.Now().UTC().Truncate(time.Second)
	idp := newTestIdP(t)
	const inResponseTo = "_req-encrypted"
	encrypted := `<saml:EncryptedAssertion><xenc:EncryptedData xmlns:xenc="http://www.w3.org/2001/04/xmlenc#"><xenc:CipherData><xenc:CipherValue>AAAA</xenc:CipherValue></xenc:CipherData></xenc:EncryptedData></saml:EncryptedAssertion>`

	// Encrypted-only response.
	responseXML := round3ResponseXML(now, inResponseTo, encrypted)
	signed := signRound3Document(t, idp, responseXML, round3SignOptions{
		References: []round3Reference{{URI: "#_r3resp", Enveloped: true, Transform: c14nExc}},
		InsertAt:   openTagEnd(t, responseXML, "<samlp:Response"),
	})
	if _, _, err := ValidateResponseXML([]byte(signed), idp.cert, validateOptions(now, inResponseTo)); err == nil || !strings.Contains(err.Error(), "encrypted assertions are not supported") {
		t.Fatalf("encrypted assertion must be rejected explicitly, got %v", err)
	}
	// Encrypted assertion alongside a plain assertion is ambiguous and rejected.
	plain := round3AssertionXML(now, inResponseTo, false, false)
	mixedXML := round3ResponseXML(now, inResponseTo, plain+encrypted)
	mixed := signRound3Document(t, idp, mixedXML, round3SignOptions{
		References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExc}},
		InsertAt:   openTagEnd(t, mixedXML, "<saml:Assertion"),
	})
	if _, _, err := ValidateResponseXML([]byte(mixed), idp.cert, validateOptions(now, inResponseTo)); err == nil || !strings.Contains(err.Error(), "encrypted assertions are not supported") {
		t.Fatalf("plain + encrypted assertion must be rejected explicitly, got %v", err)
	}
	if _, err := ParseResponse([]byte(responseXML)); err == nil || !strings.Contains(err.Error(), "encrypted assertions are not supported") {
		t.Fatalf("ParseResponse must reject encrypted assertions, got %v", err)
	}
	// EncryptedData nested inside an otherwise plain assertion is rejected too.
	nested := round3AssertionXML(now, inResponseTo, false, false)
	nested = strings.Replace(nested, `<saml:AttributeStatement>`,
		`<saml:AttributeStatement><saml:Attribute Name="secret"><xenc:EncryptedData xmlns:xenc="http://www.w3.org/2001/04/xmlenc#"><xenc:CipherData><xenc:CipherValue>AAAA</xenc:CipherValue></xenc:CipherData></xenc:EncryptedData></saml:Attribute>`, 1)
	nestedXML := round3ResponseXML(now, inResponseTo, nested)
	nestedSigned := signRound3Document(t, idp, nestedXML, round3SignOptions{
		References: []round3Reference{{URI: "#_r3assert", Enveloped: true, Transform: c14nExc}},
		InsertAt:   openTagEnd(t, nestedXML, "<saml:Assertion"),
	})
	if _, _, err := ValidateResponseXML([]byte(nestedSigned), idp.cert, validateOptions(now, inResponseTo)); err == nil || !strings.Contains(err.Error(), "encrypted assertions are not supported") {
		t.Fatalf("nested EncryptedData must be rejected explicitly, got %v", err)
	}
}

// TestSAMLRealisticIdPResponse combines the features seen in real IdP responses:
// comments, xsi:type QName attributes, multiple references, KeyInfo X509Data,
// a comment inside SignedInfo and #WithComments transforms.
func TestSAMLRealisticIdPResponse(t *testing.T) {
	now := time.Now().UTC().Truncate(time.Second)
	idp := newTestIdP(t)
	const inResponseTo = "_req-realistic"
	options := round3SignOptions{
		References: []round3Reference{
			{URI: "#_r3assert", Enveloped: true, Transform: c14nExcComments},
			{URI: "#_r3subject", Enveloped: false, Transform: c14nExcComments},
		},
		SignedInfoC14N:  c14nExcComments,
		SignedInfoNotes: true,
		KeyInfoXML: `<ds:KeyInfo><ds:X509Data><ds:X509Certificate>` +
			base64.StdEncoding.EncodeToString(idp.cert.Raw) +
			`</ds:X509Certificate></ds:X509Data></ds:KeyInfo>`,
	}
	response, infos, err := verifyRound3Response(t, idp, now, inResponseTo, true, true, options, "")
	if err != nil {
		t.Fatalf("realistic IdP response must verify: %v", err)
	}
	if response.Assertion.NameID != "alice@example.com" || len(response.Assertion.Audience) != 1 {
		t.Fatalf("unexpected parsed assertion: %+v", response.Assertion)
	}
	if len(infos) != 1 || infos[0].ReferenceCount != 2 || infos[0].SignatureMethod != algRSASHA256 || infos[0].DigestMethod != algSHA256 {
		t.Fatalf("unexpected signature info: %+v", infos)
	}
}
