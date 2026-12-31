package httpapi

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// This file implements the enterprise half of the in-memory Store test double.
// It deliberately mirrors the PostgreSQL store semantics (error sentinels,
// ordering, visibility rules) closely enough for HTTP handler tests; the real
// SQL behaviour is covered by the PostgreSQL integration tests.

func (s *fakeStore) ensureEnterprise() {
	if s.orgs == nil {
		s.orgs = map[string]store.Organization{}
	}
	if s.orgMembers == nil {
		s.orgMembers = map[string]map[string]store.OrganizationMember{}
	}
	if s.scopes == nil {
		s.scopes = map[string][]string{}
	}
	if s.approvals == nil {
		s.approvals = map[string]*store.Approval{}
	}
	if s.catalog == nil {
		s.catalog = map[string]store.CatalogItem{}
	}
	if s.catalogVersions == nil {
		s.catalogVersions = map[string][]store.CatalogVersion{}
	}
	if s.tasks == nil {
		s.tasks = map[string]*store.Task{}
	}
	if s.backups == nil {
		s.backups = map[string]store.BackupRecord{}
	}
	if s.mfa == nil {
		s.mfa = map[string]store.MFACredential{}
	}
	if s.mfaChallenges == nil {
		s.mfaChallenges = map[string]store.MFAChallenge{}
	}
	if s.providers == nil {
		s.providers = map[string]store.AuthProvider{}
	}
}

func (s *fakeStore) entNow() time.Time {
	return s.currentTime().UTC().Truncate(time.Microsecond)
}

func copyTimePointer(value *time.Time) *time.Time {
	if value == nil {
		return nil
	}
	copied := *value
	return &copied
}

func copyBytes(value []byte) []byte {
	if value == nil {
		return nil
	}
	return append([]byte(nil), value...)
}

func copyStrings(value []string) []string {
	if value == nil {
		return []string{}
	}
	return append([]string(nil), value...)
}

// ------------------------------ organizations ------------------------------

func (s *fakeStore) orgWithCount(org store.Organization) store.Organization {
	org.MemberCount = len(s.orgMembers[org.ID])
	return org
}

func (s *fakeStore) CreateOrganization(_ context.Context, name, slug, description, kind, parentID, createdBy string) (store.Organization, error) {
	s.ensureEnterprise()
	for _, existing := range s.orgs {
		if strings.EqualFold(existing.Name, name) || existing.Slug == slug {
			return store.Organization{}, store.ErrOrganizationExists
		}
	}
	org := store.Organization{
		ID:          fmt.Sprintf("org_%04d", len(s.orgOrder)+1),
		Name:        name,
		Slug:        slug,
		Description: description,
		Kind:        kind,
		ParentID:    parentID,
		CreatedBy:   createdBy,
		CreatedAt:   s.entNow(),
	}
	s.orgs[org.ID] = org
	s.orgOrder = append(s.orgOrder, org.ID)
	s.orgMembers[org.ID] = map[string]store.OrganizationMember{}
	return s.orgWithCount(org), nil
}

func (s *fakeStore) ListOrganizations(_ context.Context, orgIDs []string, kind string) ([]store.Organization, error) {
	s.ensureEnterprise()
	allowed := map[string]struct{}{}
	if orgIDs != nil {
		for _, id := range orgIDs {
			allowed[id] = struct{}{}
		}
	}
	result := make([]store.Organization, 0, len(s.orgOrder))
	for _, id := range s.orgOrder {
		org, ok := s.orgs[id]
		if !ok {
			continue
		}
		if orgIDs != nil {
			if _, ok := allowed[id]; !ok {
				continue
			}
		}
		if kind != "" && org.Kind != kind {
			continue
		}
		result = append(result, s.orgWithCount(org))
	}
	return result, nil
}

func (s *fakeStore) FindOrganization(_ context.Context, id string) (store.Organization, error) {
	s.ensureEnterprise()
	org, ok := s.orgs[id]
	if !ok {
		return store.Organization{}, store.ErrOrganizationNotFound
	}
	return s.orgWithCount(org), nil
}

func (s *fakeStore) AddOrganizationMember(_ context.Context, orgID, userID, orgRole, addedBy string, now time.Time) (store.OrganizationMember, error) {
	s.ensureEnterprise()
	if _, ok := s.orgs[orgID]; !ok {
		return store.OrganizationMember{}, store.ErrOrganizationNotFound
	}
	var user store.User
	found := false
	for _, candidate := range s.users {
		if candidate.ID == userID {
			user = candidate
			found = true
			break
		}
	}
	if !found {
		return store.OrganizationMember{}, store.ErrUserNotFound
	}
	if s.orgMembers[orgID] == nil {
		s.orgMembers[orgID] = map[string]store.OrganizationMember{}
	}
	if _, exists := s.orgMembers[orgID][userID]; exists {
		return store.OrganizationMember{}, store.ErrOrganizationMemberExists
	}
	member := store.OrganizationMember{
		OrganizationID: orgID,
		UserID:         user.ID,
		UserName:       user.Name,
		DisplayName:    user.DisplayName,
		GlobalRole:     user.Role,
		OrgRole:        orgRole,
		AddedBy:        addedBy,
		AddedAt:        now.UTC(),
	}
	s.orgMembers[orgID][userID] = member
	return member, nil
}

