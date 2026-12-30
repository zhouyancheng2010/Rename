# RenameHub 控制面企业能力 API 约定（第 1 轮，task-16）

> 本文档已与实际实现核对（`routes.go`、各 `*_handlers.go`、`internal/store/*.go`），并作为 cp-web-ui 联调契约。

所有接口位于 `/api/v1` 下，使用 `Authorization: Bearer <session token>`（Agent 接口使用 Agent token）。
成功：`{"ok":true,"data":{...}}`；失败：`{"ok":false,"code":"<stable_code>","message":"..."}`。
跨组织不可见对象统一返回 `404 not_found`（不泄露存在性）；角色不足 `403 forbidden`。
时间均为 RFC3339 UTC 字符串。创建类接口成功返回 `200`（与现有 API 一致）。
`GET /api/v1/audit/verify` 的哈希链算法与历史事件完全不变（`organization_id` 不参与哈希材料）。

## RBAC 与可见性总表

| 资源 | admin | operator | auditor |
|---|---|---|---|
| 组织 GET/成员 GET | 全部 | 仅所属组织（非成员 404） | 仅所属组织（非成员 404） |
| 组织 POST | ✅ | ❌ 403 | ❌ 403 |
| 成员 POST/DELETE | ✅ | 仅 `org_admin`（否则 403；非成员 404） | ❌ 403（即使 org_admin 也只读） |
| 用户 scopes GET | 任意用户 | 仅本人（否则 403） | 仅本人（否则 403） |
| 用户 scopes PUT | ✅ | ❌ 403 | ❌ 403 |
| 审批 GET | 全部 | 全局 + 所属组织 + 自己发起 | 全局 + 所属组织 |
| 审批 POST / decide | ✅（不能自批） | ✅（不能自批） | ❌ 403 |
| 许可证 GET | ✅ | ✅ | ✅ |
| 许可证 activate | ✅ | ❌ 403 | ❌ 403 |
| 规则/模板 GET | 全部 | 全局 + 所属组织 | 全局 + 所属组织 |
| 规则/模板 POST/PUT/DELETE | ✅ | 所属组织内任意；全局仅自己创建的 | ❌ 403 |
| 报表导出 | ✅ | ❌ 403 | ✅（审计/任务/审批等按所属组织 + 全局过滤） |
| 备份 GET/verify | ✅ | ❌ 403 | ✅ |
| 备份 POST/下载 | ✅ | ❌ 403 | ❌ 403 |
| 保留 GET | ✅ | ❌ 403 | ✅ |
| 保留 PUT / cleanup | ✅ | ❌ 403 | ❌ 403 |
| 任务 GET | 全部 | 全局 + 所属组织 + 自己发起 | 全局 + 所属组织 |
| 任务 POST/retry/cancel | ✅ | ✅（可见范围内） | ❌ 403 |
| 审计 GET/导出 | 全部 | ❌ 403 | 全局 + 所属组织 |
| MFA 管理 | 自己的 + 重置他人 | 仅自己的 | 仅自己的 |
| 身份提供方配置 | ✅ | ❌ 403 | ❌ 403 |
| SSO 状态 | ✅ | ✅ | ✅ |
| 路径检查 `/paths/check` | ✅ | ✅ | ❌ 403 |

Agent token（`/agent/tasks/claim`、`/agent/tasks/{id}/result`、`/agent/fs/check`）不属于用户 RBAC，只能操作自身范围。

## 0. 新增环境变量与工具

| 变量 | 默认 | 说明 |
|---|---|---|
| `RH_BACKUP_DIR` | `./backups` | 备份 JSON 文件目录；生产请放在受保护路径（备份含凭据哈希） |
| `RH_LICENSE_HMAC_SECRET` | 空 | HMAC-SHA256 许可证验签密钥 |
| `RH_LICENSE_ED25519_PUBLIC_KEY` | 空 | Ed25519 公钥（PEM / hex / base64 32 字节） |
| `RH_MFA_ISSUER` | `RenameHub` | TOTP 发行方名称 |
| `RH_MFA_CHALLENGE_TTL_SECONDS` | `300`（30..1800） | 登录 MFA 挑战有效期 |

