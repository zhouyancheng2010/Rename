# RenameHub 控制面企业能力 API 约定（第 1 轮 + 第 2 轮 identity/运维收尾）

> 本文档已与实际实现核对（`routes.go`、各 `*_handlers.go`、`internal/store/*.go`、`internal/oidc`、`internal/saml`、`internal/ldapclient`），并作为 cp-web-ui 联调契约。第 2 轮在保持第 1 轮全部接口兼容的前提下补齐：OIDC/SAML/LDAP 登录、MFA 恢复码/强制策略/密钥加密、WebAuthn 数据模型、备份恢复、保留清理扩展、许可证席位/端点强制、组织改名/删除、审批单条 GET 与审计导出说明。

所有接口位于 `/api/v1` 下，使用 `Authorization: Bearer <session token>`（Agent 接口使用 Agent token）。
成功：`{"ok":true,"data":{...}}`；失败：`{"ok":false,"code":"<stable_code>","message":"..."}`（个别冲突响应附带 `references` 等辅助字段）。
跨组织不可见对象统一返回 `404 not_found`（不泄露存在性）；角色不足 `403 forbidden`。时间均为 RFC3339 UTC 字符串。创建类接口成功返回 `200`（与现有 API 一致）。
`GET /api/v1/audit/verify` 的哈希链算法与历史事件完全不变（`organization_id` 不参与哈希材料）。
**匿名可访问**：`GET /health`、`POST /auth/login`、`POST /auth/register`（仅当开启自助注册）、`GET /auth/sso/status`、`GET /auth/oidc/login`、`GET /auth/oidc/callback`、`GET /auth/saml/login`、`POST /auth/saml/callback`、`GET /auth/saml/metadata`、`POST /auth/ldap/login`、`POST /auth/sso/exchange`。

## RBAC 与可见性总表