func (s *fakeStore) FindOrganizationMember(_ context.Context, orgID, userID string) (store.OrganizationMember, error) {
	s.ensureEnterprise()
	member, ok := s.orgMembers[orgID][userID]
	if !ok {
		return store.OrganizationMember{}, store.ErrOrganizationMemberNotFound
	}
	return member, nil
}

func (s *fakeStore) ListOrganizationMembers(_ context.Context, orgID string) ([]store.OrganizationMember, error) {
	s.ensureEnterprise()
	members := make([]store.OrganizationMember, 0, len(s.orgMembers[orgID]))
	for _, member := range s.orgMembers[orgID] {
		members = append(members, member)
	}
	sort.Slice(members, func(i, j int) bool {
		if members[i].AddedAt.Equal(members[j].AddedAt) {
			return members[i].UserID < members[j].UserID
		}
		return members[i].AddedAt.Before(members[j].AddedAt)
	})
	return members, nil
}

func (s *fakeStore) RemoveOrganizationMember(_ context.Context, orgID, userID string) (bool, error) {
	s.ensureEnterprise()
	members := s.orgMembers[orgID]
	member, ok := members[userID]
	if !ok {
		return false, store.ErrOrganizationMemberNotFound
	}
	if member.OrgRole == store.OrgRoleAdmin {
		admins := 0
		for _, candidate := range members {
			if candidate.OrgRole == store.OrgRoleAdmin {
				admins++
			}
		}
		if admins <= 1 {
			return false, store.ErrLastOrgAdmin
		}
	}
	delete(members, userID)
	return true, nil
}

func (s *fakeStore) ListUserOrganizationIDs(_ context.Context, userID string) ([]string, error) {
	s.ensureEnterprise()
	ids := make([]string, 0, 4)
	for _, orgID := range s.orgOrder {
		if _, ok := s.orgMembers[orgID][userID]; ok {
			ids = append(ids, orgID)
		}
	}
	return ids, nil
}

// --------------------------------- scopes ----------------------------------

func (s *fakeStore) GetUserPathScopes(_ context.Context, userID string) ([]string, error) {
	s.ensureEnterprise()
	return copyStrings(s.scopes[userID]), nil
}

func (s *fakeStore) SetUserPathScopes(_ context.Context, userID string, scopes []string, _ string, _ time.Time) error {
	s.ensureEnterprise()
	found := false
	for _, user := range s.users {
		if user.ID == userID {
			found = true
			break
		}
	}
	if !found {
		return store.ErrUserNotFound
	}
	s.scopes[userID] = copyStrings(scopes)
	return nil
}

// -------------------------------- approvals --------------------------------

func copyApproval(value store.Approval) store.Approval {
	copied := value
	copied.Payload = copyBytes(value.Payload)
	copied.DecidedAt = copyTimePointer(value.DecidedAt)
	copied.UsedAt = copyTimePointer(value.UsedAt)
	return copied
}

func (s *fakeStore) CreateApproval(_ context.Context, input store.ApprovalInput) (store.Approval, error) {
	s.ensureEnterprise()
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = s.entNow()
	}
	record := &store.Approval{
		ID:             fmt.Sprintf("apr_%04d", len(s.approvalOrder)+1),
		Action:         input.Action,
		TargetID:       input.TargetID,
		TargetPath:     input.TargetPath,
		Payload:        copyBytes(input.Payload),
		OrganizationID: input.OrganizationID,
		Reason:         input.Reason,
		PlanHash:       input.PlanHash,
		Status:         "pending",
		RequestedBy:    input.RequestedBy,
		RequestedByID:  input.RequestedByID,
		ExpiresAt:      input.ExpiresAt.UTC(),
		CreatedAt:      now,
	}
	s.approvals[record.ID] = record
	s.approvalOrder = append(s.approvalOrder, record.ID)
	return copyApproval(*record), nil
}

func (s *fakeStore) ListApprovals(_ context.Context, filter store.ApprovalFilter) ([]store.Approval, error) {
	s.ensureEnterprise()
	now := filter.Now.UTC()
	if now.IsZero() {
		now = s.entNow()
	}
	limit := filter.Limit
	if limit <= 0 || limit > 500 {
		limit = 100
	}
	result := make([]store.Approval, 0, limit)
	for index := len(s.approvalOrder) - 1; index >= 0 && len(result) < limit; index-- {
		record := s.approvals[s.approvalOrder[index]]
		if record == nil {
			continue
		}
		switch filter.Status {
		case "", "all":
		case "pending":
			if record.Status != "pending" || !record.ExpiresAt.After(now) {
				continue
			}
		case "expired":
			if record.Status != "pending" || record.ExpiresAt.After(now) {
				continue
			}
		default:
			if record.Status != filter.Status {
				continue
			}
		}
		if filter.OrganizationID != "" && record.OrganizationID != filter.OrganizationID {
			continue
		}
		if !filter.All {
			visible := record.OrganizationID == "" || containsString(filter.VisibleOrgIDs, record.OrganizationID) ||
				(filter.RequestedByID != "" && record.RequestedByID == filter.RequestedByID)
			if !visible {
				continue
			}
		}
		result = append(result, copyApproval(*record))
	}
	return result, nil
}