许可证签名工具：`cmd/rh-license-sign`（构建产物 `build/agents/cp-backend/rh-license-sign.exe`）
- HMAC：`RH_LICENSE_HMAC_SECRET=... rh-license-sign -tenant "Acme" -license-id lic-1 -days 365 -seats 50 -out license.json`
- Ed25519：`rh-license-sign -gen-ed25519` 生成密钥对；`RH_LICENSE_ED25519_PRIVATE_KEY=... rh-license-sign -alg ed25519 -tenant "Acme" -days 365`
- 其它参数：`-features`（逗号分隔，默认 `core,audit,approvals,rules,templates,tasks,reports,backups,sso,mfa`）、`-agents`、`-endpoints`、`-grace-days`、`-issued-at`、`-expires-at`、`-hmac-secret`、`-ed25519-private-key`。

## 1. 组织 / 成员（ENT-002）

- `GET /organizations?kind=company|department|project` → `{organizations:[{id,name,slug,description,kind,parent_id,created_by,created_at,member_count}]}`
- `POST /organizations`（admin）body `{name, description?, slug?, kind?, parent_id?}` → `{organization:{...}}`
- `GET /organizations/{id}` → `{organization:{...}}`（admin 或成员）
- `GET /organizations/{id}/members` → `{members:[{organization_id,user_id,user_name,display_name,role,org_role,added_by,added_at}]}`
  - `role` 为全局角色；`org_role` ∈ `org_admin|member|viewer`。
- `POST /organizations/{id}/members` body `{user_id?|user_name?|name?, org_role?|role?}` → `{member:{...}}`（admin 或 `org_admin`；默认 `member`）
- `DELETE /organizations/{id}/members/{userId}` → `{removed:true,organization_id,user_id}`
- 项目 = `kind:"project"` 的组织节点（可带 `parent_id`）；规则/模板/任务/审批/审计/会话通过 `organization_id` 关联组织（空串 = 全局）。
- 登录：`POST /auth/login` 可带 `organization_id`；admin 可选任意已存在组织，其他账号必须是成员（否则 403 `organization_forbidden`）。会话记录 `organization_id`。
- `GET /sessions?organization_id=`：admin 全部；operator 仅全局 + 所属组织会话；非成员过滤 404。
- `GET /users?organization_id=`（admin）：按组织成员过滤。
- `GET /audit?organization_id=`：admin 任意；auditor 仅所属组织（非成员 404）；事件按 `organization_id` 过滤。
- 删除限制：组织最后一个 `org_admin` 不可移除（409 `last_org_admin`）；需先添加另一名 `org_admin`。
- 错误码：`organization_exists`(409)、`invalid_organization`(422)、`invalid_parent`(422)、`member_exists`(409)、`invalid_org_role`(422)、`user_not_found`(404)、`last_org_admin`(409)、`organization_forbidden`(403 登录)。

## 2. 路径范围（ENT-003）

- `GET /users/{id}/scopes` → `{user_id,user_name,path_scopes:[...],scopes:[...]}`（`scopes` 为 `path_scopes` 别名；admin 或本人）
- `PUT /users/{id}/scopes`（admin）body `{path_scopes:[...]}`（接受 `scopes` / `roots` 别名；元素为字符串或 `{path, access}`）→ 同上
  - `access` 仅接受 `allow`/`read`/`write`/`rw`/`ro`（当前均按允许根处理，没有 deny 规则）；响应统一返回字符串数组。
  - 根路径必须是绝对路径（POSIX `/...`、Windows `X:\...` 或 UNC `\\server\share`），禁止 `..`、控制字符；最多 100 个、单个 ≤1024 字符。错误码 `invalid_path_scope`(422)。
