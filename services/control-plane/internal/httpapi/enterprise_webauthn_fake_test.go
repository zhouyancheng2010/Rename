package httpapi

import (
	"context"
	"fmt"
	"sort"
	"time"

	"renamehub.local/control-plane/internal/store"
)

// This file implements the WebAuthn, atomic seat-limited user creation,
// agent mTLS binding and resumable task surface of the in-memory Store test
// double.

func (s *fakeStore) ensureWebAuthnFake() {
	s.ensureIdentity()
	if s.webauthnChallenges == nil {
		s.webauthnChallenges = map[string]store.WebAuthnChallenge{}
	}
}

/* --------------------------- seat-limited users --------------------------- */

// CreateUserLimited mirrors store.CreateUserLimited: it refuses to create an
// account once the in-memory user count has reached seatLimit. Handler tests
// are sequential, so a plain count check is sufficient; the atomicity of the
// PostgreSQL implementation is covered by the store integration tests.
func (s *fakeStore) CreateUserLimited(ctx context.Context, name, displayName, role, passwordHash string, seatLimit int) (store.User, error) {
	if seatLimit > 0 && len(s.users) >= seatLimit {
		return store.User{}, store.ErrSeatLimitExceeded
	}
	return s.CreateUser(ctx, name, displayName, role, passwordHash)
}

/* -------------------------------- WebAuthn -------------------------------- */

func (s *fakeStore) ListWebAuthnCredentials(_ context.Context, userID string) ([]store.WebAuthnCredential, error) {
	s.ensureWebAuthnFake()
	credentials := s.webauthn[userID]
	result := make([]store.WebAuthnCredential, 0, len(credentials))
	for _, credential := range credentials {
		if credential.RevokedAt == nil {
			result = append(result, credential)
		}
	}
	return result, nil
}

func (s *fakeStore) CreateWebAuthnChallenge(_ context.Context, challengeHash, challenge, purpose, userID string, expiresAt time.Time) error {
	s.ensureWebAuthnFake()
	s.webauthnChallenges[challengeHash] = store.WebAuthnChallenge{
		ChallengeHash: challengeHash,
		Challenge:     challenge,
		Purpose:       purpose,
		UserID:        userID,
		ExpiresAt:     expiresAt.UTC(),
		CreatedAt:     s.currentTime(),
	}
	return nil
}

func (s *fakeStore) ConsumeWebAuthnChallenge(_ context.Context, challengeHash, purpose, userID string, now time.Time) (store.WebAuthnChallenge, error) {
	s.ensureWebAuthnFake()
	challenge, ok := s.webauthnChallenges[challengeHash]
	if !ok || challenge.UsedAt != nil || challenge.Purpose != purpose || challenge.UserID != userID {
		return store.WebAuthnChallenge{}, store.ErrWebAuthnChallengeNotFound
	}
	if !challenge.ExpiresAt.After(now) {
		return store.WebAuthnChallenge{}, store.ErrWebAuthnChallengeExpired
	}
	usedAt := now.UTC()
	challenge.UsedAt = &usedAt
	s.webauthnChallenges[challengeHash] = challenge
	return challenge, nil
}

func (s *fakeStore) FindWebAuthnCredentialByCredentialID(_ context.Context, credentialID string) (store.WebAuthnCredential, error) {
	s.ensureWebAuthnFake()
	for _, credentials := range s.webauthn {
		for _, credential := range credentials {
			if credential.CredentialID == credentialID && credential.RevokedAt == nil {
				return credential, nil
			}
		}
	}
	return store.WebAuthnCredential{}, store.ErrWebAuthnCredentialNotFound
}

func (s *fakeStore) CreateWebAuthnCredential(_ context.Context, input store.WebAuthnCredentialInput) (store.WebAuthnCredential, error) {
	s.ensureWebAuthnFake()
	for userID, credentials := range s.webauthn {
		for index := range credentials {
			if credentials[index].CredentialID != input.CredentialID {
				continue
			}
			if userID != input.UserID || credentials[index].RevokedAt == nil {
				return store.WebAuthnCredential{}, store.ErrWebAuthnCredentialExists
			}
			// Revive a revoked credential of the same account.
			revived := credentials[index]
			revived.PublicKey = input.PublicKey
			revived.Alg = input.Alg
			revived.AAGUID = input.AAGUID
			revived.SignCount = input.SignCount
			revived.Name = input.Name
			revived.Transports = append([]string(nil), input.Transports...)
			revived.CreatedAt = input.Now
			revived.LastUsedAt = nil
			revived.RevokedAt = nil
			credentials[index] = revived
			s.webauthn[userID] = credentials
			return revived, nil
		}
	}
	s.webauthnSeq++
	credential := store.WebAuthnCredential{
		ID:           fmt.Sprintf("wa_%04d", s.webauthnSeq),
		UserID:       input.UserID,
		CredentialID: input.CredentialID,
		PublicKey:    input.PublicKey,
		Alg:          input.Alg,
		AAGUID:       input.AAGUID,
		SignCount:    input.SignCount,
		Name:         input.Name,
		Transports:   append([]string(nil), input.Transports...),
		CreatedAt:    input.Now,
	}
	s.webauthn[input.UserID] = append(s.webauthn[input.UserID], credential)
	return credential, nil
}

