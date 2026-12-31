// Package saml implements the SAML 2.0 Web Browser SSO profile subset used by
// the control plane: SP-initiated AuthnRequest (HTTP-Redirect binding), IdP
// metadata parsing and POST response validation with RSA-SHA256 XML signature
// verification. It only uses the Go standard library.
//
// The XML canonicalizer implements Exclusive and Inclusive XML
// Canonicalization 1.0, with and without comments, for the subset of documents
// produced by common IdPs (no DTDs, no entity references). QName-valued
// xsi:type attributes propagate their prefix for exclusive canonicalization;
// other schema-specific QName attributes are not interpreted. See
// VerifyResponseSignatures for the explicit support matrix and limitations.
package saml

import (
	"bytes"
	"encoding/xml"
	"errors"
	"fmt"
	"io"
	"sort"
	"strings"
)

// Namespace URIs used by SAML 2.0 and XMLDSig.
const (
	NSProtocol = "urn:oasis:names:tc:SAML:2.0:protocol"
	NSAssertion = "urn:oasis:names:tc:SAML:2.0:assertion"
	NSMetadata = "urn:oasis:names:tc:SAML:2.0:metadata"
	NSDSig     = "http://www.w3.org/2000/09/xmldsig#"
	NSXML      = "http://www.w3.org/XML/1998/namespace"
	NSXSI      = "http://www.w3.org/2001/XMLSchema-instance"
	NSXMLEnc   = "http://www.w3.org/2001/04/xmlenc#"
)

// NodeKind distinguishes element, text and comment nodes.
type NodeKind int

const (
	// ElementNode is an XML element.
	ElementNode NodeKind = iota
	// TextNode is character data inside an element.
	TextNode
	// CommentNode is an XML comment (<!-- ... -->). Comments are retained so
	// canonicalization with comments can reproduce the signed bytes; the
	// comment-less canonicalization modes omit them.
	CommentNode
)

// Attr is a namespace-resolved attribute (xmlns declarations are excluded).
type Attr struct {
	Prefix string
	Local  string
	URI    string
	Value  string
}

// Node is a namespace-aware DOM node built from xml.Decoder.RawToken, which
// preserves the original namespace prefixes needed for canonicalization.
type Node struct {
	Kind     NodeKind
	Prefix   string
	Local    string
	URI      string
	Attrs    []Attr
	Children []*Node
	Text     string
	// NS is the in-scope namespace map (prefix -> URI, "" is the default
	// namespace) at this element.
	NS     map[string]string
	Parent *Node
}

// Document is a parsed XML document.
type Document struct {
	Root *Node
	Raw  []byte
}