- 有效范围语义：用户/Agent 的 roots 为空 = 不受限（兼容旧数据）；非空时目标路径必须等于某个 root 或位于其下（大小写：Windows 盘符/UNC 不敏感，POSIX 敏感；`D:\Data` 不匹配 `D:\Data2`）。
- 强制校验点：
  - `POST /agents`（admin）：可选 `owner_user_id`（默认创建者）、`path_scopes`；显式 `path_scopes` 必须落在 owner 的 `path_scopes` 内（owner 无范围则不限），否则 422 `invalid_path_scope`。响应新增 `owner_user_id`、`path_scopes`、`registered_roots`。
  - `POST /agents/register`：可带 `roots`（别名 `path_roots`）；每个 root 必须落在 Agent 有效范围（Agent 显式 `path_scopes`，否则 owner 的 `path_scopes`；均为空则不限）内，否则 422 `path_scope_denied` 且**不消费**一次性注册码；非法 root 422 `invalid_path_scope`。
  - `POST /tasks`：目标路径 = `target_path` + `payload.target_path` / `payload.path` / `payload.paths[]`。先校验语法（非法/穿越 422 `invalid_path` / `path_traversal`）；创建者范围非空时越权 403 `path_scope_denied`；指定 Agent 时 Agent 有效范围越权 403 `path_scope_denied`，超出 Agent 注册 `registered_roots` 422 `agent_root_mismatch`。
  - `POST /agent/fs/check`（Agent token）body `{path,operation?}`：允许 200 `{allowed:true,path,normalized_path,operation,agent_id,allowed_roots,registered_roots}`；越权 403 `path_scope_denied`；超出注册 roots 422 `agent_root_mismatch`。
  - `POST /paths/check`（admin/operator）body `{path,agent_id?}`：允许 200；越权 403 `path_scope_denied`；超出注册 roots 422 `agent_root_mismatch`；非法 422 `invalid_path`/`path_traversal`。
  - `POST /agent/tasks/claim`：仅领取范围内任务；范围外任务被跳过并计入 `skipped_scope`，不会领取。
  - 审批创建时 `target_path` 也受创建者范围约束（越权 403 `path_scope_denied`）。

## 3. 审批 / 四眼（ENT-005）

- `GET /approvals?status=pending|approved|rejected|expired|all&organization_id=&limit=` → `{approvals:[...]}`（无单个 GET 路由）
- `POST /approvals`（admin/operator）body `{action, target_path?, target_id?, payload?, organization_id?, reason?, expires_in_hours?, expires_at?}`（接受 `title`/`type` 作为 `action` 别名、`target` 作为 `target_path`/`target_id` 别名）→ `{approval:{...}}`
- `POST /approvals/{id}/decide` body `{decision:"approved"|"rejected"|"approve"|"reject", comment?}` → `{approval:{...}}`
- approval 字段：`id,action,title,type,status,requested_by,requester,created_by,requested_by_id,target_path,target_id,target,payload,organization_id,reason,plan_hash,expires_at,decided_by,decided_by_id,decided_at,decision_comment,used_at,used_by_task_id,created_at,expired,consumed`。
  - `status` 展示值：`pending|approved|rejected|expired`（pending 且过期显示 `expired`；`expired`/`consumed` 为布尔辅助字段）。
- 规则：
  - 不能自批：403 `self_approval_forbidden`（按 `requested_by_id` 判定）。
  - 已决定再批 409 `approval_already_decided`；过期 409 `approval_expired`。
  - 同一请求者 + action + plan_hash + 组织已有 pending 时 409 `approval_duplicate`。
  - `action` 规则：1-80 字符小写 `[a-z0-9][a-z0-9_.-]*`；`payload` 必须为 JSON 对象或省略；`expires_in_hours` 1..720（默认 24）；`expires_at` 必须为未来且 ≤30 天。
  - `plan_hash = SHA256(JSON{action,target_path,payload})`（payload 键排序规范化；缺省为 `null`）。
- 高风险任务（`risk_level` 为 `high`/`critical`，或 `requires_approval:true`，或 payload `overwrite:true` / `delete:true` / `remove:true` / `script` 非空 / `operation` ∈ `delete|overwrite|script|remove`）：
  - 必须带 `approval_id`（action=`high_risk_task`，已批准、未过期、未消费、请求者一致、plan_hash 一致），否则：缺审批 403 `approval_required`；未批准 409 `approval_not_approved`；已消费 409 `approval_already_used`；过期 409 `approval_expired`；请求者不一致 403 `approval_not_owned`；计划变化 409 `approval_plan_mismatch`；action 不符 409 `approval_action_mismatch`；不存在 404 `approval_not_found`。
  - **申请审批时的 `target_path` 与 `payload` 必须与随后 `POST /tasks` 完全一致**；批准后一次性消费并记录 `used_at`/`used_by_task_id`。
  - 非高风险任务如主动带 `approval_id` 也会按 `high_risk_task` 规则校验并消费。
