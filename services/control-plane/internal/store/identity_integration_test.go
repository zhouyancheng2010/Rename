package store

import (
	"context"
	"encoding/json"
	"errors"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/auth"
)

func TestIntegrationSSOStatesAndExchangeCodes(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC()

	// OIDC/SAML login state: one-time, expiring.
	state := SSOState{
		StateHash:    auth.HashToken("state-1"),
		Provider:     "oidc",
		Nonce:        "nonce-1",
		CodeVerifier: "verifier-1",
		RedirectURI:  "https://cp.example.com/cb",
		ExpiresAt:    now.Add(5 * time.Minute),
		CreatedAt:    now,
	}
	mustNoErr(t, "create sso state", s.CreateSSOState(ctx, state))
	consumed, err := s.ConsumeSSOState(ctx, state.StateHash, now)
	mustNoErr(t, "consume sso state", err)
	if consumed.Provider != "oidc" || consumed.Nonce != "nonce-1" || consumed.CodeVerifier != "verifier-1" {
		t.Fatalf("unexpected consumed state: %+v", consumed)
	}
	if _, err := s.ConsumeSSOState(ctx, state.StateHash, now); !errors.Is(err, ErrSSOStateNotFound) {
		t.Fatalf("state must be single-use, got %v", err)
	}
	// Expired state cannot be consumed.
	expired := state
	expired.StateHash = auth.HashToken("state-expired")
	expired.ExpiresAt = now.Add(-time.Minute)
	mustNoErr(t, "create expired sso state", s.CreateSSOState(ctx, expired))
	if _, err := s.ConsumeSSOState(ctx, expired.StateHash, now); !errors.Is(err, ErrSSOStateNotFound) {
		t.Fatalf("expired state must not be consumable, got %v", err)
	}
	// SAML request binding fields round trip.
	samlState := SSOState{
		StateHash: auth.HashToken("relay-1"), Provider: "saml", RequestID: "_req1",
		RelayState: "relay-1", ExpiresAt: now.Add(5 * time.Minute), CreatedAt: now,
	}
	mustNoErr(t, "create saml state", s.CreateSSOState(ctx, samlState))
	consumed, err = s.ConsumeSSOState(ctx, samlState.StateHash, now)
	mustNoErr(t, "consume saml state", err)
	if consumed.RequestID != "_req1" || consumed.RelayState != "relay-1" {
		t.Fatalf("unexpected saml state: %+v", consumed)
	}

	// One-time exchange codes.
	user := integrationUser(t, ctx, s, "ssoexchange", "operator")
	code := SSOExchangeCode{
		CodeHash: auth.HashToken("rhsso_code1"), UserID: user.ID, Provider: "oidc",
		ExpiresAt: now.Add(2 * time.Minute), CreatedAt: now,
	}
	mustNoErr(t, "create exchange code", s.CreateSSOExchangeCode(ctx, code))
	exchange, err := s.ConsumeSSOExchangeCode(ctx, code.CodeHash, now)
	mustNoErr(t, "consume exchange code", err)
	if exchange.UserID != user.ID || exchange.Provider != "oidc" {
		t.Fatalf("unexpected exchange code: %+v", exchange)
	}
	if _, err := s.ConsumeSSOExchangeCode(ctx, code.CodeHash, now); !errors.Is(err, ErrSSOExchangeNotFound) {
		t.Fatalf("exchange code must be single-use, got %v", err)
	}
	expiredCode := code
	expiredCode.CodeHash = auth.HashToken("rhsso_expired")
	expiredCode.ExpiresAt = now.Add(-time.Second)
	mustNoErr(t, "create expired exchange code", s.CreateSSOExchangeCode(ctx, expiredCode))
	if _, err := s.ConsumeSSOExchangeCode(ctx, expiredCode.CodeHash, now); !errors.Is(err, ErrSSOExchangeNotFound) {
		t.Fatalf("expired exchange code must not be consumable, got %v", err)
	}
}

