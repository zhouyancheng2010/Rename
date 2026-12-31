package store

// enterpriseSchemaStatements returns the idempotent DDL for the enterprise
// capabilities (organizations, path scopes, approvals, licenses, rule/template
// catalog, task queue, backups/retention, MFA and identity providers). The
// statements are safe to run against databases created by earlier releases and
// only add tables, columns and indexes; legacy rows are preserved.
func enterpriseSchemaStatements() []string {
	return []string{
		// --- organizations (tenant / company / department / project tree) ---
		`CREATE TABLE IF NOT EXISTS organizations (
			id TEXT PRIMARY KEY,
			name TEXT NOT NULL,
			slug TEXT NOT NULL,
			description TEXT NOT NULL DEFAULT '',
			kind TEXT NOT NULL DEFAULT 'company',
			parent_id TEXT NOT NULL DEFAULT '',
			created_by TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE UNIQUE INDEX IF NOT EXISTS organizations_name_idx ON organizations (lower(name))`,
		`CREATE UNIQUE INDEX IF NOT EXISTS organizations_slug_idx ON organizations (slug)`,
		`CREATE INDEX IF NOT EXISTS organizations_parent_idx ON organizations (parent_id)`,
		`CREATE TABLE IF NOT EXISTS organization_members (
			organization_id TEXT NOT NULL REFERENCES organizations(id) ON DELETE CASCADE,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			org_role TEXT NOT NULL DEFAULT 'member',
			added_by TEXT NOT NULL DEFAULT '',
			added_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			PRIMARY KEY (organization_id, user_id)
		)`,
		`CREATE INDEX IF NOT EXISTS organization_members_user_idx ON organization_members (user_id)`,

		// --- per-user path scopes ---
		`CREATE TABLE IF NOT EXISTS user_path_scopes (
			user_id TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
			scopes JSONB NOT NULL DEFAULT '[]'::jsonb,
			updated_by TEXT NOT NULL DEFAULT '',
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,

		// --- agent ownership and path scope metadata ---
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS owner_user_id TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS path_scopes JSONB NOT NULL DEFAULT '[]'::jsonb`,
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS registered_roots JSONB NOT NULL DEFAULT '[]'::jsonb`,
		// --- agent mTLS client-certificate binding (ENT-008) ---
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS mtls_fingerprint TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS mtls_subject TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS mtls_san JSONB NOT NULL DEFAULT '[]'::jsonb`,
		`ALTER TABLE agents ADD COLUMN IF NOT EXISTS mtls_bound_at TIMESTAMPTZ`,
		// A client certificate may be bound to at most one non-revoked agent;
		// revoking the agent frees the certificate for re-registration.
		`CREATE UNIQUE INDEX IF NOT EXISTS agents_mtls_fingerprint_idx ON agents (mtls_fingerprint) WHERE mtls_fingerprint <> '' AND revoked_at IS NULL`,

		// --- organization association for sessions and audit events ---
		`ALTER TABLE sessions ADD COLUMN IF NOT EXISTS organization_id TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE login_events ADD COLUMN IF NOT EXISTS organization_id TEXT NOT NULL DEFAULT ''`,
		`CREATE INDEX IF NOT EXISTS login_events_org_idx ON login_events (organization_id)`,

		// --- approvals (four-eyes) ---
		`CREATE TABLE IF NOT EXISTS approvals (
			id TEXT PRIMARY KEY,
			action TEXT NOT NULL,
			target_id TEXT NOT NULL DEFAULT '',
			target_path TEXT NOT NULL DEFAULT '',
			payload JSONB,
			organization_id TEXT NOT NULL DEFAULT '',
			reason TEXT NOT NULL DEFAULT '',
			plan_hash TEXT NOT NULL DEFAULT '',
			status TEXT NOT NULL DEFAULT 'pending',
			requested_by TEXT NOT NULL DEFAULT '',
			requested_by_id TEXT NOT NULL DEFAULT '',
			expires_at TIMESTAMPTZ NOT NULL,
			decided_by TEXT NOT NULL DEFAULT '',
			decided_by_id TEXT NOT NULL DEFAULT '',
			decided_at TIMESTAMPTZ,
			decision_comment TEXT NOT NULL DEFAULT '',
			used_at TIMESTAMPTZ,
			used_by_task_id TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS approvals_status_idx ON approvals (status, created_at DESC)`,
		`CREATE INDEX IF NOT EXISTS approvals_org_idx ON approvals (organization_id)`,

		// --- rule / template catalog with version history ---
		`CREATE TABLE IF NOT EXISTS catalog_items (
			id TEXT PRIMARY KEY,
			kind TEXT NOT NULL,
			name TEXT NOT NULL,
			description TEXT NOT NULL DEFAULT '',
			organization_id TEXT NOT NULL DEFAULT '',
			version INTEGER NOT NULL DEFAULT 1,
			enabled BOOLEAN NOT NULL DEFAULT true,
			author TEXT NOT NULL DEFAULT '',
			author_id TEXT NOT NULL DEFAULT '',
			updated_by TEXT NOT NULL DEFAULT '',
			content JSONB NOT NULL DEFAULT '{}'::jsonb,
			extra JSONB,
			tags JSONB NOT NULL DEFAULT '[]'::jsonb,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE UNIQUE INDEX IF NOT EXISTS catalog_items_org_name_idx ON catalog_items (kind, organization_id, lower(name))`,
		`CREATE INDEX IF NOT EXISTS catalog_items_kind_idx ON catalog_items (kind, organization_id)`,
		`CREATE TABLE IF NOT EXISTS catalog_versions (
			kind TEXT NOT NULL,
			item_id TEXT NOT NULL REFERENCES catalog_items(id) ON DELETE CASCADE,
			version INTEGER NOT NULL,
			name TEXT NOT NULL,
			description TEXT NOT NULL DEFAULT '',
			content JSONB NOT NULL DEFAULT '{}'::jsonb,
			extra JSONB,
			tags JSONB NOT NULL DEFAULT '[]'::jsonb,
			enabled BOOLEAN NOT NULL DEFAULT true,
			author TEXT NOT NULL DEFAULT '',
			updated_by TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			PRIMARY KEY (kind, item_id, version)
		)`,

		// --- license state (single active document) ---
		`CREATE TABLE IF NOT EXISTS license_state (
			id INTEGER PRIMARY KEY CHECK (id = 1),
			license_id TEXT NOT NULL,
			document JSONB NOT NULL,
			signature_valid BOOLEAN NOT NULL DEFAULT false,
			activated_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			activated_by TEXT NOT NULL DEFAULT ''
		)`,

		// --- task queue / priority / retry / agent dispatch ---
		`CREATE TABLE IF NOT EXISTS tasks (
			id TEXT PRIMARY KEY,
			title TEXT NOT NULL,
			type TEXT NOT NULL DEFAULT 'general',
			payload JSONB NOT NULL DEFAULT '{}'::jsonb,
			priority INTEGER NOT NULL DEFAULT 50,
			status TEXT NOT NULL DEFAULT 'queued',
			agent_id TEXT NOT NULL DEFAULT '',
			organization_id TEXT NOT NULL DEFAULT '',
			target_path TEXT NOT NULL DEFAULT '',
			rule_id TEXT NOT NULL DEFAULT '',
			rule_version INTEGER NOT NULL DEFAULT 0,
			rule_snapshot JSONB,
			requested_by TEXT NOT NULL DEFAULT '',
			requested_by_id TEXT NOT NULL DEFAULT '',
			approval_id TEXT NOT NULL DEFAULT '',
			retry_count INTEGER NOT NULL DEFAULT 0,
			max_retries INTEGER NOT NULL DEFAULT 3,
			error TEXT NOT NULL DEFAULT '',
			result JSONB,
			output TEXT NOT NULL DEFAULT '',
			idempotency_key TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			claimed_at TIMESTAMPTZ,
			started_at TIMESTAMPTZ,
			completed_at TIMESTAMPTZ,
			cancelled_at TIMESTAMPTZ,
			cancelled_by TEXT NOT NULL DEFAULT ''
		)`,
		`CREATE INDEX IF NOT EXISTS tasks_queue_idx ON tasks (status, priority DESC, created_at ASC, id ASC)`,
		`CREATE INDEX IF NOT EXISTS tasks_agent_idx ON tasks (agent_id, status)`,
		`CREATE INDEX IF NOT EXISTS tasks_org_idx ON tasks (organization_id)`,
		`CREATE UNIQUE INDEX IF NOT EXISTS tasks_idempotency_idx ON tasks (requested_by, idempotency_key) WHERE idempotency_key <> ''`,

		// --- backups and retention ---
		`CREATE TABLE IF NOT EXISTS backups (
			id TEXT PRIMARY KEY,
			filename TEXT NOT NULL,
			label TEXT NOT NULL DEFAULT '',
			size_bytes BIGINT NOT NULL DEFAULT 0,
			sha256 TEXT NOT NULL,
			status TEXT NOT NULL DEFAULT 'completed',
			table_counts JSONB NOT NULL DEFAULT '{}'::jsonb,
			created_by TEXT NOT NULL DEFAULT '',
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS backups_created_idx ON backups (created_at DESC)`,
		`CREATE TABLE IF NOT EXISTS retention_settings (
			id INTEGER PRIMARY KEY CHECK (id = 1),
			audit_days INTEGER NOT NULL DEFAULT 365,
			sessions_days INTEGER NOT NULL DEFAULT 30,
			tasks_days INTEGER NOT NULL DEFAULT 180,
			approvals_days INTEGER NOT NULL DEFAULT 365,
			backups_days INTEGER NOT NULL DEFAULT 90,
			backup_keep_count INTEGER NOT NULL DEFAULT 10,
			cleanup_enabled BOOLEAN NOT NULL DEFAULT false,
			updated_by TEXT NOT NULL DEFAULT '',
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`INSERT INTO retention_settings(id) VALUES (1) ON CONFLICT (id) DO NOTHING`,

		// --- MFA (TOTP) credentials and login challenges ---
		`CREATE TABLE IF NOT EXISTS mfa_credentials (
			user_id TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
			secret TEXT NOT NULL,
			enabled BOOLEAN NOT NULL DEFAULT false,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			enabled_at TIMESTAMPTZ,
			last_used_at TIMESTAMPTZ
		)`,
		`CREATE TABLE IF NOT EXISTS mfa_challenges (
			token_hash TEXT PRIMARY KEY,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			organization_id TEXT NOT NULL DEFAULT '',
			attempts INTEGER NOT NULL DEFAULT 0,
			expires_at TIMESTAMPTZ NOT NULL,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS mfa_challenges_expires_idx ON mfa_challenges (expires_at)`,

		// --- SSO / LDAP provider configuration ---
		`CREATE TABLE IF NOT EXISTS auth_providers (
			type TEXT PRIMARY KEY,
			enabled BOOLEAN NOT NULL DEFAULT false,
			config JSONB NOT NULL DEFAULT '{}'::jsonb,
			updated_by TEXT NOT NULL DEFAULT '',
			updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,

		// --- SSO login state (one-time OIDC/SAML request bindings) ---
		`CREATE TABLE IF NOT EXISTS sso_login_states (
			state_hash TEXT PRIMARY KEY,
			provider TEXT NOT NULL,
			request_id TEXT NOT NULL DEFAULT '',
			nonce TEXT NOT NULL DEFAULT '',
			code_verifier TEXT NOT NULL DEFAULT '',
			redirect_uri TEXT NOT NULL DEFAULT '',
			relay_state TEXT NOT NULL DEFAULT '',
			organization_id TEXT NOT NULL DEFAULT '',
			expires_at TIMESTAMPTZ NOT NULL,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			used_at TIMESTAMPTZ
		)`,
		`CREATE INDEX IF NOT EXISTS sso_login_states_expires_idx ON sso_login_states (expires_at)`,
		`CREATE TABLE IF NOT EXISTS sso_exchange_codes (
			code_hash TEXT PRIMARY KEY,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			organization_id TEXT NOT NULL DEFAULT '',
			provider TEXT NOT NULL DEFAULT '',
			expires_at TIMESTAMPTZ NOT NULL,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			used_at TIMESTAMPTZ
		)`,
		`CREATE INDEX IF NOT EXISTS sso_exchange_codes_expires_idx ON sso_exchange_codes (expires_at)`,

		// --- MFA recovery codes (one-time, salted SHA-256 hashes only) ---
		`CREATE TABLE IF NOT EXISTS mfa_recovery_codes (
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			code_hash TEXT NOT NULL,
			used_at TIMESTAMPTZ,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			PRIMARY KEY (user_id, code_hash)
		)`,
		`CREATE INDEX IF NOT EXISTS mfa_recovery_codes_user_idx ON mfa_recovery_codes (user_id)`,

		// --- WebAuthn / passkey credentials and one-time ceremony challenges ---
		`CREATE TABLE IF NOT EXISTS webauthn_credentials (
			id TEXT PRIMARY KEY,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			credential_id TEXT NOT NULL UNIQUE,
			public_key TEXT NOT NULL DEFAULT '',
			alg BIGINT NOT NULL DEFAULT 0,
			aaguid TEXT NOT NULL DEFAULT '',
			sign_count BIGINT NOT NULL DEFAULT 0,
			name TEXT NOT NULL DEFAULT '',
			transports JSONB NOT NULL DEFAULT '[]'::jsonb,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
			last_used_at TIMESTAMPTZ,
			revoked_at TIMESTAMPTZ
		)`,
		`ALTER TABLE webauthn_credentials ADD COLUMN IF NOT EXISTS alg BIGINT NOT NULL DEFAULT 0`,
		`ALTER TABLE webauthn_credentials ADD COLUMN IF NOT EXISTS aaguid TEXT NOT NULL DEFAULT ''`,
		`CREATE INDEX IF NOT EXISTS webauthn_credentials_user_idx ON webauthn_credentials (user_id)`,
		// One-time, expiring WebAuthn ceremony challenges. The raw challenge is
		// kept so verification can bind clientDataJSON to the stored nonce; the
		// SHA-256 digest of the decoded challenge is the primary key.
		`CREATE TABLE IF NOT EXISTS webauthn_challenges (
			challenge_hash TEXT PRIMARY KEY,
			challenge TEXT NOT NULL,
			purpose TEXT NOT NULL,
			user_id TEXT NOT NULL DEFAULT '',
			expires_at TIMESTAMPTZ NOT NULL,
			used_at TIMESTAMPTZ,
			created_at TIMESTAMPTZ NOT NULL DEFAULT now()
		)`,
		`CREATE INDEX IF NOT EXISTS webauthn_challenges_expires_idx ON webauthn_challenges (expires_at)`,
		`CREATE INDEX IF NOT EXISTS webauthn_challenges_user_idx ON webauthn_challenges (user_id)`,
	}
}