- `POST /retention/cleanup` 且 `dry_run=false`：需要 action=`retention_cleanup` 的已批准审批（`target_path`/`payload` 留空）；**由执行清理的 admin 发起审批，另一名 admin/operator 批准**，清理时由该 admin 消费（`approval_not_owned` 保护）。
- 错误码补充：`invalid_approval`(422)、`invalid_decision`(422)、`approval_not_found`(404)、`approval_not_owned`(403)。

## 4. 许可证（ENT-007）

- `GET /license`（admin/operator/auditor）→ `data:{status:"missing"|"active"|"expired"|"invalid",valid,expired,signature_valid,activated,license_id,tenant,seats,features,limits:{seats,agents,endpoints},issued_at,expires_at,grace_days,grace_until,alg,activated_at,activated_by,days_remaining,new_tasks_allowed,enforcement:{new_tasks_allowed,reason},note}`
  - `valid = signature_valid && !expired`；`missing` 时 `new_tasks_allowed:true`（未授权模式，全部功能放行）。
- `POST /license/activate`（admin）body `{license:"<JSON 文本或对象>"}`（接受 `signed_license` 别名）→ 同 GET 结构。
- 许可证文档：`{version:1,license_id,tenant,issued_at,expires_at,features:[...],limits:{seats,agents,endpoints},grace_days?,alg:"hmac-sha256"|"ed25519",signature}`。
  - 签名材料 = 规范化 payload JSON（字段顺序 `version,license_id,tenant,issued_at,expires_at,features,limits,grace_days,alg`；features 去重排序；时间 RFC3339 UTC；`alg` 缺省 `hmac-sha256`）。
  - HMAC 签名 = hex(HMAC-SHA256(secret, payload))；Ed25519 签名 = base64(Ed25519(payload))；验签同时接受 hex/base64 签名。
  - 密钥：`RH_LICENSE_HMAC_SECRET` / `RH_LICENSE_ED25519_PUBLIC_KEY`；未配置 → 503 `license_verification_unconfigured`。
  - 非法 JSON → 400 `invalid_license`；字段/版本/算法/签名错误 → 422 `license_invalid`。过期许可证可激活（`status:"expired"`）。
- 到期策略：超过 `expires_at + grace_days` 后 `POST /tasks` 返回 403 `license_expired`；宽限期内 `new_tasks_allowed:true`、`enforcement.reason:"license_grace_period"`。**已有任务查询/领取/完成/取消/重试不受影响**（历史数据不破坏）。
- 功能位：许可证已安装时，`reports`、`backups`、`sso` 端点要求 features 包含对应项，否则 403 `license_feature_denied`；未安装许可证时全部放行。核心端点（组织/用户/任务/规则/模板/审批/审计/Agent/MFA）不受 features 限制。
- 审计：`license_activated`、`license_activation_failed`、`license_feature_denied`。

## 5. 规则与模板（ENT-009）

- `GET /rules?organization_id=&enabled=true|false&limit=` → `{rules:[...]}`；`POST /rules` body `{name,description?,organization_id?,definition,tags?,enabled?}`（`definition` 接受 `dsl`/`content` 别名；对象或字符串）→ `{rule:{...}}`
- `GET /rules/{id}` → `{rule:{...}}`；`PUT /rules/{id}`（部分字段，`version` 每次自增）→ `{rule:{...}}`；`DELETE /rules/{id}` → `{deleted:true,id}`；`GET /rules/{id}/versions` → `{versions:[{kind,item_id,version,name,description,definition,enabled,author,updated_by,tags,created_at}]}`
- rule 字段：`id,name,description,organization_id,version,enabled,author,author_id,updated_by,definition,tags,created_at,updated_at`
- `GET /templates?organization_id=&enabled=&limit=` → `{templates:[...]}`；`POST /templates` body `{name,description?,organization_id?,template,variables?,tags?,enabled?}`（`template` 接受 `content` 别名；字符串或对象；`variables` 对象或数组）→ `{template:{...}}`；`GET/PUT/DELETE /templates/{id}` 同构；`GET /templates/{id}/versions`。
- template 字段：`id,name,description,organization_id,version,enabled,author,author_id,updated_by,template,variables,tags,created_at,updated_at`（`variables` 缺省 `{}`）。
- 组织隔离：组织内对象对非成员不可见（列表不出现、直接访问 404）；全局对象（`organization_id:""`）所有登录角色可读。operator 可写所属组织对象；全局对象仅 admin 或作者可写（否则 403）；auditor 只读。组织内同名（忽略大小写）冲突 409 `rule_exists`/`template_exists`；不同组织可同名。
- 任务引用规则：`POST /tasks` 的 `rule_id` 必须可见且 `enabled=true`（否则 422 `rule_disabled`）；可带 `rule_version` 取历史版本（不存在 422 `invalid_rule_version`）；任务保存 `rule_snapshot`，保证旧版本任务可复现。规则所属组织会继承为任务组织；与显式任务组织不一致时 422 `invalid_task`。
- 错误码：`invalid_rule`/`invalid_template`(422)、`rule_exists`/`template_exists`(409)、`rule_disabled`(422)、`invalid_rule_version`(422)。