// ParseDocument parses XML into a prefix-preserving DOM. Comments inside the
// document are retained as CommentNode children (comments in the prolog and
// epilog are ignored); processing instructions and directives are ignored;
// character data is preserved verbatim (after XML entity decoding) so
// canonicalization stays faithful.
func ParseDocument(data []byte) (*Document, error) {
	decoder := xml.NewDecoder(bytes.NewReader(data))
	decoder.Strict = true
	decoder.CharsetReader = func(charset string, input io.Reader) (io.Reader, error) {
		if strings.EqualFold(strings.TrimSpace(charset), "utf-8") || strings.EqualFold(strings.TrimSpace(charset), "utf8") {
			return input, nil
		}
		return nil, fmt.Errorf("unsupported xml charset %q", charset)
	}
	var root *Node
	stack := make([]*Node, 0, 16)
	// A document may contain a single root element; text outside the root
	// (whitespace in the prolog/epilog) is ignored.
	for {
		token, err := decoder.RawToken()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return nil, fmt.Errorf("parse xml: %w", err)
		}
		switch typed := token.(type) {
		case xml.StartElement:
			inScope := map[string]string{"xml": NSXML}
			if len(stack) > 0 {
				parent := stack[len(stack)-1]
				for prefix, uri := range parent.NS {
					inScope[prefix] = uri
				}
			}
			for _, attribute := range typed.Attr {
				switch {
				case attribute.Name.Space == "" && attribute.Name.Local == "xmlns":
					inScope[""] = attribute.Value
				case attribute.Name.Space == "xmlns":
					inScope[attribute.Name.Local] = attribute.Value
				}
			}
			node := &Node{
				Kind:   ElementNode,
				Prefix: typed.Name.Space,
				Local:  typed.Name.Local,
				URI:    inScope[typed.Name.Space],
				NS:     inScope,
			}
			for _, attribute := range typed.Attr {
				if attribute.Name.Space == "xmlns" ||
					(attribute.Name.Space == "" && attribute.Name.Local == "xmlns") {
					continue
				}
				attributeURI := ""
				if attribute.Name.Space != "" {
					attributeURI = inScope[attribute.Name.Space]
				}
				node.Attrs = append(node.Attrs, Attr{
					Prefix: attribute.Name.Space,
					Local:  attribute.Name.Local,
					URI:    attributeURI,
					Value:  attribute.Value,
				})
			}
			if len(stack) > 0 {
				parent := stack[len(stack)-1]
				node.Parent = parent
				parent.Children = append(parent.Children, node)
			} else {
				if root != nil {
					return nil, errors.New("xml document has multiple root elements")
				}
				root = node
			}
			stack = append(stack, node)
		case xml.EndElement:
			if len(stack) == 0 {
				return nil, errors.New("xml document has an unmatched closing tag")
			}
			stack = stack[:len(stack)-1]
		case xml.CharData:
			if len(stack) == 0 {
				continue
			}
			parent := stack[len(stack)-1]
			parent.Children = append(parent.Children, &Node{
				Kind:   TextNode,
				Text:   string(typed),
				Parent: parent,
			})
		case xml.Comment:
			if len(stack) == 0 {
				continue
			}
			parent := stack[len(stack)-1]
			parent.Children = append(parent.Children, &Node{
				Kind:   CommentNode,
				Text:   string(typed),
				Parent: parent,
			})
		case xml.ProcInst, xml.Directive:
			// Processing instructions and DTD directives are not part of SAML
			// documents and are ignored.
		}
	}
	if root == nil {
		return nil, errors.New("xml document has no root element")
	}
	if len(stack) != 0 {
		return nil, errors.New("xml document has unclosed elements")
	}
	return &Document{Root: root, Raw: data}, nil
}

// CanonMode selects the canonicalization algorithm.
type CanonMode int

const (
	// ExcC14N is Exclusive XML Canonicalization 1.0 (without comments).
	ExcC14N CanonMode = iota
	// InclC14N is Canonical XML 1.0 (without comments).
	InclC14N
)

// Canonicalize serializes a subtree following the selected canonicalization
// algorithm without comments (the XMLDSig default). The output is
// deterministic for equivalent DOM trees and is used for both digest and
// signature verification.
func Canonicalize(node *Node, mode CanonMode) []byte {
	return CanonicalizeWithComments(node, mode, false)
}

// CanonicalizeWithComments serializes a subtree following the selected
// canonicalization algorithm. When withComments is true, comment nodes are
// rendered (the ...#WithComments algorithms); otherwise they are omitted.
func CanonicalizeWithComments(node *Node, mode CanonMode, withComments bool) []byte {
	var buffer bytes.Buffer
	canonicalizeNode(&buffer, node, map[string]string{}, mode, withComments)
	return buffer.Bytes()
}

