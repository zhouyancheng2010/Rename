// Package ldapclient implements the small LDAPv3 client subset needed for
// directory login (simple bind, subtree search, StartTLS / LDAPS) directly on
// top of the standard library. It intentionally avoids external LDAP
// dependencies so the control plane stays buildable offline.
package ldapclient

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"net"
	"net/url"
	"strconv"
	"strings"
	"time"
)

// Errors returned by Authenticate. Handlers map them to stable API errors.
var (
	// ErrInvalidCredentials means the user bind failed or the user was not found.
	ErrInvalidCredentials = errors.New("ldap invalid credentials")
	// ErrUserNotFound means the search returned no user entry.
	ErrUserNotFound = errors.New("ldap user not found")
	// ErrAmbiguousUser means the search matched more than one entry.
	ErrAmbiguousUser = errors.New("ldap search matched multiple entries")
	// ErrUnavailable covers connection, TLS and service-bind failures.
	ErrUnavailable = errors.New("ldap directory unavailable")
	// ErrInvalidConfig means the provider configuration is unusable.
	ErrInvalidConfig = errors.New("ldap configuration is invalid")
)

// Config is the LDAP provider configuration (stored in auth_providers).
type Config struct {
	URL                  string
	BindDN               string
	BindPassword         string
	BaseDN               string
	UserFilter           string
	AttributeMapping     map[string]string
	StartTLS             bool
	TLSInsecureSkipVerify bool
	Timeout              time.Duration
}

// Entry is a directory entry returned by a successful bind.
type Entry struct {
	DN         string
	Attributes map[string][]string
}

// First returns the first value of an attribute (case-insensitive lookup).
func (e Entry) First(names ...string) string {
	for _, name := range names {
		wanted := strings.ToLower(strings.TrimSpace(name))
		if wanted == "" {
			continue
		}
		for key, values := range e.Attributes {
			if strings.ToLower(key) == wanted && len(values) > 0 {
				return values[0]
			}
		}
	}
	return ""
}

// DefaultUserFilter is used when the provider config omits user_filter.
const DefaultUserFilter = "(|(uid={username})(sAMAccountName={username})(mail={username}))"

const startTLSOID = "1.3.6.1.4.1.1466.20037"