## 6. 报表导出（ENT-010）

- `GET /reports/export?format=csv|json&kind=users|sessions|audit|agents|tasks|approvals[&organization_id=&limit=]`（admin/auditor；`reports` feature 门控；`limit` 默认 1000，最大 10000）
- `format=json`（默认）：`{ok:true,data:{kind,format:"json",generated_at,columns:[...],rows:[{...}],count}}`
- `format=csv`：响应 `text/csv; charset=utf-8`，UTF-8 BOM + CRLF + RFC4180 转义（含逗号/引号/换行的字段加双引号，引号翻倍；并非所有字段都加引号），`Content-Disposition: attachment; filename="renamehub-<kind>-<UTC yyyyMMdd-HHmmss>.csv"`；首行为 `columns`。
- 列：users=`id,name,display_name,role,created_at`；sessions=`public_id,user_name,display_name,role,ip,user_agent,organization_id,created_at,expires_at,last_seen_at`；audit=`id,created_at,user_name,event,target,organization_id,ip,prev_hash,hash`；agents=`id,name,description,status,owner_user_id,created_by,created_at,registered_at,last_seen_at,revoked_at,revoked_by`；tasks=`id,title,type,status,priority,agent_id,organization_id,requested_by,retry_count,max_retries,target_path,error,created_at,updated_at,claimed_at,completed_at`；approvals=`id,action,status,requested_by,organization_id,target_path,decided_by,decided_at,decision_comment,created_at,expires_at,used_at`。
- 不导出任何口令/令牌/密钥哈希（`password_hash`、`token_hash`、`client_secret` 等均不出现）。
- 组织过滤：`organization_id` 非成员 404；auditor 的 audit/tasks/approvals/sessions 仅所属组织 + 全局；users/sessions 按组织成员/会话组织过滤；agents 无组织维度（返回全部 Agent 元数据，不含密钥）。每次导出写审计 `report_exported`。
- 错误码：`invalid_kind`/`invalid_format`(422)。

## 7. 备份与保留（ENT-011）

- `GET /backups`（admin/auditor；`backups` feature）→ `{backups:[{id,name,filename,label,size_bytes,sha256,status:"completed",table_counts,created_by,created_at}]}`
- `POST /backups`（admin；`backups` feature）body `{label?}`（≤80 字符）→ `{backup:{...}}`
  - 在单个 `REPEATABLE READ READ ONLY` 事务内导出核心表：`users, sessions, agents, organizations, organization_members, user_path_scopes, login_events, approvals, catalog_items, catalog_versions, tasks, license_state, retention_settings, mfa_credentials, auth_providers`（`backups` 自身与临时 `mfa_challenges` 不导出）。
  - 文件 JSON：`{format_version:1, created_at, server_version, build_id, tables:{<table>:[...]}, table_counts:{...}}`；写临时文件 + fsync + 原子重命名；POSIX 下权限 0600（Windows 不建模 POSIX 位）；记录 sha256/size/时间/表行数；失败返回 500 `backup_failed` 且不留下元数据记录。
  - **备份文件包含凭据哈希（口令哈希、Agent token 摘要、MFA secret 等）**：目录应仅管理员可读；API 列表/详情不返回文件内容；下载仅 admin 且写审计。