func (s *fakeStore) FindApproval(_ context.Context, id string) (store.Approval, error) {
	s.ensureEnterprise()
	record, ok := s.approvals[id]
	if !ok {
		return store.Approval{}, store.ErrApprovalNotFound
	}
	return copyApproval(*record), nil
}

func (s *fakeStore) DecideApproval(_ context.Context, id, decision, decidedBy, decidedByID, comment string, now time.Time) (store.Approval, error) {
	s.ensureEnterprise()
	record, ok := s.approvals[id]
	if !ok {
		return store.Approval{}, store.ErrApprovalNotFound
	}
	if record.Status != "pending" {
		return store.Approval{}, store.ErrApprovalAlreadyDecided
	}
	decidedAt := now.UTC()
	record.Status = decision
	record.DecidedBy = decidedBy
	record.DecidedByID = decidedByID
	record.DecidedAt = &decidedAt
	record.DecisionComment = comment
	return copyApproval(*record), nil
}

func (s *fakeStore) ConsumeApproval(_ context.Context, id, usedBy string, now time.Time) (bool, error) {
	s.ensureEnterprise()
	record, ok := s.approvals[id]
	if !ok {
		return false, nil
	}
	if record.Status != "approved" || record.UsedAt != nil || !record.ExpiresAt.After(now.UTC()) {
		return false, nil
	}
	usedAt := now.UTC()
	record.UsedAt = &usedAt
	record.UsedByTaskID = usedBy
	return true, nil
}

// --------------------------------- license ---------------------------------

func (s *fakeStore) GetLicense(context.Context) (store.StoredLicense, error) {
	if s.license == nil {
		return store.StoredLicense{}, store.ErrLicenseNotFound
	}
	copied := *s.license
	copied.Document = copyBytes(s.license.Document)
	return copied, nil
}

func (s *fakeStore) SaveLicense(_ context.Context, licenseID string, document []byte, signatureValid bool, activatedBy string, now time.Time) (store.StoredLicense, error) {
	stored := store.StoredLicense{
		LicenseID:      licenseID,
		Document:       copyBytes(document),
		SignatureValid: signatureValid,
		ActivatedAt:    now.UTC(),
		ActivatedBy:    activatedBy,
	}
	s.license = &stored
	copied := stored
	copied.Document = copyBytes(stored.Document)
	return copied, nil
}

// --------------------------------- catalog ---------------------------------

func catalogKey(kind, id string) string { return kind + "/" + id }

func copyCatalogItem(item store.CatalogItem) store.CatalogItem {
	copied := item
	copied.Content = copyBytes(item.Content)
	copied.Extra = copyBytes(item.Extra)
	copied.Tags = copyStrings(item.Tags)
	return copied
}

func copyCatalogVersion(version store.CatalogVersion) store.CatalogVersion {
	copied := version
	copied.Content = copyBytes(version.Content)
	copied.Extra = copyBytes(version.Extra)
	copied.Tags = copyStrings(version.Tags)
	return copied
}

func catalogSnapshot(item store.CatalogItem) store.CatalogVersion {
	return store.CatalogVersion{
		Kind:        item.Kind,
		ItemID:      item.ID,
		Version:     item.Version,
		Name:        item.Name,
		Description: item.Description,
		Content:     copyBytes(item.Content),
		Extra:       copyBytes(item.Extra),
		Tags:        copyStrings(item.Tags),
		Enabled:     item.Enabled,
		Author:      item.Author,
		UpdatedBy:   item.UpdatedBy,
		CreatedAt:   item.UpdatedAt,
	}
}

func (s *fakeStore) CreateCatalogItem(_ context.Context, input store.CatalogInput) (store.CatalogItem, error) {
	s.ensureEnterprise()
	for _, existing := range s.catalog {
		if existing.Kind == input.Kind && existing.OrganizationID == input.OrganizationID &&
			strings.EqualFold(existing.Name, input.Name) {
			return store.CatalogItem{}, store.ErrCatalogNameExists
		}
	}
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = s.entNow()
	}
	prefix := input.Kind
	id := fmt.Sprintf("%s_%04d", prefix, len(s.catalogOrder)+1)
	item := store.CatalogItem{
		ID:             id,
		Kind:           input.Kind,
		Name:           input.Name,
		Description:    input.Description,
		OrganizationID: input.OrganizationID,
		Version:        1,
		Enabled:        input.Enabled,
		Author:         input.Author,
		AuthorID:       input.AuthorID,
		UpdatedBy:      input.Author,
		Content:        copyBytes(input.Content),
		Extra:          copyBytes(input.Extra),
		Tags:           copyStrings(input.Tags),
		CreatedAt:      now,
		UpdatedAt:      now,
	}
	s.catalog[catalogKey(item.Kind, item.ID)] = item
	s.catalogOrder = append(s.catalogOrder, catalogKey(item.Kind, item.ID))
	s.catalogVersions[catalogKey(item.Kind, item.ID)] = []store.CatalogVersion{catalogSnapshot(item)}
	return copyCatalogItem(item), nil
}

