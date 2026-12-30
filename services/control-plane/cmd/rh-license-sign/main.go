// rh-license-sign generates signed offline license documents for RenameHub.
//
// HMAC-SHA256 example (the same secret must be set as RH_LICENSE_HMAC_SECRET
// on the control plane):
//
//	RH_LICENSE_HMAC_SECRET=... rh-license-sign -tenant "Example University" \
//	  -license-id lic-2026-001 -days 365 -seats 50 -out license.json
//
// Ed25519 example (the control plane only needs RH_LICENSE_ED25519_PUBLIC_KEY):
//
//	rh-license-sign -gen-ed25519            # prints a fresh key pair once
//	RH_LICENSE_ED25519_PRIVATE_KEY=... rh-license-sign -alg ed25519 \
//	  -tenant "Example University" -days 365 -out license.json
package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/license"
)

func main() {
	os.Exit(run())
}

func run() int {
	genEd25519 := flag.Bool("gen-ed25519", false, "generate an Ed25519 key pair, print it and exit")
	licenseID := flag.String("license-id", "", "license identifier (default lic-<timestamp>)")
	tenant := flag.String("tenant", "", "licensed tenant / organization name")
	issuedAt := flag.String("issued-at", "", "issue time (RFC3339 UTC, default now)")
	expiresAt := flag.String("expires-at", "", "expiry time (RFC3339 UTC)")
	days := flag.Int("days", 365, "validity in days when -expires-at is not set")
	features := flag.String("features", "core,audit,approvals,rules,templates,tasks,reports,backups,sso,mfa",
		"comma separated feature list")
	seats := flag.Int("seats", 10, "seat limit (0 = unlimited)")
	agents := flag.Int("agents", 10, "agent limit (0 = unlimited)")
	endpoints := flag.Int("endpoints", 10, "endpoint limit (0 = unlimited)")
	graceDays := flag.Int("grace-days", 0, "grace period in days after expiry")
	alg := flag.String("alg", license.AlgorithmHMAC, "signature algorithm: hmac-sha256 or ed25519")
	hmacSecret := flag.String("hmac-secret", os.Getenv("RH_LICENSE_HMAC_SECRET"), "HMAC secret (or RH_LICENSE_HMAC_SECRET)")
	ed25519Key := flag.String("ed25519-private-key", os.Getenv("RH_LICENSE_ED25519_PRIVATE_KEY"),
		"Ed25519 private key as PEM, hex or base64 (or RH_LICENSE_ED25519_PRIVATE_KEY)")
	out := flag.String("out", "", "write the license JSON to this file instead of stdout")
	flag.Parse()

	if *genEd25519 {
		publicKey, privateKey, err := ed25519.GenerateKey(rand.Reader)
		if err != nil {
			fmt.Fprintln(os.Stderr, "generate ed25519 key:", err)
			return 1
		}
		fmt.Printf("RH_LICENSE_ED25519_PUBLIC_KEY=%s\n", base64.StdEncoding.EncodeToString(publicKey))
		fmt.Printf("RH_LICENSE_ED25519_PRIVATE_KEY=%s\n", base64.StdEncoding.EncodeToString(privateKey))
		return 0
	}

	tenantName := strings.TrimSpace(*tenant)
	if tenantName == "" {
		fmt.Fprintln(os.Stderr, "rh-license-sign: -tenant is required")
		return 2
	}
	now := time.Now().UTC()
	issued := now
	if strings.TrimSpace(*issuedAt) != "" {
		parsed, err := time.Parse(time.RFC3339, strings.TrimSpace(*issuedAt))
		if err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign: -issued-at must be RFC3339:", err)
			return 2
		}
		issued = parsed.UTC()
	}
	expiry := issued.Add(time.Duration(*days) * 24 * time.Hour)
	if strings.TrimSpace(*expiresAt) != "" {
		parsed, err := time.Parse(time.RFC3339, strings.TrimSpace(*expiresAt))
		if err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign: -expires-at must be RFC3339:", err)
			return 2
		}
		expiry = parsed.UTC()
	}
	id := strings.TrimSpace(*licenseID)
	if id == "" {
		id = "lic-" + now.Format("20060102-150405")
	}
	featureList := make([]string, 0, 8)
	for _, feature := range strings.Split(*features, ",") {
		if trimmed := strings.TrimSpace(feature); trimmed != "" {
			featureList = append(featureList, trimmed)
		}
	}
	doc := license.Document{
		Version:   license.DocumentVersion,
		LicenseID: id,
		Tenant:    tenantName,
		IssuedAt:  issued.Format(time.RFC3339),
		ExpiresAt: expiry.Format(time.RFC3339),
		Features:  featureList,
		Limits: license.Limits{
			Seats:     *seats,
			Agents:    *agents,
			Endpoints: *endpoints,
		},
		GraceDays: *graceDays,
		Alg:       strings.ToLower(strings.TrimSpace(*alg)),
	}
	switch doc.Alg {
	case license.AlgorithmHMAC:
		if *hmacSecret == "" {
			fmt.Fprintln(os.Stderr, "rh-license-sign: -hmac-secret or RH_LICENSE_HMAC_SECRET is required for hmac-sha256")
			return 2
		}
		if err := license.SignHMAC(&doc, *hmacSecret); err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign: sign:", err)
			return 1
		}
	case license.AlgorithmEd25519:
		if *ed25519Key == "" {
			fmt.Fprintln(os.Stderr, "rh-license-sign: -ed25519-private-key or RH_LICENSE_ED25519_PRIVATE_KEY is required for ed25519")
			return 2
		}
		privateKey, err := license.ParseEd25519PrivateKey(*ed25519Key)
		if err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign:", err)
			return 2
		}
		if err := license.SignEd25519(&doc, privateKey); err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign: sign:", err)
			return 1
		}
	default:
		fmt.Fprintln(os.Stderr, "rh-license-sign: -alg must be hmac-sha256 or ed25519")
		return 2
	}
	encoded, err := json.MarshalIndent(doc, "", "  ")
	if err != nil {
		fmt.Fprintln(os.Stderr, "rh-license-sign: encode:", err)
		return 1
	}
	encoded = append(encoded, '\n')
	if *out != "" {
		if err := os.WriteFile(*out, encoded, 0o600); err != nil {
			fmt.Fprintln(os.Stderr, "rh-license-sign: write:", err)
			return 1
		}
		fmt.Fprintf(os.Stderr, "license written to %s\n", *out)
		return 0
	}
	_, _ = os.Stdout.Write(encoded)
	return 0
}