- `GET /backups/{id}` → `{backup:{...}}`；`GET /backups/{id}/verify` → `{backup_id,exists,sha256_match,size_match,sha256,size_bytes,recorded_sha256,recorded_size_bytes,verified_at}`（文件被篡改/丢失时返回 200 且匹配为 false）；`GET /backups/{id}/download`（admin）→ 附件 + 审计 `backup_downloaded`。
- **不提供破坏性恢复接口**；恢复为离线/人工流程（备份 JSON 可读、可校验、可下载）。
- `GET /retention`（admin/auditor）→ `{retention:{audit_days,sessions_days,tasks_days,approvals_days,backups_days,backup_keep_count,cleanup_enabled,updated_by,updated_at,audit_append_only:true}}`
- `PUT /retention`（admin）body 上述字段任意子集 → `{retention:{...}}`；天数 1..3650、`backup_keep_count` 1..1000，否则 422 `invalid_retention`。
- `POST /retention/cleanup`（admin）body `{dry_run?:true|false, approval_id?}`（默认 `dry_run:true`；`dry_run:false` 必须带已批准 `approval_id`，否则 403 `approval_required`）→ `{cleanup:{dry_run,sessions_deleted,tasks_deleted,approvals_deleted,backups_deleted,backup_files_removed,audit_events_retained:true,audit_events_older_than_days,executed_at}}`
  - 清理范围：`sessions.expires_at < now - sessions_days`；终态任务（completed/failed/cancelled）`updated_at < now - tasks_days`；已决定审批 `COALESCE(decided_at, created_at) < now - approvals_days`；备份记录按 `backup_keep_count` 保留最新并删除 `created_at < now - backups_days` 的旧记录及对应文件（dry-run 不删文件/记录）。
  - **审计事件永不物理删除**（`login_events` 为追加式哈希链，删除会破坏可验证性）；`audit_events_older_than_days` 仅统计并报告。
  - 审计：`backup_created`、`backup_downloaded`、`retention_updated`、`retention_cleanup`。

## 8. 任务队列 / Agent 派发（ENT-012 / AUTO-005）

- `GET /tasks?status=&agent_id=&organization_id=&priority=&limit=` → `{tasks:[...]}`（按 `created_at DESC, id DESC`；admin 全部；operator/auditor 全局 + 所属组织 + 自己发起）
- `GET /tasks/{id}` → `{task:{...}}`（不可见 404）
- `POST /tasks`（admin/operator）body `{title|name,type?,payload?,priority?,agent_id?,organization_id?,target_path?,rule_id?,rule_version?,max_retries?,idempotency_key?,approval_id?,risk_level?,requires_approval?}` → `{task:{...},idempotent:bool}`
- `POST /tasks/{id}/retry` → `{task:{...}}`（仅 `failed` 且 `retry_count < max_retries`；否则 409 `task_not_retryable` / `max_retries_exceeded`）
- `POST /tasks/{id}/cancel` → `{task:{...},cancelled:true,already_cancelled:bool}`（queued/claimed/running 可取消；已取消幂等 200；completed/failed 409 `task_not_cancellable`）
- `POST /agent/tasks/claim`（Agent token）body `{limit?:1..10}` → `{tasks:[...],count,skipped_scope,scope:{agent_id,allowed_roots,registered_roots,checked:true}}`
  - 候选：`status=queued AND (agent_id=本 Agent OR agent_id="")`，按 `priority DESC, created_at ASC, id ASC`；范围外任务跳过并计数；并发安全（条件更新，已被抢走则继续下一个）。
- `POST /agent/tasks/{id}/result`（Agent token）body `{status:"completed"|"failed",output?,result?,error?}` → `{task:{...}}`；仅可提交本 Agent 已领取（claimed/running）的任务，否则 404 `not_found`（非本 Agent/不存在）或 409 `task_not_claimable`（状态不符）。
- task 字段：`id,title,name,type,payload,priority,status,agent_id,agent_name,organization_id,target_path,rule_id,rule_version,rule_snapshot,requested_by,requested_by_id,approval_id,retry_count,attempts,max_retries,error,result,output,idempotency_key,created_at,updated_at,claimed_at,started_at,completed_at,cancelled_at,cancelled_by`（`attempts = retry_count + 1`）。
- 状态：`queued → claimed → completed|failed`；`retry` 将 failed 置回 queued（`retry_count+1`，清空 error/output/result/完成时间）；`cancel` 置 cancelled。`priority` 0..100（默认 50，越大越先）；`max_retries` 0..10（默认 3）。
- `idempotency_key` 在 `(requested_by,idempotency_key)` 唯一；重复提交返回已有任务（`idempotent:true`）且不再校验/消费审批。
- 校验：`title` 1..200；`type` 1..40 小写 `[a-z0-9][a-z0-9_.-]*`（默认 `general`）；`payload` 必须为 JSON 对象（缺省 `{}`）；`agent_id` 必须存在且 active（否则 422 `agent_not_found`/`agent_inactive`）；`organization_id` 非成员 404。
- 审计：`task_created`、`task_claimed`、`task_completed`、`task_failed`、`task_retried`、`task_cancelled`、`task_denied`（审批/许可证拒绝）、`approval_used`。
- 错误码：`task_not_found`(404)、`agent_not_found`/`agent_inactive`(422)、`invalid_task`(422)、`invalid_priority`(422)、`rule_disabled`(422)、`invalid_rule_version`(422)、`task_not_retryable`(409)、`max_retries_exceeded`(409)、`task_not_cancellable`(409)、`task_not_claimable`(409)、`license_expired`(403)、`path_scope_denied`(403)、`agent_root_mismatch`(422)、`approval_*`（见 §3）。