func canonicalizeNode(buffer *bytes.Buffer, node *Node, rendered map[string]string, mode CanonMode, withComments bool) {
	if node == nil {
		return
	}
	if node.Kind == TextNode {
		escapeText(buffer, node.Text)
		return
	}
	if node.Kind == CommentNode {
		if withComments {
			buffer.WriteString("<!--")
			buffer.WriteString(node.Text)
			buffer.WriteString("-->")
		}
		return
	}
	scope := make(map[string]string, len(rendered)+4)
	for prefix, uri := range rendered {
		scope[prefix] = uri
	}
	declarations := map[string]string{}
	if mode == InclC14N {
		for prefix, uri := range node.NS {
			if prefix == "xml" {
				continue
			}
			// A default namespace reset (xmlns="") must be emitted when an
			// ancestor rendered a non-empty default namespace.
			if prefix == "" && uri == "" && scope[""] == "" {
				continue
			}
			if scope[prefix] != uri {
				declarations[prefix] = uri
			}
		}
	} else {
		for prefix := range visiblePrefixes(node) {
			uri := node.NS[prefix]
			if prefix == "" && uri == "" && scope[""] == "" {
				continue
			}
			if prefix == "xml" {
				continue
			}
			if scope[prefix] != uri {
				declarations[prefix] = uri
			}
		}
	}

	buffer.WriteByte('<')
	writeQName(buffer, node.Prefix, node.Local)
	// Namespace declarations sort by prefix with the default namespace first.
	prefixes := make([]string, 0, len(declarations))
	for prefix := range declarations {
		prefixes = append(prefixes, prefix)
	}
	sort.Slice(prefixes, func(left, right int) bool {
		if prefixes[left] == "" {
			return prefixes[right] != ""
		}
		if prefixes[right] == "" {
			return false
		}
		return prefixes[left] < prefixes[right]
	})
	for _, prefix := range prefixes {
		uri := declarations[prefix]
		scope[prefix] = uri
		if prefix == "" {
			buffer.WriteString(` xmlns="`)
		} else {
			buffer.WriteString(` xmlns:`)
			buffer.WriteString(prefix)
			buffer.WriteString(`="`)
		}
		escapeAttribute(buffer, uri)
		buffer.WriteByte('"')
	}
	attributes := make([]Attr, len(node.Attrs))
	copy(attributes, node.Attrs)
	sort.SliceStable(attributes, func(left, right int) bool {
		if attributes[left].URI != attributes[right].URI {
			return attributes[left].URI < attributes[right].URI
		}
		if attributes[left].Local != attributes[right].Local {
			return attributes[left].Local < attributes[right].Local
		}
		return attributes[left].Prefix < attributes[right].Prefix
	})
	for _, attribute := range attributes {
		buffer.WriteByte(' ')
		writeQName(buffer, attribute.Prefix, attribute.Local)
		buffer.WriteString(`="`)
		escapeAttribute(buffer, attribute.Value)
		buffer.WriteByte('"')
	}
	buffer.WriteByte('>')
	for _, child := range node.Children {
		canonicalizeNode(buffer, child, scope, mode, withComments)
	}
	buffer.WriteString("</")
	writeQName(buffer, node.Prefix, node.Local)
	buffer.WriteByte('>')
}

func visiblePrefixes(node *Node) map[string]struct{} {
	used := map[string]struct{}{}
	if node.Prefix != "" {
		used[node.Prefix] = struct{}{}
	} else {
		used[""] = struct{}{}
	}
	for _, attribute := range node.Attrs {
		if attribute.Prefix != "" {
			used[attribute.Prefix] = struct{}{}
		}
	}
	// xsi:type is a QName-valued attribute: the prefix used in its value must
	// be visible for exclusive canonicalization. Other schema-defined QName
	// attributes are not interpreted (documented limitation).
	for _, attribute := range node.Attrs {
		if attribute.URI == NSXSI && attribute.Local == "type" {
			value := strings.TrimSpace(attribute.Value)
			if colon := strings.IndexByte(value, ':'); colon > 0 {
				prefix := value[:colon]
				if _, declared := node.NS[prefix]; declared && prefix != "xml" {
					used[prefix] = struct{}{}
				}
			}
		}
	}
	return used
}

func writeQName(buffer *bytes.Buffer, prefix, local string) {
	if prefix != "" {
		buffer.WriteString(prefix)
		buffer.WriteByte(':')
	}
	buffer.WriteString(local)
}

func escapeText(buffer *bytes.Buffer, value string) {
	for _, character := range value {
		switch character {
		case '&':
			buffer.WriteString("&amp;")
		case '<':
			buffer.WriteString("&lt;")
		case '>':
			buffer.WriteString("&gt;")
		case '\r':
			buffer.WriteString("&#xD;")
		default:
			buffer.WriteRune(character)
		}
	}
}

func escapeAttribute(buffer *bytes.Buffer, value string) {
	for _, character := range value {
		switch character {
		case '&':
			buffer.WriteString("&amp;")
		case '<':
			buffer.WriteString("&lt;")
		case '"':
			buffer.WriteString("&quot;")
		case '\t':
			buffer.WriteString("&#x9;")
		case '\n':
			buffer.WriteString("&#xA;")
		case '\r':
			buffer.WriteString("&#xD;")
		default:
			buffer.WriteRune(character)
		}
	}
}

// FirstChild returns the first direct child matching namespace URI and local
// name. An empty uri matches any namespace.
func (n *Node) FirstChild(uri, local string) *Node {
	if n == nil {
		return nil
	}
	for _, child := range n.Children {
		if child.Kind != ElementNode || child.Local != local {
			continue
		}
		if uri == "" || child.URI == uri {
			return child
		}
	}
	return nil
}