func TestIntegrationRecoveryCodesAndWebAuthnModel(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC()
	user := integrationUser(t, ctx, s, "mfarecovery", "operator")

	codes, err := auth.NewRecoveryCodes(3)
	mustNoErr(t, "generate recovery codes", err)
	hashes := make([]string, 0, len(codes))
	for _, code := range codes {
		hash, hashErr := auth.HashRecoveryCode(code)
		mustNoErr(t, "hash recovery code", hashErr)
		hashes = append(hashes, hash)
	}
	mustNoErr(t, "replace recovery codes", s.ReplaceMFARecoveryCodes(ctx, user.ID, hashes, now))
	unused, err := s.ListUnusedMFARecoveryCodeHashes(ctx, user.ID)
	mustNoErr(t, "list unused recovery codes", err)
	if len(unused) != 3 {
		t.Fatalf("expected 3 unused codes, got %d", len(unused))
	}
	total, remaining, err := s.CountMFARecoveryCodes(ctx, user.ID)
	mustNoErr(t, "count recovery codes", err)
	if total != 3 || remaining != 3 {
		t.Fatalf("unexpected counts: total=%d remaining=%d", total, remaining)
	}
	// Find the hash matching codes[0] and consume it.
	match := ""
	for _, hash := range unused {
		if auth.VerifyRecoveryCodeHash(hash, codes[0]) {
			match = hash
		}
	}
	if match == "" {
		t.Fatal("could not match generated recovery code")
	}
	consumed, err := s.ConsumeMFARecoveryCode(ctx, user.ID, match, now)
	mustNoErr(t, "consume recovery code", err)
	if !consumed {
		t.Fatal("recovery code was not consumed")
	}
	consumed, err = s.ConsumeMFARecoveryCode(ctx, user.ID, match, now)
	mustNoErr(t, "re-consume recovery code", err)
	if consumed {
		t.Fatal("recovery code must be single-use")
	}
	total, remaining, _ = s.CountMFARecoveryCodes(ctx, user.ID)
	if total != 3 || remaining != 2 {
		t.Fatalf("unexpected counts after use: total=%d remaining=%d", total, remaining)
	}
	// Replacing invalidates the previous batch.
	newCodes, err := auth.NewRecoveryCodes(2)
	mustNoErr(t, "generate replacement codes", err)
	newHashes := make([]string, 0, len(newCodes))
	for _, code := range newCodes {
		hash, hashErr := auth.HashRecoveryCode(code)
		mustNoErr(t, "hash replacement code", hashErr)
		newHashes = append(newHashes, hash)
	}
	mustNoErr(t, "replace recovery codes again", s.ReplaceMFARecoveryCodes(ctx, user.ID, newHashes, now))
	unused, _ = s.ListUnusedMFARecoveryCodeHashes(ctx, user.ID)
	if len(unused) != 2 {
		t.Fatalf("expected 2 replacement codes, got %d", len(unused))
	}
	for _, oldHash := range hashes {
		if oldHash == unused[0] || oldHash == unused[1] {
			t.Fatal("old recovery code hash survived replacement")
		}
	}
	mustNoErr(t, "delete recovery codes", s.DeleteMFARecoveryCodes(ctx, user.ID))
	total, remaining, _ = s.CountMFARecoveryCodes(ctx, user.ID)
	if total != 0 || remaining != 0 {
		t.Fatalf("recovery codes not deleted: %d/%d", total, remaining)
	}

	// WebAuthn credential model: rows persist and list (interface only).
	_, err = s.pool.Exec(ctx,
		`INSERT INTO webauthn_credentials(id, user_id, credential_id, public_key, name, transports)
		 VALUES('wa_1', $1, 'cred-1', 'pk', 'YubiKey', '["usb"]'::jsonb)`, user.ID)
	mustNoErr(t, "insert webauthn credential", err)
	credentials, err := s.ListWebAuthnCredentials(ctx, user.ID)
	mustNoErr(t, "list webauthn credentials", err)
	if len(credentials) != 1 || credentials[0].CredentialID != "cred-1" || credentials[0].Name != "YubiKey" ||
		len(credentials[0].Transports) != 1 || credentials[0].Transports[0] != "usb" {
		t.Fatalf("unexpected webauthn credentials: %+v", credentials)
	}
	// Revoked credentials are hidden.
	_, err = s.pool.Exec(ctx, `UPDATE webauthn_credentials SET revoked_at = now() WHERE id = 'wa_1'`)
	mustNoErr(t, "revoke webauthn credential", err)
	credentials, _ = s.ListWebAuthnCredentials(ctx, user.ID)
	if len(credentials) != 0 {
		t.Fatalf("revoked credentials should not be listed: %+v", credentials)
	}
}