func (s *fakeStore) UpdateWebAuthnCredentialUsage(_ context.Context, credentialID string, newSignCount int64, now time.Time) (bool, error) {
	s.ensureWebAuthnFake()
	for userID, credentials := range s.webauthn {
		for index := range credentials {
			credential := &credentials[index]
			if credential.CredentialID != credentialID || credential.RevokedAt != nil {
				continue
			}
			if newSignCount > 0 {
				if credential.SignCount >= newSignCount {
					return false, nil
				}
			} else if credential.SignCount != 0 {
				return false, nil
			}
			credential.SignCount = newSignCount
			lastUsed := now.UTC()
			credential.LastUsedAt = &lastUsed
			s.webauthn[userID] = credentials
			return true, nil
		}
	}
	return false, nil
}

func (s *fakeStore) RevokeWebAuthnCredential(_ context.Context, userID, idOrCredentialID string, now time.Time) (bool, error) {
	s.ensureWebAuthnFake()
	credentials := s.webauthn[userID]
	for index := range credentials {
		credential := &credentials[index]
		if credential.RevokedAt != nil {
			continue
		}
		if credential.ID == idOrCredentialID || credential.CredentialID == idOrCredentialID {
			revokedAt := now.UTC()
			credential.RevokedAt = &revokedAt
			s.webauthn[userID] = credentials
			return true, nil
		}
	}
	return false, nil
}

func (s *fakeStore) RevokeAllWebAuthnCredentials(_ context.Context, userID string, now time.Time) (int, error) {
	s.ensureWebAuthnFake()
	revoked := 0
	credentials := s.webauthn[userID]
	for index := range credentials {
		if credentials[index].RevokedAt == nil {
			revokedAt := now.UTC()
			credentials[index].RevokedAt = &revokedAt
			revoked++
		}
	}
	s.webauthn[userID] = credentials
	return revoked, nil
}

/* ------------------------------ agent mTLS -------------------------------- */

func (s *fakeStore) BindAgentMTLS(_ context.Context, agentID, fingerprint, subject string, sans []string, now time.Time) (store.Agent, error) {
	for id, stored := range s.agents {
		if id == agentID {
			continue
		}
		if stored.agent.RevokedAt == nil && stored.agent.Status != store.AgentStatusRevoked &&
			stored.agent.MTLSFingerprint == fingerprint {
			return store.Agent{}, store.ErrAgentMTLSFingerprintInUse
		}
	}
	stored, ok := s.agents[agentID]
	if !ok {
		return store.Agent{}, store.ErrAgentNotFound
	}
	boundAt := now.UTC()
	stored.agent.MTLSFingerprint = fingerprint
	stored.agent.MTLSSubject = subject
	stored.agent.MTLSSAN = append([]string(nil), sans...)
	stored.agent.MTLSBoundAt = &boundAt
	return stored.agent, nil
}

func (s *fakeStore) ClearAgentMTLS(_ context.Context, agentID string) (store.Agent, error) {
	stored, ok := s.agents[agentID]
	if !ok {
		return store.Agent{}, store.ErrAgentNotFound
	}
	stored.agent.MTLSFingerprint = ""
	stored.agent.MTLSSubject = ""
	stored.agent.MTLSSAN = nil
	stored.agent.MTLSBoundAt = nil
	return stored.agent, nil
}

/* --------------------------- resumable tasks ------------------------------ */

func (s *fakeStore) ListResumableTasksForAgent(_ context.Context, agentID string, limit int) ([]store.Task, error) {
	s.ensureEnterprise()
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	tasks := make([]store.Task, 0, 8)
	for _, task := range s.tasks {
		if task.AgentID != agentID {
			continue
		}
		if task.Status != store.TaskStatusClaimed && task.Status != store.TaskStatusRunning {
			continue
		}
		tasks = append(tasks, copyTask(*task))
	}
	sort.Slice(tasks, func(i, j int) bool {
		left, right := tasks[i].ClaimedAt, tasks[j].ClaimedAt
		switch {
		case left == nil && right == nil:
			return tasks[i].ID < tasks[j].ID
		case left == nil:
			return false
		case right == nil:
			return true
		case !left.Equal(*right):
			return left.Before(*right)
		default:
			return tasks[i].ID < tasks[j].ID
		}
	})
	if len(tasks) > limit {
		tasks = tasks[:limit]
	}
	return tasks, nil
}
