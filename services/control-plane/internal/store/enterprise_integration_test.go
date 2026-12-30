package store

import (
	"context"
	"errors"
	"strings"
	"testing"
	"time"

	"renamehub.local/control-plane/internal/approval"
	"renamehub.local/control-plane/internal/auth"
)

func integrationUser(t *testing.T, ctx context.Context, s *Store, name, role string) User {
	t.Helper()
	user, err := s.CreateUser(ctx, name, name, role, "integration-hash")
	if err != nil {
		t.Fatalf("create user %s: %v", name, err)
	}
	return user
}

func mustNoErr(t *testing.T, label string, err error) {
	t.Helper()
	if err != nil {
		t.Fatalf("%s: %v", label, err)
	}
}

// TestIntegrationEnterpriseMetadata exercises the new PostgreSQL schema and
// store methods end to end: idempotent migrations, organizations, scopes,
// agents, approvals, license, catalog versions, tasks, MFA, providers and
// organization-scoped audit.
func TestIntegrationEnterpriseMetadata(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	// Migration must be safe to run twice.
	mustNoErr(t, "migrate again", s.Migrate(ctx))

	now := time.Date(2026, 12, 30, 8, 0, 0, 0, time.UTC)
	admin := integrationUser(t, ctx, s, "admin", "admin")
	operator := integrationUser(t, ctx, s, "operator", "operator")
	operatorB := integrationUser(t, ctx, s, "operatorb", "operator")
	auditor := integrationUser(t, ctx, s, "auditor", "auditor")

	// ---------------- organizations ----------------
	orgA, err := s.CreateOrganization(ctx, "Acme Corp", "acme", "tenant A", OrganizationKindCompany, "", "admin")
	mustNoErr(t, "create org A", err)
	if orgA.ID == "" || orgA.MemberCount != 0 || orgA.Kind != OrganizationKindCompany {
		t.Fatalf("unexpected organization: %+v", orgA)
	}
	if _, err := s.CreateOrganization(ctx, "acme corp", "acme2", "", OrganizationKindCompany, "", "admin"); !errors.Is(err, ErrOrganizationExists) {
		t.Fatalf("expected duplicate organization error, got %v", err)
	}
	orgB, err := s.CreateOrganization(ctx, "Beta Dept", "beta", "", OrganizationKindDepartment, orgA.ID, "admin")
	mustNoErr(t, "create org B", err)
	if orgB.ParentID != orgA.ID {
		t.Fatalf("parent mismatch: %+v", orgB)
	}
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, operator.ID, OrgRoleAdmin, "admin", now); err != nil {
		t.Fatalf("add org admin: %v", err)
	}
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, operator.ID, OrgRoleMember, "admin", now); !errors.Is(err, ErrOrganizationMemberExists) {
		t.Fatalf("expected duplicate member error, got %v", err)
	}
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, operatorB.ID, OrgRoleMember, "admin", now); err != nil {
		t.Fatalf("add member: %v", err)
	}
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, "user-missing", OrgRoleMember, "admin", now); !errors.Is(err, ErrUserNotFound) {
		t.Fatalf("expected ErrUserNotFound for missing user, got %v", err)
	}
	members, err := s.ListOrganizationMembers(ctx, orgA.ID)
	mustNoErr(t, "list members", err)
	if len(members) != 2 || members[0].UserName == "" || members[0].GlobalRole == "" {
		t.Fatalf("unexpected members: %+v", members)
	}
	found, err := s.FindOrganization(ctx, orgA.ID)
	mustNoErr(t, "find org", err)
	if found.MemberCount != 2 {
		t.Fatalf("member count = %d, want 2", found.MemberCount)
	}
	allOrgs, err := s.ListOrganizations(ctx, nil, "")
	mustNoErr(t, "list all orgs", err)
	if len(allOrgs) != 2 {
		t.Fatalf("expected 2 orgs, got %d", len(allOrgs))
	}
	visibleOrgs, err := s.ListOrganizations(ctx, []string{orgA.ID}, "")
	mustNoErr(t, "list visible orgs", err)
	if len(visibleOrgs) != 1 || visibleOrgs[0].ID != orgA.ID {
		t.Fatalf("org visibility filter failed: %+v", visibleOrgs)
	}
	projects, err := s.ListOrganizations(ctx, nil, OrganizationKindProject)
	mustNoErr(t, "list projects", err)
	if len(projects) != 0 {
		t.Fatalf("expected no projects, got %+v", projects)
	}
	ids, err := s.ListUserOrganizationIDs(ctx, operator.ID)
	mustNoErr(t, "list user org ids", err)
	if len(ids) != 1 || ids[0] != orgA.ID {
		t.Fatalf("user org ids mismatch: %v", ids)
	}
	// Last org_admin cannot be removed; with a second org_admin it can.
	if _, err := s.RemoveOrganizationMember(ctx, orgA.ID, operator.ID); !errors.Is(err, ErrLastOrgAdmin) {
		t.Fatalf("expected ErrLastOrgAdmin, got %v", err)
	}
	if _, err := s.AddOrganizationMember(ctx, orgA.ID, admin.ID, OrgRoleAdmin, "admin", now); err != nil {
		t.Fatalf("add second org admin: %v", err)
	}
	removed, err := s.RemoveOrganizationMember(ctx, orgA.ID, operator.ID)
	mustNoErr(t, "remove org admin", err)
	if !removed {
		t.Fatal("member removal reported false")
	}
	if _, err := s.RemoveOrganizationMember(ctx, orgA.ID, operator.ID); !errors.Is(err, ErrOrganizationMemberNotFound) {
		t.Fatalf("expected member not found, got %v", err)
	}

	// ---------------- path scopes + agents ----------------
	mustNoErr(t, "set scopes", s.SetUserPathScopes(ctx, operator.ID, []string{`D:\Data`, `/srv/rename`}, "admin", now))
	scopes, err := s.GetUserPathScopes(ctx, operator.ID)
	mustNoErr(t, "get scopes", err)
	if len(scopes) != 2 || scopes[0] != `D:\Data` || scopes[1] != `/srv/rename` {
		t.Fatalf("scopes mismatch: %v", scopes)
	}
	emptyScopes, err := s.GetUserPathScopes(ctx, auditor.ID)
	mustNoErr(t, "get empty scopes", err)
	if len(emptyScopes) != 0 {
		t.Fatalf("expected no scopes, got %v", emptyScopes)
	}
	if err := s.SetUserPathScopes(ctx, "user-missing", []string{`D:\Data`}, "admin", now); !errors.Is(err, ErrUserNotFound) {
		t.Fatalf("expected ErrUserNotFound, got %v", err)
	}

	_, codeHash, codePrefix, err := auth.NewAgentRegistrationCode()
	mustNoErr(t, "registration code", err)
	agent, err := s.CreateAgentWithOptions(ctx, AgentCreateInput{
		Name:                   "agent-win-01",
		Description:            "endpoint",
		CreatedBy:              "admin",
		OwnerUserID:            operator.ID,
		PathScopes:             []string{`D:\Data`},
		RegistrationCodeHash:   codeHash,
		RegistrationCodePrefix: codePrefix,
		RegistrationExpiresAt:  now.Add(time.Hour),
	})
	mustNoErr(t, "create agent with options", err)
	if agent.OwnerUserID != operator.ID || len(agent.PathScopes) != 1 || agent.PathScopes[0] != `D:\Data` {
		t.Fatalf("agent options not persisted: %+v", agent)
	}
	pending, err := s.FindAgentByRegistrationCodeHash(ctx, codeHash)
	mustNoErr(t, "find agent by code", err)
	if pending.ID != agent.ID {
		t.Fatalf("registration code lookup mismatch: %+v", pending)
	}
	rawToken, tokenHash, tokenPrefix, err := auth.NewAgentToken()
	mustNoErr(t, "agent token", err)
	registered, err := s.RegisterAgentWithRoots(ctx, codeHash, tokenHash, tokenPrefix, []string{`D:\Data\project`}, now)
	mustNoErr(t, "register agent with roots", err)
	if len(registered.RegisteredRoots) != 1 || registered.RegisteredRoots[0] != `D:\Data\project` {
		t.Fatalf("registered roots not persisted: %+v", registered)
	}
	byID, err := s.FindAgentByID(ctx, agent.ID)
	mustNoErr(t, "find agent by id", err)
	if byID.OwnerUserID != operator.ID || len(byID.PathScopes) != 1 || len(byID.RegisteredRoots) != 1 {
		t.Fatalf("agent extensions lost on read: %+v", byID)
	}
	byToken, err := s.FindAgentByTokenHash(ctx, auth.HashToken(rawToken))
	mustNoErr(t, "find agent by token", err)
	if byToken.ID != agent.ID {
		t.Fatalf("agent token lookup mismatch: %+v", byToken)
	}
	if _, err := s.RegisterAgentWithRoots(ctx, codeHash, tokenHash, tokenPrefix, nil, now); !errors.Is(err, ErrRegistrationCodeInvalid) {
		t.Fatalf("code reuse should fail, got %v", err)
	}

	// ---------------- approvals ----------------
	payload := []byte(`{"overwrite":true}`)
	planHash := approval.ComputePlanHash(approval.ActionHighRiskTask, `D:\Data`, payload)
	approvalInput := ApprovalInput{
		Action:         approval.ActionHighRiskTask,
		TargetPath:     `D:\Data`,
		Payload:        payload,
		OrganizationID: orgA.ID,
		Reason:         "overwrite",
		PlanHash:       planHash,
		RequestedBy:    operator.Name,
		RequestedByID:  operator.ID,
		ExpiresAt:      now.Add(time.Hour),
		Now:            now,
	}
	record, err := s.CreateApproval(ctx, approvalInput)
	mustNoErr(t, "create approval", err)
	if record.Status != approval.StatusPending || record.PlanHash != planHash || record.OrganizationID != orgA.ID {
		t.Fatalf("unexpected approval: %+v", record)
	}
	// Filtering: pending, org, visibility.
	pendingList, err := s.ListApprovals(ctx, ApprovalFilter{Status: "pending", All: true, Now: now})
	mustNoErr(t, "list pending approvals", err)
	if len(pendingList) != 1 || pendingList[0].ID != record.ID {
		t.Fatalf("pending filter failed: %+v", pendingList)
	}
	foreignList, err := s.ListApprovals(ctx, ApprovalFilter{Status: "pending", VisibleOrgIDs: []string{orgB.ID}, RequestedByID: operatorB.ID, Now: now})
	mustNoErr(t, "list foreign approvals", err)
	if len(foreignList) != 0 {
		t.Fatalf("foreign approval leaked: %+v", foreignList)
	}
	ownList, err := s.ListApprovals(ctx, ApprovalFilter{Status: "pending", VisibleOrgIDs: []string{orgA.ID}, RequestedByID: operator.ID, Now: now})
	mustNoErr(t, "list own approvals", err)
	if len(ownList) != 1 {
		t.Fatalf("own approval missing: %+v", ownList)
	}
	// Decision + second decision conflict.
	decided, err := s.DecideApproval(ctx, record.ID, approval.StatusApproved, "admin", admin.ID, "ok", now.Add(time.Minute))
	mustNoErr(t, "decide approval", err)
	if decided.Status != approval.StatusApproved || decided.DecidedBy != "admin" || decided.DecidedAt == nil {
		t.Fatalf("unexpected decided approval: %+v", decided)
	}
	if _, err := s.DecideApproval(ctx, record.ID, approval.StatusRejected, "admin", admin.ID, "", now); !errors.Is(err, ErrApprovalAlreadyDecided) {
		t.Fatalf("expected ErrApprovalAlreadyDecided, got %v", err)
	}
	if _, err := s.FindApproval(ctx, "apr_missing"); !errors.Is(err, ErrApprovalNotFound) {
		t.Fatalf("expected ErrApprovalNotFound, got %v", err)
	}
	// ConsumeApproval marks it used once.
	consumed, err := s.ConsumeApproval(ctx, record.ID, "retention_cleanup", now.Add(2*time.Minute))
	mustNoErr(t, "consume approval", err)
	if !consumed {
		t.Fatal("first consume should succeed")
	}
	consumed, err = s.ConsumeApproval(ctx, record.ID, "retention_cleanup", now.Add(2*time.Minute))
	mustNoErr(t, "consume approval again", err)
	if consumed {
		t.Fatal("second consume must not succeed")
	}

	// ---------------- license ----------------
	if _, err := s.GetLicense(ctx); !errors.Is(err, ErrLicenseNotFound) {
		t.Fatalf("expected ErrLicenseNotFound, got %v", err)
	}
	licenseDoc := []byte(`{"version":1,"license_id":"lic-int","tenant":"Acme","features":["core"]}`)
	storedLicense, err := s.SaveLicense(ctx, "lic-int", licenseDoc, true, "admin", now)
	mustNoErr(t, "save license", err)
	if storedLicense.LicenseID != "lic-int" || !storedLicense.SignatureValid {
		t.Fatalf("unexpected stored license: %+v", storedLicense)
	}
	loadedLicense, err := s.GetLicense(ctx)
	mustNoErr(t, "get license", err)
	if loadedLicense.LicenseID != "lic-int" || string(loadedLicense.Document) == "" {
		t.Fatalf("license roundtrip failed: %+v", loadedLicense)
	}

	// ---------------- catalog (rules + templates) ----------------
	rule, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindRule, Name: "Rename Rule", Description: "v1", OrganizationID: orgA.ID,
		Enabled: true, Author: operator.Name, AuthorID: operator.ID,
		Content: []byte(`{"pattern":"{name}"}`), Tags: []string{"rename"}, Now: now,
	})
	mustNoErr(t, "create rule", err)
	if rule.Version != 1 || rule.Kind != CatalogKindRule || rule.Author != operator.Name {
		t.Fatalf("unexpected rule: %+v", rule)
	}
	if _, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindRule, Name: "rename rule", OrganizationID: orgA.ID, Enabled: true,
		Author: operator.Name, Content: []byte(`{}`), Now: now,
	}); !errors.Is(err, ErrCatalogNameExists) {
		t.Fatalf("expected duplicate catalog name error, got %v", err)
	}
	// Same name in another organization is allowed.
	ruleB, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindRule, Name: "Rename Rule", OrganizationID: orgB.ID, Enabled: true,
		Author: operatorB.Name, Content: []byte(`{"pattern":"other"}`), Now: now,
	})
	mustNoErr(t, "create rule in org B", err)
	if ruleB.OrganizationID != orgB.ID {
		t.Fatalf("unexpected org B rule: %+v", ruleB)
	}
	allRules, err := s.ListCatalogItems(ctx, CatalogFilter{Kind: CatalogKindRule, All: true})
	mustNoErr(t, "list all rules", err)
	if len(allRules) != 2 {
		t.Fatalf("expected 2 rules, got %d", len(allRules))
	}
	visibleRules, err := s.ListCatalogItems(ctx, CatalogFilter{Kind: CatalogKindRule, OrgIDs: []string{orgA.ID}})
	mustNoErr(t, "list visible rules", err)
	if len(visibleRules) != 1 || visibleRules[0].ID != rule.ID {
		t.Fatalf("rule visibility filter failed: %+v", visibleRules)
	}
	disabled := false
	updatedRule, err := s.UpdateCatalogItem(ctx, CatalogKindRule, rule.ID, CatalogUpdate{
		Description: stringPointer("v2"),
		Content:     []byte(`{"pattern":"{name}_{index}"}`),
		Enabled:     &disabled,
	}, operator.Name, now.Add(time.Minute))
	mustNoErr(t, "update rule", err)
	if updatedRule.Version != 2 || updatedRule.Description != "v2" || updatedRule.Enabled {
		t.Fatalf("unexpected updated rule: %+v", updatedRule)
	}
	versions, err := s.ListCatalogVersions(ctx, CatalogKindRule, rule.ID)
	mustNoErr(t, "list rule versions", err)
	if len(versions) != 2 || versions[0].Version != 2 || versions[1].Version != 1 {
		t.Fatalf("unexpected rule versions: %+v", versions)
	}
	disabledFilter := false
	disabledRules, err := s.ListCatalogItems(ctx, CatalogFilter{Kind: CatalogKindRule, All: true, Enabled: &disabledFilter})
	mustNoErr(t, "list disabled rules", err)
	if len(disabledRules) != 1 || disabledRules[0].ID != rule.ID {
		t.Fatalf("enabled filter failed: %+v", disabledRules)
	}
	template, err := s.CreateCatalogItem(ctx, CatalogInput{
		Kind: CatalogKindTemplate, Name: "Naming Template", OrganizationID: orgA.ID, Enabled: true,
		Author: operator.Name, Content: []byte(`"{name}_{date}"`), Extra: []byte(`{"date":"YYYYMMDD"}`),
		Now: now,
	})
	mustNoErr(t, "create template", err)
	if !strings.Contains(string(template.Extra), "YYYYMMDD") {
		t.Fatalf("template extra mismatch: %s", template.Extra)
	}
	if err := s.DeleteCatalogItem(ctx, CatalogKindTemplate, template.ID); err != nil {
		t.Fatalf("delete template: %v", err)
	}
	if _, err := s.FindCatalogItem(ctx, CatalogKindTemplate, template.ID); !errors.Is(err, ErrCatalogNotFound) {
		t.Fatalf("expected ErrCatalogNotFound, got %v", err)
	}

	// ---------------- tasks ----------------
	// Approval flow for a high-risk task.
	taskApproval, err := s.CreateApproval(ctx, ApprovalInput{
		Action: approval.ActionHighRiskTask, TargetPath: `D:\Data`, Payload: payload,
		OrganizationID: orgA.ID, PlanHash: planHash, RequestedBy: operator.Name,
		RequestedByID: operator.ID, ExpiresAt: now.Add(time.Hour), Now: now,
	})
	mustNoErr(t, "create task approval", err)
	taskInput := TaskInput{
		Title: "overwrite batch", Type: "rename", Payload: payload, Priority: 80,
		AgentID: agent.ID, OrganizationID: orgA.ID, TargetPath: `D:\Data`,
		RequestedBy: operator.Name, RequestedByID: operator.ID,
		ApprovalID: taskApproval.ID, ApprovalAction: approval.ActionHighRiskTask, PlanHash: planHash,
		MaxRetries: 2, IdempotencyKey: "idem-1", Now: now,
	}
	// Pending approval is refused.
	if _, _, err := s.CreateTask(ctx, taskInput); !errors.Is(err, ErrApprovalNotApproved) {
		t.Fatalf("expected ErrApprovalNotApproved, got %v", err)
	}
	if _, err := s.DecideApproval(ctx, taskApproval.ID, approval.StatusApproved, "admin", admin.ID, "ok", now); err != nil {
		t.Fatalf("approve task approval: %v", err)
	}
	// A changed plan is refused and does not consume the approval.
	changedPlan := taskInput
	changedPlan.Payload = []byte(`{"overwrite":true,"extra":1}`)
	changedPlan.PlanHash = approval.ComputePlanHash(approval.ActionHighRiskTask, `D:\Data`, changedPlan.Payload)
	if _, _, err := s.CreateTask(ctx, changedPlan); !errors.Is(err, ErrApprovalPlanMismatch) {
		t.Fatalf("expected ErrApprovalPlanMismatch, got %v", err)
	}
	// The approved plan succeeds and consumes the approval atomically.
	task, idempotent, err := s.CreateTask(ctx, taskInput)
	mustNoErr(t, "create task", err)
	if idempotent || task.Status != TaskStatusQueued || task.ApprovalID != taskApproval.ID {
		t.Fatalf("unexpected created task: %+v idempotent=%v", task, idempotent)
	}
	usedApproval, err := s.FindApproval(ctx, taskApproval.ID)
	mustNoErr(t, "find used approval", err)
	if usedApproval.UsedAt == nil || usedApproval.UsedByTaskID != task.ID {
		t.Fatalf("approval was not consumed by the task: %+v", usedApproval)
	}
	// Reusing the approval fails.
	reuse := taskInput
	reuse.IdempotencyKey = "idem-2"
	if _, _, err := s.CreateTask(ctx, reuse); !errors.Is(err, ErrApprovalAlreadyUsed) {
		t.Fatalf("expected ErrApprovalAlreadyUsed, got %v", err)
	}
	// Idempotent replay returns the same task without a new approval check.
	replay, idempotent, err := s.CreateTask(ctx, taskInput)
	mustNoErr(t, "idempotent replay", err)
	if !idempotent || replay.ID != task.ID {
		t.Fatalf("idempotency failed: %+v idempotent=%v", replay, idempotent)
	}

	// More tasks for ordering/claiming.
	lowTask, _, err := s.CreateTask(ctx, TaskInput{
		Title: "low", Payload: []byte(`{}`), Priority: 10, RequestedBy: operator.Name,
		RequestedByID: operator.ID, MaxRetries: 1, Now: now.Add(time.Second),
	})
	mustNoErr(t, "create low task", err)
	highTask, _, err := s.CreateTask(ctx, TaskInput{
		Title: "high", Payload: []byte(`{}`), Priority: 90, RequestedBy: operator.Name,
		RequestedByID: operator.ID, MaxRetries: 3, Now: now.Add(2 * time.Second),
	})
	mustNoErr(t, "create high task", err)
	midTask, _, err := s.CreateTask(ctx, TaskInput{
		Title: "mid", Payload: []byte(`{}`), Priority: 50, RequestedBy: admin.Name,
		RequestedByID: admin.ID, OrganizationID: orgA.ID, MaxRetries: 3, Now: now.Add(3 * time.Second),
	})
	mustNoErr(t, "create mid task", err)

	// Visibility: operator (member of org A) sees global + org A tasks; a
	// non-member only sees global tasks.
	operatorTasks, err := s.ListTasks(ctx, TaskFilter{All: false, VisibleOrgIDs: []string{orgA.ID}, RequestedByID: operator.ID, Limit: 50})
	mustNoErr(t, "list operator tasks", err)
	if len(operatorTasks) != 4 {
		t.Fatalf("operator should see 4 tasks, got %d", len(operatorTasks))
	}
	foreignTasks, err := s.ListTasks(ctx, TaskFilter{All: false, VisibleOrgIDs: []string{orgB.ID}, RequestedByID: operatorB.ID, Limit: 50})
	mustNoErr(t, "list foreign tasks", err)
	if len(foreignTasks) != 2 {
		t.Fatalf("non-member should see only the 2 global tasks, got %d", len(foreignTasks))
	}
	allTasks, err := s.ListTasks(ctx, TaskFilter{All: true, Limit: 50})
	mustNoErr(t, "list all tasks", err)
	if len(allTasks) != 4 {
		t.Fatalf("expected 4 tasks, got %d", len(allTasks))
	}

	// Queue ordering: highest priority first.
	queued, err := s.ListQueuedTasksForAgent(ctx, agent.ID, 10)
	mustNoErr(t, "list queued tasks", err)
	if len(queued) != 4 || queued[0].ID != highTask.ID || queued[1].ID != task.ID ||
		queued[2].ID != midTask.ID || queued[3].ID != lowTask.ID {
		t.Fatalf("queue ordering wrong: %+v", queued)
	}
	// Claim the highest-priority task; a second claim for the same agent is
	// rejected (already claimed).
	claimed, ok, err := s.ClaimTask(ctx, highTask.ID, agent.ID, now.Add(time.Minute))
	mustNoErr(t, "claim high task", err)
	if !ok || claimed.Status != TaskStatusClaimed || claimed.AgentID != agent.ID || claimed.ClaimedAt == nil {
		t.Fatalf("unexpected claimed task: %+v ok=%v", claimed, ok)
	}
	if _, ok, err := s.ClaimTask(ctx, highTask.ID, agent.ID, now.Add(time.Minute)); err != nil || ok {
		t.Fatalf("double claim should fail: ok=%v err=%v", ok, err)
	}
	// Wrong agent cannot finish the task.
	if _, err := s.FinishTask(ctx, highTask.ID, "agt_other", TaskStatusCompleted, "", nil, "", now); !errors.Is(err, ErrTaskNotOwned) {
		t.Fatalf("expected ErrTaskNotOwned, got %v", err)
	}
	finished, err := s.FinishTask(ctx, highTask.ID, agent.ID, TaskStatusCompleted, "done", []byte(`{"ok":true}`), "", now.Add(2*time.Minute))
	mustNoErr(t, "finish high task", err)
	if finished.Status != TaskStatusCompleted || finished.Output != "done" || string(finished.Result) != `{"ok": true}` && string(finished.Result) != `{"ok":true}` {
		t.Fatalf("unexpected finished task: %+v result=%s", finished, finished.Result)
	}
	// Finishing an already finished task conflicts.
	if _, err := s.FinishTask(ctx, highTask.ID, agent.ID, TaskStatusCompleted, "", nil, "", now); !errors.Is(err, ErrTaskInvalidState) {
		t.Fatalf("expected ErrTaskInvalidState, got %v", err)
	}

	// Fail -> retry -> reclaim -> fail -> retry limit.
	if _, ok, err := s.ClaimTask(ctx, lowTask.ID, agent.ID, now.Add(3*time.Minute)); err != nil || !ok {
		t.Fatalf("claim low task: ok=%v err=%v", ok, err)
	}
	failed, err := s.FinishTask(ctx, lowTask.ID, agent.ID, TaskStatusFailed, "", nil, "disk full", now.Add(4*time.Minute))
	mustNoErr(t, "fail low task", err)
	if failed.Status != TaskStatusFailed || failed.Error != "disk full" {
		t.Fatalf("unexpected failed task: %+v", failed)
	}
	retried, err := s.RetryTask(ctx, lowTask.ID, now.Add(5*time.Minute))
	mustNoErr(t, "retry low task", err)
	if retried.Status != TaskStatusQueued || retried.RetryCount != 1 || retried.Error != "" || retried.CompletedAt != nil {
		t.Fatalf("unexpected retried task: %+v", retried)
	}
	// max_retries=1: one more failure exhausts retries.
	if _, ok, err := s.ClaimTask(ctx, lowTask.ID, agent.ID, now.Add(6*time.Minute)); err != nil || !ok {
		t.Fatalf("reclaim low task: ok=%v err=%v", ok, err)
	}
	if _, err := s.FinishTask(ctx, lowTask.ID, agent.ID, TaskStatusFailed, "", nil, "again", now.Add(7*time.Minute)); err != nil {
		t.Fatalf("fail low task again: %v", err)
	}
	if _, err := s.RetryTask(ctx, lowTask.ID, now.Add(8*time.Minute)); !errors.Is(err, ErrMaxRetriesExceeded) {
		t.Fatalf("expected ErrMaxRetriesExceeded, got %v", err)
	}
	// Retry of a non-failed task conflicts.
	if _, err := s.RetryTask(ctx, task.ID, now); !errors.Is(err, ErrTaskNotRetryable) {
		t.Fatalf("expected ErrTaskNotRetryable, got %v", err)
	}
	// Cancel queued task; idempotent; terminal task cannot be cancelled.
	cancelled, changed, err := s.CancelTask(ctx, task.ID, operator.Name, now.Add(9*time.Minute))
	mustNoErr(t, "cancel task", err)
	if !changed || cancelled.Status != TaskStatusCancelled || cancelled.CancelledBy != operator.Name || cancelled.CancelledAt == nil {
		t.Fatalf("unexpected cancelled task: %+v changed=%v", cancelled, changed)
	}
	if _, changed, err := s.CancelTask(ctx, task.ID, operator.Name, now); err != nil || changed {
		t.Fatalf("second cancel should be idempotent: changed=%v err=%v", changed, err)
	}
	if _, _, err := s.CancelTask(ctx, highTask.ID, operator.Name, now); !errors.Is(err, ErrTaskNotCancellable) {
		t.Fatalf("expected ErrTaskNotCancellable, got %v", err)
	}
	if _, err := s.FindTask(ctx, "tsk_missing"); !errors.Is(err, ErrTaskNotFound) {
		t.Fatalf("expected ErrTaskNotFound, got %v", err)
	}
	// Cancelled tasks are not claimable.
	if _, ok, err := s.ClaimTask(ctx, task.ID, agent.ID, now); err != nil || ok {
		t.Fatalf("cancelled task must not be claimable: ok=%v err=%v", ok, err)
	}
	_ = midTask

	// ---------------- MFA ----------------
	mustNoErr(t, "save mfa secret", s.SaveMFASecret(ctx, operator.ID, "JBSWY3DPEHPK3PXP", now))
	credential, err := s.GetMFACredential(ctx, operator.ID)
	mustNoErr(t, "get mfa credential", err)
	if credential.Enabled || credential.Secret != "JBSWY3DPEHPK3PXP" {
		t.Fatalf("unexpected mfa credential: %+v", credential)
	}
	mustNoErr(t, "enable mfa", s.EnableMFA(ctx, operator.ID, now))
	credential, err = s.GetMFACredential(ctx, operator.ID)
	mustNoErr(t, "get enabled mfa", err)
	if !credential.Enabled || credential.EnabledAt == nil {
		t.Fatalf("mfa not enabled: %+v", credential)
	}
	if err := s.SaveMFASecret(ctx, operator.ID, "NEWSECRET", now); !errors.Is(err, ErrMFAAlreadyEnabled) {
		t.Fatalf("expected ErrMFAAlreadyEnabled, got %v", err)
	}
	mustNoErr(t, "touch mfa", s.TouchMFALastUsed(ctx, operator.ID, now))
	mustNoErr(t, "create challenge", s.CreateMFAChallenge(ctx, "challenge-hash", operator.ID, orgA.ID, now.Add(5*time.Minute)))
	challenge, err := s.FindMFAChallenge(ctx, "challenge-hash")
	mustNoErr(t, "find challenge", err)
	if challenge.UserID != operator.ID || challenge.OrganizationID != orgA.ID {
		t.Fatalf("unexpected challenge: %+v", challenge)
	}
	mustNoErr(t, "increment attempts", s.IncrementMFAChallengeAttempts(ctx, "challenge-hash"))
	challenge, err = s.FindMFAChallenge(ctx, "challenge-hash")
	mustNoErr(t, "find challenge after increment", err)
	if challenge.Attempts != 1 {
		t.Fatalf("attempts = %d, want 1", challenge.Attempts)
	}
	mustNoErr(t, "delete challenge", s.DeleteMFAChallenge(ctx, "challenge-hash"))
	if _, err := s.FindMFAChallenge(ctx, "challenge-hash"); !errors.Is(err, ErrMFAChallengeNotFound) {
		t.Fatalf("expected ErrMFAChallengeNotFound, got %v", err)
	}
	mustNoErr(t, "disable mfa", s.DisableMFA(ctx, operator.ID))
	if _, err := s.GetMFACredential(ctx, operator.ID); !errors.Is(err, ErrMFANotFound) {
		t.Fatalf("expected ErrMFANotFound, got %v", err)
	}
	if err := s.DisableMFA(ctx, operator.ID); !errors.Is(err, ErrMFANotFound) {
		t.Fatalf("expected ErrMFANotFound on second disable, got %v", err)
	}

	// ---------------- identity providers ----------------
	oidcConfig := []byte(`{"issuer":"https://idp.example.com","client_id":"renamehub","client_secret":"secret","redirect_uri":"https://cp.example.com/cb"}`)
	provider, err := s.SaveAuthProvider(ctx, "oidc", true, oidcConfig, "admin", now)
	mustNoErr(t, "save provider", err)
	if provider.Type != "oidc" || !provider.Enabled ||
		!strings.Contains(string(provider.Config), "idp.example.com") ||
		!strings.Contains(string(provider.Config), "client_secret") {
		t.Fatalf("unexpected provider: %+v", provider)
	}
	providers, err := s.ListAuthProviders(ctx)
	mustNoErr(t, "list providers", err)
	if len(providers) != 1 {
		t.Fatalf("expected 1 provider, got %d", len(providers))
	}
	foundProvider, err := s.FindAuthProvider(ctx, "oidc")
	mustNoErr(t, "find provider", err)
	if foundProvider.Type != "oidc" {
		t.Fatalf("unexpected found provider: %+v", foundProvider)
	}
	mustNoErr(t, "delete provider", s.DeleteAuthProvider(ctx, "oidc"))
	if _, err := s.FindAuthProvider(ctx, "oidc"); !errors.Is(err, ErrAuthProviderNotFound) {
		t.Fatalf("expected ErrAuthProviderNotFound, got %v", err)
	}

	// ---------------- organization-scoped audit ----------------
	_, err = s.RecordAuditEvent(ctx, AuditEventInput{UserName: "admin", Event: "organization_created", Target: "organization:" + orgA.ID, OrganizationID: orgA.ID, IP: "127.0.0.1"})
	mustNoErr(t, "record org audit", err)
	_, err = s.RecordAuditEvent(ctx, AuditEventInput{UserName: "admin", Event: "login_success", Target: "admin", IP: "127.0.0.1"})
	mustNoErr(t, "record global audit", err)
	orgEvents, err := s.ListAuditEventsFor(ctx, AuditFilter{Limit: 50, OrganizationID: orgA.ID, All: true})
	mustNoErr(t, "list org audit", err)
	if len(orgEvents) != 1 || orgEvents[0].OrganizationID != orgA.ID || orgEvents[0].Event != "organization_created" {
		t.Fatalf("org audit filter failed: %+v", orgEvents)
	}
	visibleEvents, err := s.ListAuditEventsFor(ctx, AuditFilter{Limit: 50, VisibleOrgIDs: []string{orgB.ID}})
	mustNoErr(t, "list visible audit", err)
	if len(visibleEvents) != 1 || visibleEvents[0].Event != "login_success" {
		t.Fatalf("audit visibility filter failed: %+v", visibleEvents)
	}
	verifyResult, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit chain", err)
	if !verifyResult.Valid || verifyResult.Total != 2 {
		t.Fatalf("audit chain invalid: %+v", verifyResult)
	}

	// ---------------- metadata snapshot ----------------
	snapshots, err := s.SnapshotMetadata(ctx)
	mustNoErr(t, "snapshot metadata", err)
	byTable := make(map[string]TableSnapshot, len(snapshots))
	for _, snapshot := range snapshots {
		byTable[snapshot.Name] = snapshot
	}
	for _, table := range []string{"users", "organizations", "organization_members", "user_path_scopes", "agents", "approvals", "catalog_items", "catalog_versions", "tasks", "license_state", "retention_settings", "login_events"} {
		snapshot, ok := byTable[table]
		if !ok {
			t.Fatalf("snapshot missing table %q", table)
		}
		if snapshot.Count == 0 && table != "approvals" && table != "catalog_versions" {
			t.Fatalf("snapshot table %q unexpectedly empty", table)
		}
	}
	if byTable["users"].Count != 4 {
		t.Fatalf("users snapshot count = %d, want 4", byTable["users"].Count)
	}
}