func TestIntegrationOrganizationUpdateAndDeletePolicy(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)
	admin := integrationUser(t, ctx, s, "orgadmin", "admin")
	operator := integrationUser(t, ctx, s, "orgoperator", "operator")

	orgA, err := s.CreateOrganization(ctx, "Acme", "acme", "first", OrganizationKindCompany, "", "orgadmin")
	mustNoErr(t, "create org A", err)
	orgB, err := s.CreateOrganization(ctx, "Beta", "beta", "", OrganizationKindCompany, "", "orgadmin")
	mustNoErr(t, "create org B", err)
	orgC, err := s.CreateOrganization(ctx, "Child", "child", "", OrganizationKindDepartment, orgA.ID, "orgadmin")
	mustNoErr(t, "create org C", err)
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, operator.ID, OrgRoleMember, "orgadmin", now); err != nil {
		t.Fatalf("add member: %v", err)
	}

	// Rename and metadata update.
	newName := "Acme Renamed"
	newDescription := "renamed org"
	updated, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{Name: &newName, Description: &newDescription})
	mustNoErr(t, "rename org", err)
	if updated.Name != "Acme Renamed" || updated.Description != "renamed org" {
		t.Fatalf("rename did not apply: %+v", updated)
	}
	duplicate := "Beta"
	if _, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{Name: &duplicate}); !errors.Is(err, ErrOrganizationExists) {
		t.Fatalf("duplicate name: expected ErrOrganizationExists, got %v", err)
	}
	// Parent cycle checks: self, descendant, missing parent.
	if _, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{ParentID: &orgA.ID}); !errors.Is(err, ErrOrganizationInvalidParent) {
		t.Fatalf("self parent: expected ErrOrganizationInvalidParent, got %v", err)
	}
	if _, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{ParentID: &orgC.ID}); !errors.Is(err, ErrOrganizationInvalidParent) {
		t.Fatalf("descendant parent: expected ErrOrganizationInvalidParent, got %v", err)
	}
	missing := "org_missing"
	if _, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{ParentID: &missing}); !errors.Is(err, ErrOrganizationInvalidParent) {
		t.Fatalf("missing parent: expected ErrOrganizationInvalidParent, got %v", err)
	}
	// Moving under org B is allowed.
	moved, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{ParentID: &orgB.ID})
	mustNoErr(t, "move org A under B", err)
	if moved.ParentID != orgB.ID {
		t.Fatalf("parent not updated: %+v", moved)
	}
	// Move back to root so A has child C but no parent.
	root := ""
	if _, err := s.UpdateOrganization(ctx, orgA.ID, OrganizationUpdate{ParentID: &root}); err != nil {
		t.Fatalf("move org A to root: %v", err)
	}

	// Attach a rule, a task and a pending approval to org A.
	rule, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindRule, Name: "Org A Rule", OrganizationID: orgA.ID,
		Enabled: true, Author: "orgoperator", AuthorID: operator.ID,
		Content: []byte(`{"pattern":"x"}`), Now: now,
	})
	mustNoErr(t, "create rule", err)
	task, _, err := s.CreateTask(ctx, TaskInput{
		Title: "Org A task", Payload: []byte("{}"), OrganizationID: orgA.ID, RequestedBy: operator.Name,
		RequestedByID: operator.ID, Now: now,
	})
	mustNoErr(t, "create task", err)
	approvalRecord, err := s.CreateApproval(ctx, ApprovalInput{
		Action: "high_risk_task", OrganizationID: orgA.ID, Reason: "org A",
		RequestedBy: admin.Name, RequestedByID: admin.ID, ExpiresAt: now.Add(24 * time.Hour), Now: now,
	})
	mustNoErr(t, "create approval", err)

	usage, err := s.OrganizationUsage(ctx, orgA.ID, now)
	mustNoErr(t, "org usage", err)
	if usage.Members != 1 || usage.Children != 1 || usage.Rules != 1 || usage.Tasks != 1 ||
		usage.ActiveTasks != 1 || usage.Approvals != 1 || usage.PendingApprovals != 1 {
		t.Fatalf("unexpected org usage: %+v", usage)
	}

	// Safe-delete policy.
	if _, err := s.DeleteOrganization(ctx, orgA.ID, false, now); !errors.Is(err, ErrOrganizationInUse) {
		t.Fatalf("non-force delete in use: expected ErrOrganizationInUse, got %v", err)
	}
	if _, err := s.DeleteOrganization(ctx, orgA.ID, true, now); !errors.Is(err, ErrOrganizationHasChildren) {
		t.Fatalf("force delete with children: expected ErrOrganizationHasChildren, got %v", err)
	}
	// Move child C out, then active tasks block a forced delete.
	childRoot := ""
	if _, err := s.UpdateOrganization(ctx, orgC.ID, OrganizationUpdate{ParentID: &childRoot}); err != nil {
		t.Fatalf("reparent child: %v", err)
	}
	if _, err := s.DeleteOrganization(ctx, orgA.ID, true, now); !errors.Is(err, ErrOrganizationHasActiveTasks) {
		t.Fatalf("force delete with active task: expected ErrOrganizationHasActiveTasks, got %v", err)
	}
	// Cancel the task; pending approval blocks next.
	if _, _, err := s.CancelTask(ctx, task.ID, operator.Name, now); err != nil {
		t.Fatalf("cancel task: %v", err)
	}
	if _, err := s.DeleteOrganization(ctx, orgA.ID, true, now); !errors.Is(err, ErrOrganizationHasPendingApprovals) {
		t.Fatalf("force delete with pending approval: expected ErrOrganizationHasPendingApprovals, got %v", err)
	}
	// Reject the approval; forced delete now succeeds.
	if _, err := s.DecideApproval(ctx, approvalRecord.ID, "rejected", admin.Name, admin.ID, "not needed", now); err != nil {
		t.Fatalf("reject approval: %v", err)
	}
	deletion, err := s.DeleteOrganization(ctx, orgA.ID, true, now)
	mustNoErr(t, "force delete org A", err)
	if deletion.MembersDeleted != 1 || deletion.RulesDeleted != 1 || deletion.TemplatesDeleted != 0 {
		t.Fatalf("unexpected deletion counts: %+v", deletion)
	}
	if _, err := s.FindOrganization(ctx, orgA.ID); !errors.Is(err, ErrOrganizationNotFound) {
		t.Fatalf("deleted org still found: %v", err)
	}
	if _, err := s.FindCatalogItem(ctx, CatalogKindRule, rule.ID); err == nil {
		t.Fatal("organization rule should have been deleted")
	}
	// Historical tasks and approvals are retained.
	if _, err := s.FindTask(ctx, task.ID); err != nil {
		t.Fatalf("historical task should be retained: %v", err)
	}
	if _, err := s.FindApproval(ctx, approvalRecord.ID); err != nil {
		t.Fatalf("historical approval should be retained: %v", err)
	}
	// A clean organization can be deleted without force.
	emptyOrg, err := s.CreateOrganization(ctx, "Empty", "empty", "", OrganizationKindProject, "", "orgadmin")
	mustNoErr(t, "create empty org", err)
	if _, err := s.DeleteOrganization(ctx, emptyOrg.ID, false, now); err != nil {
		t.Fatalf("delete empty org: %v", err)
	}
	if _, err := s.DeleteOrganization(ctx, "org_missing", false, now); !errors.Is(err, ErrOrganizationNotFound) {
		t.Fatalf("delete missing org: expected ErrOrganizationNotFound, got %v", err)
	}
}

