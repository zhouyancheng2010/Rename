package ldapclient

import (
	"context"
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"errors"
	"math/big"
	"net"
	"strings"
	"testing"
	"time"
)

func testTLSCertificate(t *testing.T) tls.Certificate {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatalf("generate key: %v", err)
	}
	now := time.Now()
	template := &x509.Certificate{
		SerialNumber: big.NewInt(7),
		Subject:      pkix.Name{CommonName: "127.0.0.1"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature | x509.KeyUsageKeyEncipherment,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
		DNSNames:     []string{"localhost"},
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatalf("create cert: %v", err)
	}
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(key)})
	certificate, err := tls.X509KeyPair(certPEM, keyPEM)
	if err != nil {
		t.Fatalf("key pair: %v", err)
	}
	return certificate
}

func newDirectory(t *testing.T, tlsConfig *tls.Config) *MockServer {
	t.Helper()
	server, err := NewMockServer(tlsConfig)
	if err != nil {
		t.Fatalf("start mock ldap: %v", err)
	}
	t.Cleanup(server.Close)
	server.ServiceDN = "cn=svc,dc=test"
	server.ServicePass = "svc-secret"
	server.Users["uid=alice,ou=people,dc=test"] = "alice-pass"
	server.Users["uid=bob,ou=people,dc=test"] = "bob-pass"
	server.Entries = []MockEntry{
		{
			DN: "uid=alice,ou=people,dc=test",
			Attributes: map[string][]string{
				"uid":         {"alice"},
				"mail":        {"alice@example.com"},
				"displayName": {"Alice Example"},
				"cn":          {"Alice Example"},
			},
		},
		{
			DN: "uid=bob,ou=people,dc=test",
			Attributes: map[string][]string{
				"uid":         {"bob"},
				"mail":        {"bob@example.com"},
				"displayName": {"Bob Example"},
			},
		},
	}
	return server
}

func testLDAPConfig(server *MockServer) Config {
	return Config{
		URL:          server.URL(false),
		BindDN:       "cn=svc,dc=test",
		BindPassword: "svc-secret",
		BaseDN:       "ou=people,dc=test",
		UserFilter:   "(uid={username})",
		Timeout:      5 * time.Second,
	}
}

func TestAuthenticateSuccessAndFailures(t *testing.T) {
	server := newDirectory(t, nil)
	ctx := context.Background()
	cfg := testLDAPConfig(server)

	entry, err := Authenticate(ctx, cfg, "alice", "alice-pass")
	if err != nil {
		t.Fatalf("Authenticate alice: %v", err)
	}
	if entry.DN != "uid=alice,ou=people,dc=test" {
		t.Fatalf("unexpected DN: %q", entry.DN)
	}
	if entry.First("mail") != "alice@example.com" || entry.First("displayName") != "Alice Example" {
		t.Fatalf("unexpected attributes: %+v", entry.Attributes)
	}

	if _, err := Authenticate(ctx, cfg, "alice", "wrong-pass"); !errors.Is(err, ErrInvalidCredentials) {
		t.Fatalf("wrong password: expected ErrInvalidCredentials, got %v", err)
	}
	if _, err := Authenticate(ctx, cfg, "alice", ""); !errors.Is(err, ErrInvalidCredentials) {
		t.Fatalf("empty password must be rejected, got %v", err)
	}
	if _, err := Authenticate(ctx, cfg, "nobody", "whatever"); !errors.Is(err, ErrUserNotFound) {
		t.Fatalf("unknown user: expected ErrUserNotFound, got %v", err)
	}
	// Filter injection attempts must not match any entry.
	for _, injection := range []string{"*", "*)(uid=*", "alice)(|(uid=*", "alice\\"} {
		if _, err := Authenticate(ctx, cfg, injection, "alice-pass"); err == nil {
			t.Fatalf("injection %q unexpectedly authenticated", injection)
		}
	}

	// Wrong service credentials are reported as unavailable, not invalid creds.
	badService := cfg
	badService.BindPassword = "wrong"
	if _, err := Authenticate(ctx, badService, "alice", "alice-pass"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("bad service bind: expected ErrUnavailable, got %v", err)
	}

	// Default filter also matches sAMAccountName/mail.
	defaultFilter := cfg
	defaultFilter.UserFilter = ""
	if _, err := Authenticate(ctx, defaultFilter, "alice@example.com", "alice-pass"); err != nil {
		t.Fatalf("default filter with mail: %v", err)
	}
	if _, err := Authenticate(ctx, defaultFilter, "bob", "bob-pass"); err != nil {
		t.Fatalf("default filter with uid: %v", err)
	}

	// Invalid configuration is reported before dialing.
	invalid := cfg
	invalid.BaseDN = ""
	if _, err := Authenticate(ctx, invalid, "alice", "alice-pass"); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("missing base_dn: expected ErrInvalidConfig, got %v", err)
	}
	invalidURL := cfg
	invalidURL.URL = "http://ldap.example.com"
	if _, err := Authenticate(ctx, invalidURL, "alice", "alice-pass"); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("bad url: expected ErrInvalidConfig, got %v", err)
	}
}

