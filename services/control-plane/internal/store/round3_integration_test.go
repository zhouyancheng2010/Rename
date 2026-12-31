package store

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sync"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
	"renamehub.local/control-plane/internal/webauthn"
)

// TestIntegrationCreateUserLimitedAtomic verifies that the seat-limited
// account creation shared by every provisioning path (admin, self-registration,
// OIDC/SAML/LDAP) never overshoots the license seat limit under concurrency.
func TestIntegrationCreateUserLimitedAtomic(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	integrationUser(t, ctx, s, "seat-admin", "admin")

	const limit = 3
	const racers = 8
	var wait sync.WaitGroup
	created := make(chan string, racers)
	denied := make(chan error, racers)
	wait.Add(racers)
	for index := 0; index < racers; index++ {
		index := index
		go func() {
			defer wait.Done()
			user, err := s.CreateUserLimited(ctx, fmt.Sprintf("racer%02d", index), "Racer", "operator", "hash", limit)
			if err != nil {
				denied <- err
				return
			}
			created <- user.Name
		}()
	}
	wait.Wait()
	close(created)
	close(denied)

	createdNames := make([]string, 0, racers)
	for name := range created {
		createdNames = append(createdNames, name)
	}
	if len(createdNames) != limit-1 {
		t.Fatalf("expected exactly %d racers to get a seat, got %d (%v)", limit-1, len(createdNames), createdNames)
	}
	for err := range denied {
		if !errors.Is(err, ErrSeatLimitExceeded) {
			t.Fatalf("expected ErrSeatLimitExceeded for rejected racers, got %v", err)
		}
	}
	users, err := s.ListUsers(ctx)
	mustNoErr(t, "list users", err)
	if len(users) != limit {
		t.Fatalf("expected exactly %d users in total, got %d", limit, len(users))
	}
	// A limit of 0 means unlimited and is not enforced.
	if _, err := s.CreateUserLimited(ctx, "unlimited", "Unlimited", "operator", "hash", 0); err != nil {
		t.Fatalf("limit 0 must be unlimited: %v", err)
	}
}