func TestIntegrationLicenseUsage(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC()
	integrationUser(t, ctx, s, "usageadmin", "admin")
	integrationUser(t, ctx, s, "usageop", "operator")

	usage, err := s.LicenseUsage(ctx)
	mustNoErr(t, "license usage users", err)
	if usage.Seats != 2 || usage.Agents != 0 || usage.Endpoints != 0 {
		t.Fatalf("unexpected usage: %+v", usage)
	}
	createAgent := func(name string, active bool) Agent {
		agent, createErr := s.CreateAgentWithOptions(ctx, AgentCreateInput{
			Name: name, CreatedBy: "usageadmin", OwnerUserID: "",
			RegistrationCodeHash: auth.HashToken("code-" + name), RegistrationCodePrefix: "rhreg_x",
			RegistrationExpiresAt: now.Add(time.Hour),
		})
		mustNoErr(t, "create agent "+name, createErr)
		if active {
			_, regErr := s.RegisterAgentWithRoots(ctx, auth.HashToken("code-"+name), auth.HashToken("token-"+name), "rha_x", nil, now)
			mustNoErr(t, "register agent "+name, regErr)
		}
		return agent
	}
	pending := createAgent("pending-agent", false)
	active := createAgent("active-agent", true)
	usage, err = s.LicenseUsage(ctx)
	mustNoErr(t, "license usage agents", err)
	if usage.Agents != 2 || usage.Endpoints != 1 {
		t.Fatalf("unexpected usage with agents: %+v", usage)
	}
	// Revoking an active agent frees both an agent slot and an endpoint slot.
	if _, changed, revokeErr := s.RevokeAgent(ctx, active.ID, "usageadmin", now); revokeErr != nil || !changed {
		t.Fatalf("revoke agent: changed=%v err=%v", changed, revokeErr)
	}
	usage, _ = s.LicenseUsage(ctx)
	if usage.Agents != 1 || usage.Endpoints != 0 {
		t.Fatalf("unexpected usage after revoke: %+v", usage)
	}
	_ = pending
}