| 资源 | admin | operator | auditor |
|---|---|---|---|
| 组织 GET/成员 GET | 全部 | 仅所属组织（非成员 404） | 仅所属组织（非成员 404） |
| 组织 POST / PUT / DELETE | ✅ | ❌ 403 | ❌ 403 |
| 成员 POST/DELETE | ✅ | 仅 `org_admin`（否则 403；非成员 404） | ❌ 403（即使 org_admin 也只读） |
| 用户 scopes GET | 任意用户 | 仅本人（否则 403） | 仅本人（否则 403） |
| 用户 scopes PUT | ✅ | ❌ 403 | ❌ 403 |
| 审批 GET（列表/单条） | 全部 | 全局 + 所属组织 + 自己发起 | 全局 + 所属组织 |
| 审批 POST / decide | ✅（不能自批） | ✅（不能自批） | ❌ 403 |
| 许可证 GET | ✅ | ✅ | ✅ |
| 许可证 activate | ✅ | ❌ 403 | ❌ 403 |
| 规则/模板 GET | 全部 | 全局 + 所属组织 | 全局 + 所属组织 |
| 规则/模板 POST/PUT/DELETE | ✅ | 所属组织内任意；全局仅自己创建的 | ❌ 403 |
| 报表导出 | ✅ | ❌ 403 | ✅（审计/任务/审批等按所属组织 + 全局过滤） |
| 备份 GET/verify | ✅ | ❌ 403 | ✅ |
| 备份 POST/下载/**恢复** | ✅（恢复需二次确认或已批准审批） | ❌ 403 | ❌ 403 |
| 保留 GET | ✅ | ❌ 403 | ✅ |
| 保留 PUT / cleanup | ✅ | ❌ 403 | ❌ 403 |
| 任务 GET | 全部 | 全局 + 所属组织 + 自己发起 | 全局 + 所属组织 |
| 任务 POST/retry/cancel | ✅ | ✅（可见范围内） | ❌ 403 |
| 审计 GET/导出 | 全部 | ❌ 403 | 全局 + 所属组织 |
| MFA 管理（含恢复码） | 自己的 + 重置他人 | 仅自己的 | 仅自己的 |
| 身份提供方配置 `/auth/providers` | ✅ | ❌ 403 | ❌ 403 |
| SSO 状态 `/auth/sso/status` | ✅ | ✅ | ✅（**匿名也可读**，仅布尔状态） |
| SSO 登录发起/回调 | 匿名（由提供方配置开关控制） | 同左 | 同左 |
| 路径检查 `/paths/check` | ✅ | ✅ | ❌ 403 |
| WebAuthn 只读列表 | 自己的 | 自己的 | 自己的 |

Agent token（`/agent/tasks/claim`、`/agent/tasks/{id}/result`、`/agent/fs/check`）不属于用户 RBAC，只能操作自身范围。

## 0. 环境变量与工具

| 变量 | 默认 | 说明 |
|---|---|---|
| `RH_BACKUP_DIR` | `./backups` | 备份 JSON 文件目录；生产请放在受保护路径（备份含凭据哈希/加密后的 TOTP 种子） |
| `RH_LICENSE_HMAC_SECRET` | 空 | HMAC-SHA256 许可证验签密钥 |
| `RH_LICENSE_ED25519_PUBLIC_KEY` | 空 | Ed25519 公钥（PEM / hex / base64 32 字节） |
| `RH_MFA_ISSUER` | `RenameHub` | TOTP 发行方名称 |
| `RH_MFA_CHALLENGE_TTL_SECONDS` | `300`（30..1800） | 登录 MFA 挑战有效期 |
| `RH_MFA_ENCRYPTION_KEY` | 空 | 可选。TOTP 种子静态加密密钥（AES-256-GCM）：接受 32 字节原始值、64 位 hex、base64(32 字节) 或 ≥16 字符口令（SHA-256 派生）。为空时种子明文存储，API 明确返回 `secret_encrypted:false` / `encryption_configured:false` |
| `RH_MFA_REQUIRED_ROLES` | 空 | 可选。MFA 强制策略：逗号分隔 `admin,operator,auditor`，或 `all`/`*` 表示全局强制；空/none/off 表示关闭（默认）。启动时校验非法角色 |
| `RH_SSO_EXCHANGE_TTL_SECONDS` | `120`（30..600） | OIDC/SAML 回调后一次性交换码的有效期 |

许可证签名工具：`cmd/rh-license-sign`（构建产物 `build/agents/identity/rh-license-sign.exe` 或 `build/agents/cp-backend/rh-license-sign.exe`）
- HMAC：`RH_LICENSE_HMAC_SECRET=... rh-license-sign -tenant "Acme" -license-id lic-1 -days 365 -seats 50 -out license.json`
- Ed25519：`rh-license-sign -gen-ed25519` 生成密钥对；`RH_LICENSE_ED25519_PRIVATE_KEY=... rh-license-sign -alg ed25519 -tenant "Acme" -days 365`
- 其它参数：`-features`（逗号分隔，默认 `core,audit,approvals,rules,templates,tasks,reports,backups,sso,mfa`）、`-agents`、`-endpoints`、`-grace-days`、`-issued-at`、`-expires-at`、`-hmac-secret`、`-ed25519-private-key`。

## 1. 组织 / 成员（ENT-002，第 2 轮补齐改名/删除）

- `GET /organizations?kind=company|department|project` → `{organizations:[{id,name,slug,description,kind,parent_id,created_by,created_at,member_count}]}`
- `POST /organizations`（admin）body `{name, description?, slug?, kind?, parent_id?}` → `{organization:{...}}`
- `GET /organizations/{id}` → `{organization:{...}}`（admin 或成员）
- `PUT /organizations/{id}`（admin）body `{name?, slug?, description?, kind?, parent_id?}`（至少一个字段）→ `{organization:{...}}`
  - `name` 1..80 字符；`slug` 2..64 位 `[a-z0-9][a-z0-9-]*`；`description` ≤500；`kind` ∈ `company|department|project`；`parent_id` 可为 `""` 表示移到根。
  - 名称（忽略大小写）与 slug 唯一；`parent_id` 必须存在、不能是自身或自身后代（防环）。
  - 错误码：`invalid_organization`(422)、`organization_exists`(409)、`invalid_parent`(422)、`not_found`(404)。审计：`organization_updated`。
- `DELETE /organizations/{id}`（admin）body `{force?, confirm_name?}` 或 query `?force=true&confirm_name=<name>`（`confirm` 为别名）→ `{deleted:true,organization_id,organization:{id,name,slug},force,removed:{members_deleted,rules_deleted,templates_deleted},retained:{tasks,approvals,audit_events:true}}`
  - **安全删除策略**：
    1. 非强制：组织仍有关联成员/任务/审批/规则/模板/下级组织 → `409 organization_in_use`，响应附带 `references:{members,children,tasks,active_tasks,approvals,pending_approvals,rules,templates}`。
    2. 强制（`force=true`）：必须 `confirm_name` 与组织名称**完全一致**，否则 `422 confirmation_required`；仍有下级组织 → `409 organization_has_children`；仍有 queued/claimed/running 任务 → `409 organization_has_active_tasks`；仍有未过期 pending 审批 → `409 organization_has_pending_approvals`。
    3. 强制删除会删除成员关系与组织内规则/模板（`catalog_items` 及其版本）；**历史任务、审批与审计事件保留**（其 `organization_id` 指向已删除组织，仅管理员可见；成员关系消失后普通账号不再可见这些历史数据）。
    4. 删除成功后 `GET /organizations/{id}` 返回 404；审计：`organization_deleted`（目标 `organization:<id>`，事件保留 `organization_id`）。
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
- 错误码：`organization_exists`(409)、`invalid_organization`(422)、`invalid_parent`(422)、`member_exists`(409)、`invalid_org_role`(422)、`user_not_found`(404)、`last_org_admin`(409)、`organization_forbidden`(403 登录)、`organization_in_use`(409)、`organization_has_children`(409)、`organization_has_active_tasks`(409)、`organization_has_pending_approvals`(409)、`confirmation_required`(422)。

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

## 3. 审批 / 四眼（ENT-005，第 2 轮补齐单条 GET 与 backup_restore 动作）

- `GET /approvals?status=pending|approved|rejected|expired|all&organization_id=&limit=` → `{approvals:[...]}`
- `GET /approvals/{id}` → `{approval:{...}}`
  - 可见性同列表：admin 全部；operator 全局 + 所属组织 + 自己发起；auditor 全局 + 所属组织。不存在返回 `404 approval_not_found`；不可见返回 `404 not_found`（不泄露存在性）。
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
- `POST /backups/{id}/restore` 使用 action=`backup_restore` 的审批：`payload={"backup_id":"<backup id>"}`（`target_path` 留空，因为 `target_path` 仅用于文件系统路径校验；`target_id` 可填备份 ID 便于展示，不参与 plan_hash）。plan_hash = `ComputePlanHash("backup_restore", "", payload)`。
- 错误码补充：`invalid_approval`(422)、`invalid_decision`(422)、`approval_not_found`(404)、`approval_not_owned`(403)。

## 4. 许可证（ENT-007，第 2 轮补齐席位/端点强制）

- `GET /license`（admin/operator/auditor）→ `data:{status:"missing"|"active"|"expired"|"invalid",valid,expired,signature_valid,activated,license_id,tenant,seats,features,limits:{seats,agents,endpoints},issued_at,expires_at,grace_days,grace_until,alg,activated_at,activated_by,days_remaining,new_tasks_allowed,usage:{seats,agents,endpoints},limits_exceeded:[...],enforcement:{new_tasks_allowed,reason,limits:{seats:{limit,used,enforced,exceeded},agents:{...},endpoints:{...}}},note}`
  - `valid = signature_valid && !expired`；`missing` 时 `new_tasks_allowed:true`（未授权模式，全部功能放行）。
- `POST /license/activate`（admin）body `{license:"<JSON 文本或对象>"}`（接受 `signed_license` 别名）→ 同 GET 结构（含 `usage`、`limits_exceeded`、`enforcement.limits`）。
  - **激活时检查**：按当前用量计算是否超出 seats/agents/endpoints；超限不会阻止激活，但会在响应中返回 `limits_exceeded` 与逐项 `enforcement.limits`，并写审计 `license_limits_exceeded`；之后的新建资源请求按上限拒绝。
- 许可证文档：`{version:1,license_id,tenant,issued_at,expires_at,features:[...],limits:{seats,agents,endpoints},grace_days?,alg:"hmac-sha256"|"ed25519",signature}`。
  - 签名材料 = 规范化 payload JSON（字段顺序 `version,license_id,tenant,issued_at,expires_at,features,limits,grace_days,alg`；features 去重排序；时间 RFC3339 UTC；`alg` 缺省 `hmac-sha256`）。
  - HMAC 签名 = hex(HMAC-SHA256(secret, payload))；Ed25519 签名 = base64(Ed25519(payload))；验签同时接受 hex/base64 签名。
  - 密钥：`RH_LICENSE_HMAC_SECRET` / `RH_LICENSE_ED25519_PUBLIC_KEY`；未配置 → 503 `license_verification_unconfigured`。
  - 非法 JSON → 400 `invalid_license`；字段/版本/算法/签名错误 → 422 `license_invalid`。过期许可证可激活（`status:"expired"`）。
- **上限定义与强制**：
  - `seats` = 用户账号总数；`agents` = 未吊销 Agent 数（pending + active）；`endpoints` = 已激活（active）Agent 端点数量。
  - **`0` 表示不限**；仅当许可证 `valid`（签名有效且未过期）时强制上限；过期/宽限期只限制新任务，**不限制** seats/agents/endpoints（已有部署不会因到期而无法建号/建 Agent）。
  - 强制点：`POST /users`、`POST /auth/register`、SSO/LDAP 自动建号 → 403 `license_seat_limit_exceeded`；`POST /agents` → 403 `license_agent_limit_exceeded`；`POST /agents/register` → 403 `license_endpoint_limit_exceeded`（被拒绝时不消费一次性注册码）。
  - 到期策略：超过 `expires_at + grace_days` 后 `POST /tasks` 返回 403 `license_expired`；宽限期内 `new_tasks_allowed:true`、`enforcement.reason:"license_grace_period"`。**已有任务查询/领取/完成/取消/重试不受影响**；`license` 文档解析失败（invalid）时同样只阻止新任务（`license_expired`）。
  - 功能位：许可证已安装时，`reports`、`backups`、`sso` 端点要求 features 包含对应项，否则 403 `license_feature_denied`；未安装许可证时全部放行。核心端点（组织/用户/任务/规则/模板/审批/审计/Agent/MFA）不受 features 限制。
  - 审计：`license_activated`、`license_activation_failed`、`license_feature_denied`、`license_limits_exceeded`、`license_limit_denied`。

## 5. 规则与模板（ENT-009）

- `GET /rules?organization_id=&enabled=true|false&limit=` → `{rules:[...]}`；`POST /rules` body `{name,description?,organization_id?,definition,tags?,enabled?}`（`definition` 接受 `dsl`/`content` 别名；对象或字符串）→ `{rule:{...}}`
- `GET /rules/{id}` → `{rule:{...}}`；`PUT /rules/{id}`（部分字段，`version` 每次自增）→ `{rule:{...}}`；`DELETE /rules/{id}` → `{deleted:true,id}`；`GET /rules/{id}/versions` → `{versions:[{kind,item_id,version,name,description,definition,enabled,author,updated_by,tags,created_at}]}`
- rule 字段：`id,name,description,organization_id,version,enabled,author,author_id,updated_by,definition,tags,created_at,updated_at`
- `GET /templates?organization_id=&enabled=&limit=` → `{templates:[...]}`；`POST /templates` body `{name,description?,organization_id?,template,variables?,tags?,enabled?}`（`template` 接受 `content` 别名；字符串或对象；`variables` 对象或数组）→ `{template:{...}}`；`GET/PUT/DELETE /templates/{id}` 同构；`GET /templates/{id}/versions`。
- template 字段：`id,name,description,organization_id,version,enabled,author,author_id,updated_by,template,variables,tags,created_at,updated_at`（`variables` 缺省 `{}`）。
- 组织隔离：组织内对象对非成员不可见（列表不出现、直接访问 404）；全局对象（`organization_id:""`）所有登录角色可读。operator 可写所属组织对象；全局对象仅 admin 或作者可写（否则 403）；auditor 只读。组织内同名（忽略大小写）冲突 409 `rule_exists`/`template_exists`；不同组织可同名。
- 任务引用规则：`POST /tasks` 的 `rule_id` 必须可见且 `enabled=true`（否则 422 `rule_disabled`）；可带 `rule_version` 取历史版本（不存在 422 `invalid_rule_version`）；任务保存 `rule_snapshot`，保证旧版本任务可复现。规则所属组织会继承为任务组织；与显式任务组织不一致时 422 `invalid_task`。
- 错误码：`invalid_rule`/`invalid_template`(422)、`rule_exists`/`template_exists`(409)、`rule_disabled`(422)、`invalid_rule_version`(422)。

## 6. 报表导出与审计导出（ENT-010）

- `GET /reports/export?format=csv|json&kind=users|sessions|audit|agents|tasks|approvals[&organization_id=&limit=]`（admin/auditor；`reports` feature 门控；`limit` 默认 1000，最大 10000）
- `format=json`（默认）：`{ok:true,data:{kind,format:"json",generated_at,columns:[...],rows:[{...}],count}}`
- `format=csv`：响应 `text/csv; charset=utf-8`，UTF-8 BOM + CRLF + RFC4180 转义；`Content-Disposition: attachment; filename="renamehub-<kind>-<UTC yyyyMMdd-HHmmss>.csv"`；首行为 `columns`。
- 列：users=`id,name,display_name,role,created_at`；sessions=`public_id,user_name,display_name,role,ip,user_agent,organization_id,created_at,expires_at,last_seen_at`；audit=`id,created_at,user_name,event,target,organization_id,ip,prev_hash,hash`；agents=`id,name,description,status,owner_user_id,created_by,created_at,registered_at,last_seen_at,revoked_at,revoked_by`；tasks=`id,title,type,status,priority,agent_id,organization_id,requested_by,retry_count,max_retries,target_path,error,created_at,updated_at,claimed_at,completed_at`；approvals=`id,action,status,requested_by,organization_id,target_path,decided_by,decided_at,decision_comment,created_at,expires_at,used_at`。
- 不导出任何口令/令牌/密钥哈希（`password_hash`、`token_hash`、`client_secret` 等均不出现）。
- 组织过滤：`organization_id` 非成员 404；auditor 的 audit/tasks/approvals/sessions 仅所属组织 + 全局；users/sessions 按组织成员/会话组织过滤；agents 无组织维度（返回全部 Agent 元数据，不含密钥）。每次导出写审计 `report_exported`。
- **审计按组织/保留策略导出说明**：
  - 审计事件（`login_events`）是追加式哈希链，**永不物理删除**；`retention.audit_days` 只用于统计与报告（`POST /retention/cleanup` 返回 `audit_events_older_than_days`），不改变导出范围。
  - 按组织导出：`GET /reports/export?kind=audit&format=csv|json&organization_id=<org>`。auditor 必须为该组织成员，否则 404；不传 `organization_id` 时 auditor 仅得到所属组织 + 全局（`organization_id=""`）事件；admin 得到全部。
  - `GET /audit?organization_id=&limit=` 提供相同可见性语义的实时列表；`GET /audit/verify` 始终校验全量链（不受过滤影响）。
  - 导出不会截断历史审计；如需归档，请按组织/时间在客户端拆分导出文件。
- 错误码：`invalid_kind`/`invalid_format`(422)。

## 7. 备份、恢复与保留（ENT-011，第 2 轮补齐恢复与清理报告）

- `GET /backups`（admin/auditor；`backups` feature）→ `{backups:[{id,name,filename,label,size_bytes,sha256,status:"completed",table_counts,created_by,created_at}]}`
- `POST /backups`（admin；`backups` feature）body `{label?}`（≤80 字符）→ `{backup:{...}}`
  - 在单个 `REPEATABLE READ READ ONLY` 事务内导出核心表：`users, sessions, agents, organizations, organization_members, user_path_scopes, login_events, approvals, catalog_items, catalog_versions, tasks, license_state, retention_settings, mfa_credentials, mfa_recovery_codes, webauthn_credentials, auth_providers`（`backups` 自身、临时 `mfa_challenges`、`sso_login_states`、`sso_exchange_codes` 不导出）。
  - 文件 JSON：`{format_version:1, created_at, server_version, build_id, tables:{<table>:[...]}, table_counts:{...}}`；写临时文件 + fsync + 原子重命名；POSIX 下权限 0600；记录 sha256/size/时间/表行数；失败返回 500 `backup_failed` 且不留下元数据记录。
  - **备份文件包含凭据哈希与（加密或明文的）MFA 种子**：目录应仅管理员可读；API 列表/详情不返回文件内容；下载仅 admin 且写审计。
- `GET /backups/{id}` → `{backup:{...}}`；`GET /backups/{id}/verify` → `{backup_id,exists,sha256_match,size_match,sha256,size_bytes,recorded_sha256,recorded_size_bytes,verified_at}`（文件被篡改/丢失时返回 200 且匹配为 false）；`GET /backups/{id}/download`（admin）→ 附件 + 审计 `backup_downloaded`。
- **`POST /backups/{id}/restore`（admin；`backups` feature）** body `{approval_id?}` 或 `{confirm:true, confirm_sha256, confirm_backup_id?}`
  - **授权**：必须满足其一——(a) 四眼审批：`approval_id` 对应 action=`backup_restore`、已批准、未过期、未消费、请求者为本 admin、`payload.backup_id == {id}`（plan_hash 绑定），否则按 §3 返回 `approval_*`；(b) 管理员二次确认：`confirm=true` 且 `confirm_sha256` 等于备份记录 SHA256（大小写不敏感），若提供 `confirm_backup_id` 也必须等于 `{id}`。缺失/不匹配 → 422 `confirmation_required` / `confirmation_mismatch`。operator/auditor → 403。
  - **校验（任何破坏性操作之前）**：备份文件存在（否则 409 `backup_unavailable`）；文件 SHA256 与大小与记录一致（否则 422 `backup_checksum_mismatch`）；JSON 合法（否则 422 `backup_invalid`）；`format_version == 1`；表名仅限已知备份表；各表为对象数组且与 `table_counts` 一致；`users` 非空且至少包含一个 `admin` 账号（否则 422 `backup_invalid`）。
  - **自动安全备份**：校验通过后先创建 `label="pre-restore safety backup for <id>"` 的安全备份（记录与文件），写审计 `backup_created`；安全备份失败则中止恢复（500 `restore_failed`）。
  - **恢复范围**：单事务内清空并恢复元数据表：`users, agents, organizations, organization_members, user_path_scopes, sessions, mfa_credentials, mfa_recovery_codes, webauthn_credentials, auth_providers, license_state, retention_settings, catalog_items, catalog_versions, tasks, approvals`。**`login_events`（审计哈希链）永不修改**；临时 `mfa_challenges`、`sso_exchange_codes` 被清空。
  - **当前会话保留**：发起恢复的管理员会话在恢复后重新写入（若其用户在备份中存在），避免自我锁定；备份中的会话也会恢复。
  - **回滚**：任何步骤失败（外键/约束/管理员校验等）事务回滚，数据库保持原状；返回 500 `restore_failed`（`ErrRestoreNoAdmin`/未知表为 422 `backup_invalid`）。审计：`backup_restored` 或 `backup_restore_failed`（失败也写审计）。
  - 响应：`{restored:true,backup_id,mode:"approval"|"admin_confirmation",approval_id,restored_from,safety_backup,tables:{<table>:rows},preserved_session,audit_chain_preserved:true,audit_chain_valid,restored_at,note}`。
  - 限制：恢复应在维护窗口执行（未对并发写加全局表锁，仅用 advisory lock 串行化恢复请求）；备份需由同版本/兼容 schema 生成；跨版本恢复若缺少新增列会因 NOT NULL 失败并回滚。
- `GET /retention`（admin/auditor）→ `{retention:{audit_days,sessions_days,tasks_days,approvals_days,backups_days,backup_keep_count,cleanup_enabled,updated_by,updated_at,audit_append_only:true}}`
- `PUT /retention`（admin）body 上述字段任意子集 → `{retention:{...}}`；天数 1..3650、`backup_keep_count` 1..1000，否则 422 `invalid_retention`。
- `POST /retention/cleanup`（admin）body `{dry_run?:true|false, approval_id?}`（默认 `dry_run:true`；`dry_run:false` 必须带已批准 `approval_id`，否则 403 `approval_required`）→ `{cleanup:{dry_run,sessions_deleted,tasks_deleted,approvals_deleted,backups_deleted,backup_files_removed,mfa_challenges_deleted,login_attempts_deleted,sso_states_deleted,audit_events_retained:true,audit_events_older_than_days,audit_policy,policy:{...},executed_by,executed_at}}`
  - 清理范围：`sessions.expires_at < now - sessions_days`；终态任务（completed/failed/cancelled）`updated_at < now - tasks_days`；已决定审批 `COALESCE(decided_at, created_at) < now - approvals_days`；备份记录按 `backup_keep_count` 保留最新并删除 `created_at < now - backups_days` 的旧记录及对应文件（dry-run 不删文件/记录）；临时表：过期 `mfa_challenges`、过期 `sso_login_states`、过期 `sso_exchange_codes`、`updated_at < now - sessions_days` 的 `login_attempts`。
  - **审计事件永不物理删除**（`login_events` 为追加式哈希链，删除会破坏可验证性）；`audit_events_older_than_days` 仅统计并报告。
  - 审计：`backup_created`、`backup_downloaded`、`backup_restored`、`backup_restore_failed`、`retention_updated`、`retention_cleanup`。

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

## 9. MFA（ENT-004：TOTP + 恢复码 + 强制策略 + 加密存储）

- `GET /auth/mfa` → `{enabled,enabled_at,last_used_at,recovery_codes_total,recovery_codes_remaining,secret_encrypted,encryption_configured,policy:{enforced,required_roles,enforced_for_all,default_off,note},enrollment_required,webauthn_available:false}`
- `POST /auth/mfa/setup`（已登录；无请求体）→ `{secret,otpauth_url,issuer,account,enabled:false,secret_encrypted,encryption_configured,notice}`；已启用时 409 `mfa_already_enabled`
  - 配置 `RH_MFA_ENCRYPTION_KEY` 后，种子以 `enc:v1:<base64(nonce||ciphertext)>`（AES-256-GCM）存储；未配置时明文存储并在 `notice`/`secret_encrypted` 中明确提示。历史明文种子保持可读。
- `POST /auth/mfa/enable` body `{code, generate_recovery_codes?}`（默认 true）→ `{enabled:true,enabled_at,secret_encrypted,encryption_configured,recovery_codes:[...],recovery_codes_count,recovery_codes_notice}`；未 setup 409 `mfa_not_setup`；错误码 401 `invalid_mfa_code`。**恢复码明文仅在本次响应返回一次**，库中只存加盐 SHA-256（`salt:digest`）。
- `POST /auth/mfa/recovery-codes`（已登录，需 MFA 已启用）body `{code?|password?}`；`code` 可为当前 TOTP 动态码、未使用的一次性恢复码，或改传账号口令 → `{recovery_codes:[10 个],count,generated_at,previous_invalidated:true,notice}`；**重新生成会立即作废全部旧恢复码**；错误 401 `invalid_mfa_code`/`invalid_credentials`、409 `mfa_not_enabled`。审计 `mfa_recovery_codes_generated`。
- `POST /auth/mfa/disable` body `{code?|password?}`；`code` 可为 TOTP 或未使用恢复码 → `{enabled:false,recovery_codes_remaining:0}`；停用会删除凭据、挑战与全部恢复码；未启用 409 `mfa_not_enabled`。
- 登录：启用 MFA 的账号 `POST /auth/login`（密码正确后）返回 `{mfa_required:true,mfa_token,expires_at,user,mfa_enrollment_required:false,mfa_policy_required}`（不创建会话）；随后 `POST /auth/mfa/verify` body `{mfa_token,code}` → 与普通登录相同的 `{token,token_type,expires_at,user,organization_id,used_recovery_code,recovery_codes_remaining,mfa_enrollment_required:false}`。
  - `code`：6 位数字按 TOTP 校验（±1 步）；`XXXXX-XXXXX` 形式（或 10 位字母数字）按一次性恢复码校验，成功即标记已用并返回 `used_recovery_code:true` 与剩余数量。恢复码重放/已用 → 401 `invalid_mfa_code`。
  - 错误：401 `invalid_mfa_code`；401 `invalid_mfa_token`（挑战不存在/过期/已用/尝试耗尽）；挑战一次性、TTL 默认 300 秒、最多 5 次错误尝试，超限销毁。
  - 密码错误仍走 `invalid_credentials` 与登录锁定逻辑；`mfa_token` 不创建会话。
- `POST /users/{id}/mfa/reset`（admin）→ `{reset:true,user}`（清除凭据、未完成挑战与恢复码；审计 `mfa_reset`）。
- **MFA 强制策略**（默认关闭）：
  - 由 `RH_MFA_REQUIRED_ROLES` 配置（角色列表或 `all`）。策略命中的角色未启用 MFA 时：`POST /auth/login` 仍返回会话 token，但响应带 `mfa_enrollment_required:true`、`mfa_policy_required:true`，并写审计 `mfa_enrollment_required`；该账号访问业务接口返回 403 `mfa_enrollment_required`。
  - 豁免路径（用于完成绑定/退出）：`GET /auth/me`、`POST /auth/logout`、`GET /auth/mfa`、`POST /auth/mfa/setup`、`POST /auth/mfa/enable`、`POST /auth/mfa/disable`、`POST /auth/mfa/recovery-codes`、`GET /auth/webauthn`。
  - 完成 `setup` + `enable` 后限制立即解除。`GET /auth/sso/status` 的 `mfa_policy` 公开策略摘要（不含用户状态）。
- TOTP：RFC 6238，HMAC-SHA1，6 位，30 秒步长，±1 步窗口；secret 160-bit base32；`otpauth://totp/...`。
- **WebAuthn / Passkey**：本版本仅实现数据模型与只读接口（未完成登录验证）：
  - 表 `webauthn_credentials(id,user_id,credential_id,public_key,sign_count,name,transports,created_at,last_used_at,revoked_at)`。
  - `GET /auth/webauthn`（已登录）→ `{available:false,supported:false,credentials:[...],note}`；`POST /auth/webauthn/register` → 501 `webauthn_not_implemented`。`GET /auth/sso/status` 返回 `webauthn_available:false`。WebAuthn 不能作为登录因子。
- 错误码：`mfa_already_enabled`(409)、`mfa_not_setup`(409)、`mfa_not_enabled`(409)、`invalid_mfa_code`(401)、`invalid_mfa_token`(401)、`mfa_enrollment_required`(403)、`mfa_secret_unavailable`(503，密钥不匹配或加密种子无法解密)。
- 审计：`mfa_setup`、`mfa_enabled`、`mfa_disabled`、`mfa_reset`、`mfa_challenge_issued`、`mfa_verified`、`mfa_verify_failed`、`mfa_recovery_codes_generated`、`mfa_recovery_code_used`、`mfa_enrollment_required`。

## 10. 身份提供方与 SSO 登录（ENT-004，第 2 轮实现）

### 10.1 配置管理（admin）

- `GET /auth/providers`（admin）→ `{providers:[{type,enabled,configured,config,has_secret,updated_by,updated_at,login_enabled}]}`；始终返回 `oidc`、`saml`、`ldap` 三个槽位。`login_enabled = configured && enabled && 必填登录字段完整`。
- `PUT /auth/providers/{type}`（admin）body `{enabled?,config:{...}}` → `{provider:{...}}`；`DELETE /auth/providers/{type}`（admin）→ `{deleted:true,type}`。
- 配置结构（secret 响应脱敏为 `"***"`；再次提交 `"***"`/省略时保留原密钥；保存后写审计 `auth_provider_updated`/`auth_provider_deleted`）：
  - **OIDC**：`{issuer(https 或 localhost http),client_id,client_secret?,redirect_uri|redirect_url,scopes?[]}`；可选：`auto_create`(默认 false)、`default_role`(`operator`|`auditor`，默认 operator；`admin` 被拒绝)、`email_claim`(默认 email)、`name_claim`(默认 name)、`username_claim`(默认 preferred_username)、`require_verified_email`(默认 false)、`authorization_endpoint`/`token_endpoint`/`jwks_uri`（覆盖 discovery，便于内网/测试）。`scopes` 缺省 `openid profile email`。
  - **SAML**：`{entity_id(IdP entityID),sso_url?,certificate?,sp_entity_id?,acs_url?,idp_metadata?,idp_metadata_url?,attribute_mapping?{email,name,username},name_id_format?,auto_create?,default_role?}`；`sso_url+certificate` 与 `idp_metadata`/`idp_metadata_url` 至少提供一组；metadata 中的 entityID/SSO URL/签名证书用于补齐未显式配置的字段（显式字段优先）。`acs_url` 缺省由请求来源派生为 `<origin>/api/v1/auth/saml/callback`；`sp_entity_id` 缺省为 `acs_url` 的 origin。
  - **LDAP**：`{url(ldap:// 或 ldaps://),base_dn,bind_dn?,bind_password?,user_filter?,attribute_mapping?{username,email,display_name},start_tls?,tls_skip_verify?,timeout_seconds?(1..30),auto_create?,default_role?}`；`bind_password` 需配合 `bind_dn`；`user_filter` 缺省 `(|(uid={username})(sAMAccountName={username})(mail={username}))`；`auto_create` 对 LDAP 默认 **true**（可显式 false）。
- 错误码：`invalid_provider`(422)、`not_found`(404)。

### 10.2 SSO 状态（匿名可读）

- `GET /auth/sso/status`（无需登录）→ `{providers:{oidc:{configured,enabled,login_enabled},saml:{...},ldap:{...}},login_enabled,methods:["oidc"|"saml"|"ldap"...],local_login_enabled:true,webauthn_available:false,mfa_policy:{...},note}`
  - 只暴露布尔状态与策略摘要，**不返回任何配置、密钥、URL 或账号信息**；本地管理员登录始终可用。

### 10.3 OIDC 登录（Authorization Code + PKCE S256）

- `GET /auth/oidc/login` → 302 到 IdP `authorization_endpoint`（`response_type=code&client_id&redirect_uri&scope&state&nonce&code_challenge&code_challenge_method=S256`）。
  - 生成随机 state/nonce/PKCE verifier；仅将 `state` 的 SHA-256 摘要与 nonce/verifier/redirect_uri 存入 `sso_login_states`（10 分钟有效、一次性）。未启用 → 409 `sso_not_enabled`；discovery 失败 → 502 `sso_unavailable`。
  - discovery：`GET {issuer}/.well-known/openid-configuration`（校验返回的 issuer 与配置一致，缓存 10 分钟）；可用 `authorization_endpoint`/`token_endpoint`/`jwks_uri` 显式覆盖。
- `GET /auth/oidc/callback?state=&code=`（或 `?error=...`）→ 302 到 `/?sso_code=<一次性交换码>` 或 `/?sso_error=<公开错误码>`。
  - 原子消费 state（一次性；未知/过期/已用 → `sso_state_invalid`）；向 `token_endpoint` 以 `application/x-www-form-urlencoded` 提交 `grant_type=authorization_code, code, redirect_uri, client_id, code_verifier, client_secret?`；要求返回 `id_token`。
  - **ID Token 校验**：仅接受 `RS256`/`ES256`（拒绝 `none`/`HS256` 等）；按 `kid` 从 `jwks_uri` 取公钥（缓存 10 分钟，签名失败时刷新一次重试）；校验 `iss`（与 issuer 一致，忽略尾部 `/`）、`aud` 含 `client_id`、多 audience 时 `azp == client_id`、`exp`（60 秒时钟偏差）、`iat`/`nbf`、`nonce` 常量时间匹配；`sub` 必填；`require_verified_email=true` 时拒绝 `email_verified:false`。
  - **账号映射**：按 `username_claim`/`preferred_username` → email 本地部分 → `sub` 的顺序取账号名，清洗为控制面账号格式（2-32 位 `[A-Za-z0-9._-]`，邮箱取 @ 前部分，非法字符转 `.`，过短加 `sso-` 前缀，空则 `sso-<hash>`）；显示名取 `name_claim`/`name`/`preferred_username`/email（≤40 字符）；邮箱取 `email_claim`/`email`。
  - **建号**：已有同名账号直接关联；不存在时仅当 `auto_create=true` 才建号，角色取 `default_role`（`operator`/`auditor`，非法值在保存配置时已拒绝，运行时兜底 operator；**永不创建 admin**），并写审计 `user_sso_provisioned` + `sso_account_linked`；`auto_create=false` 且账号不存在 → 公开错误 `sso_account_not_found`（审计 `sso_login_failed`）。自动建号受许可证席位上限约束（超限 → `sso_license_limit`）。
  - 成功：写审计 `sso_login_succeeded`，生成一次性交换码（见 10.6），302 到 `/?sso_code=...`。
  - 失败：所有错误统一 302 到 `/?sso_error=<code>`（`sso_failed`/`sso_state_invalid`/`sso_access_denied`/`sso_account_not_found`/`sso_not_enabled`/`sso_license_limit`），**不向浏览器泄露内部原因**；详细原因仅写服务端日志与审计 `sso_login_failed`（目标 `provider:oidc`）。

### 10.4 SAML 登录（SP-initiated，HTTP-Redirect + HTTP-POST）

- `GET /auth/saml/login` → 302 到 IdP SSO URL（`SAMLRequest=<deflate+base64+urlencode>&RelayState=<随机值>`）。
  - AuthnRequest：`ID="_<随机>"`, `Version="2.0"`, `IssueInstant`, `Destination`, `AssertionConsumerServiceURL=<acs_url>`, `ProtocolBinding=HTTP-POST`, `<saml:Issuer><sp_entity_id>`, `<samlp:NameIDPolicy Format=... AllowCreate="true">`（默认 `emailAddress`）。
  - 一次性绑定：`RelayState` 的 SHA-256 摘要、`request_id`、ACS URL 存入 `sso_login_states`（10 分钟）。未启用 → 409 `sso_not_enabled`；配置/metadata 不可用 → 502 `sso_unavailable`。
- `POST /auth/saml/callback`（`application/x-www-form-urlencoded`：`SAMLResponse` base64 XML + `RelayState`）→ 302 到 `/?sso_code=...` 或 `/?sso_error=...`。
  - 消费 `RelayState` 对应 state（一次性）；`SAMLResponse` 解码并解析；**要求恰好一个 Assertion**。
  - **XML 签名校验（强制，至少一个签名）**：验证 Response 与/或 Assertion 上的 `<ds:Signature>`；若两者都有则两者都必须通过；签名必须引用其所在元素（`Reference URI="#<id>"` 必须指向该 Response/Assertion 的 ID，防签名包装）。支持：
    - 签名算法：`RSA-SHA256`（`http://www.w3.org/2001/04/xmldsig-more#rsa-sha256`）、`ECDSA-SHA256`；
    - 摘要算法：SHA-256（`http://www.w3.org/2001/04/xmlenc#sha256`）；
    - 转换：enveloped-signature + Exclusive C14N 1.0（无注释）或 Inclusive C14N 1.0（无注释）；
    - SignedInfo 规范化后验签；引用元素去除签名后规范化计算摘要并常量时间比较；证书有效期校验（±5 分钟）。
    - **不支持**（会拒绝）：XML 加密、RSA-SHA1/SHA-1 摘要、XPath/XSLT 转换、注释保留模式、DTD/实体引用、QName 属性值命名空间传播、多 Reference；复杂/非标准 C14N 的 IdP 可能校验失败（见 §13）。
  - **协议校验**：`StatusCode == Success`（否则 `sso_access_denied`）；Response 与 Assertion 的 `Issuer` 均等于配置 `entity_id`；`InResponseTo == 本次 request_id`；`Destination`（若存在）等于 `acs_url`；`Audience` 包含 `sp_entity_id`；`Conditions/NotBefore/NotOnOrAfter`（120 秒偏差）；`SubjectConfirmationData` 的 `InResponseTo`/`Recipient`/`NotOnOrAfter`（若存在）；Response/Assertion `IssueInstant` 不超前且不超过 15 分钟；`NameID` 非空。
  - **账号映射**：`attribute_mapping`（`{email,name,username}`）指定属性名（按 Name、FriendlyName 或 URI 末段匹配，大小写不敏感）；缺省按 `email|mail`、`name|displayName|cn`、`uid|sAMAccountName|preferred_username`；NameID 为邮箱时回退为邮箱/账号名；账号名清洗、建号与角色规则同 OIDC（`auto_create` 默认 false，`default_role` 仅 operator/auditor）。
  - 成功/失败处理、审计与错误码同 OIDC（`sso_login_succeeded`/`sso_login_failed`）。
- `GET /auth/saml/metadata`（匿名；SAML 启用时）→ `application/samlmetadata+xml`：SP `EntityDescriptor`（entityID=`sp_entity_id`，HTTP-POST ACS=`acs_url`，NameIDFormat），供 IdP 管理员配置。未启用返回 404。

### 10.5 LDAP / AD 登录

- `POST /auth/ldap/login`（匿名）body `{username|name|user, password|pass}` → 与本地登录相同的会话响应（或 MFA 挑战 `mfa_required` + `mfa_token`）；含 `provider:"ldap"`、`mfa_enrollment_required`、`mfa_policy_required`。
  - 流程：连接（`ldap://` + 可选 StartTLS，或 `ldaps://`；TLS 1.2+，默认校验证书，`tls_skip_verify:true` 为显式例外）→ 服务账号/匿名 bind → 子树搜索（`user_filter` 中 `{username}`/`%s` 先按 RFC 4515 转义再代入，防止过滤器注入）→ 要求唯一匹配（0 条 → 401 `invalid_credentials`，>1 条 → 401 `invalid_credentials` 并记审计）→ 以用户 DN + 提交口令 bind 校验。**空口令一律拒绝**（防匿名 bind 误判）。不返回 DN/属性。
  - 超时：`timeout_seconds`（1..30，默认 5）；连接/TLS/服务 bind/搜索失败 → 503 `ldap_unavailable`（审计 `sso_login_failed`）。
  - 账号映射：`attribute_mapping`（`username,email,display_name`）+ 缺省 `uid|sAMAccountName|userPrincipalName|cn`、`mail|userPrincipalName`、`displayName|cn`；账号名清洗规则同 OIDC。
  - 建号：`auto_create` 默认 **true**（可显式 false）；角色 `default_role`（默认 operator，仅 operator/auditor）；`auto_create=false` 且未建号 → 403 `ldap_account_not_provisioned`；席位上限 → 403 `license_seat_limit_exceeded`。
  - 失败限速：与本地登录共用锁定策略，按 `ldap:<username>` 计数（`RH_LOGIN_MAX_FAILURES`/`RH_LOGIN_LOCK_MINUTES`）；锁定时 429 `login_locked` + `Retry-After`。
  - 审计：`login_success`、`login_failed`、`login_locked`、`sso_login_succeeded`（目标 `provider:ldap`）、`sso_login_failed`。
  - 未启用 → 409 `sso_not_enabled`。

### 10.6 一次性交换码与 MFA 衔接

- `POST /auth/sso/exchange`（匿名）body `{code}` → `{token,token_type:"Bearer",expires_at,user,organization_id,provider,mfa_enrollment_required,mfa_policy_required}` 或（账号已启用 MFA）`{mfa_required:true,mfa_token,expires_at,user,provider,organization_id}`。
  - 交换码格式 `rhsso_<随机>`；库中仅存 SHA-256；TTL `RH_SSO_EXCHANGE_TTL_SECONDS`（默认 120 秒）；原子消费一次性；无效/过期/已用 → 401 `invalid_sso_code`。
  - 交换时创建与本地登录**完全相同**的会话并写 `login_success`；MFA 账号返回 `mfa_token`，随后走 `POST /auth/mfa/verify`（支持 TOTP/恢复码）。策略要求但未启用 MFA 时返回 `mfa_enrollment_required:true`（同本地登录）。
  - SSO 登录当前不绑定组织（`organization_id:""`，全局会话）；组织上下文可在登录后由管理员通过成员关系/会话管理处理。
- SSO 自动建号账号没有可用本地口令（库中为随机值的 bcrypt 哈希）；管理员仍可通过 `POST /users/{id}/password` 为其设置本地口令。
- 登录页（`web/index.html` + `app.js`）：读取匿名 `/auth/sso/status` 显示 OIDC/SAML 按钮与 LDAP 表单；处理 `?sso_code=`/`?sso_error=`；两步验证表单支持 TOTP 与“使用恢复码”切换；控制台“安全设置”弹窗支持绑定、启用（展示一次性恢复码）、重新生成恢复码、停用；MFA 强制策略生效时显示横幅并引导绑定。

## 11. 审计扩展（ENT-006）

- `login_events` 新增 `organization_id`（不参与哈希材料；历史链校验完全兼容）；`GET /audit` 与导出含 `organization_id`。
- `GET /audit` 返回字段：`id,user_name,event,target,ip,organization_id,prev_hash,hash,created_at`；`GET /audit/verify` 字段不变（`valid,total,verified,head_hash,first_invalid_id,first_invalid_index,reason,algorithm,genesis_hash,checked_at`）。
- 新事件类型：`organization_created`、`organization_updated`、`organization_deleted`、`organization_member_added`、`organization_member_removed`、`user_scopes_updated`、`approval_requested`、`approval_approved`、`approval_rejected`、`approval_used`、`license_activated`、`license_activation_failed`、`license_feature_denied`、`license_limits_exceeded`、`license_limit_denied`、`rule_created`、`rule_updated`、`rule_deleted`、`template_created`、`template_updated`、`template_deleted`、`task_created`、`task_claimed`、`task_completed`、`task_failed`、`task_retried`、`task_cancelled`、`task_denied`、`backup_created`、`backup_downloaded`、`backup_restored`、`backup_restore_failed`、`retention_updated`、`retention_cleanup`、`report_exported`、`mfa_setup`、`mfa_enabled`、`mfa_disabled`、`mfa_reset`、`mfa_challenge_issued`、`mfa_verified`、`mfa_verify_failed`、`mfa_recovery_codes_generated`、`mfa_recovery_code_used`、`mfa_enrollment_required`、`auth_provider_updated`、`auth_provider_deleted`、`user_sso_provisioned`、`sso_account_linked`、`sso_login_succeeded`、`sso_login_failed`、`agent_registration_denied`、`login_organization_denied`、`path_scope_denied`、`access_denied`（既有）。
- 目标格式：`organization:<id>`、`user:<id>`、`approval:<id>`、`rule:<id>`、`template:<id>`、`task:<id>`、`backup:<id>`、`license:<id>`、`provider:<type>`、`mfa:<userID>`、`report:<kind>`、`agent:<id>`。
- 追加式保证：`login_events` 的 UPDATE/DELETE 触发器保留；`VerifyAuditChain` 全量校验，不受列表过滤影响；恢复/清理均不修改 `login_events`。

## 12. 数据库迁移（幂等）

`store.Migrate` 在单事务 + advisory lock 内执行；新增 DDL 位于 `internal/store/enterprise_schema.go`，全部 `IF NOT EXISTS` / `ADD COLUMN IF NOT EXISTS`，兼容旧库并保留历史数据：
- 第 1 轮新表：`organizations`、`organization_members`、`user_path_scopes`、`approvals`、`catalog_items`、`catalog_versions`、`license_state`、`tasks`、`backups`、`retention_settings`、`mfa_credentials`、`mfa_challenges`、`auth_providers`。
- 第 2 轮新表：`sso_login_states`（一次性 OIDC/SAML 登录绑定）、`sso_exchange_codes`（一次性交换码）、`mfa_recovery_codes`（加盐哈希）、`webauthn_credentials`（WebAuthn 数据模型）。
- 旧表扩展：`agents`(+`owner_user_id`,`path_scopes`,`registered_roots`)、`sessions`(+`organization_id`)、`login_events`(+`organization_id`)。
- `retention_settings` 迁移时插入默认行（`ON CONFLICT DO NOTHING`）；旧 `login_events` 哈希链回填与触发器重建逻辑保持不变。

## 13. 已知限制 / 未完成（如实声明）

1. **WebAuthn / Passkey 未实现**：仅有数据模型、`webauthn_credentials` 表与只读 `GET /auth/webauthn`；`POST /auth/webauthn/register` 返回 501 `webauthn_not_implemented`；不能用于登录或第二因子。
2. **SAML 签名校验为最小实现**：仅支持 RSA-SHA256 / ECDSA-SHA256、SHA-256 摘要、enveloped-signature + Exclusive/Inclusive C14N 1.0（无注释）；不支持 XML 加密、RSA-SHA1/SHA-1、XPath/XSLT 转换、注释保留模式、QName 属性值命名空间传播、多 Reference、签名覆盖多个元素。使用非标准 C14N 或复杂结构的 IdP 可能校验失败；生产接入前请用真实 IdP 响应回归，必要时以标准 XMLDSig 库替换 `internal/saml`（接口保持不变）。未实现 SAML Single Logout、Attribute Query、加密断言、SP 签名 AuthnRequest。
3. **OIDC**：仅 Authorization Code + PKCE（S256）；不调用 userinfo 端点（ID Token 必须含所需声明）；不支持加密 ID Token（JWE）、implicit/hybrid 流、动态客户端注册、mTLS/private_key_jwt；client_secret 仅以表单参数提交（未使用 Basic 认证）；discovery/JWKS 有 10 分钟缓存，密钥轮换后最多一次刷新重试。
4. **LDAP**：使用标准库实现的精简 LDAPv3 客户端（**未新增 go.mod 依赖**，离线可构建）：支持 simple bind、子树搜索、StartTLS、LDAPS、AND/OR/NOT/等值/存在/子串/比较过滤器；不支持 SASL/Kerberos/AD 集成认证、分页/排序控件、引用跟随、组到角色映射、多 base DN、密码修改；搜索最多读取 2 条用于检测歧义；未对目录返回属性做缓存。
5. **MFA 密钥**：未配置 `RH_MFA_ENCRYPTION_KEY` 时 TOTP 种子明文存储（API 明确标记）；更换/丢失密钥后旧密文无法解密，登录返回 503 `mfa_secret_unavailable`，需管理员重置 MFA 或恢复原密钥；备份文件中的种子按存储形态（加密或明文）保存。恢复码仅存加盐 SHA-256，无法找回；重新生成会作废全部旧码。MFA 策略为环境变量配置（重启生效），未提供运行时管理界面/接口修改。
6. **备份恢复**：仅恢复元数据表，不恢复审计事件（追加式哈希链永不覆盖）；恢复期间未对并发写入加全局锁（仅 advisory lock 串行化恢复请求），建议维护窗口执行；跨 schema 版本的旧备份可能因缺少新增列而失败并回滚；强制删除组织后历史任务/审批的 `organization_id` 会指向已删除组织（仅管理员可见）；恢复不会回滚已下载/已外发的备份文件；不提供定时自动备份/自动恢复演练。
7. **审计**：`login_events` 永不物理删除；`retention.audit_days` 仅用于统计报告；归档需通过 `/reports/export?kind=audit` 按组织/时间自行导出。
8. **许可证**：`seats` = 用户数、`agents` = 未吊销 Agent 数、`endpoints` = 已激活 Agent 数；`0` 表示不限；仅在许可证有效（签名有效且未过期）时强制上限，过期/宽限期只阻止新任务；`invalid` 许可证同样只阻止新任务。未实现按功能位限制 seats/agents/endpoints。
9. **SSO 账号**：自动建号默认仅 operator/auditor，永不创建 admin；OIDC/SAML 默认 `auto_create=false`（LDAP 默认 true）；SSO 登录不绑定组织；自动建号受席位上限约束；SSO 账号无本地口令（管理员可重置设置）。账号按清洗后的用户名（`username_claim`/`preferred_username`/邮箱本地部分/`sub`，或 SAML NameID/属性，或 LDAP 映射属性）匹配已有本地账号；若 IdP 中允许与本地管理员同名，SSO 登录会关联到该管理员账号（仍受 MFA 与登录策略约束）。请管理员确保 IdP 用户名空间受控，或为管理员启用 MFA。
10. **规则 DSL 语义执行**仍在 C++ 引擎；控制面只做存储/版本/权限/快照。**跨组织隔离**依赖 `organization_id` 与成员关系；历史遗留数据（`organization_id=''`）视为全局，对所有 staff 可见。