func (s *fakeStore) ListCatalogItems(_ context.Context, filter store.CatalogFilter) ([]store.CatalogItem, error) {
	s.ensureEnterprise()
	limit := filter.Limit
	if limit <= 0 || limit > 500 {
		limit = 200
	}
	result := make([]store.CatalogItem, 0, limit)
	for _, key := range s.catalogOrder {
		item, ok := s.catalog[key]
		if !ok || item.Kind != filter.Kind {
			continue
		}
		if filter.FilterOrg != "" {
			if item.OrganizationID != filter.FilterOrg {
				continue
			}
		} else if !filter.All {
			if item.OrganizationID != "" && !containsString(filter.OrgIDs, item.OrganizationID) {
				continue
			}
		}
		if filter.Enabled != nil && item.Enabled != *filter.Enabled {
			continue
		}
		result = append(result, copyCatalogItem(item))
		if len(result) >= limit {
			break
		}
	}
	return result, nil
}

func (s *fakeStore) FindCatalogItem(_ context.Context, kind, id string) (store.CatalogItem, error) {
	s.ensureEnterprise()
	item, ok := s.catalog[catalogKey(kind, id)]
	if !ok {
		return store.CatalogItem{}, store.ErrCatalogNotFound
	}
	return copyCatalogItem(item), nil
}

func (s *fakeStore) UpdateCatalogItem(_ context.Context, kind, id string, update store.CatalogUpdate, updatedBy string, now time.Time) (store.CatalogItem, error) {
	s.ensureEnterprise()
	key := catalogKey(kind, id)
	item, ok := s.catalog[key]
	if !ok {
		return store.CatalogItem{}, store.ErrCatalogNotFound
	}
	if update.Name != nil {
		item.Name = *update.Name
	}
	if update.Description != nil {
		item.Description = *update.Description
	}
	if update.OrganizationID != nil {
		item.OrganizationID = *update.OrganizationID
	}
	if update.Enabled != nil {
		item.Enabled = *update.Enabled
	}
	if len(update.Content) > 0 {
		item.Content = copyBytes(update.Content)
	}
	if len(update.Extra) > 0 {
		item.Extra = copyBytes(update.Extra)
	}
	if update.Tags != nil {
		item.Tags = copyStrings(*update.Tags)
	}
	item.Version++
	item.UpdatedBy = updatedBy
	item.UpdatedAt = now.UTC()
	for _, existing := range s.catalog {
		if existing.Kind == kind && existing.ID != id &&
			existing.OrganizationID == item.OrganizationID && strings.EqualFold(existing.Name, item.Name) {
			return store.CatalogItem{}, store.ErrCatalogNameExists
		}
	}
	s.catalog[key] = item
	s.catalogVersions[key] = append(s.catalogVersions[key], catalogSnapshot(item))
	return copyCatalogItem(item), nil
}

func (s *fakeStore) DeleteCatalogItem(_ context.Context, kind, id string) error {
	s.ensureEnterprise()
	key := catalogKey(kind, id)
	if _, ok := s.catalog[key]; !ok {
		return store.ErrCatalogNotFound
	}
	delete(s.catalog, key)
	delete(s.catalogVersions, key)
	return nil
}

func (s *fakeStore) ListCatalogVersions(_ context.Context, kind, itemID string) ([]store.CatalogVersion, error) {
	s.ensureEnterprise()
	stored := s.catalogVersions[catalogKey(kind, itemID)]
	result := make([]store.CatalogVersion, 0, len(stored))
	for index := len(stored) - 1; index >= 0; index-- {
		result = append(result, copyCatalogVersion(stored[index]))
	}
	return result, nil
}

// ---------------------------------- tasks ----------------------------------

func copyTask(task store.Task) store.Task {
	copied := task
	copied.Payload = copyBytes(task.Payload)
	copied.RuleSnapshot = copyBytes(task.RuleSnapshot)
	copied.Result = copyBytes(task.Result)
	copied.ClaimedAt = copyTimePointer(task.ClaimedAt)
	copied.StartedAt = copyTimePointer(task.StartedAt)
	copied.CompletedAt = copyTimePointer(task.CompletedAt)
	copied.CancelledAt = copyTimePointer(task.CancelledAt)
	return copied
}