func TestAuthenticateStartTLSAndLDAPS(t *testing.T) {
	certificate := testTLSCertificate(t)
	tlsConfig := &tls.Config{Certificates: []tls.Certificate{certificate}, MinVersion: tls.VersionTLS12}
	server := newDirectory(t, tlsConfig)
	ctx := context.Background()

	// StartTLS over ldap://.
	startTLSConfig := testLDAPConfig(server)
	startTLSConfig.StartTLS = true
	startTLSConfig.TLSInsecureSkipVerify = true
	entry, err := Authenticate(ctx, startTLSConfig, "alice", "alice-pass")
	if err != nil {
		t.Fatalf("Authenticate over StartTLS: %v", err)
	}
	if entry.First("uid") != "alice" {
		t.Fatalf("unexpected entry: %+v", entry)
	}

	// LDAPS.
	ldapsConfig := testLDAPConfig(server)
	ldapsConfig.URL = server.URL(true)
	ldapsConfig.TLSInsecureSkipVerify = true
	if _, err := Authenticate(ctx, ldapsConfig, "alice", "alice-pass"); err != nil {
		t.Fatalf("Authenticate over LDAPS: %v", err)
	}

	// TLS verification is on by default: the self-signed certificate must be
	// rejected unless explicitly opted out of.
	strictConfig := ldapsConfig
	strictConfig.TLSInsecureSkipVerify = false
	if _, err := Authenticate(ctx, strictConfig, "alice", "alice-pass"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("self-signed certificate should fail verification, got %v", err)
	}
}

func TestFilterEncoding(t *testing.T) {
	encoded, err := encodeFilter("(|(uid={username})(mail={username}))", "alice")
	if err != nil {
		t.Fatalf("encodeFilter: %v", err)
	}
	if len(encoded) == 0 || encoded[0] != 0xA1 {
		t.Fatalf("expected OR filter tag, got 0x%02x", encoded[0])
	}
	// Special characters are escaped before substitution and restored as
	// literal bytes in the BER value, never as filter syntax.
	encoded, err = encodeFilter("(uid={username})", "a*(b)\\c")
	if err != nil {
		t.Fatalf("encodeFilter escaped: %v", err)
	}
	if !strings.Contains(string(encoded), "a*(b)\\c") {
		t.Fatalf("escaped value was not preserved literally: %q", encoded)
	}
	for _, filter := range []string{"uid=alice", "(uid=alice", "(&)", "(uid=alice))", "(uid=alice)(uid=bob)"} {
		if _, err := encodeFilter(filter, "alice"); err == nil {
			t.Fatalf("malformed filter %q should fail", filter)
		}
	}
	// Present and substring filters.
	if _, err := encodeFilter("(uid=*)", "alice"); err != nil {
		t.Fatalf("present filter: %v", err)
	}
	if _, err := encodeFilter("(uid=ali*)", "alice"); err != nil {
		t.Fatalf("substring filter: %v", err)
	}
	if _, err := encodeFilter("(uid>=a)", "alice"); err != nil {
		t.Fatalf("greater-or-equal filter: %v", err)
	}
}

func TestAuthenticateTimeout(t *testing.T) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer listener.Close()
	go func() {
		conn, acceptErr := listener.Accept()
		if acceptErr != nil {
			return
		}
		// Hold the connection open without replying so the client times out.
		time.Sleep(2 * time.Second)
		_ = conn.Close()
	}()
	cfg := Config{
		URL:          "ldap://" + listener.Addr().String(),
		BindDN:       "cn=svc,dc=test",
		BindPassword: "svc-secret",
		BaseDN:       "dc=test",
		Timeout:      150 * time.Millisecond,
	}
	started := time.Now()
	if _, err := Authenticate(context.Background(), cfg, "alice", "alice-pass"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected ErrUnavailable on timeout, got %v", err)
	}
	if elapsed := time.Since(started); elapsed > 2*time.Second {
		t.Fatalf("timeout took too long: %v", elapsed)
	}
}