## 9. MFA（ENT-004，TOTP；已实现）

- `GET /auth/mfa` → `{enabled,enabled_at,last_used_at}`
- `POST /auth/mfa/setup`（已登录；无请求体）→ `{secret,otpauth_url,issuer,account,enabled:false,notice}`；已启用时 409 `mfa_already_enabled`
- `POST /auth/mfa/enable` body `{code}` → `{enabled:true,enabled_at}`；未 setup 409 `mfa_not_setup`；错误码 401 `invalid_mfa_code`
- `POST /auth/mfa/disable` body `{code}` 或 `{password}` → `{enabled:false}`；未启用 409 `mfa_not_enabled`
- 登录：启用 MFA 的账号 `POST /auth/login`（密码正确后）返回 `{mfa_required:true,mfa_token,expires_at,user}`（不创建会话）；随后 `POST /auth/mfa/verify` body `{mfa_token,code}` → 与普通登录相同的 `{token,token_type,expires_at,user,organization_id}`。
  - 错误：401 `invalid_mfa_code`（TOTP 错）；401 `invalid_mfa_token`（挑战不存在/过期/已用/尝试耗尽）；挑战一次性、TTL 默认 300 秒、最多 5 次错误尝试，超限销毁。
  - 密码错误仍走 `invalid_credentials` 与登录锁定逻辑；`mfa_token` 不创建会话。
- `POST /users/{id}/mfa/reset`（admin）→ `{reset:true,user}`（清除凭据与未完成挑战；审计 `mfa_reset`）。
- TOTP：RFC 6238，HMAC-SHA1，6 位，30 秒步长，±1 步窗口；secret 160-bit base32；`otpauth://totp/...`。
- 默认所有账号 MFA 关闭，不影响现有登录/测试；现有会话/登录流程不变。
- 审计：`mfa_setup`、`mfa_enabled`、`mfa_disabled`、`mfa_reset`、`mfa_challenge_issued`、`mfa_verified`、`mfa_verify_failed`。
- **未实现**：恢复码（recovery codes）、WebAuthn/Passkey、MFA 策略强制（如管理员强制全员开启）。

## 10. 身份提供方配置（ENT-004 部分完成）

- `GET /auth/providers`（admin）→ `{providers:[{type,enabled,configured,config,has_secret,updated_by,updated_at,login_enabled:false}]}`；始终返回 `oidc`、`saml`、`ldap` 三个槽位。
- `PUT /auth/providers/{type}`（admin）body `{enabled?,config:{...}}` → `{provider:{...}}`；`DELETE /auth/providers/{type}`（admin）→ `{deleted:true,type}`。
- 配置结构：
  - OIDC：`{issuer(https 或 localhost http),client_id,client_secret?,redirect_uri,scopes?[]}`；`client_secret` 响应脱敏为 `"***"`；再次提交 `"***"`/省略时保留原密钥。
  - SAML：`{entity_id,sso_url(https/localhost http),certificate,attribute_mapping?}`。
  - LDAP：`{url(ldap:// 或 ldaps://),bind_dn,bind_password?,base_dn,user_filter?,attribute_mapping?}`；`bind_password` 脱敏/保留规则同上。
- `GET /auth/sso/status`（admin/operator/auditor）→ `{providers:{oidc:{configured,enabled,login_enabled:false},...},login_enabled:false,note:"..."}`。
- 错误码：`invalid_provider`(422)、`not_found`(404)。
- **明确未完成**：OIDC/SAML 授权跳转与回调、LDAP bind 登录、SSO 账号映射/自动建号、SSO 会话签发。本轮仅实现配置存储/校验/脱敏/审计与状态查询；`login_enabled` 恒为 `false`。