// Authenticate binds to the directory, searches for the user and verifies the
// user's password with a user bind. An empty password is always rejected so
// an anonymous bind can never be mistaken for a successful login.
func Authenticate(ctx context.Context, cfg Config, username, password string) (Entry, error) {
	if strings.TrimSpace(username) == "" || password == "" {
		return Entry{}, ErrInvalidCredentials
	}
	if strings.TrimSpace(cfg.BaseDN) == "" {
		return Entry{}, ErrInvalidConfig
	}
	target, err := parseLDAPURL(cfg.URL)
	if err != nil {
		return Entry{}, err
	}
	timeout := cfg.Timeout
	if timeout <= 0 {
		timeout = 5 * time.Second
	}
	if timeout > 30*time.Second {
		timeout = 30 * time.Second
	}
	deadline := time.Now().Add(timeout)
	if contextDeadline, ok := ctx.Deadline(); ok && contextDeadline.Before(deadline) {
		deadline = contextDeadline
	}

	dialer := &net.Dialer{Timeout: timeout}
	conn, err := dialer.DialContext(ctx, "tcp", target.address)
	if err != nil {
		return Entry{}, fmt.Errorf("%w: dial: %v", ErrUnavailable, err)
	}
	closed := false
	closeConn := func() {
		if !closed {
			closed = true
			_ = conn.Close()
		}
	}
	defer closeConn()
	if err := conn.SetDeadline(deadline); err != nil {
		return Entry{}, fmt.Errorf("%w: set deadline: %v", ErrUnavailable, err)
	}
	reader := bufio.NewReader(conn)
	messageID := 0
	nextID := func() int {
		messageID++
		return messageID
	}

	if target.tls {
		tlsConn := tls.Client(conn, tlsConfig(target.host, cfg.TLSInsecureSkipVerify))
		if err := tlsConn.HandshakeContext(ctx); err != nil {
			return Entry{}, fmt.Errorf("%w: tls handshake: %v", ErrUnavailable, err)
		}
		conn = tlsConn
		reader = bufio.NewReader(conn)
	} else if cfg.StartTLS {
		if err := startTLS(conn, reader, nextID); err != nil {
			return Entry{}, fmt.Errorf("%w: starttls: %v", ErrUnavailable, err)
		}
		tlsConn := tls.Client(conn, tlsConfig(target.host, cfg.TLSInsecureSkipVerify))
		if err := tlsConn.HandshakeContext(ctx); err != nil {
			return Entry{}, fmt.Errorf("%w: tls handshake: %v", ErrUnavailable, err)
		}
		conn = tlsConn
		reader = bufio.NewReader(conn)
	}

	// Service (or anonymous) bind used for the directory search.
	if err := simpleBind(conn, reader, nextID, cfg.BindDN, cfg.BindPassword); err != nil {
		return Entry{}, fmt.Errorf("%w: service bind failed: %v", ErrUnavailable, err)
	}

	// Search for the user entry.
	userFilter := strings.TrimSpace(cfg.UserFilter)
	if userFilter == "" {
		userFilter = DefaultUserFilter
	}
	encodedFilter, err := encodeFilter(userFilter, username)
	if err != nil {
		return Entry{}, fmt.Errorf("%w: user filter: %v", ErrInvalidConfig, err)
	}
	requestedAttributes := requestedAttributes(cfg.AttributeMapping)
	entries, err := search(conn, reader, nextID, cfg.BaseDN, encodedFilter, requestedAttributes)
	if err != nil {
		return Entry{}, fmt.Errorf("%w: search: %v", ErrUnavailable, err)
	}
	if len(entries) == 0 {
		return Entry{}, ErrUserNotFound
	}
	if len(entries) > 1 {
		return Entry{}, ErrAmbiguousUser
	}
	entry := entries[0]
	if entry.DN == "" {
		return Entry{}, fmt.Errorf("%w: entry has no DN", ErrUnavailable)
	}

	// Verify the user's password with a bind as the user.
	if err := simpleBind(conn, reader, nextID, entry.DN, password); err != nil {
		return Entry{}, ErrInvalidCredentials
	}
	sendUnbind(conn, nextID)
	return entry, nil
}

type ldapTarget struct {
	address string
	host    string
	tls     bool
}

func parseLDAPURL(raw string) (ldapTarget, error) {
	parsed, err := url.Parse(strings.TrimSpace(raw))
	if err != nil || parsed.Host == "" {
		return ldapTarget{}, fmt.Errorf("%w: url is invalid", ErrInvalidConfig)
	}
	var useTLS bool
	var defaultPort string
	switch strings.ToLower(parsed.Scheme) {
	case "ldaps":
		useTLS = true
		defaultPort = "636"
	case "ldap":
		defaultPort = "389"
	default:
		return ldapTarget{}, fmt.Errorf("%w: url must be ldap:// or ldaps://", ErrInvalidConfig)
	}
	host := parsed.Hostname()
	port := parsed.Port()
	if host == "" {
		return ldapTarget{}, fmt.Errorf("%w: url host is missing", ErrInvalidConfig)
	}
	if port == "" {
		port = defaultPort
	}
	return ldapTarget{address: net.JoinHostPort(host, port), host: host, tls: useTLS}, nil
}

func tlsConfig(host string, insecureSkipVerify bool) *tls.Config {
	return &tls.Config{
		ServerName:         host,
		MinVersion:         tls.VersionTLS12,
		InsecureSkipVerify: insecureSkipVerify, //nolint:gosec // explicit provider opt-in for private CAs
	}
}