func TestIntegrationWebAuthnCredentialsAndChallenges(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC().Truncate(time.Second)
	user := integrationUser(t, ctx, s, "passkey-owner", "operator")
	other := integrationUser(t, ctx, s, "passkey-other", "operator")

	// --- one-time, expiring challenges ---------------------------------------
	challenge, err := webauthn.RandomChallenge()
	mustNoErr(t, "random challenge", err)
	hash, err := webauthn.ChallengeHash(challenge)
	mustNoErr(t, "challenge hash", err)
	mustNoErr(t, "create register challenge", s.CreateWebAuthnChallenge(ctx, hash, challenge, WebAuthnPurposeRegistration, user.ID, now.Add(5*time.Minute)))
	consumed, err := s.ConsumeWebAuthnChallenge(ctx, hash, WebAuthnPurposeRegistration, user.ID, now)
	mustNoErr(t, "consume register challenge", err)
	if consumed.Challenge != challenge || consumed.Purpose != WebAuthnPurposeRegistration || consumed.UserID != user.ID || consumed.UsedAt == nil {
		t.Fatalf("unexpected consumed challenge: %+v", consumed)
	}
	// Replay is rejected.
	if _, err := s.ConsumeWebAuthnChallenge(ctx, hash, WebAuthnPurposeRegistration, user.ID, now); !errors.Is(err, ErrWebAuthnChallengeNotFound) {
		t.Fatalf("challenge must be one-time, got %v", err)
	}
	// Wrong purpose or user is indistinguishable from unknown.
	loginChallenge, _ := webauthn.RandomChallenge()
	loginHash, _ := webauthn.ChallengeHash(loginChallenge)
	mustNoErr(t, "create login challenge", s.CreateWebAuthnChallenge(ctx, loginHash, loginChallenge, WebAuthnPurposeLogin, "", now.Add(5*time.Minute)))
	if _, err := s.ConsumeWebAuthnChallenge(ctx, loginHash, WebAuthnPurposeRegistration, "", now); !errors.Is(err, ErrWebAuthnChallengeNotFound) {
		t.Fatalf("purpose mismatch must be rejected, got %v", err)
	}
	if _, err := s.ConsumeWebAuthnChallenge(ctx, loginHash, WebAuthnPurposeLogin, user.ID, now); !errors.Is(err, ErrWebAuthnChallengeNotFound) {
		t.Fatalf("user mismatch must be rejected, got %v", err)
	}
	if _, err := s.ConsumeWebAuthnChallenge(ctx, loginHash, WebAuthnPurposeLogin, "", now); err != nil {
		t.Fatalf("login challenge should still be consumable: %v", err)
	}
	// Expired challenges return a distinct error and are not consumed.
	expiredChallenge, _ := webauthn.RandomChallenge()
	expiredHash, _ := webauthn.ChallengeHash(expiredChallenge)
	mustNoErr(t, "create expired challenge", s.CreateWebAuthnChallenge(ctx, expiredHash, expiredChallenge, WebAuthnPurposeLogin, "", now.Add(-time.Second)))
	if _, err := s.ConsumeWebAuthnChallenge(ctx, expiredHash, WebAuthnPurposeLogin, "", now); !errors.Is(err, ErrWebAuthnChallengeExpired) {
		t.Fatalf("expected ErrWebAuthnChallengeExpired, got %v", err)
	}
	removed, err := s.DeleteExpiredWebAuthnChallenges(ctx, now.Add(2*time.Hour))
	mustNoErr(t, "cleanup expired challenges", err)
	if removed < 1 {
		t.Fatalf("expected at least one expired challenge to be cleaned up, removed %d", removed)
	}

	// --- credential lifecycle -------------------------------------------------
	input := WebAuthnCredentialInput{
		UserID:       user.ID,
		CredentialID: "cred-one",
		PublicKey:    "cHVibGljLWtleS0x",
		Alg:          webauthn.AlgES256,
		AAGUID:       "00000000-0000-0000-0000-000000000000",
		SignCount:    0,
		Name:         "YubiKey 5",
		Transports:   []string{"usb", "nfc"},
		Now:          now,
	}
	credential, err := s.CreateWebAuthnCredential(ctx, input)
	mustNoErr(t, "create webauthn credential", err)
	if credential.ID == "" || credential.UserID != user.ID || credential.CredentialID != "cred-one" ||
		credential.Alg != webauthn.AlgES256 || credential.SignCount != 0 || credential.Name != "YubiKey 5" ||
		len(credential.Transports) != 2 || credential.AAGUID == "" || credential.RevokedAt != nil {
		t.Fatalf("unexpected created credential: %+v", credential)
	}
	listed, err := s.ListWebAuthnCredentials(ctx, user.ID)
	mustNoErr(t, "list webauthn credentials", err)
	if len(listed) != 1 || listed[0].CredentialID != "cred-one" {
		t.Fatalf("unexpected credential list: %+v", listed)
	}
	found, err := s.FindWebAuthnCredentialByCredentialID(ctx, "cred-one")
	mustNoErr(t, "find webauthn credential", err)
	if found.ID != credential.ID {
		t.Fatalf("found wrong credential: %+v", found)
	}
	// Duplicate active credential is rejected, both for the same user and for
	// another account.
	if _, err := s.CreateWebAuthnCredential(ctx, input); !errors.Is(err, ErrWebAuthnCredentialExists) {
		t.Fatalf("duplicate active credential must be rejected, got %v", err)
	}
	otherInput := input
	otherInput.UserID = other.ID
	if _, err := s.CreateWebAuthnCredential(ctx, otherInput); !errors.Is(err, ErrWebAuthnCredentialExists) {
		t.Fatalf("credential id owned by another account must be rejected, got %v", err)
	}

	// Signature counter updates are monotonic and reject rollback/replay.
	updated, err := s.UpdateWebAuthnCredentialUsage(ctx, "cred-one", 0, now.Add(time.Second))
	mustNoErr(t, "zero to zero counter", err)
	if !updated {
		t.Fatal("0 -> 0 counter update must succeed")
	}
	updated, err = s.UpdateWebAuthnCredentialUsage(ctx, "cred-one", 5, now.Add(2*time.Second))
	mustNoErr(t, "zero to five counter", err)
	if !updated {
		t.Fatal("0 -> 5 counter update must succeed")
	}
	for _, stale := range []int64{4, 5, 0} {
		updated, err = s.UpdateWebAuthnCredentialUsage(ctx, "cred-one", stale, now.Add(3*time.Second))
		mustNoErr(t, "stale counter update", err)
		if updated {
			t.Fatalf("counter rollback/replay to %d must be rejected", stale)
		}
	}
	updated, err = s.UpdateWebAuthnCredentialUsage(ctx, "cred-one", 6, now.Add(4*time.Second))
	mustNoErr(t, "advance counter", err)
	if !updated {
		t.Fatal("5 -> 6 counter update must succeed")
	}
	found, err = s.FindWebAuthnCredentialByCredentialID(ctx, "cred-one")
	mustNoErr(t, "find after usage", err)
	if found.SignCount != 6 || found.LastUsedAt == nil {
		t.Fatalf("counter/last-used not persisted: %+v", found)
	}

	// Revocation: only the owner can revoke; revoked credentials disappear and
	// cannot be used or advanced.
	changed, err := s.RevokeWebAuthnCredential(ctx, other.ID, "cred-one", now)
	mustNoErr(t, "cross-account revoke", err)
	if changed {
		t.Fatal("another account must not revoke the credential")
	}
	changed, err = s.RevokeWebAuthnCredential(ctx, user.ID, credential.ID, now)
	mustNoErr(t, "revoke by stored id", err)
	if !changed {
		t.Fatal("owner revoke must succeed")
	}
	if _, err := s.FindWebAuthnCredentialByCredentialID(ctx, "cred-one"); !errors.Is(err, ErrWebAuthnCredentialNotFound) {
		t.Fatalf("revoked credential must not be found, got %v", err)
	}
	if listed, _ := s.ListWebAuthnCredentials(ctx, user.ID); len(listed) != 0 {
		t.Fatalf("revoked credential must not be listed: %+v", listed)
	}
	updated, err = s.UpdateWebAuthnCredentialUsage(ctx, "cred-one", 9, now)
	mustNoErr(t, "usage on revoked credential", err)
	if updated {
		t.Fatal("revoked credential must not accept usage updates")
	}
	changed, err = s.RevokeWebAuthnCredential(ctx, user.ID, credential.ID, now)
	mustNoErr(t, "second revoke", err)
	if changed {
		t.Fatal("revoking an already revoked credential must report no change")
	}

	// Re-registering the same authenticator revives the row with fresh key
	// material and a reset counter.
	reviveInput := input
	reviveInput.PublicKey = "bmV3LWtleQ"
	reviveInput.SignCount = 0
	reviveInput.Name = "YubiKey 5 (re-registered)"
	reviveInput.Now = now.Add(time.Minute)
	revived, err := s.CreateWebAuthnCredential(ctx, reviveInput)
	mustNoErr(t, "revive credential", err)
	if revived.ID != credential.ID || revived.RevokedAt != nil || revived.PublicKey != "bmV3LWtleQ" ||
		revived.Name != "YubiKey 5 (re-registered)" || revived.SignCount != 0 {
		t.Fatalf("unexpected revived credential: %+v", revived)
	}

	// A second credential can coexist; revoking all clears the account.
	secondInput := input
	secondInput.CredentialID = "cred-two"
	secondInput.Name = "Windows Hello"
	if _, err := s.CreateWebAuthnCredential(ctx, secondInput); err != nil {
		t.Fatalf("create second credential: %v", err)
	}
	if listed, _ := s.ListWebAuthnCredentials(ctx, user.ID); len(listed) != 2 {
		t.Fatalf("expected two active credentials, got %d", len(listed))
	}
	revoked, err := s.RevokeAllWebAuthnCredentials(ctx, user.ID, now.Add(2*time.Minute))
	mustNoErr(t, "revoke all credentials", err)
	if revoked != 2 {
		t.Fatalf("expected 2 revoked credentials, got %d", revoked)
	}
	if listed, _ := s.ListWebAuthnCredentials(ctx, user.ID); len(listed) != 0 {
		t.Fatalf("expected no active credentials after revoke-all, got %d", len(listed))
	}
}

