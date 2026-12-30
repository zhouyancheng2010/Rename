package httpapi

import (
	"context"
	"encoding/json"
	"strings"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// This file implements the identity/restore/organization-lifecycle half of the
// in-memory Store test double used by handler tests.

type fakeRecoveryCode struct {
	hash string
	used bool
}

func (s *fakeStore) ensureIdentity() {
	s.ensureEnterprise()
	if s.ssoStates == nil {
		s.ssoStates = map[string]store.SSOState{}
	}
	if s.ssoCodes == nil {
		s.ssoCodes = map[string]store.SSOExchangeCode{}
	}
	if s.recoveryCodes == nil {
		s.recoveryCodes = map[string][]fakeRecoveryCode{}
	}
	if s.webauthn == nil {
		s.webauthn = map[string][]store.WebAuthnCredential{}
	}
}

/* ------------------------------- SSO state -------------------------------- */

func (s *fakeStore) CreateSSOState(_ context.Context, state store.SSOState) error {
	s.ensureIdentity()
	s.ssoStates[state.StateHash] = state
	return nil
}

func (s *fakeStore) ConsumeSSOState(_ context.Context, stateHash string, now time.Time) (store.SSOState, error) {
	s.ensureIdentity()
	state, ok := s.ssoStates[stateHash]
	if !ok || !state.ExpiresAt.After(now) {
		return store.SSOState{}, store.ErrSSOStateNotFound
	}
	delete(s.ssoStates, stateHash)
	return state, nil
}

func (s *fakeStore) CreateSSOExchangeCode(_ context.Context, code store.SSOExchangeCode) error {
	s.ensureIdentity()
	s.ssoCodes[code.CodeHash] = code
	return nil
}

func (s *fakeStore) ConsumeSSOExchangeCode(_ context.Context, codeHash string, now time.Time) (store.SSOExchangeCode, error) {
	s.ensureIdentity()
	code, ok := s.ssoCodes[codeHash]
	if !ok || !code.ExpiresAt.After(now) {
		return store.SSOExchangeCode{}, store.ErrSSOExchangeNotFound
	}
	delete(s.ssoCodes, codeHash)
	return code, nil
}

/* ----------------------------- recovery codes ----------------------------- */

func (s *fakeStore) ReplaceMFARecoveryCodes(_ context.Context, userID string, hashes []string, _ time.Time) error {
	s.ensureIdentity()
	codes := make([]fakeRecoveryCode, 0, len(hashes))
	for _, hash := range hashes {
		codes = append(codes, fakeRecoveryCode{hash: hash})
	}
	s.recoveryCodes[userID] = codes
	return nil
}

func (s *fakeStore) ListUnusedMFARecoveryCodeHashes(_ context.Context, userID string) ([]string, error) {
	s.ensureIdentity()
	hashes := make([]string, 0, len(s.recoveryCodes[userID]))
	for _, code := range s.recoveryCodes[userID] {
		if !code.used {
			hashes = append(hashes, code.hash)
		}
	}
	return hashes, nil
}

func (s *fakeStore) ConsumeMFARecoveryCode(_ context.Context, userID, codeHash string, _ time.Time) (bool, error) {
	s.ensureIdentity()
	codes := s.recoveryCodes[userID]
	for index := range codes {
		if codes[index].hash == codeHash && !codes[index].used {
			codes[index].used = true
			s.recoveryCodes[userID] = codes
			return true, nil
		}
	}
	return false, nil
}

func (s *fakeStore) CountMFARecoveryCodes(_ context.Context, userID string) (int, int, error) {
	s.ensureIdentity()
	codes := s.recoveryCodes[userID]
	unused := 0
	for _, code := range codes {
		if !code.used {
			unused++
		}
	}
	return len(codes), unused, nil
}

func (s *fakeStore) DeleteMFARecoveryCodes(_ context.Context, userID string) error {
	s.ensureIdentity()
	delete(s.recoveryCodes, userID)
	return nil
}

/* -------------------------------- WebAuthn -------------------------------- */

func (s *fakeStore) ListWebAuthnCredentials(_ context.Context, userID string) ([]store.WebAuthnCredential, error) {
	s.ensureIdentity()
	credentials := s.webauthn[userID]
	result := make([]store.WebAuthnCredential, len(credentials))
	copy(result, credentials)
	return result, nil
}

/* --------------------------- organizations lifecycle ---------------------- */

func (s *fakeStore) UpdateOrganization(_ context.Context, id string, update store.OrganizationUpdate) (store.Organization, error) {
	s.ensureEnterprise()
	org, ok := s.orgs[id]
	if !ok {
		return store.Organization{}, store.ErrOrganizationNotFound
	}
	if update.Name != nil {
		for otherID, other := range s.orgs {
			if otherID != id && strings.EqualFold(other.Name, *update.Name) {
				return store.Organization{}, store.ErrOrganizationExists
			}
		}
		org.Name = *update.Name
	}
	if update.Slug != nil {
		for otherID, other := range s.orgs {
			if otherID != id && other.Slug == *update.Slug {
				return store.Organization{}, store.ErrOrganizationExists
			}
		}
		org.Slug = *update.Slug
	}
	if update.Description != nil {
		org.Description = *update.Description
	}
	if update.Kind != nil {
		org.Kind = *update.Kind
	}
	if update.ParentID != nil {
		parentID := *update.ParentID
		if parentID != "" {
			if parentID == id {
				return store.Organization{}, store.ErrOrganizationInvalidParent
			}
			if _, exists := s.orgs[parentID]; !exists {
				return store.Organization{}, store.ErrOrganizationInvalidParent
			}
			// Reject cycles by walking up from the proposed parent.
			current := parentID
			for current != "" {
				if current == id {
					return store.Organization{}, store.ErrOrganizationInvalidParent
				}
				parent := s.orgs[current]
				current = parent.ParentID
			}
		}
		org.ParentID = parentID
	}
	s.orgs[id] = org
	return s.orgWithCount(org), nil
}

func (s *fakeStore) fakeOrganizationUsage(orgID string, now time.Time) store.OrganizationUsage {
	usage := store.OrganizationUsage{}
	for _, members := range s.orgMembers[orgID] {
		_ = members
		usage.Members++
	}
	for _, org := range s.orgs {
		if org.ParentID == orgID {
			usage.Children++
		}
	}
	for _, task := range s.tasks {
		if task.OrganizationID != orgID {
			continue
		}
		usage.Tasks++
		switch task.Status {
		case "queued", "claimed", "running":
			usage.ActiveTasks++
		}
	}
	for _, approval := range s.approvals {
		if approval.OrganizationID != orgID {
			continue
		}
		usage.Approvals++
		if approval.Status == "pending" && approval.ExpiresAt.After(now) {
			usage.PendingApprovals++
		}
	}
	for _, item := range s.catalog {
		if item.OrganizationID != orgID {
			continue
		}
		switch item.Kind {
		case store.CatalogKindRule:
			usage.Rules++
		case store.CatalogKindTemplate:
			usage.Templates++
		}
	}
	return usage
}

func (s *fakeStore) OrganizationUsage(_ context.Context, orgID string, now time.Time) (store.OrganizationUsage, error) {
	s.ensureEnterprise()
	if _, ok := s.orgs[orgID]; !ok {
		return store.OrganizationUsage{}, store.ErrOrganizationNotFound
	}
	return s.fakeOrganizationUsage(orgID, now), nil
}

func (s *fakeStore) DeleteOrganization(_ context.Context, orgID string, force bool, now time.Time) (store.OrganizationDeletion, error) {
	s.ensureEnterprise()
	if _, ok := s.orgs[orgID]; !ok {
		return store.OrganizationDeletion{}, store.ErrOrganizationNotFound
	}
	usage := s.fakeOrganizationUsage(orgID, now)
	if !force && !usage.Empty() {
		return store.OrganizationDeletion{}, store.ErrOrganizationInUse
	}
	if force {
		if usage.Children > 0 {
			return store.OrganizationDeletion{}, store.ErrOrganizationHasChildren
		}
		if usage.ActiveTasks > 0 {
			return store.OrganizationDeletion{}, store.ErrOrganizationHasActiveTasks
		}
		if usage.PendingApprovals > 0 {
			return store.OrganizationDeletion{}, store.ErrOrganizationHasPendingApprovals
		}
	}
	deletion := store.OrganizationDeletion{
		MembersDeleted:   usage.Members,
		RulesDeleted:     usage.Rules,
		TemplatesDeleted: usage.Templates,
	}
	if force {
		for key, item := range s.catalog {
			if item.OrganizationID == orgID {
				delete(s.catalog, key)
			}
		}
		delete(s.orgMembers, orgID)
	}
	delete(s.orgs, orgID)
	order := make([]string, 0, len(s.orgOrder))
	for _, existing := range s.orgOrder {
		if existing != orgID {
			order = append(order, existing)
		}
	}
	s.orgOrder = order
	return deletion, nil
}

/* ------------------------------- license usage ---------------------------- */

func (s *fakeStore) LicenseUsage(context.Context) (store.LicenseUsage, error) {
	usage := store.LicenseUsage{Seats: len(s.users)}
	for _, stored := range s.agents {
		if stored.agent.Status == store.AgentStatusRevoked || stored.agent.RevokedAt != nil {
			continue
		}
		usage.Agents++
		if stored.agent.Status == store.AgentStatusActive {
			usage.Endpoints++
		}
	}
	return usage, nil
}

/* --------------------------------- restore -------------------------------- */

// RestoreMetadata mirrors the PostgreSQL restore semantics closely enough for
// handler tests: users and tasks are rebuilt from the backup rows, sessions are
// cleared and the current admin session is preserved, and at least one admin
// must exist in the backup. The authoritative transactional restore is covered
// by the PostgreSQL integration tests.
func (s *fakeStore) RestoreMetadata(_ context.Context, tables map[string]json.RawMessage, preserveSessionTokenHash string, now time.Time) (store.RestoreResult, error) {
	s.ensureEnterprise()
	result := store.RestoreResult{
		Tables:              map[string]int{},
		AuditChainPreserved: true,
		RestoredAt:          now,
	}
	type userRow struct {
		ID           string `json:"id"`
		Name         string `json:"name"`
		DisplayName  string `json:"display_name"`
		Role         string `json:"role"`
		PasswordHash string `json:"password_hash"`
		CreatedAt    string `json:"created_at"`
	}
	var restoredUsers []userRow
	if raw, ok := tables["users"]; ok {
		if err := json.Unmarshal(raw, &restoredUsers); err != nil {
			return store.RestoreResult{}, store.ErrRestoreInvalid
		}
	}
	if len(restoredUsers) == 0 {
		return store.RestoreResult{}, store.ErrRestoreNoAdmin
	}
	adminCount := 0
	for _, row := range restoredUsers {
		if row.Role == RoleAdmin {
			adminCount++
		}
	}
	if adminCount == 0 {
		return store.RestoreResult{}, store.ErrRestoreNoAdmin
	}
	// Preserve the current session before clearing sessions.
	preservedSession, hasPreserved := s.sessions[preserveSessionTokenHash]
	// Rebuild users.
	s.users = map[string]store.User{}
	for _, row := range restoredUsers {
		createdAt, _ := time.Parse(time.RFC3339, row.CreatedAt)
		if createdAt.IsZero() {
			createdAt = now
		}
		s.users[row.Name] = store.User{
			ID:           row.ID,
			Name:         row.Name,
			DisplayName:  row.DisplayName,
			Role:         row.Role,
			PasswordHash: row.PasswordHash,
			CreatedAt:    createdAt,
		}
	}
	result.Tables["users"] = len(restoredUsers)
	// Rebuild sessions from the backup (if present), then restore the current one.
	s.sessions = map[string]fakeSession{}
	if raw, ok := tables["sessions"]; ok {
		var rows []struct {
			TokenHash      string `json:"token_hash"`
			UserID         string `json:"user_id"`
			CreatedAt      string `json:"created_at"`
			ExpiresAt      string `json:"expires_at"`
			LastSeenAt     string `json:"last_seen_at"`
			IP             string `json:"ip"`
			UserAgent      string `json:"user_agent"`
			OrganizationID string `json:"organization_id"`
		}
		if err := json.Unmarshal(raw, &rows); err == nil {
			for _, row := range rows {
				createdAt, _ := time.Parse(time.RFC3339, row.CreatedAt)
				expiresAt, _ := time.Parse(time.RFC3339, row.ExpiresAt)
				lastSeen, _ := time.Parse(time.RFC3339, row.LastSeenAt)
				s.sessions[row.TokenHash] = fakeSession{
					userID: row.UserID, expiresAt: expiresAt, createdAt: createdAt,
					lastSeen: lastSeen, ip: row.IP, userAgent: row.UserAgent,
					organizationID: row.OrganizationID,
				}
			}
		}
		result.Tables["sessions"] = len(rows)
	}
	if hasPreserved {
		userExists := false
		for _, user := range s.users {
			if user.ID == preservedSession.userID {
				userExists = true
				break
			}
		}
		if userExists {
			if existing, ok := s.sessions[preserveSessionTokenHash]; ok && existing.expiresAt.After(preservedSession.expiresAt) {
				preservedSession.expiresAt = existing.expiresAt
			}
			s.sessions[preserveSessionTokenHash] = preservedSession
			result.PreservedSession = true
		}
	}
	// Tasks: rebuild when present; otherwise clear.
	s.tasks = map[string]*store.Task{}
	s.taskOrder = nil
	if raw, ok := tables["tasks"]; ok {
		var rows []struct {
			ID             string `json:"id"`
			Title          string `json:"title"`
			Type           string `json:"type"`
			Status         string `json:"status"`
			OrganizationID string `json:"organization_id"`
			RequestedBy    string `json:"requested_by"`
			CreatedAt      string `json:"created_at"`
			UpdatedAt      string `json:"updated_at"`
		}
		if err := json.Unmarshal(raw, &rows); err == nil {
			for _, row := range rows {
				createdAt, _ := time.Parse(time.RFC3339, row.CreatedAt)
				updatedAt, _ := time.Parse(time.RFC3339, row.UpdatedAt)
				s.tasks[row.ID] = &store.Task{
					ID: row.ID, Title: row.Title, Type: row.Type, Status: row.Status,
					OrganizationID: row.OrganizationID, RequestedBy: row.RequestedBy,
					CreatedAt: createdAt, UpdatedAt: updatedAt,
				}
				s.taskOrder = append(s.taskOrder, row.ID)
			}
		}
		result.Tables["tasks"] = len(rows)
	}
	for table, raw := range tables {
		if table == "users" || table == "sessions" || table == "tasks" {
			continue
		}
		var rows []json.RawMessage
		if err := json.Unmarshal(raw, &rows); err == nil {
			result.Tables[table] = len(rows)
		}
	}
	if s.restoredTables == nil {
		s.restoredTables = map[string]int{}
	}
	for table, count := range result.Tables {
		s.restoredTables[table] = count
	}
	return result, nil
}