func requestedAttributes(mapping map[string]string) []string {
	seen := map[string]bool{}
	attributes := make([]string, 0, 8)
	add := func(name string) {
		name = strings.TrimSpace(name)
		if name == "" || seen[strings.ToLower(name)] {
			return
		}
		seen[strings.ToLower(name)] = true
		attributes = append(attributes, name)
	}
	for _, key := range []string{"username", "email", "display_name", "name", "member_of"} {
		add(mapping[key])
	}
	for _, name := range []string{"uid", "sAMAccountName", "cn", "mail", "displayName", "userPrincipalName", "memberOf", "objectClass", "dn"} {
		add(name)
	}
	return attributes
}

/* ----------------------------- LDAP operations ---------------------------- */

func simpleBind(conn net.Conn, reader *bufio.Reader, nextID func() int, dn, password string) error {
	id := nextID()
	auth := berTLV(0x80, []byte(password))
	body := bytes.Join([][]byte{
		berInt(0x02, 3),
		berTLV(0x04, []byte(dn)),
		auth,
	}, nil)
	request := berSequence(0x60, body)
	if err := writeMessage(conn, id, request); err != nil {
		return err
	}
	_, opTag, opContent, err := readMessage(reader)
	if err != nil {
		return err
	}
	if opTag != 0x61 {
		return fmt.Errorf("unexpected bind response tag 0x%02x", opTag)
	}
	code, _, err := parseResult(opContent)
	if err != nil {
		return err
	}
	if code != 0 {
		return fmt.Errorf("bind failed with result code %d", code)
	}
	return nil
}

func startTLS(conn net.Conn, reader *bufio.Reader, nextID func() int) error {
	id := nextID()
	request := berSequence(0x77, berTLV(0x80, []byte(startTLSOID)))
	if err := writeMessage(conn, id, request); err != nil {
		return err
	}
	_, opTag, opContent, err := readMessage(reader)
	if err != nil {
		return err
	}
	if opTag != 0x78 {
		return fmt.Errorf("unexpected extended response tag 0x%02x", opTag)
	}
	code, _, err := parseResult(opContent)
	if err != nil {
		return err
	}
	if code != 0 {
		return fmt.Errorf("starttls failed with result code %d", code)
	}
	return nil
}

func search(conn net.Conn, reader *bufio.Reader, nextID func() int, baseDN string, filter []byte, attributes []string) ([]Entry, error) {
	id := nextID()
	attributeList := make([]byte, 0, 64)
	for _, attribute := range attributes {
		attributeList = append(attributeList, berTLV(0x04, []byte(attribute))...)
	}
	body := bytes.Join([][]byte{
		berTLV(0x04, []byte(baseDN)),
		berInt(0x0A, 2), // wholeSubtree
		berInt(0x0A, 0), // neverDerefAliases
		berInt(0x02, 2), // sizeLimit: at most 2 entries needed to detect ambiguity
		berInt(0x02, 5), // timeLimit seconds
		berBool(0x01, false),
		filter,
		berSequence(0x30, attributeList),
	}, nil)
	request := berSequence(0x63, body)
	if err := writeMessage(conn, id, request); err != nil {
		return nil, err
	}
	entries := make([]Entry, 0, 2)
	for {
		_, opTag, opContent, err := readMessage(reader)
		if err != nil {
			return nil, err
		}
		switch opTag {
		case 0x64: // SearchResultEntry
			entry, parseErr := parseSearchEntry(opContent)
			if parseErr != nil {
				return nil, parseErr
			}
			entries = append(entries, entry)
		case 0x65: // SearchResultDone
			code, diagnostic, err := parseResult(opContent)
			if err != nil {
				return nil, err
			}
			if code != 0 {
				return nil, fmt.Errorf("search failed with result code %d: %s", code, diagnostic)
			}
			return entries, nil
		case 0x73: // SearchResultReference (ignored)
			continue
		default:
			return nil, fmt.Errorf("unexpected search response tag 0x%02x", opTag)
		}
	}
}