func (s *fakeStore) CreateTask(_ context.Context, input store.TaskInput) (store.Task, bool, error) {
	s.ensureEnterprise()
	now := input.Now.UTC().Truncate(time.Microsecond)
	if now.IsZero() {
		now = s.entNow()
	}
	if input.IdempotencyKey != "" {
		for _, existing := range s.tasks {
			if existing.RequestedBy == input.RequestedBy && existing.IdempotencyKey == input.IdempotencyKey {
				return copyTask(*existing), true, nil
			}
		}
	}
	if input.ApprovalID != "" {
		approval, ok := s.approvals[input.ApprovalID]
		if !ok {
			return store.Task{}, false, store.ErrApprovalNotFound
		}
		switch {
		case approval.Status != "approved":
			return store.Task{}, false, store.ErrApprovalNotApproved
		case approval.UsedAt != nil:
			return store.Task{}, false, store.ErrApprovalAlreadyUsed
		case !approval.ExpiresAt.After(now):
			return store.Task{}, false, store.ErrApprovalExpired
		case input.ApprovalAction != "" && approval.Action != input.ApprovalAction:
			return store.Task{}, false, store.ErrApprovalActionMismatch
		case approval.RequestedByID != "" && input.RequestedByID != "" && approval.RequestedByID != input.RequestedByID:
			return store.Task{}, false, store.ErrApprovalNotOwned
		case approval.RequestedByID == "" && approval.RequestedBy != input.RequestedBy:
			return store.Task{}, false, store.ErrApprovalNotOwned
		case approval.PlanHash != input.PlanHash:
			return store.Task{}, false, store.ErrApprovalPlanMismatch
		}
	}
	taskType := input.Type
	if taskType == "" {
		taskType = "general"
	}
	task := &store.Task{
		ID:             fmt.Sprintf("tsk_%04d", len(s.taskOrder)+1),
		Title:          input.Title,
		Type:           taskType,
		Payload:        copyBytes(input.Payload),
		Priority:       input.Priority,
		Status:         store.TaskStatusQueued,
		AgentID:        input.AgentID,
		OrganizationID: input.OrganizationID,
		TargetPath:     input.TargetPath,
		RuleID:         input.RuleID,
		RuleVersion:    input.RuleVersion,
		RuleSnapshot:   copyBytes(input.RuleSnapshot),
		RequestedBy:    input.RequestedBy,
		RequestedByID:  input.RequestedByID,
		ApprovalID:     input.ApprovalID,
		MaxRetries:     input.MaxRetries,
		IdempotencyKey: input.IdempotencyKey,
		CreatedAt:      now,
		UpdatedAt:      now,
	}
	if input.ApprovalID != "" {
		usedAt := now
		s.approvals[input.ApprovalID].UsedAt = &usedAt
		s.approvals[input.ApprovalID].UsedByTaskID = task.ID
	}
	s.tasks[task.ID] = task
	s.taskOrder = append(s.taskOrder, task.ID)
	return copyTask(*task), false, nil
}

func (s *fakeStore) ListTasks(_ context.Context, filter store.TaskFilter) ([]store.Task, error) {
	s.ensureEnterprise()
	limit := filter.Limit
	if limit <= 0 || limit > 10000 {
		limit = 200
	}
	result := make([]store.Task, 0, limit)
	for index := len(s.taskOrder) - 1; index >= 0 && len(result) < limit; index-- {
		task := s.tasks[s.taskOrder[index]]
		if task == nil {
			continue
		}
		if filter.Status != "" && task.Status != filter.Status {
			continue
		}
		if filter.AgentID != "" && task.AgentID != filter.AgentID {
			continue
		}
		if filter.OrganizationID != "" && task.OrganizationID != filter.OrganizationID {
			continue
		}
		if filter.Priority != nil && task.Priority != *filter.Priority {
			continue
		}
		if !filter.All {
			visible := task.OrganizationID == "" || containsString(filter.VisibleOrgIDs, task.OrganizationID) ||
				(filter.RequestedByID != "" && task.RequestedByID == filter.RequestedByID)
			if !visible {
				continue
			}
		}
		result = append(result, copyTask(*task))
	}
	return result, nil
}

func (s *fakeStore) FindTask(_ context.Context, id string) (store.Task, error) {
	s.ensureEnterprise()
	task, ok := s.tasks[id]
	if !ok {
		return store.Task{}, store.ErrTaskNotFound
	}
	return copyTask(*task), nil
}

func (s *fakeStore) ListQueuedTasksForAgent(_ context.Context, agentID string, limit int) ([]store.Task, error) {
	s.ensureEnterprise()
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	candidates := make([]store.Task, 0, len(s.tasks))
	for _, task := range s.tasks {
		if task.Status != store.TaskStatusQueued {
			continue
		}
		if task.AgentID != "" && task.AgentID != agentID {
			continue
		}
		candidates = append(candidates, copyTask(*task))
	}
	sort.Slice(candidates, func(i, j int) bool {
		if candidates[i].Priority != candidates[j].Priority {
			return candidates[i].Priority > candidates[j].Priority
		}
		if !candidates[i].CreatedAt.Equal(candidates[j].CreatedAt) {
			return candidates[i].CreatedAt.Before(candidates[j].CreatedAt)
		}
		return candidates[i].ID < candidates[j].ID
	})
	if len(candidates) > limit {
		candidates = candidates[:limit]
	}
	return candidates, nil
}

func (s *fakeStore) ClaimTask(_ context.Context, taskID, agentID string, now time.Time) (store.Task, bool, error) {
	s.ensureEnterprise()
	task, ok := s.tasks[taskID]
	if !ok || task.Status != store.TaskStatusQueued {
		return store.Task{}, false, nil
	}
	if task.AgentID != "" && task.AgentID != agentID {
		return store.Task{}, false, nil
	}
	claimedAt := now.UTC()
	task.Status = store.TaskStatusClaimed
	task.AgentID = agentID
	task.ClaimedAt = &claimedAt
	task.StartedAt = &claimedAt
	task.UpdatedAt = claimedAt
	return copyTask(*task), true, nil
}