// ChildrenBy returns every direct child matching namespace URI and local name.
func (n *Node) ChildrenBy(uri, local string) []*Node {
	if n == nil {
		return nil
	}
	matched := make([]*Node, 0, 4)
	for _, child := range n.Children {
		if child.Kind != ElementNode || child.Local != local {
			continue
		}
		if uri == "" || child.URI == uri {
			matched = append(matched, child)
		}
	}
	return matched
}

// FindDescendant returns the first descendant matching namespace URI and local
// name (depth first, document order).
func (n *Node) FindDescendant(uri, local string) *Node {
	if n == nil {
		return nil
	}
	for _, child := range n.Children {
		if child.Kind != ElementNode {
			continue
		}
		if child.Local == local && (uri == "" || child.URI == uri) {
			return child
		}
		if found := child.FindDescendant(uri, local); found != nil {
			return found
		}
	}
	return nil
}

// AttrValue returns an unprefixed attribute value.
func (n *Node) AttrValue(local string) (string, bool) {
	if n == nil {
		return "", false
	}
	for _, attribute := range n.Attrs {
		if attribute.Prefix == "" && attribute.Local == local {
			return attribute.Value, true
		}
	}
	return "", false
}

// TextContent concatenates all descendant text nodes.
func (n *Node) TextContent() string {
	if n == nil {
		return ""
	}
	var builder strings.Builder
	var walk func(*Node)
	walk = func(current *Node) {
		for _, child := range current.Children {
			if child.Kind == TextNode {
				builder.WriteString(child.Text)
			} else if child.Kind == ElementNode {
				walk(child)
			}
		}
	}
	walk(n)
	return builder.String()
}

// FindByID locates the element whose ID/Id/id attribute equals id.
func FindByID(root *Node, id string) *Node {
	if root == nil || id == "" {
		return nil
	}
	var walk func(*Node) *Node
	walk = func(current *Node) *Node {
		if current.Kind == ElementNode {
			for _, attribute := range current.Attrs {
				switch attribute.Local {
				case "ID", "Id", "id":
					if attribute.Value == id {
						return current
					}
				}
			}
		}
		for _, child := range current.Children {
			if found := walk(child); found != nil {
				return found
			}
		}
		return nil
	}
	return walk(root)
}

// childPath returns the child index path from ancestor to descendant, or nil
// when descendant is not inside ancestor.
func childPath(ancestor, descendant *Node) []int {
	if ancestor == nil || descendant == nil {
		return nil
	}
	path := make([]int, 0, 8)
	current := descendant
	for current != ancestor {
		parent := current.Parent
		if parent == nil {
			return nil
		}
		index := -1
		for position, child := range parent.Children {
			if child == current {
				index = position
				break
			}
		}
		if index < 0 {
			return nil
		}
		path = append([]int{index}, path...)
		current = parent
	}
	return path
}

// cloneWithoutSignature deep-copies node while omitting the signature subtree
// identified by path (indices from node to the signature element).
func cloneWithoutSignature(node *Node, removePath []int) *Node {
	if node == nil {
		return nil
	}
	if node.Kind == TextNode {
		return &Node{Kind: TextNode, Text: node.Text}
	}
	if node.Kind == CommentNode {
		return &Node{Kind: CommentNode, Text: node.Text}
	}
	clone := &Node{
		Kind:   ElementNode,
		Prefix: node.Prefix,
		Local:  node.Local,
		URI:    node.URI,
		Attrs:  append([]Attr(nil), node.Attrs...),
		NS:     node.NS,
	}
	for index, child := range node.Children {
		if len(removePath) > 0 && index == removePath[0] {
			if len(removePath) == 1 {
				continue
			}
			clone.Children = append(clone.Children, cloneWithoutSignature(child, removePath[1:]))
			continue
		}
		clone.Children = append(clone.Children, cloneWithoutSignature(child, nil))
	}
	for _, child := range clone.Children {
		child.Parent = clone
	}
	return clone
}

// isDescendantOrSelf reports whether descendant is ancestor itself or lies
// inside ancestor's subtree. Signature references are restricted to the signed
// element and its descendants to prevent signature wrapping.
func isDescendantOrSelf(ancestor, descendant *Node) bool {
	if ancestor == nil || descendant == nil {
		return false
	}
	for current := descendant; current != nil; current = current.Parent {
		if current == ancestor {
			return true
		}
	}
	return false
}