func sendUnbind(conn net.Conn, nextID func() int) {
	id := nextID()
	_ = writeMessage(conn, id, berTLV(0x42, nil))
}

func parseSearchEntry(content []byte) (Entry, error) {
	tlvs, err := parseTLVs(content)
	if err != nil || len(tlvs) < 2 {
		return Entry{}, errors.New("malformed search result entry")
	}
	entry := Entry{DN: string(tlvs[0].value), Attributes: map[string][]string{}}
	attributeTLVs, err := parseTLVs(tlvs[1].value)
	if err != nil {
		return Entry{}, err
	}
	for _, attributeTLV := range attributeTLVs {
		parts, parseErr := parseTLVs(attributeTLV.value)
		if parseErr != nil || len(parts) < 2 {
			continue
		}
		name := string(parts[0].value)
		values := make([]string, 0, 2)
		valueTLVs, valueErr := parseTLVs(parts[1].value)
		if valueErr == nil {
			for _, valueTLV := range valueTLVs {
				values = append(values, string(valueTLV.value))
			}
		}
		entry.Attributes[name] = values
	}
	return entry, nil
}

func parseResult(content []byte) (int, string, error) {
	tlvs, err := parseTLVs(content)
	if err != nil || len(tlvs) < 3 {
		return 0, "", errors.New("malformed ldap result")
	}
	code := 0
	for _, b := range tlvs[0].value {
		code = code<<8 | int(b)
	}
	diagnostic := ""
	if tlvs[2].tag == 0x04 {
		diagnostic = string(tlvs[2].value)
	}
	return code, diagnostic, nil
}

/* --------------------------------- BER codec ------------------------------- */

func writeMessage(writer io.Writer, messageID int, protocolOp []byte) error {
	body := append(berInt(0x02, messageID), protocolOp...)
	_, err := writer.Write(berSequence(0x30, body))
	return err
}

func readMessage(reader *bufio.Reader) (int, byte, []byte, error) {
	tag, err := reader.ReadByte()
	if err != nil {
		return 0, 0, nil, err
	}
	if tag != 0x30 {
		return 0, 0, nil, fmt.Errorf("unexpected ldap message tag 0x%02x", tag)
	}
	length, err := readBERLength(reader)
	if err != nil {
		return 0, 0, nil, err
	}
	if length < 0 || length > 1<<20 {
		return 0, 0, nil, errors.New("ldap message is too large")
	}
	content := make([]byte, length)
	if _, err := io.ReadFull(reader, content); err != nil {
		return 0, 0, nil, err
	}
	tlvs, err := parseTLVs(content)
	if err != nil || len(tlvs) < 2 {
		return 0, 0, nil, errors.New("malformed ldap message")
	}
	messageID := 0
	for _, b := range tlvs[0].value {
		messageID = messageID<<8 | int(b)
	}
	return messageID, tlvs[1].tag, tlvs[1].value, nil
}

func readBERLength(reader *bufio.Reader) (int, error) {
	first, err := reader.ReadByte()
	if err != nil {
		return 0, err
	}
	if first < 0x80 {
		return int(first), nil
	}
	count := int(first & 0x7f)
	if count == 0 || count > 4 {
		return 0, errors.New("unsupported BER length encoding")
	}
	length := 0
	for index := 0; index < count; index++ {
		next, readErr := reader.ReadByte()
		if readErr != nil {
			return 0, readErr
		}
		length = length<<8 | int(next)
	}
	return length, nil
}

type tlv struct {
	tag   byte
	value []byte
}