// snapshotTables returns the restore-table map from a metadata snapshot,
// skipping login_events (which is never restored).
func snapshotTables(t *testing.T, ctx context.Context, s *Store) map[string]json.RawMessage {
	t.Helper()
	snapshots, err := s.SnapshotMetadata(ctx)
	mustNoErr(t, "snapshot metadata", err)
	restorable := map[string]bool{}
	for _, table := range restoreInsertOrder {
		restorable[table] = true
	}
	tables := map[string]json.RawMessage{}
	for _, snapshot := range snapshots {
		if !restorable[snapshot.Name] {
			continue
		}
		tables[snapshot.Name] = json.RawMessage(snapshot.Rows)
	}
	return tables
}

func TestIntegrationRestoreMetadata(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Date(2026, 12, 30, 9, 0, 0, 0, time.UTC)
	admin := integrationUser(t, ctx, s, "restoreadmin", "admin")
	operator := integrationUser(t, ctx, s, "restoreoperator", "operator")

	org, err := s.CreateOrganization(ctx, "Restore Org", "restore-org", "before", OrganizationKindCompany, "", "restoreadmin")
	mustNoErr(t, "create org", err)
	if _, err := s.AddOrganizationMember(ctx, org.ID, operator.ID, OrgRoleMember, "restoreadmin", now); err != nil {
		t.Fatalf("add member: %v", err)
	}
	rule, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindRule, Name: "Restore Rule", OrganizationID: org.ID, Enabled: true,
		Author: "restoreadmin", AuthorID: admin.ID, Content: []byte(`{"pattern":"before"}`), Now: now,
	})
	mustNoErr(t, "create rule", err)
	task, _, err := s.CreateTask(ctx, TaskInput{Title: "Restore task", Payload: []byte("{}"), OrganizationID: org.ID, RequestedBy: admin.Name, RequestedByID: admin.ID, Now: now})
	mustNoErr(t, "create task", err)
	if err := s.SaveMFASecret(ctx, admin.ID, "PLAINTEXT-SEED", now); err != nil {
		t.Fatalf("save mfa secret: %v", err)
	}
	if err := s.ReplaceMFARecoveryCodes(ctx, admin.ID, []string{"salt:hash1", "salt:hash2"}, now); err != nil {
		t.Fatalf("save recovery codes: %v", err)
	}
	if _, err := s.SaveAuthProvider(ctx, "oidc", true, []byte(`{"issuer":"https://idp.example.com","client_id":"x","redirect_uri":"https://cp/cb"}`), "restoreadmin", now); err != nil {
		t.Fatalf("save provider: %v", err)
	}
	if _, err := s.SaveRetention(ctx, DefaultRetentionSettings(), "restoreadmin", now); err != nil {
		t.Fatalf("save retention: %v", err)
	}
	approvalRecord, err := s.CreateApproval(ctx, ApprovalInput{
		Action: "other", OrganizationID: org.ID, Reason: "before restore",
		RequestedBy: admin.Name, RequestedByID: admin.ID, ExpiresAt: now.Add(24 * time.Hour), Now: now,
	})
	mustNoErr(t, "create approval", err)
	if _, err := s.RecordAuditEvent(ctx, AuditEventInput{UserName: "restoreadmin", Event: "before_backup", Target: "test", IP: "127.0.0.1"}); err != nil {
		t.Fatalf("record audit: %v", err)
	}
	// Session created before the backup (present in the snapshot).
	preRaw, preHash, err := auth.NewSessionToken()
	mustNoErr(t, "pre session token", err)
	_ = preRaw
	mustNoErr(t, "create pre session", s.CreateSession(ctx, admin.ID, preHash, now.Add(24*time.Hour), "127.0.0.1", "test"))

	tables := snapshotTables(t, ctx, s)
	chainBefore, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit before", err)
	if !chainBefore.Valid || chainBefore.Total == 0 {
		t.Fatalf("unexpected chain before restore: %+v", chainBefore)
	}

	// Mutate state after the backup: rename org, delete operator, add user,
	// change rule, create a task, add audit event, create a post-backup session.
	changedName := "Restore Org CHANGED"
	if _, err := s.UpdateOrganization(ctx, org.ID, OrganizationUpdate{Name: &changedName}); err != nil {
		t.Fatalf("rename org: %v", err)
	}
	if _, err := s.pool.Exec(ctx, `DELETE FROM organization_members WHERE organization_id = $1 AND user_id = $2`, org.ID, operator.ID); err != nil {
		t.Fatalf("remove member: %v", err)
	}
	if _, err := s.pool.Exec(ctx, `DELETE FROM users WHERE id = $1`, operator.ID); err != nil {
		t.Fatalf("delete operator: %v", err)
	}
	extra := integrationUser(t, ctx, s, "afterbackup", "operator")
	ruleAfter := "after"
	if _, err := s.UpdateCatalogItem(ctx, CatalogKindRule, rule.ID, CatalogUpdate{Name: &ruleAfter}, "restoreadmin", now); err != nil {
		t.Fatalf("update rule: %v", err)
	}
	if _, err := s.RecordAuditEvent(ctx, AuditEventInput{UserName: "restoreadmin", Event: "after_backup", Target: "test", IP: "127.0.0.1"}); err != nil {
		t.Fatalf("record audit after: %v", err)
	}
	postRaw, postHash, err := auth.NewSessionToken()
	mustNoErr(t, "post session token", err)
	_ = postRaw
	mustNoErr(t, "create post session", s.CreateSession(ctx, admin.ID, postHash, now.Add(24*time.Hour), "127.0.0.1", "test"))
	chainMid, _ := s.VerifyAuditChain(ctx)
	if chainMid.Total <= chainBefore.Total {
		t.Fatalf("expected new audit events after backup: %d -> %d", chainBefore.Total, chainMid.Total)
	}

	// Restore the pre-change snapshot, preserving the current (post) session.
	result, err := s.RestoreMetadata(ctx, tables, postHash, now.Add(time.Hour))
	mustNoErr(t, "restore metadata", err)
	if !result.AuditChainPreserved || !result.PreservedSession {
		t.Fatalf("unexpected restore result: %+v", result)
	}
	if result.Tables["users"] != 2 {
		t.Fatalf("expected 2 restored users, got %v", result.Tables["users"])
	}
	if result.Tables["tasks"] != 1 || result.Tables["approvals"] != 1 || result.Tables["catalog_items"] != 1 {
		t.Fatalf("unexpected restored table counts: %+v", result.Tables)
	}
	// Operator is back; the post-backup user is gone; org name and rule restored.
	if _, err := s.FindUserByID(ctx, operator.ID); err != nil {
		t.Fatalf("operator should be restored: %v", err)
	}
	if _, err := s.FindUserByID(ctx, extra.ID); !errors.Is(err, ErrUserNotFound) {
		t.Fatalf("post-backup user should be gone, got %v", err)
	}
	restoredOrg, err := s.FindOrganization(ctx, org.ID)
	mustNoErr(t, "find restored org", err)
	if restoredOrg.Name != "Restore Org" || restoredOrg.MemberCount != 1 {
		t.Fatalf("organization not restored: %+v", restoredOrg)
	}
	restoredRule, err := s.FindCatalogItem(ctx, CatalogKindRule, rule.ID)
	mustNoErr(t, "find restored rule", err)
	if restoredRule.Name != "Restore Rule" {
		t.Fatalf("rule not restored: %+v", restoredRule)
	}
	if _, err := s.FindTask(ctx, task.ID); err != nil {
		t.Fatalf("task not restored: %v", err)
	}
	if _, err := s.FindApproval(ctx, approvalRecord.ID); err != nil {
		t.Fatalf("approval not restored: %v", err)
	}
	credential, err := s.GetMFACredential(ctx, admin.ID)
	mustNoErr(t, "restored mfa credential", err)
	if credential.Secret != "PLAINTEXT-SEED" {
		t.Fatalf("mfa credential not restored: %+v", credential)
	}
	_, remaining, _ := s.CountMFARecoveryCodes(ctx, admin.ID)
	if remaining != 2 {
		t.Fatalf("recovery codes not restored: %d", remaining)
	}
	if provider, err := s.FindAuthProvider(ctx, "oidc"); err != nil || !provider.Enabled {
		t.Fatalf("auth provider not restored: %+v %v", provider, err)
	}
	// The current admin session survives the restore; the pre-backup session is
	// restored as well.
	if _, err := s.FindSessionUser(ctx, postHash); err != nil {
		t.Fatalf("current session was not preserved: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, preHash); err != nil {
		t.Fatalf("pre-backup session was not restored: %v", err)
	}
	// Audit chain is untouched and still valid; both events remain.
	chainAfter, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit after", err)
	if !chainAfter.Valid || chainAfter.Total != chainMid.Total {
		t.Fatalf("audit chain changed by restore: before=%+v after=%+v", chainMid, chainAfter)
	}

	// --- rollback on failure: a bad FK in organization_members must leave the
	// database untouched -------------------------------------------------------
	badTables := snapshotTables(t, ctx, s)
	badMembers := []map[string]any{{
		"organization_id": "org_missing", "user_id": admin.ID, "org_role": "member",
		"added_by": "restoreadmin", "added_at": now.Format(time.RFC3339),
	}}
	badRaw, _ := json.Marshal(badMembers)
	badTables["organization_members"] = badRaw
	if _, err := s.RestoreMetadata(ctx, badTables, postHash, now); err == nil {
		t.Fatal("restore with dangling FK should fail")
	}
	// State must be exactly what it was after the successful restore.
	if _, err := s.FindUserByID(ctx, operator.ID); err != nil {
		t.Fatalf("failed restore corrupted users: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, postHash); err != nil {
		t.Fatalf("failed restore dropped the current session: %v", err)
	}
	if _, err := s.FindOrganization(ctx, org.ID); err != nil {
		t.Fatalf("failed restore corrupted organizations: %v", err)
	}

	// --- rollback when the backup has no administrator ------------------------
	noAdminTables := snapshotTables(t, ctx, s)
	var users []map[string]any
	if err := json.Unmarshal(noAdminTables["users"], &users); err != nil {
		t.Fatalf("decode users: %v", err)
	}
	filtered := make([]map[string]any, 0, len(users))
	for _, user := range users {
		if user["role"] != "admin" {
			filtered = append(filtered, user)
		}
	}
	noAdminRaw, _ := json.Marshal(filtered)
	noAdminTables["users"] = noAdminRaw
	// Drop tables that reference the removed admin user so the insert phase
	// succeeds and the administrator check is what rejects the restore.
	for _, table := range []string{"sessions", "mfa_credentials", "mfa_recovery_codes", "webauthn_credentials"} {
		noAdminTables[table] = json.RawMessage("[]")
	}
	if _, err := s.RestoreMetadata(ctx, noAdminTables, postHash, now); !errors.Is(err, ErrRestoreNoAdmin) {
		t.Fatalf("expected ErrRestoreNoAdmin, got %v", err)
	}
	if _, err := s.FindUserByID(ctx, admin.ID); err != nil {
		t.Fatalf("no-admin restore corrupted users: %v", err)
	}
	if _, err := s.FindSessionUser(ctx, postHash); err != nil {
		t.Fatalf("no-admin restore dropped the current session: %v", err)
	}

	// --- unknown table is rejected before any change ---------------------------
	if _, err := s.RestoreMetadata(ctx, map[string]json.RawMessage{"evil": json.RawMessage("[]")}, postHash, now); !errors.Is(err, ErrRestoreInvalid) {
		t.Fatalf("expected ErrRestoreInvalid, got %v", err)
	}
}

func TestIntegrationRetentionCleanupPurgesEphemeralRows(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Date(2026, 12, 30, 10, 0, 0, 0, time.UTC)
	user := integrationUser(t, ctx, s, "cleanupuser", "operator")

	// Ephemeral rows: expired MFA challenge, expired SSO state/code, stale
	// login attempt.
	_, err := s.pool.Exec(ctx,
		`INSERT INTO mfa_challenges(token_hash, user_id, organization_id, attempts, expires_at, created_at)
		 VALUES('expired-challenge', $1, '', 0, $2, $3)`, user.ID, now.Add(-time.Hour), now.Add(-2*time.Hour))
	mustNoErr(t, "insert mfa challenge", err)
	mustNoErr(t, "insert sso state", s.CreateSSOState(ctx, SSOState{
		StateHash: "expired-state", Provider: "oidc", ExpiresAt: now.Add(-time.Hour), CreatedAt: now.Add(-2 * time.Hour),
	}))
	mustNoErr(t, "insert sso code", s.CreateSSOExchangeCode(ctx, SSOExchangeCode{
		CodeHash: "expired-code", UserID: user.ID, Provider: "oidc", ExpiresAt: now.Add(-time.Hour), CreatedAt: now.Add(-2 * time.Hour),
	}))
	_, err = s.pool.Exec(ctx,
		`INSERT INTO login_attempts(account_key, failed_count, last_failed_at, updated_at)
		 VALUES('stale-account', 3, $1, $1)`, now.Add(-90*24*time.Hour))
	mustNoErr(t, "insert login attempt", err)
	// Audit events are never deleted.
	if _, err := s.RecordAuditEvent(ctx, AuditEventInput{UserName: "cleanupuser", Event: "old_event", Target: "test", IP: "127.0.0.1"}); err != nil {
		t.Fatalf("record audit: %v", err)
	}
	_, _ = s.pool.Exec(ctx, `UPDATE login_events SET created_at = $1 WHERE event = 'old_event'`, now.Add(-400*24*time.Hour))
	// Note: the append-only trigger rejects UPDATE on login_events; that is
	// expected and the event stays with its original timestamp.
	settings := DefaultRetentionSettings()
	settings.SessionsDays = 30

	dryCounts, _, err := s.CleanupMetadata(ctx, settings, now, true)
	mustNoErr(t, "dry-run cleanup", err)
	if dryCounts.MFAChallengesDeleted != 1 || dryCounts.SSOStatesDeleted != 2 || dryCounts.LoginAttemptsDeleted != 1 {
		t.Fatalf("unexpected dry-run counts: %+v", dryCounts)
	}
	// Dry run changed nothing.
	var challenges int
	if err := s.pool.QueryRow(ctx, `SELECT count(*) FROM mfa_challenges`).Scan(&challenges); err != nil || challenges != 1 {
		t.Fatalf("dry run deleted mfa challenges: %d %v", challenges, err)
	}
	realCounts, _, err := s.CleanupMetadata(ctx, settings, now, false)
	mustNoErr(t, "real cleanup", err)
	if realCounts.MFAChallengesDeleted != 1 || realCounts.SSOStatesDeleted != 2 || realCounts.LoginAttemptsDeleted != 1 {
		t.Fatalf("unexpected real counts: %+v", realCounts)
	}
	for table, expected := range map[string]int{
		"mfa_challenges":    0,
		"sso_login_states":  0,
		"sso_exchange_codes": 0,
		"login_attempts":    0,
	} {
		var count int
		if err := s.pool.QueryRow(ctx, `SELECT count(*) FROM `+table).Scan(&count); err != nil {
			t.Fatalf("count %s: %v", table, err)
		}
		if count != expected {
			t.Fatalf("%s: expected %d rows after cleanup, got %d", table, expected, count)
		}
	}
	// Audit events remain and the chain still verifies.
	chain, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit after cleanup", err)
	if !chain.Valid || chain.Total == 0 {
		t.Fatalf("audit chain invalid after cleanup: %+v", chain)
	}
}