func TestIntegrationAgentMTLSBinding(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC().Truncate(time.Second)
	admin := integrationUser(t, ctx, s, "mtls-admin", "admin")
	fingerprintA := "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	fingerprintB := "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"

	createAgent := func(name, fingerprint string) (Agent, string) {
		t.Helper()
		code := "code-" + name
		agent, err := s.CreateAgentWithOptions(ctx, AgentCreateInput{
			Name:                   name,
			CreatedBy:              admin.Name,
			OwnerUserID:            admin.ID,
			RegistrationCodeHash:   auth.HashToken(code),
			RegistrationCodePrefix: "rhreg_" + name,
			RegistrationExpiresAt:  now.Add(time.Hour),
			MTLSFingerprint:        fingerprint,
		})
		mustNoErr(t, "create agent "+name, err)
		return agent, code
	}

	agentA, codeA := createAgent("mtls-agent-a", fingerprintA)
	if agentA.MTLSFingerprint != fingerprintA {
		t.Fatalf("pre-bound fingerprint not stored: %+v", agentA)
	}
	// A second active agent cannot be pre-bound to the same certificate.
	if _, err := s.CreateAgentWithOptions(ctx, AgentCreateInput{
		Name: "mtls-agent-dup", CreatedBy: admin.Name,
		RegistrationCodeHash: auth.HashToken("code-dup"), RegistrationCodePrefix: "rhreg_dup",
		RegistrationExpiresAt: now.Add(time.Hour), MTLSFingerprint: fingerprintA,
	}); !errors.Is(err, ErrAgentMTLSFingerprintInUse) {
		t.Fatalf("expected ErrAgentMTLSFingerprintInUse, got %v", err)
	}
	// Registering binds the presented certificate metadata.
	registered, err := s.RegisterAgentWithRoots(ctx, auth.HashToken(codeA), auth.HashToken("token-a"), "rha_a", nil, now)
	mustNoErr(t, "register agent A", err)
	bound, err := s.BindAgentMTLS(ctx, registered.ID, fingerprintA, "CN=agent-a,O=RenameHub", []string{"DNS:agent-a.test", "IP:10.0.0.5"}, now)
	mustNoErr(t, "bind agent A", err)
	if bound.MTLSFingerprint != fingerprintA || bound.MTLSSubject != "CN=agent-a,O=RenameHub" ||
		len(bound.MTLSSAN) != 2 || bound.MTLSBoundAt == nil {
		t.Fatalf("unexpected bound agent: %+v", bound)
	}
	fetched, err := s.FindAgentByID(ctx, registered.ID)
	mustNoErr(t, "find bound agent", err)
	if fetched.MTLSFingerprint != fingerprintA || len(fetched.MTLSSAN) != 2 {
		t.Fatalf("mtls binding not persisted: %+v", fetched)
	}
	// Another agent cannot bind the same certificate while A is active.
	agentB, codeB := createAgent("mtls-agent-b", "")
	if _, err := s.BindAgentMTLS(ctx, agentB.ID, fingerprintA, "CN=agent-a", nil, now); !errors.Is(err, ErrAgentMTLSFingerprintInUse) {
		t.Fatalf("expected ErrAgentMTLSFingerprintInUse when binding to another agent, got %v", err)
	}
	// A fresh certificate can be bound, and cleared again.
	registeredB, err := s.RegisterAgentWithRoots(ctx, auth.HashToken(codeB), auth.HashToken("token-b"), "rha_b", nil, now)
	mustNoErr(t, "register agent B", err)
	if _, err := s.BindAgentMTLS(ctx, registeredB.ID, fingerprintB, "CN=agent-b", nil, now); err != nil {
		t.Fatalf("bind agent B: %v", err)
	}
	cleared, err := s.ClearAgentMTLS(ctx, registeredB.ID)
	mustNoErr(t, "clear agent B", err)
	if cleared.MTLSFingerprint != "" || cleared.MTLSSubject != "" || len(cleared.MTLSSAN) != 0 || cleared.MTLSBoundAt != nil {
		t.Fatalf("mtls binding not cleared: %+v", cleared)
	}
	// Revoking A frees the certificate for re-registration under a new agent.
	if _, _, err := s.RevokeAgent(ctx, registered.ID, admin.Name, now); err != nil {
		t.Fatalf("revoke agent A: %v", err)
	}
	replacement, _ := createAgent("mtls-agent-c", fingerprintA)
	registeredC, err := s.RegisterAgentWithRoots(ctx, auth.HashToken("code-mtls-agent-c"), auth.HashToken("token-c"), "rha_c", nil, now)
	mustNoErr(t, "register agent C", err)
	if _, err := s.BindAgentMTLS(ctx, registeredC.ID, fingerprintA, "CN=agent-a", nil, now); err != nil {
		t.Fatalf("re-bind certificate after revoke: %v", err)
	}
	if replacement.ID == "" {
		t.Fatal("replacement agent was not created")
	}
}