func parseTLVs(data []byte) ([]tlv, error) {
	items := make([]tlv, 0, 8)
	position := 0
	for position < len(data) {
		tag := data[position]
		position++
		if position >= len(data) {
			return nil, errors.New("truncated BER length")
		}
		first := data[position]
		position++
		var length int
		if first < 0x80 {
			length = int(first)
		} else {
			count := int(first & 0x7f)
			if count == 0 || count > 4 || position+count > len(data) {
				return nil, errors.New("invalid BER length")
			}
			for index := 0; index < count; index++ {
				length = length<<8 | int(data[position])
				position++
			}
		}
		if length < 0 || position+length > len(data) {
			return nil, errors.New("truncated BER value")
		}
		items = append(items, tlv{tag: tag, value: data[position : position+length]})
		position += length
	}
	return items, nil
}

func berLength(length int) []byte {
	if length < 0x80 {
		return []byte{byte(length)}
	}
	bytesNeeded := 0
	for value := length; value > 0; value >>= 8 {
		bytesNeeded++
	}
	result := make([]byte, bytesNeeded+1)
	result[0] = 0x80 | byte(bytesNeeded)
	for index := bytesNeeded; index > 0; index-- {
		result[index] = byte(length)
		length >>= 8
	}
	return result
}

func berTLV(tag byte, value []byte) []byte {
	result := make([]byte, 0, 1+len(value)+4)
	result = append(result, tag)
	result = append(result, berLength(len(value))...)
	result = append(result, value...)
	return result
}

func berSequence(tag byte, children []byte) []byte {
	return berTLV(tag, children)
}

func berInt(tag byte, value int) []byte {
	if value == 0 {
		return berTLV(tag, []byte{0})
	}
	buffer := make([]byte, 0, 8)
	for value > 0 {
		buffer = append([]byte{byte(value & 0xff)}, buffer...)
		value >>= 8
	}
	if buffer[0]&0x80 != 0 {
		buffer = append([]byte{0}, buffer...)
	}
	return berTLV(tag, buffer)
}

func berBool(tag byte, value bool) []byte {
	if value {
		return berTLV(tag, []byte{0xff})
	}
	return berTLV(tag, []byte{0x00})
}

/* ------------------------------ filter encoding ---------------------------- */

// encodeFilter substitutes the username into the configured filter template and
// encodes the RFC 4515 filter string as an LDAP BER filter. The username is
// escaped so directory metacharacters cannot alter the filter.
func encodeFilter(filter, username string) ([]byte, error) {
	escapedUsername := escapeFilterValue(username)
	template := strings.ReplaceAll(filter, "{username}", escapedUsername)
	template = strings.ReplaceAll(template, "%s", escapedUsername)
	parser := &filterParser{input: template}
	encoded, err := parser.parse()
	if err != nil {
		return nil, err
	}
	parser.skipSpaces()
	if parser.pos != len(parser.input) {
		return nil, fmt.Errorf("unexpected trailing filter input at position %d", parser.pos)
	}
	return encoded, nil
}

func escapeFilterValue(value string) string {
	var builder strings.Builder
	for _, b := range []byte(value) {
		switch b {
		case '\\', '*', '(', ')', 0:
			builder.WriteString(fmt.Sprintf("\\%02x", b))
		default:
			builder.WriteByte(b)
		}
	}
	return builder.String()
}

func unescapeFilterValue(value string) ([]byte, error) {
	result := make([]byte, 0, len(value))
	for index := 0; index < len(value); index++ {
		if value[index] != '\\' {
			result = append(result, value[index])
			continue
		}
		if index+2 >= len(value) {
			return nil, errors.New("truncated filter escape")
		}
		hexText := value[index+1 : index+3]
		parsed, err := strconv.ParseUint(hexText, 16, 8)
		if err != nil {
			return nil, errors.New("invalid filter escape")
		}
		result = append(result, byte(parsed))
		index += 2
	}
	return result, nil
}

type filterParser struct {
	input string
	pos   int
}

func (p *filterParser) skipSpaces() {
	for p.pos < len(p.input) && (p.input[p.pos] == ' ' || p.input[p.pos] == '\t' || p.input[p.pos] == '\n' || p.input[p.pos] == '\r') {
		p.pos++
	}
}