func TestIntegrationEnterpriseBackupsRetention(t *testing.T) {
	s, ctx := openIntegrationStore(t)
	mustNoErr(t, "migrate", s.Migrate(ctx))
	now := time.Now().UTC().Truncate(time.Microsecond)
	admin := integrationUser(t, ctx, s, "admin", "admin")
	_ = admin

	// Default retention row is inserted by the migration.
	settings, err := s.GetRetention(ctx)
	mustNoErr(t, "get default retention", err)
	if settings.AuditDays != 365 || settings.BackupKeepCount != 10 || settings.CleanupEnabled {
		t.Fatalf("unexpected default retention: %+v", settings)
	}
	updated, err := s.SaveRetention(ctx, RetentionSettings{
		AuditDays: 30, SessionsDays: 10, TasksDays: 20, ApprovalsDays: 30,
		BackupsDays: 30, BackupKeepCount: 2, CleanupEnabled: true,
	}, "admin", now)
	mustNoErr(t, "save retention", err)
	if updated.UpdatedBy != "admin" || updated.TasksDays != 20 {
		t.Fatalf("unexpected saved retention: %+v", updated)
	}
	reloaded, err := s.GetRetention(ctx)
	mustNoErr(t, "reload retention", err)
	if reloaded.TasksDays != 20 || reloaded.BackupKeepCount != 2 || !reloaded.CleanupEnabled {
		t.Fatalf("retention did not persist: %+v", reloaded)
	}

	// Seed rows that the cleanup should remove.
	err = s.CreateSession(ctx, admin.ID, "expired-session", now.Add(-40*24*time.Hour), "127.0.0.1", "test")
	mustNoErr(t, "create expired session", err)
	err = s.CreateSession(ctx, admin.ID, "fresh-session", now.Add(24*time.Hour), "127.0.0.1", "test")
	mustNoErr(t, "create fresh session", err)

	oldTask, _, err := s.CreateTask(ctx, TaskInput{Title: "old task", Payload: []byte(`{}`), Priority: 1, RequestedBy: "admin", MaxRetries: 1, Now: now})
	mustNoErr(t, "create old task", err)
	if _, err := s.pool.Exec(ctx, `UPDATE tasks SET status = 'completed', updated_at = $2 WHERE id = $1`, oldTask.ID, now.Add(-40*24*time.Hour)); err != nil {
		t.Fatalf("age old task: %v", err)
	}
	freshTask, _, err := s.CreateTask(ctx, TaskInput{Title: "fresh task", Payload: []byte(`{}`), Priority: 1, RequestedBy: "admin", MaxRetries: 1, Now: now})
	mustNoErr(t, "create fresh task", err)

	oldApproval, err := s.CreateApproval(ctx, ApprovalInput{
		Action: "retention_cleanup", RequestedBy: "admin", RequestedByID: admin.ID,
		ExpiresAt: now.Add(time.Hour), Now: now.Add(-40 * 24 * time.Hour),
	})
	mustNoErr(t, "create old approval", err)
	if _, err := s.DecideApproval(ctx, oldApproval.ID, approval.StatusApproved, "admin2", "user-x", "", now.Add(-40*24*time.Hour)); err != nil {
		t.Fatalf("decide old approval: %v", err)
	}
	freshApproval, err := s.CreateApproval(ctx, ApprovalInput{
		Action: "high_risk_task", RequestedBy: "admin", RequestedByID: admin.ID,
		ExpiresAt: now.Add(time.Hour), Now: now,
	})
	mustNoErr(t, "create fresh approval", err)

	// Three backup records: the two newest are kept, the oldest is removed by
	// the keep-count policy.
	backupRecords := []BackupRecord{
		{ID: "bkp_old", Filename: "old.json", SHA256: "a", SizeBytes: 1, Status: "completed", CreatedAt: now.Add(-40 * 24 * time.Hour)},
		{ID: "bkp_new1", Filename: "new1.json", SHA256: "b", SizeBytes: 1, Status: "completed", CreatedAt: now.Add(-2 * time.Hour)},
		{ID: "bkp_new2", Filename: "new2.json", SHA256: "c", SizeBytes: 1, Status: "completed", CreatedAt: now.Add(-1 * time.Hour)},
	}
	for _, record := range backupRecords {
		mustNoErr(t, "create backup record "+record.ID, s.CreateBackupRecord(ctx, record))
	}
	listed, err := s.ListBackups(ctx)
	mustNoErr(t, "list backups", err)
	if len(listed) != 3 || listed[0].ID != "bkp_new2" {
		t.Fatalf("backup ordering wrong: %+v", listed)
	}
	foundBackup, err := s.FindBackup(ctx, "bkp_old")
	mustNoErr(t, "find backup", err)
	if foundBackup.Filename != "old.json" {
		t.Fatalf("unexpected backup: %+v", foundBackup)
	}

	// Audit events are never deleted; record one before cleanup.
	_, err = s.RecordAuditEvent(ctx, AuditEventInput{UserName: "admin", Event: "backup_created", Target: "backup:bkp_old", IP: "127.0.0.1"})
	mustNoErr(t, "record audit", err)
	auditBefore, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit before cleanup", err)

	// Dry run reports counts without deleting anything.
	dryCounts, dryBackups, err := s.CleanupMetadata(ctx, reloaded, now, true)
	mustNoErr(t, "dry-run cleanup", err)
	if dryBackups != nil {
		t.Fatalf("dry-run must not return backups to delete: %+v", dryBackups)
	}
	if dryCounts.SessionsDeleted != 1 || dryCounts.TasksDeleted != 1 || dryCounts.ApprovalsDeleted != 1 || dryCounts.BackupsDeleted != 1 {
		t.Fatalf("unexpected dry-run counts: %+v", dryCounts)
	}
	// Audit events recorded during this test are fresh, so none are reported as
	// older than the policy window; they must still never be deleted.
	if dryCounts.AuditEventsOlderThanDays != 0 {
		t.Fatalf("unexpected old audit event count: %+v", dryCounts)
	}
	if _, err := s.FindTask(ctx, oldTask.ID); err != nil {
		t.Fatalf("dry-run must not delete tasks: %v", err)
	}
	if _, err := s.FindBackup(ctx, "bkp_old"); err != nil {
		t.Fatalf("dry-run must not delete backups: %v", err)
	}

	// Real cleanup removes only rows past the policy; audit and fresh rows stay.
	counts, removedBackups, err := s.CleanupMetadata(ctx, reloaded, now, false)
	mustNoErr(t, "cleanup", err)
	if counts.SessionsDeleted != 1 || counts.TasksDeleted != 1 || counts.ApprovalsDeleted != 1 || counts.BackupsDeleted != 1 {
		t.Fatalf("unexpected cleanup counts: %+v", counts)
	}
	if len(removedBackups) != 1 || removedBackups[0].ID != "bkp_old" {
		t.Fatalf("unexpected removed backups: %+v", removedBackups)
	}
	if _, err := s.FindTask(ctx, oldTask.ID); !errors.Is(err, ErrTaskNotFound) {
		t.Fatalf("old task should be deleted, got %v", err)
	}
	if _, err := s.FindTask(ctx, freshTask.ID); err != nil {
		t.Fatalf("fresh task should remain: %v", err)
	}
	if _, err := s.FindApproval(ctx, oldApproval.ID); !errors.Is(err, ErrApprovalNotFound) {
		t.Fatalf("old approval should be deleted, got %v", err)
	}
	if _, err := s.FindApproval(ctx, freshApproval.ID); err != nil {
		t.Fatalf("fresh approval should remain: %v", err)
	}
	if _, err := s.FindBackup(ctx, "bkp_old"); !errors.Is(err, ErrBackupNotFound) {
		t.Fatalf("old backup record should be deleted, got %v", err)
	}
	if _, err := s.FindBackup(ctx, "bkp_new2"); err != nil {
		t.Fatalf("new backup record should remain: %v", err)
	}
	sessions, err := s.ListSessions(ctx)
	mustNoErr(t, "list sessions after cleanup", err)
	if len(sessions) != 1 || sessions[0].TokenHash != "fresh-session" {
		t.Fatalf("unexpected sessions after cleanup: %+v", sessions)
	}
	auditAfter, err := s.VerifyAuditChain(ctx)
	mustNoErr(t, "verify audit after cleanup", err)
	if !auditAfter.Valid || auditAfter.Total != auditBefore.Total {
		t.Fatalf("audit events must be retained: before=%+v after=%+v", auditBefore, auditAfter)
	}
}

func stringPointer(value string) *string { return &value }