func (s *fakeStore) FinishTask(_ context.Context, taskID, agentID, status, output string, result []byte, errMsg string, now time.Time) (store.Task, error) {
	s.ensureEnterprise()
	task, ok := s.tasks[taskID]
	if !ok {
		return store.Task{}, store.ErrTaskNotFound
	}
	if task.AgentID != agentID {
		return store.Task{}, store.ErrTaskNotOwned
	}
	if task.Status != store.TaskStatusClaimed && task.Status != store.TaskStatusRunning {
		return store.Task{}, store.ErrTaskInvalidState
	}
	completedAt := now.UTC()
	task.Status = status
	task.Output = output
	task.Result = copyBytes(result)
	task.Error = errMsg
	task.CompletedAt = &completedAt
	task.UpdatedAt = completedAt
	return copyTask(*task), nil
}

func (s *fakeStore) RetryTask(_ context.Context, id string, now time.Time) (store.Task, error) {
	s.ensureEnterprise()
	task, ok := s.tasks[id]
	if !ok {
		return store.Task{}, store.ErrTaskNotFound
	}
	if task.Status != store.TaskStatusFailed {
		return store.Task{}, store.ErrTaskNotRetryable
	}
	if task.RetryCount >= task.MaxRetries {
		return store.Task{}, store.ErrMaxRetriesExceeded
	}
	task.Status = store.TaskStatusQueued
	task.RetryCount++
	task.Error = ""
	task.Output = ""
	task.Result = nil
	task.CompletedAt = nil
	task.ClaimedAt = nil
	task.StartedAt = nil
	task.UpdatedAt = now.UTC()
	return copyTask(*task), nil
}

func (s *fakeStore) CancelTask(_ context.Context, id, cancelledBy string, now time.Time) (store.Task, bool, error) {
	s.ensureEnterprise()
	task, ok := s.tasks[id]
	if !ok {
		return store.Task{}, false, store.ErrTaskNotFound
	}
	if task.Status == store.TaskStatusCancelled {
		return copyTask(*task), false, nil
	}
	if task.Status == store.TaskStatusCompleted || task.Status == store.TaskStatusFailed {
		return store.Task{}, false, store.ErrTaskNotCancellable
	}
	cancelledAt := now.UTC()
	task.Status = store.TaskStatusCancelled
	task.CancelledAt = &cancelledAt
	task.CancelledBy = cancelledBy
	task.UpdatedAt = cancelledAt
	return copyTask(*task), true, nil
}

// ---------------------------- backups / retention --------------------------

func (s *fakeStore) CreateBackupRecord(_ context.Context, record store.BackupRecord) error {
	s.ensureEnterprise()
	if record.CreatedAt.IsZero() {
		record.CreatedAt = s.entNow()
	}
	s.backups[record.ID] = record
	s.backupOrder = append(s.backupOrder, record.ID)
	return nil
}

func (s *fakeStore) ListBackups(context.Context) ([]store.BackupRecord, error) {
	s.ensureEnterprise()
	result := make([]store.BackupRecord, 0, len(s.backupOrder))
	for index := len(s.backupOrder) - 1; index >= 0; index-- {
		if record, ok := s.backups[s.backupOrder[index]]; ok {
			result = append(result, record)
		}
	}
	return result, nil
}

func (s *fakeStore) FindBackup(_ context.Context, id string) (store.BackupRecord, error) {
	s.ensureEnterprise()
	record, ok := s.backups[id]
	if !ok {
		return store.BackupRecord{}, store.ErrBackupNotFound
	}
	return record, nil
}

func (s *fakeStore) SnapshotMetadata(context.Context) ([]store.TableSnapshot, error) {
	// Emit realistic JSON rows for the tables the handler tests inspect; the
	// PostgreSQL store produces the authoritative snapshot.
	userNames := make([]string, 0, len(s.users))
	for name := range s.users {
		userNames = append(userNames, name)
	}
	sort.Strings(userNames)
	userRows := make([]map[string]any, 0, len(userNames))
	for _, name := range userNames {
		user := s.users[name]
		userRows = append(userRows, map[string]any{
			"id":            user.ID,
			"name":          user.Name,
			"display_name":  user.DisplayName,
			"role":          user.Role,
			"password_hash": user.PasswordHash,
			"created_at":    user.CreatedAt.UTC().Format(time.RFC3339),
		})
	}
	usersJSON, _ := json.Marshal(userRows)
	taskIDs := make([]string, 0, len(s.tasks))
	for id := range s.tasks {
		taskIDs = append(taskIDs, id)
	}
	sort.Strings(taskIDs)
	taskRows := make([]map[string]any, 0, len(taskIDs))
	for _, id := range taskIDs {
		task := s.tasks[id]
		taskRows = append(taskRows, map[string]any{
			"id":              task.ID,
			"title":           task.Title,
			"type":            task.Type,
			"status":          task.Status,
			"organization_id": task.OrganizationID,
			"requested_by":    task.RequestedBy,
			"created_at":      task.CreatedAt.UTC().Format(time.RFC3339),
			"updated_at":      task.UpdatedAt.UTC().Format(time.RFC3339),
		})
	}
	tasksJSON, _ := json.Marshal(taskRows)
	return []store.TableSnapshot{
		{Name: "users", Rows: usersJSON, Count: len(userRows)},
		{Name: "tasks", Rows: tasksJSON, Count: len(taskRows)},
	}, nil
}