func (p *filterParser) parse() ([]byte, error) {
	p.skipSpaces()
	if p.pos >= len(p.input) || p.input[p.pos] != '(' {
		return nil, errors.New("filter must start with '('")
	}
	p.pos++
	p.skipSpaces()
	if p.pos >= len(p.input) {
		return nil, errors.New("unexpected end of filter")
	}
	switch p.input[p.pos] {
	case '&', '|':
		operator := p.input[p.pos]
		p.pos++
		children := make([]byte, 0, 64)
		for {
			p.skipSpaces()
			if p.pos >= len(p.input) {
				return nil, errors.New("unclosed filter group")
			}
			if p.input[p.pos] == ')' {
				p.pos++
				break
			}
			child, err := p.parse()
			if err != nil {
				return nil, err
			}
			children = append(children, child...)
		}
		if len(children) == 0 {
			return nil, errors.New("empty filter group")
		}
		tag := byte(0xA0)
		if operator == '|' {
			tag = 0xA1
		}
		return berTLV(tag, children), nil
	case '!':
		p.pos++
		child, err := p.parse()
		if err != nil {
			return nil, err
		}
		p.skipSpaces()
		if p.pos >= len(p.input) || p.input[p.pos] != ')' {
			return nil, errors.New("unclosed NOT filter")
		}
		p.pos++
		return berTLV(0xA2, child), nil
	default:
		return p.parseItem()
	}
}

func (p *filterParser) parseItem() ([]byte, error) {
	start := p.pos
	for p.pos < len(p.input) && p.input[p.pos] != '=' && p.input[p.pos] != ')' {
		p.pos++
	}
	if p.pos >= len(p.input) || p.input[p.pos] != '=' {
		return nil, errors.New("filter item is missing '='")
	}
	attribute := strings.TrimSpace(p.input[start:p.pos])
	if attribute == "" {
		return nil, errors.New("filter item is missing an attribute")
	}
	p.pos++
	// Support >=, <=, ~= operators.
	operator := byte('=')
	if p.pos < len(p.input) {
		switch p.input[p.pos] {
		case '>', '<', '~':
			operator = p.input[p.pos]
			p.pos++
			if p.pos >= len(p.input) || p.input[p.pos] != '=' {
				return nil, errors.New("malformed filter operator")
			}
		}
	}
	valueStart := p.pos
	for p.pos < len(p.input) && p.input[p.pos] != ')' {
		if p.input[p.pos] == '\\' && p.pos+2 < len(p.input) {
			p.pos += 3
			continue
		}
		p.pos++
	}
	if p.pos >= len(p.input) {
		return nil, errors.New("unclosed filter item")
	}
	rawValue := p.input[valueStart:p.pos]
	p.pos++
	if operator != '=' {
		value, err := unescapeFilterValue(rawValue)
		if err != nil {
			return nil, err
		}
		tag := byte(0xA5)
		switch operator {
		case '<':
			tag = 0xA6
		case '~':
			tag = 0xA8
		}
		return berTLV(tag, append(berTLV(0x04, []byte(attribute)), berTLV(0x04, value)...)), nil
	}
	if rawValue == "*" {
		return berTLV(0x87, []byte(attribute)), nil
	}
	if strings.Contains(rawValue, "*") {
		segments := strings.Split(rawValue, "*")
		parts := make([]byte, 0, 32)
		for index, segment := range segments {
			if segment == "" {
				continue
			}
			value, err := unescapeFilterValue(segment)
			if err != nil {
				return nil, err
			}
			substringTag := byte(0x81) // any
			if index == 0 {
				substringTag = 0x80 // initial
			} else if index == len(segments)-1 {
				substringTag = 0x82 // final
			}
			parts = append(parts, berTLV(substringTag, value)...)
		}
		body := append(berTLV(0x04, []byte(attribute)), berSequence(0x30, parts)...)
		return berTLV(0xA4, body), nil
	}
	value, err := unescapeFilterValue(rawValue)
	if err != nil {
		return nil, err
	}
	return berTLV(0xA3, append(berTLV(0x04, []byte(attribute)), berTLV(0x04, value)...)), nil
}