func TestIntegrationResumableTasksForReconnect(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC().Truncate(time.Second)
	admin := integrationUser(t, ctx, s, "task-admin", "admin")
	createAgent := func(name string) (Agent, string) {
		t.Helper()
		code := "code-" + name
		agent, err := s.CreateAgentWithOptions(ctx, AgentCreateInput{
			Name: name, CreatedBy: admin.Name,
			RegistrationCodeHash: auth.HashToken(code), RegistrationCodePrefix: "rhreg_" + name,
			RegistrationExpiresAt: now.Add(time.Hour),
		})
		mustNoErr(t, "create agent "+name, err)
		registered, err := s.RegisterAgentWithRoots(ctx, auth.HashToken(code), auth.HashToken("token-"+name), "rha_"+name, nil, now)
		mustNoErr(t, "register agent "+name, err)
		return agent, registered.ID
	}
	agentA, _ := createAgent("resume-agent-a")
	_, agentBID := createAgent("resume-agent-b")

	createTask := func(title, agentID string) Task {
		t.Helper()
		task, _, err := s.CreateTask(ctx, TaskInput{
			Title: title, Payload: []byte(`{}`), Priority: 50,
			AgentID: agentID, RequestedBy: admin.Name, RequestedByID: admin.ID, Now: now,
		})
		mustNoErr(t, "create task "+title, err)
		return task
	}
	first := createTask("first", agentA.ID)
	second := createTask("second", "")
	third := createTask("third", agentA.ID)

	// Claim first (assigned) and second (unassigned) for agent A.
	claimedFirst, ok, err := s.ClaimTask(ctx, first.ID, agentA.ID, now)
	mustNoErr(t, "claim first", err)
	if !ok {
		t.Fatal("first task should be claimable")
	}
	claimedSecond, ok, err := s.ClaimTask(ctx, second.ID, agentA.ID, now.Add(time.Second))
	mustNoErr(t, "claim second", err)
	if !ok {
		t.Fatal("second task should be claimable")
	}
	// Agent B cannot claim a task assigned to agent A.
	if _, ok, err := s.ClaimTask(ctx, third.ID, agentBID, now); err != nil || ok {
		t.Fatalf("agent B must not claim agent A's task (ok=%v err=%v)", ok, err)
	}

	resumable, err := s.ListResumableTasksForAgent(ctx, agentA.ID, 10)
	mustNoErr(t, "list resumable", err)
	if len(resumable) != 2 || resumable[0].ID != claimedFirst.ID || resumable[1].ID != claimedSecond.ID {
		t.Fatalf("unexpected resumable tasks (oldest claim first): %+v", resumable)
	}
	if other, _ := s.ListResumableTasksForAgent(ctx, agentBID, 10); len(other) != 0 {
		t.Fatalf("agent B must not see agent A's in-flight tasks: %+v", other)
	}

	// Finished and cancelled tasks are no longer resumable.
	if _, err := s.FinishTask(ctx, claimedFirst.ID, agentA.ID, TaskStatusCompleted, "done", []byte(`{"renamed":1}`), "", now.Add(2*time.Second)); err != nil {
		t.Fatalf("finish first: %v", err)
	}
	resumable, _ = s.ListResumableTasksForAgent(ctx, agentA.ID, 10)
	if len(resumable) != 1 || resumable[0].ID != claimedSecond.ID {
		t.Fatalf("finished task must not be resumable: %+v", resumable)
	}
	if _, _, err := s.CancelTask(ctx, claimedSecond.ID, admin.Name, now.Add(3*time.Second)); err != nil {
		t.Fatalf("cancel second: %v", err)
	}
	resumable, _ = s.ListResumableTasksForAgent(ctx, agentA.ID, 10)
	if len(resumable) != 0 {
		t.Fatalf("cancelled task must not be resumable: %+v", resumable)
	}
}