func (s *fakeStore) GetRetention(context.Context) (store.RetentionSettings, error) {
	if s.retention == nil {
		return store.DefaultRetentionSettings(), nil
	}
	return *s.retention, nil
}

func (s *fakeStore) SaveRetention(_ context.Context, settings store.RetentionSettings, updatedBy string, now time.Time) (store.RetentionSettings, error) {
	settings.UpdatedBy = updatedBy
	settings.UpdatedAt = now.UTC()
	copied := settings
	s.retention = &copied
	return settings, nil
}

func (s *fakeStore) CleanupMetadata(_ context.Context, _ store.RetentionSettings, _ time.Time, dryRun bool) (store.CleanupCounts, []store.BackupRecord, error) {
	counts := s.cleanupCounts
	if dryRun {
		return counts, nil, nil
	}
	return counts, s.cleanupBackups, nil
}

// ----------------------------------- MFA -----------------------------------

func (s *fakeStore) GetMFACredential(_ context.Context, userID string) (store.MFACredential, error) {
	s.ensureEnterprise()
	credential, ok := s.mfa[userID]
	if !ok {
		return store.MFACredential{}, store.ErrMFANotFound
	}
	return credential, nil
}

func (s *fakeStore) SaveMFASecret(_ context.Context, userID, secret string, now time.Time) error {
	s.ensureEnterprise()
	if existing, ok := s.mfa[userID]; ok && existing.Enabled {
		return store.ErrMFAAlreadyEnabled
	}
	s.mfa[userID] = store.MFACredential{
		UserID:    userID,
		Secret:    secret,
		Enabled:   false,
		CreatedAt: now.UTC(),
	}
	return nil
}

func (s *fakeStore) EnableMFA(_ context.Context, userID string, now time.Time) error {
	s.ensureEnterprise()
	credential, ok := s.mfa[userID]
	if !ok {
		return store.ErrMFANotFound
	}
	enabledAt := now.UTC()
	credential.Enabled = true
	credential.EnabledAt = &enabledAt
	s.mfa[userID] = credential
	return nil
}

func (s *fakeStore) DisableMFA(_ context.Context, userID string) error {
	s.ensureEnterprise()
	if _, ok := s.mfa[userID]; !ok {
		return store.ErrMFANotFound
	}
	delete(s.mfa, userID)
	return nil
}

func (s *fakeStore) TouchMFALastUsed(_ context.Context, userID string, now time.Time) error {
	s.ensureEnterprise()
	credential, ok := s.mfa[userID]
	if !ok {
		return nil
	}
	lastUsed := now.UTC()
	credential.LastUsedAt = &lastUsed
	s.mfa[userID] = credential
	return nil
}

func (s *fakeStore) CreateMFAChallenge(_ context.Context, tokenHash, userID, organizationID string, expiresAt time.Time) error {
	s.ensureEnterprise()
	s.mfaChallenges[tokenHash] = store.MFAChallenge{
		TokenHash:      tokenHash,
		UserID:         userID,
		OrganizationID: organizationID,
		ExpiresAt:      expiresAt.UTC(),
		CreatedAt:      s.entNow(),
	}
	return nil
}

func (s *fakeStore) FindMFAChallenge(_ context.Context, tokenHash string) (store.MFAChallenge, error) {
	s.ensureEnterprise()
	challenge, ok := s.mfaChallenges[tokenHash]
	if !ok {
		return store.MFAChallenge{}, store.ErrMFAChallengeNotFound
	}
	return challenge, nil
}

func (s *fakeStore) IncrementMFAChallengeAttempts(_ context.Context, tokenHash string) error {
	s.ensureEnterprise()
	challenge, ok := s.mfaChallenges[tokenHash]
	if ok {
		challenge.Attempts++
		s.mfaChallenges[tokenHash] = challenge
	}
	return nil
}

func (s *fakeStore) DeleteMFAChallenge(_ context.Context, tokenHash string) error {
	delete(s.mfaChallenges, tokenHash)
	return nil
}

func (s *fakeStore) DeleteMFAChallengesForUser(_ context.Context, userID string) error {
	for tokenHash, challenge := range s.mfaChallenges {
		if challenge.UserID == userID {
			delete(s.mfaChallenges, tokenHash)
		}
	}
	return nil
}

// ------------------------------ auth providers -----------------------------

func (s *fakeStore) ListAuthProviders(context.Context) ([]store.AuthProvider, error) {
	s.ensureEnterprise()
	providers := make([]store.AuthProvider, 0, len(s.providers))
	for _, provider := range s.providers {
		providers = append(providers, provider)
	}
	sort.Slice(providers, func(i, j int) bool { return providers[i].Type < providers[j].Type })
	return providers, nil
}

func (s *fakeStore) FindAuthProvider(_ context.Context, providerType string) (store.AuthProvider, error) {
	s.ensureEnterprise()
	provider, ok := s.providers[providerType]
	if !ok {
		return store.AuthProvider{}, store.ErrAuthProviderNotFound
	}
	return provider, nil
}