## 11. 审计扩展（ENT-006）

- `login_events` 新增 `organization_id`（不参与哈希材料；历史链校验完全兼容）；`GET /audit` 与导出含 `organization_id`。
- `GET /audit` 返回字段：`id,user_name,event,target,ip,organization_id,prev_hash,hash,created_at`；`GET /audit/verify` 字段不变（`valid,total,verified,head_hash,first_invalid_id,first_invalid_index,reason,algorithm,genesis_hash,checked_at`）。
- 新事件类型：`organization_created`、`organization_member_added`、`organization_member_removed`、`user_scopes_updated`、`approval_requested`、`approval_approved`、`approval_rejected`、`approval_used`、`license_activated`、`license_activation_failed`、`license_feature_denied`、`rule_created`、`rule_updated`、`rule_deleted`、`template_created`、`template_updated`、`template_deleted`、`task_created`、`task_claimed`、`task_completed`、`task_failed`、`task_retried`、`task_cancelled`、`task_denied`、`backup_created`、`backup_downloaded`、`retention_updated`、`retention_cleanup`、`report_exported`、`mfa_setup`、`mfa_enabled`、`mfa_disabled`、`mfa_reset`、`mfa_challenge_issued`、`mfa_verified`、`mfa_verify_failed`、`auth_provider_updated`、`auth_provider_deleted`、`agent_registration_denied`、`login_organization_denied`、`path_scope_denied`、`access_denied`（既有）。
- 目标格式：`organization:<id>`、`user:<id>`、`approval:<id>`、`rule:<id>`、`template:<id>`、`task:<id>`、`backup:<id>`、`license:<id>`、`provider:<type>`、`mfa:<userID>`、`report:<kind>`、`agent:<id>`。
- 追加式保证：`login_events` 的 UPDATE/DELETE 触发器保留；`VerifyAuditChain` 全量校验，不受列表过滤影响。

## 12. 数据库迁移（幂等）

`store.Migrate` 在单事务 + advisory lock 内执行；新增 DDL 位于 `internal/store/enterprise_schema.go`，全部 `IF NOT EXISTS` / `ADD COLUMN IF NOT EXISTS`，兼容旧库并保留历史数据：
- 新表：`organizations`、`organization_members`、`user_path_scopes`、`approvals`、`catalog_items`、`catalog_versions`、`license_state`、`tasks`、`backups`、`retention_settings`、`mfa_credentials`、`mfa_challenges`、`auth_providers`。
- 旧表扩展：`agents`(+`owner_user_id`,`path_scopes`,`registered_roots`)、`sessions`(+`organization_id`)、`login_events`(+`organization_id`)。
- `retention_settings` 迁移时插入默认行（`ON CONFLICT DO NOTHING`）；旧 `login_events` 哈希链回填与触发器重建逻辑保持不变。

## 13. 已知限制 / 未完成（如实声明）

1. OIDC / SAML / LDAP 登录流程未实现（仅配置结构、校验、脱敏、审计、状态查询）；SAML 仅配置校验。
2. MFA 未实现恢复码、WebAuthn、管理员强制策略；TOTP secret 以明文存于 `mfa_credentials`（数据库访问控制依赖 PostgreSQL 权限；未做应用层加密）。
3. 备份不提供自动恢复/恢复演练接口；恢复需离线人工执行。备份文件含凭据哈希，必须保护 `RH_BACKUP_DIR`。
4. 审计事件不参与保留清理（追加式哈希链约束）；`audit_days` 仅统计报告。
5. 许可证只限制新任务创建（过期/宽限）与 `reports`/`backups`/`sso` 功能位；席位/Agent/端点上限仅作为许可证字段与展示，未在创建用户/Agent 时强制计数。
6. 规则 DSL 的语义执行仍在 C++ 引擎；控制面只做存储/版本/权限/快照。
7. 跨组织隔离依赖 `organization_id` 与成员关系；历史遗留数据（`organization_id=''`）视为全局，对所有 staff 可见。
8. 组织不支持改名/改层级/删除的 PUT/DELETE 接口（本轮仅创建/查询/成员管理）。