// snapshotRestoreTables captures the current metadata in the same shape the
// backup handler produces, filtered to the tables RestoreMetadata accepts.
func snapshotRestoreTables(t *testing.T, ctx context.Context, s *Store) map[string]json.RawMessage {
	t.Helper()
	snapshots, err := s.SnapshotMetadata(ctx)
	mustNoErr(t, "snapshot metadata", err)
	allowed := map[string]bool{}
	for _, table := range restoreInsertOrder {
		allowed[table] = true
	}
	tables := make(map[string]json.RawMessage, len(snapshots))
	for _, snapshot := range snapshots {
		if allowed[snapshot.Name] {
			tables[snapshot.Name] = json.RawMessage(snapshot.Rows)
		}
	}
	return tables
}

// stripJSONColumns removes keys from every row of a table's JSON rows, used to
// simulate backups produced by an older schema.
func stripJSONColumns(t *testing.T, raw json.RawMessage, columns ...string) json.RawMessage {
	t.Helper()
	var rows []map[string]json.RawMessage
	if err := json.Unmarshal(raw, &rows); err != nil {
		t.Fatalf("decode table rows: %v", err)
	}
	for index := range rows {
		for _, column := range columns {
			delete(rows[index], column)
		}
	}
	encoded, err := json.Marshal(rows)
	if err != nil {
		t.Fatalf("encode table rows: %v", err)
	}
	return encoded
}