func (s *fakeStore) SaveAuthProvider(_ context.Context, providerType string, enabled bool, config []byte, updatedBy string, now time.Time) (store.AuthProvider, error) {
	s.ensureEnterprise()
	provider := store.AuthProvider{
		Type:      providerType,
		Enabled:   enabled,
		Config:    copyBytes(config),
		UpdatedBy: updatedBy,
		UpdatedAt: now.UTC(),
	}
	s.providers[providerType] = provider
	return provider, nil
}

func (s *fakeStore) DeleteAuthProvider(_ context.Context, providerType string) error {
	s.ensureEnterprise()
	if _, ok := s.providers[providerType]; !ok {
		return store.ErrAuthProviderNotFound
	}
	delete(s.providers, providerType)
	return nil
}

// ------------------------- agents / sessions / audit -----------------------

func (s *fakeStore) CreateAgentWithOptions(_ context.Context, input store.AgentCreateInput) (store.Agent, error) {
	for _, existing := range s.agents {
		if existing.agent.Name == input.Name {
			return store.Agent{}, store.ErrAgentNameExists
		}
		if input.MTLSFingerprint != "" && existing.agent.RevokedAt == nil &&
			existing.agent.Status != store.AgentStatusRevoked &&
			existing.agent.MTLSFingerprint == input.MTLSFingerprint {
			return store.Agent{}, store.ErrAgentMTLSFingerprintInUse
		}
	}
	agent := store.Agent{
		ID:                        fmt.Sprintf("agt_%04d", len(s.agentOrder)+1),
		Name:                      input.Name,
		Description:               input.Description,
		Status:                    store.AgentStatusPending,
		RegistrationCodePrefix:    input.RegistrationCodePrefix,
		RegistrationCodeExpiresAt: input.RegistrationExpiresAt.UTC(),
		CreatedBy:                 input.CreatedBy,
		OwnerUserID:               input.OwnerUserID,
		PathScopes:                copyStrings(input.PathScopes),
		RegisteredRoots:           []string{},
		CreatedAt:                 s.entNow(),
		MTLSFingerprint:           input.MTLSFingerprint,
	}
	s.agents[agent.ID] = &fakeAgent{agent: agent, regHash: input.RegistrationCodeHash}
	s.agentOrder = append(s.agentOrder, agent.ID)
	return agent, nil
}

func (s *fakeStore) RegisterAgentWithRoots(_ context.Context, registrationCodeHash, tokenHash, tokenPrefix string, roots []string, now time.Time) (store.Agent, error) {
	now = now.UTC()
	for _, stored := range s.agents {
		if stored.regHash != registrationCodeHash {
			continue
		}
		agent := stored.agent
		if agent.Status != store.AgentStatusPending || agent.RegistrationCodeUsedAt != nil ||
			agent.RevokedAt != nil || !agent.RegistrationCodeExpiresAt.After(now) {
			return store.Agent{}, store.ErrRegistrationCodeInvalid
		}
		usedAt := now
		registeredAt := now
		agent.Status = store.AgentStatusActive
		agent.RegistrationCodeUsedAt = &usedAt
		agent.RegisteredAt = &registeredAt
		agent.TokenPrefix = tokenPrefix
		agent.RegisteredRoots = copyStrings(roots)
		stored.agent = agent
		stored.tokenHash = tokenHash
		return agent, nil
	}
	return store.Agent{}, store.ErrRegistrationCodeInvalid
}

func (s *fakeStore) FindAgentByID(_ context.Context, agentID string) (store.Agent, error) {
	if stored, ok := s.agents[agentID]; ok {
		return stored.agent, nil
	}
	return store.Agent{}, store.ErrAgentNotFound
}

func (s *fakeStore) FindAgentByRegistrationCodeHash(_ context.Context, registrationCodeHash string) (store.Agent, error) {
	for _, stored := range s.agents {
		if stored.regHash == registrationCodeHash {
			return stored.agent, nil
		}
	}
	return store.Agent{}, store.ErrRegistrationCodeInvalid
}

func (s *fakeStore) SetSessionOrganization(_ context.Context, tokenHash, organizationID string) error {
	if session, ok := s.sessions[tokenHash]; ok {
		session.organizationID = organizationID
		s.sessions[tokenHash] = session
	}
	return nil
}

func (s *fakeStore) ListAuditEventsFor(_ context.Context, filter store.AuditFilter) ([]store.AuditEvent, error) {
	limit := filter.Limit
	if limit <= 0 || limit > 10000 {
		limit = 100
	}
	events := make([]store.AuditEvent, 0, limit)
	for index := len(s.events) - 1; index >= 0 && len(events) < limit; index-- {
		event := s.events[index]
		if filter.OrganizationID != "" && event.OrganizationID != filter.OrganizationID {
			continue
		}
		if !filter.All && event.OrganizationID != "" && !containsString(filter.VisibleOrgIDs, event.OrganizationID) {
			continue
		}
		events = append(events, event)
	}
	return events, nil
}

// Compile-time assertion that the test double satisfies the full Store surface.
var _ Store = (*fakeStore)(nil)

var _ = json.Marshal
var _ = errors.Is
