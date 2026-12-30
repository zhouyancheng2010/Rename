package store

import (
	"testing"
	"time"
)

func buildTestChain(events []AuditEventInput, start time.Time) []AuditEvent {
	chain := make([]AuditEvent, 0, len(events))
	prev := GenesisAuditHash
	for index, input := range events {
		createdAt := start.Add(time.Duration(index) * time.Second).UTC()
		hash := ComputeAuditHash(prev, createdAt, input.UserName, input.Event, input.Target, input.IP)
		chain = append(chain, AuditEvent{
			ID:        int64(index + 1),
			UserName:  input.UserName,
			Event:     input.Event,
			Target:    input.Target,
			IP:        input.IP,
			PrevHash:  prev,
			Hash:      hash,
			CreatedAt: createdAt,
		})
		prev = hash
	}
	return chain
}

func TestComputeAuditHashCoversAllFields(t *testing.T) {
	createdAt := time.Date(2026, 12, 30, 8, 0, 0, 123456000, time.UTC)
	base := ComputeAuditHash(GenesisAuditHash, createdAt, "admin", "login_success", "admin", "127.0.0.1")
	variants := map[string]string{
		"prev":   ComputeAuditHash("f"+GenesisAuditHash[1:], createdAt, "admin", "login_success", "admin", "127.0.0.1"),
		"time":   ComputeAuditHash(GenesisAuditHash, createdAt.Add(time.Second), "admin", "login_success", "admin", "127.0.0.1"),
		"actor":  ComputeAuditHash(GenesisAuditHash, createdAt, "operator", "login_success", "admin", "127.0.0.1"),
		"event":  ComputeAuditHash(GenesisAuditHash, createdAt, "admin", "login_failed", "admin", "127.0.0.1"),
		"target": ComputeAuditHash(GenesisAuditHash, createdAt, "admin", "login_success", "operator", "127.0.0.1"),
		"ip":     ComputeAuditHash(GenesisAuditHash, createdAt, "admin", "login_success", "admin", "127.0.0.2"),
	}
	for name, digest := range variants {
		if digest == base {
			t.Fatalf("changing %s must change the hash", name)
		}
	}
	if len(base) != 64 {
		t.Fatalf("expected 64 hex characters, got %d", len(base))
	}
	// Hashing is deterministic and normalises the timestamp to microseconds.
	again := ComputeAuditHash(GenesisAuditHash, createdAt.Add(400*time.Nanosecond), "admin", "login_success", "admin", "127.0.0.1")
	if again != base {
		t.Fatal("sub-microsecond jitter must not change the hash")
	}
}

func TestVerifyAuditEntriesValidChain(t *testing.T) {
	start := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)
	chain := buildTestChain([]AuditEventInput{
		{UserName: "admin", Event: "login_success", Target: "admin", IP: "127.0.0.1"},
		{UserName: "admin", Event: "user_created", Target: "operator", IP: "127.0.0.1"},
		{UserName: "operator", Event: "login_success", Target: "operator", IP: "127.0.0.2"},
	}, start)
	result := VerifyAuditEntries(chain)
	if !result.Valid {
		t.Fatalf("expected valid chain, got %+v", result)
	}
	if result.Total != 3 || result.Verified != 3 {
		t.Fatalf("unexpected counts: %+v", result)
	}
	if result.HeadHash != chain[2].Hash {
		t.Fatalf("head hash mismatch: %q", result.HeadHash)
	}
	if result.FirstInvalidID != 0 || result.FirstInvalidIndex != 0 {
		t.Fatalf("valid chain must not report an invalid position: %+v", result)
	}
}

func TestVerifyAuditEntriesEmptyChain(t *testing.T) {
	result := VerifyAuditEntries(nil)
	if !result.Valid || result.Total != 0 || result.Verified != 0 {
		t.Fatalf("unexpected empty-chain result: %+v", result)
	}
	if result.HeadHash != GenesisAuditHash {
		t.Fatalf("empty chain head must be genesis hash, got %q", result.HeadHash)
	}
}

func TestVerifyAuditEntriesDetectsTampering(t *testing.T) {
	start := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)
	inputs := []AuditEventInput{
		{UserName: "admin", Event: "login_success", Target: "admin", IP: "127.0.0.1"},
		{UserName: "admin", Event: "user_created", Target: "operator", IP: "127.0.0.1"},
		{UserName: "operator", Event: "login_success", Target: "operator", IP: "127.0.0.2"},
		{UserName: "admin", Event: "session_revoked", Target: "operator", IP: "127.0.0.1"},
	}

	t.Run("modified field", func(t *testing.T) {
		chain := buildTestChain(inputs, start)
		chain[1].Target = "auditor"
		result := VerifyAuditEntries(chain)
		if result.Valid {
			t.Fatal("tampered field must invalidate the chain")
		}
		if result.FirstInvalidID != 2 || result.FirstInvalidIndex != 2 || result.Reason != "hash mismatch" {
			t.Fatalf("unexpected result: %+v", result)
		}
		if result.Verified != 1 {
			t.Fatalf("expected 1 verified entry before tamper, got %d", result.Verified)
		}
	})

	t.Run("modified hash", func(t *testing.T) {
		chain := buildTestChain(inputs, start)
		chain[2].Hash = "00" + chain[2].Hash[2:]
		result := VerifyAuditEntries(chain)
		if result.Valid || result.FirstInvalidID != 3 || result.FirstInvalidIndex != 3 {
			t.Fatalf("unexpected result: %+v", result)
		}
	})

	t.Run("modified prev hash", func(t *testing.T) {
		chain := buildTestChain(inputs, start)
		chain[2].PrevHash = "ff" + chain[2].PrevHash[2:]
		result := VerifyAuditEntries(chain)
		if result.Valid || result.FirstInvalidID != 3 || result.FirstInvalidIndex != 3 || result.Reason != "prev_hash mismatch" {
			t.Fatalf("unexpected result: %+v", result)
		}
	})

	t.Run("deleted middle entry", func(t *testing.T) {
		chain := buildTestChain(inputs, start)
		chain = append(chain[:1], chain[2:]...)
		result := VerifyAuditEntries(chain)
		if result.Valid || result.FirstInvalidID != 3 || result.FirstInvalidIndex != 2 || result.Reason != "prev_hash mismatch" {
			t.Fatalf("unexpected result: %+v", result)
		}
	})

	t.Run("missing hash", func(t *testing.T) {
		chain := buildTestChain(inputs, start)
		chain[0].Hash = ""
		result := VerifyAuditEntries(chain)
		if result.Valid || result.FirstInvalidID != 1 || result.FirstInvalidIndex != 1 || result.Reason != "missing hash" {
			t.Fatalf("unexpected result: %+v", result)
		}
	})
}