// TestIntegrationRestoreRollbackAndLegacyBackupDefaults covers the two
// cross-schema restore cases: an incompatible backup fails atomically and
// rolls back, while a backup from the previous release (missing the columns
// added in round 3) is still restorable thanks to injected column defaults.
func TestIntegrationRestoreRollbackAndLegacyBackupDefaults(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC().Truncate(time.Second)
	admin := integrationUser(t, ctx, s, "restore-admin", "admin")
	operator := integrationUser(t, ctx, s, "restore-operator", "operator")
	adminTokenHash := auth.HashToken("restore-admin-session")
	mustNoErr(t, "create admin session", s.CreateSession(ctx, admin.ID, adminTokenHash, now.Add(time.Hour), "127.0.0.1", "test"))

	// Seed an agent, a session and a WebAuthn credential so the legacy-backup
	// test exercises every table with round-3 columns.
	agent, err := s.CreateAgentWithOptions(ctx, AgentCreateInput{
		Name: "restore-agent", CreatedBy: admin.Name, OwnerUserID: admin.ID,
		RegistrationCodeHash: auth.HashToken("restore-code"), RegistrationCodePrefix: "rhreg_restore",
		RegistrationExpiresAt: now.Add(time.Hour), MTLSFingerprint: "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
	})
	mustNoErr(t, "create restore agent", err)
	registered, err := s.RegisterAgentWithRoots(ctx, auth.HashToken("restore-code"), auth.HashToken("restore-token"), "rha_restore", nil, now)
	mustNoErr(t, "register restore agent", err)
	if _, err := s.BindAgentMTLS(ctx, registered.ID, "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc", "CN=restore-agent", []string{"DNS:restore-agent.test"}, now); err != nil {
		t.Fatalf("bind restore agent: %v", err)
	}
	operatorSessionHash := auth.HashToken("restore-operator-session")
	mustNoErr(t, "create operator session", s.CreateSession(ctx, operator.ID, operatorSessionHash, now.Add(time.Hour), "127.0.0.1", "test"))
	if _, err := s.CreateWebAuthnCredential(ctx, WebAuthnCredentialInput{
		UserID: admin.ID, CredentialID: "restore-cred", PublicKey: "cHVibGlj", Alg: webauthn.AlgES256,
		AAGUID: "00000000-0000-0000-0000-000000000000", Name: "Restore Passkey", Transports: []string{"usb"}, Now: now,
	}); err != nil {
		t.Fatalf("create restore credential: %v", err)
	}

	base := snapshotRestoreTables(t, ctx, s)

	// --- incompatible backup: users row without password_hash ---------------
	broken := map[string]json.RawMessage{}
	for name, raw := range base {
		broken[name] = raw
	}
	broken["users"] = stripJSONColumns(t, base["users"], "password_hash")
	_, err = s.RestoreMetadata(ctx, broken, adminTokenHash, now.Add(time.Minute))
	if err == nil {
		t.Fatal("restore of a backup missing a NOT NULL core column must fail")
	}
	// Nothing was committed: both accounts and both sessions are intact.
	if _, err := s.FindUserByName(ctx, "restore-admin"); err != nil {
		t.Fatalf("admin account must survive a rolled-back restore: %v", err)
	}
	if _, err := s.FindUserByName(ctx, "restore-operator"); err != nil {
		t.Fatalf("operator account must survive a rolled-back restore: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, adminTokenHash); err != nil {
		t.Fatalf("admin session must survive a rolled-back restore: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, operatorSessionHash); err != nil {
		t.Fatalf("operator session must survive a rolled-back restore: %v", err)
	}

	// --- incompatible backup: session referencing a missing user (FK) --------
	broken = map[string]json.RawMessage{}
	for name, raw := range base {
		broken[name] = raw
	}
	var sessionRows []map[string]json.RawMessage
	if err := json.Unmarshal(base["sessions"], &sessionRows); err != nil {
		t.Fatalf("decode sessions: %v", err)
	}
	sessionRows = append(sessionRows, map[string]json.RawMessage{
		"token_hash":      json.RawMessage(`"orphan-session"`),
		"user_id":         json.RawMessage(`"missing-user-id"`),
		"created_at":      json.RawMessage(`"` + now.Format(time.RFC3339) + `"`),
		"expires_at":      json.RawMessage(`"` + now.Add(time.Hour).Format(time.RFC3339) + `"`),
		"last_seen_at":    json.RawMessage(`"` + now.Format(time.RFC3339) + `"`),
		"ip":              json.RawMessage(`"127.0.0.1"`),
		"user_agent":      json.RawMessage(`"test"`),
		"organization_id": json.RawMessage(`""`),
	})
	encodedSessions, err := json.Marshal(sessionRows)
	if err != nil {
		t.Fatalf("encode sessions: %v", err)
	}
	broken["sessions"] = encodedSessions
	_, err = s.RestoreMetadata(ctx, broken, adminTokenHash, now.Add(time.Minute))
	if err == nil {
		t.Fatal("restore with a broken foreign key must fail")
	}
	// The rollback kept the original agent binding and credentials.
	fetched, err := s.FindAgentByID(ctx, agent.ID)
	mustNoErr(t, "find agent after failed restore", err)
	if fetched.MTLSFingerprint == "" || fetched.Status != AgentStatusActive {
		t.Fatalf("agent must be unchanged after a failed restore: %+v", fetched)
	}
	if credentials, _ := s.ListWebAuthnCredentials(ctx, admin.ID); len(credentials) != 1 {
		t.Fatalf("webauthn credentials must be unchanged after a failed restore: %+v", credentials)
	}

	// --- legacy backup: round-2 rows without round-3 columns -----------------
	legacy := map[string]json.RawMessage{}
	for name, raw := range base {
		legacy[name] = raw
	}
	legacy["agents"] = stripJSONColumns(t, base["agents"],
		"mtls_fingerprint", "mtls_subject", "mtls_san", "mtls_bound_at", "owner_user_id", "path_scopes", "registered_roots")
	legacy["sessions"] = stripJSONColumns(t, base["sessions"], "organization_id")
	legacy["webauthn_credentials"] = stripJSONColumns(t, base["webauthn_credentials"], "alg", "aaguid")
	// Restore as a fresh state: remove the agent and credential rows first so
	// the restore has to recreate them from the legacy document.
	if _, _, err := s.RevokeAgent(ctx, agent.ID, admin.Name, now); err != nil {
		t.Fatalf("revoke agent before legacy restore: %v", err)
	}
	result, err := s.RestoreMetadata(ctx, legacy, adminTokenHash, now.Add(2*time.Minute))
	if err != nil {
		t.Fatalf("legacy backup without round-3 columns must still restore: %v", err)
	}
	if !result.AuditChainPreserved || !result.PreservedSession {
		t.Fatalf("unexpected restore result: %+v", result)
	}
	restoredAgent, err := s.FindAgentByID(ctx, agent.ID)
	mustNoErr(t, "find restored agent", err)
	if restoredAgent.MTLSFingerprint != "" || restoredAgent.MTLSSubject != "" || len(restoredAgent.MTLSSAN) != 0 ||
		restoredAgent.MTLSBoundAt != nil || restoredAgent.OwnerUserID != "" || len(restoredAgent.PathScopes) != 0 {
		t.Fatalf("legacy agent rows should restore with empty defaults: %+v", restoredAgent)
	}
	restoredCredentials, err := s.ListWebAuthnCredentials(ctx, admin.ID)
	mustNoErr(t, "list restored credentials", err)
	if len(restoredCredentials) != 1 || restoredCredentials[0].Alg != 0 || restoredCredentials[0].AAGUID != "" {
		t.Fatalf("legacy webauthn rows should restore with zero defaults: %+v", restoredCredentials)
	}
	if _, err := s.FindSessionUser(ctx, adminTokenHash); err != nil {
		t.Fatalf("preserved admin session missing after legacy restore: %v", err)
	}
	// The audit chain was not modified by any restore attempt.
	verify, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit chain", err)
	if !verify.Valid {
		t.Fatalf("audit chain must stay valid: %+v", verify)
	}
}