/* ------------------------------ test server -------------------------------- */

// MockServer is a minimal in-process LDAP server used by tests. It supports
// simple bind, subtree search with equality filters, StartTLS and LDAPS.
type MockServer struct {
	Listener net.Listener
	// LDAPSListener is a TLS-wrapped listener used for ldaps:// tests when a
	// TLSConfig is provided.
	LDAPSListener net.Listener
	// Users maps bind DN to password; Entries are returned for searches.
	Users       map[string]string
	ServiceDN   string
	ServicePass string
	Entries     []MockEntry
	// TLSConfig, when set, enables StartTLS and ldaps listeners.
	TLSConfig *tls.Config
	// StartTLSEnabled makes the server accept the StartTLS extended request.
	StartTLSEnabled bool
	// SearchCalls counts search requests (useful for rate limit tests).
	SearchCalls int
}

// MockEntry is a directory entry served by MockServer.
type MockEntry struct {
	DN         string
	Attributes map[string][]string
}

// NewMockServer starts a plain LDAP listener on 127.0.0.1.
func NewMockServer(tlsConfig *tls.Config) (*MockServer, error) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return nil, err
	}
	server := &MockServer{
		Listener:        listener,
		Users:           map[string]string{},
		TLSConfig:       tlsConfig,
		StartTLSEnabled: tlsConfig != nil,
	}
	if tlsConfig != nil {
		secureListener, secureErr := net.Listen("tcp", "127.0.0.1:0")
		if secureErr != nil {
			_ = listener.Close()
			return nil, secureErr
		}
		server.LDAPSListener = tls.NewListener(secureListener, tlsConfig)
		go server.serve(server.LDAPSListener, true)
	}
	go server.serve(listener)
	return server, nil
}

// URL returns the ldap:// or ldaps:// URL of the listener.
func (m *MockServer) URL(secure bool) string {
	if secure && m.LDAPSListener != nil {
		return "ldaps://" + m.LDAPSListener.Addr().String()
	}
	return "ldap://" + m.Listener.Addr().String()
}

// Close stops the listener.
func (m *MockServer) Close() {
	_ = m.Listener.Close()
	if m.LDAPSListener != nil {
		_ = m.LDAPSListener.Close()
	}
}

func (m *MockServer) serve(listener net.Listener, secure ...bool) {
	for {
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		isSecure := len(secure) > 0 && secure[0]
		go m.handleConn(conn, isSecure)
	}
}

func (m *MockServer) handleConn(conn net.Conn, secured bool) {
	defer func() { _ = conn.Close() }()
	reader := bufio.NewReader(conn)
	for {
		_, opTag, opContent, err := readMessage(reader)
		if err != nil {
			return
		}
		switch opTag {
		case 0x60: // BindRequest
			tlvs, parseErr := parseTLVs(opContent)
			if parseErr != nil || len(tlvs) < 3 {
				return
			}
			dn := string(tlvs[1].value)
			password := string(tlvs[2].value)
			ok := false
			if dn == "" && password == "" {
				ok = true
			} else if dn == m.ServiceDN && password == m.ServicePass {
				ok = true
			} else if expected, exists := m.Users[dn]; exists && expected == password {
				ok = true
			}
			result := 0
			if !ok {
				result = 49
			}
			_ = writeMessage(conn, 1, berSequence(0x61, ldapResult(result)))
		case 0x63: // SearchRequest
			m.SearchCalls++
			tlvs, parseErr := parseTLVs(opContent)
			if parseErr != nil || len(tlvs) < 7 {
				return
			}
			filter := berTLV(tlvs[6].tag, tlvs[6].value)
			for _, entry := range m.Entries {
				if !filterMatches(filter, entry.Attributes) {
					continue
				}
				attributes := make([]byte, 0, 128)
				for name, values := range entry.Attributes {
					valueBytes := make([]byte, 0, 32)
					for _, value := range values {
						valueBytes = append(valueBytes, berTLV(0x04, []byte(value))...)
					}
					attributes = append(attributes, berSequence(0x30, append(berTLV(0x04, []byte(name)), berSequence(0x31, valueBytes)...))...)
				}
				_ = writeMessage(conn, 1, berSequence(0x64, append(berTLV(0x04, []byte(entry.DN)), berSequence(0x30, attributes)...)))
			}
			_ = writeMessage(conn, 1, berSequence(0x65, ldapResult(0)))
		case 0x77: // ExtendedRequest (StartTLS)
			if !m.StartTLSEnabled || secured || m.TLSConfig == nil {
				_ = writeMessage(conn, 1, berSequence(0x78, ldapResult(2)))
				continue
			}
			_ = writeMessage(conn, 1, berSequence(0x78, ldapResult(0)))
			tlsConn := tls.Server(conn, m.TLSConfig)
			if err := tlsConn.Handshake(); err != nil {
				return
			}
			m.handleConn(tlsConn, true)
			return
		case 0x42: // UnbindRequest
			return
		default:
			return
		}
	}
}

func ldapResult(code int) []byte {
	return bytes.Join([][]byte{
		berInt(0x0A, code),
		berTLV(0x04, nil),
		berTLV(0x04, nil),
	}, nil)
}

// filterMatches evaluates the subset of filters produced by encodeFilter.
func filterMatches(filter []byte, attributes map[string][]string) bool {
	tlvs, err := parseTLVs(filter)
	if err != nil || len(tlvs) != 1 {
		return false
	}
	item := tlvs[0]
	switch item.tag {
	case 0xA0, 0xA1: // and / or
		children, parseErr := parseTLVs(item.value)
		if parseErr != nil || len(children) == 0 {
			return false
		}
		if item.tag == 0xA0 {
			for _, child := range children {
				if !filterMatches(berTLV(child.tag, child.value), attributes) {
					return false
				}
			}
			return true
		}
		for _, child := range children {
			if filterMatches(berTLV(child.tag, child.value), attributes) {
				return true
			}
		}
		return false
	case 0xA2: // not
		return !filterMatches(item.value, attributes)
	case 0x87: // present
		values, ok := lookupAttribute(attributes, string(item.value))
		return ok && len(values) > 0
	case 0xA3: // equality
		parts, parseErr := parseTLVs(item.value)
		if parseErr != nil || len(parts) < 2 {
			return false
		}
		values, ok := lookupAttribute(attributes, string(parts[0].value))
		if !ok {
			return false
		}
		for _, value := range values {
			if strings.EqualFold(value, string(parts[1].value)) {
				return true
			}
		}
		return false
	case 0xA4: // substrings
		parts, parseErr := parseTLVs(item.value)
		if parseErr != nil || len(parts) < 2 {
			return false
		}
		values, ok := lookupAttribute(attributes, string(parts[0].value))
		if !ok {
			return false
		}
		substrings, subErr := parseTLVs(parts[1].value)
		if subErr != nil {
			return false
		}
		for _, value := range values {
			lowered := strings.ToLower(value)
			matched := true
			for _, substring := range substrings {
				needle := strings.ToLower(string(substring.value))
				switch substring.tag {
				case 0x80:
					matched = matched && strings.HasPrefix(lowered, needle)
				case 0x82:
					matched = matched && strings.HasSuffix(lowered, needle)
				default:
					matched = matched && strings.Contains(lowered, needle)
				}
			}
			if matched {
				return true
			}
		}
		return false
	default:
		return false
	}
}

func lookupAttribute(attributes map[string][]string, name string) ([]string, bool) {
	for key, values := range attributes {
		if strings.EqualFold(key, name) {
			return values, true
		}
	}
	return nil, false
}
