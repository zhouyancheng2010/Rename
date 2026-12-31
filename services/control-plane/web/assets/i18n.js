/* RenameHub control-plane console i18n runtime.
 *
 * The console renders Chinese source strings directly into the DOM. This
 * runtime keeps those sources untouched (so the default zh UI is byte-for-byte
 * the same) and translates text nodes / placeholder-like attributes in place
 * when English is selected. Originals are remembered on each node so switching
 * back to Chinese restores them, and a MutationObserver translates dynamically
 * rendered tables, modals and toasts.
 */
(function () {
  "use strict";

  var STORAGE_KEY = "renamehub.console.locale";
  var DICT = {
  "；保存后立即生效。当前后端仅支持允许根，不支持拒绝规则。": "; takes effect immediately after saving. The current backend supports allow-roots only, not deny rules.",
  "。恢复前会自动创建一个安全备份；恢复失败时事务回滚。": ". A safety backup is created automatically before restoring; the transaction rolls back if restore fails.",
  "· 角色可见性由 RBAC 控制": "· Role visibility is controlled by RBAC",
  "· 只读": "· read-only",
  "（该版本无内容记录）": "(No content recorded for this version)",
  "（空）": "(empty)",
  "（未定义变量）": "(no variables defined)",
  "（未授权）": "(unauthorized)",
  "（已过期）": "(expired)",
  "（用户、会话、组织、成员、审批、任务、规则/模板、许可证、保留策略、MFA、身份提供方）；": "(users, sessions, organizations, members, approvals, tasks, rules/templates, license, retention policy, MFA, identity providers);",
  "（有效性校验未通过）": "(validity check failed)",
  "有效性校验未通过": "validity check failed",
  "），禁止包含": "), and cannot contain",
  "+ 添加路径": "+ Add path",
  "2-32 位字母、数字、点、下划线或连字符": "2-32 letters, digits, dots, underscores or hyphens",
  "2-64 位字母、数字、点、下划线或连字符": "2-64 letters, digits, dots, underscores or hyphens",
  "6 位动态码": "6-digit code",
  "6 位动态码、XXXXX-XXXXX 恢复码或账号口令": "6-digit code, XXXXX-XXXXX recovery code or account password",
  "安全策略：存在下级组织时禁止删除；存在成员、任务、审批或规则/模板时默认拒绝。勾选“强制删除”并输入组织名称后，将同时删除成员关系与组织内规则/模板；历史任务、审批与审计事件保留。": "Security policy: deletion is blocked while sub-organizations exist; it is refused by default while members, tasks, approvals or rules/templates exist. Ticking “Force delete” and entering the organization name deletes memberships and in-organization rules/templates as well; historical tasks, approvals and audit events are kept.",
  "安全设置": "Security settings",
  "安全设置 · 两步验证": "Security settings · Two-factor authentication",
  "按 RBAC": "By RBAC",
  "按角色筛选": "Filter by role",
  "按事件筛选": "Filter by event",
  "按组织筛选": "Filter by organization",
  "版本": "Version",
  "绑定并启用": "Bind and enable",
  "保存（生成新版本）": "Save (create new version)",
  "保存保留策略": "Save retention policy",
  "保存范围": "Save scope",
  "保存路径范围": "Save path scope",
  "保存修改": "Save changes",
  "保存中…": "Saving…",
  "保留策略": "Retention policy",
  "保留清理": "Retention cleanup",
  "保留天数必须为 1–3650 之间的整数。": "Retention days must be an integer between 1 and 3650.",
  "保留天数或保留份数超出允许范围（天数 1–3650，份数 1–1000）。": "Retention days or copy count is out of range (days 1–3650, copies 1–1000).",
  "保留天数与保留份数必须为整数。": "Retention days and copy count must be integers.",
  "报表": "Reports",
  "报表导出": "Report export",
  "报表导出格式无效。": "Invalid report export format.",
  "报表返回内容为空": "Report returned empty content",
  "报表数据类型无效。": "Invalid report data type.",
  "报表摘要": "Report summary",
  "备份": "Backups",
  "备份 ID": "Backup ID",
  "备份 SHA256（复制/粘贴以二次确认）": "Backup SHA256 (copy/paste to confirm)",
  "备份包含凭据哈希，下载与保管请遵循组织的数据安全要求。恢复需管理员二次确认（核对 SHA256）或已批准的四眼审批（action=backup_restore，payload.backup_id=备份 ID）；恢复前自动创建安全备份，仅恢复元数据表，不覆盖审计哈希链。": "Backups contain credential hashes; download and store them according to your organization's data-security requirements. Restore requires admin re-confirmation (SHA256 check) or an approved four-eyes approval (action=backup_restore, payload.backup_id=backup ID); a safety backup is created automatically before restoring, only metadata tables are restored, and the audit hash chain is not overwritten.",
  "备份保留份数": "Backup copies to keep",
  "备份保留份数必须为 1–1000 之间的整数。": "Backup copies to keep must be an integer between 1 and 1000.",
  "备份保留天数": "Backup retention days",
  "备份标签（可选）": "Backup label (optional)",
  "备份标签无效。": "Invalid backup label.",
  "备份创建失败，请检查后端日志与备份目录权限。": "Backup creation failed; check backend logs and backup directory permissions.",
  "备份恢复完成": "Backup restore completed",
  "备份列表": "Backup list",
  "备份文件结构、版本或内容不合法，无法恢复（例如缺少管理员账号）。": "The backup file structure, version or content is invalid and cannot be restored (for example, no administrator account).",
  "备份文件缺失或无法读取，无法恢复。": "The backup file is missing or unreadable and cannot be restored.",
  "备份文件校验通过": "Backup file verification passed",
  "备份文件校验未通过，请检查备份目录与文件完整性": "Backup file verification failed; check the backup directory and file integrity",
  "备份文件与记录的 SHA256/大小不一致，已拒绝恢复。": "The backup file's SHA256/size does not match the record; restore refused.",
  "备份详情": "Backup details",
  "备份已创建": "Backup created",
  "备份已恢复，已自动创建恢复前安全备份": "Backup restored; a pre-restore safety backup was created automatically",
  "备份与保留": "Backups & retention",
  "备注": "Notes",
  "本版本仅提供数据模型与只读接口，尚未启用登录验证": "This version only provides the data model and read-only API; login verification is not enabled yet",
  "本机工作台": "Local workbench",
  "本机工作台运行在 Windows 电脑上。请先启动 RenameHub 桌面端或本机服务，再点击“本机工作台”。": "The local workbench runs on a Windows computer. Start the RenameHub desktop app or local service first, then click “Local workbench”.",
  "本机控制台可运行 build\\bin\\control-plane\\rh-server.exe；NAS 部署可在容器内执行。新口令至少 6 位。": "The local console can run build\\bin\\control-plane\\rh-server.exe; for NAS deployments run it in the container. The new password must be at least 6 characters.",
  "本人提交": "Submitted by me",
  "本人提交的审批需由其他管理员审批，不能自批。": "Approvals you submitted must be decided by another administrator; you cannot approve your own request.",
  "编辑": "Edit",
  "标签（可选，逗号分隔）": "Tags (optional, comma-separated)",
  "表行数": "Table rows",
  "不绑定组织（全局）": "No organization (global)",
  "不会修改审计哈希链": "Does not modify the audit hash chain",
  "不能审批自己提交的申请": "You cannot approve your own request",
  "不能移除组织最后一个管理员。": "Cannot remove the last administrator of the organization.",
  "部门": "Department",
  "操作": "Actions",
  "操作冲突，请刷新后重试。": "Operation conflict; refresh and try again.",
  "操作失败": "Operation failed",
  "操作失败，请重试。": "Operation failed; please try again.",
  "查看": "View",
  "查看结果": "View result",
  "查看全部": "View all",
  "查看全部任务": "View all tasks",
  "产品": "Product",
  "产品版本": "Product version",
  "尝试": "Attempts",
  "成功": "Succeeded",
  "成员": "Members",
  "成员列表": "Member list",
  "初始化失败，请重试。": "Initialization failed; please try again.",
  "初始口令": "Initial password",
  "创建备份": "Create backup",
  "创建后可在组织列表中点击“成员”添加账号；成员仅能访问所属组织的数据。": "After creation, click “Members” in the organization list to add accounts; members can only access data of their own organization.",
  "创建后只显示一次一次性注册码；Agent 通过注册接口换取令牌。": "The one-time registration code is shown only once after creation; Agents exchange it for a token via the registration API.",
  "创建人": "Created by",
  "创建任务": "Create task",
  "创建时间": "Created",
  "创建账号": "Create account",
  "创建组织": "Create organization",
  "从组织": "from",
  "存在排队/执行中任务或待审批记录时，即使强制删除也会被拒绝，请先处理。": "Force delete is refused while queued/running tasks or pending approvals exist; handle them first.",
  "错误信息": "Error message",
  "大小": "Size",
  "大小匹配": "Size matches",
  "待处理": "Pending",
  "待激活": "Pending activation",
  "待审批": "Pending approval",
  "待注册": "Pending registration",
  "单点登录": "Single sign-on",
  "单点登录请求已失效或已使用，请重新发起登录。": "The SSO request expired or was already used; start the login again.",
  "单点登录失败，请重试。": "SSO failed; please try again.",
  "单点登录失败，请重试或联系管理员。": "SSO failed; try again or contact an administrator.",
  "单点登录失败，请重试或联系管理员查看审计日志。": "SSO failed; try again or ask an administrator to check the audit log.",
  "单点登录未启用，请使用本地账号登录。": "SSO is not enabled; sign in with a local account.",
  "单点登录一次性凭证已失效，请重新发起登录。": "The one-time SSO credential expired; start the login again.",
  "单点登录由管理员在控制台配置；登录失败不会显示具体原因，请联系管理员查看审计日志。": "SSO is configured by an administrator in the console; login failures do not show details—contact an administrator to check the audit log.",
  "单点登录由管理员在控制台配置；登录失败不会显示具体原因。": "SSO is configured by an administrator in the console; login failures do not show details.",
  "当前动态码 / 恢复码 / 账号口令（用于重新生成恢复码或停用）": "Current code / recovery code / account password (to regenerate recovery codes or disable)",
  "当前会话": "Current session",
  "当前会话保留": "Keep current session",
  "当前会话到期": "Current session expires",
  "当前角色不可查看审计日志": "The current role cannot view the audit log",
  "当前角色要求启用两步验证（MFA）。在完成绑定前，业务接口将被限制访问。": "The current role requires two-factor authentication (MFA). Business APIs are restricted until enrollment is complete.",
  "当前没有活跃会话": "No active sessions",
  "当前尚未激活许可证。": "No license is activated yet.",
  "当前尚未激活许可证。请管理员点击右上角“激活许可证”，粘贴离线许可证完成激活。": "No license is activated yet. Ask an administrator to click “Activate license” in the top right and paste the offline license.",
  "当前未过期的登录会话": "Login sessions that have not expired",
  "当前许可证未包含该功能。": "The current license does not include this feature.",
  "当前用量": "Current usage",
  "导出 CSV": "Export CSV",
  "导出 JSON": "Export JSON",
  "导出报表": "Export report",
  "导出内容为空": "Export content is empty",
  "导出数据类型": "Export data type",
  "导出说明": "Export notes",
  "导出中…": "Exporting…",
  "导出字段不含口令、令牌、密钥哈希；审计导出仅包含所属组织与全局事件。": "Exported fields exclude passwords, tokens and key hashes; audit exports include only the organization and global events.",
  "到期时间": "Expires",
  "登录": "Sign in",
  "登录、会话、账号与 Agent 操作的追加式审计记录": "Append-only audit records of logins, sessions, accounts and Agent operations",
  "登录成功": "Signed in",
  "登录控制台": "Sign in to the console",
  "登录失败": "Sign-in failed",
  "登录失败，请稍后重试。": "Sign-in failed; please try again later.",
  "登录时间": "Signed in at",
  "登录中…": "Signing in…",
  "低": "Low",
  "低（20）": "Low (20)",
  "吊销": "Revoke",
  "吊销 Agent": "Revoke Agent",
  "吊销后该 Agent 的令牌立即失效，未使用的注册码也无法再注册。此操作不可撤销。": "Revoking immediately invalidates the Agent's token, and unused registration codes can no longer register. This cannot be undone.",
  "动态码": "Code",
  "动态码或恢复码不正确，请重试。": "Incorrect code or recovery code; please try again.",
  "端点": "Endpoints",
  "端点 Agent 的一次性注册码、令牌前缀与吊销": "One-time registration codes, token prefixes and revocation for endpoint Agents",
  "二次确认信息与备份不一致，请核对备份 ID 与 SHA256。": "Re-confirmation data does not match the backup; check the backup ID and SHA256.",
  "返回重新登录": "Back to sign in",
  "风险等级": "Risk level",
  "否": "No",
  "服务暂时不可用，请稍后重试（HTTP 503）。": "Service temporarily unavailable; please try again later (HTTP 503).",
  "服务状态": "Service status",
  "复制": "Copy",
  "该单点登录账号尚未在控制台开通，请联系管理员。": "This SSO account has not been provisioned in the console; contact an administrator.",
  "该目录账号尚未开通控制台账号，请联系管理员。": "This directory account has no console account yet; contact an administrator.",
  "该任务当前状态不可取消。": "The task cannot be cancelled in its current state.",
  "该任务当前状态不可重试。": "The task cannot be retried in its current state.",
  "该任务当前状态不可重试（仅失败任务可重试）。": "The task cannot be retried in its current state (only failed tasks can be retried).",
  "该审批已被其他任务使用，请重新提交审批。": "This approval was already used by another task; submit a new approval.",
  "该审批已处理，请刷新列表后查看。": "This approval has already been decided; refresh the list to view it.",
  "该审批已过期，请重新提交。": "This approval has expired; submit a new one.",
  "该账号已启用两步验证。请输入身份验证器中的 6 位动态码，或勾选下方使用一次性恢复码。": "This account has two-factor authentication enabled. Enter the 6-digit code from your authenticator app, or tick below to use a recovery code.",
  "该账号已启用两步验证。请输入身份验证器中的 6 位动态码，或使用一次性恢复码。": "This account has two-factor authentication enabled. Enter the 6-digit code from your authenticator app, or use a one-time recovery code.",
  "该账号已是组织成员。": "This account is already an organization member.",
  "该组织暂无成员，可在上方选择账号添加。": "This organization has no members yet; select an account above to add.",
  "该组织暂无成员。": "This organization has no members yet.",
  "改名": "Rename",
  "概览": "Overview",
  "高": "High",
  "高（80）": "High (80)",
  "高风险（需审批）": "High risk (approval required)",
  "高风险任务": "High-risk task",
  "高风险任务、保留清理等操作需先提交审批，并由其他管理员批准（四眼原则）。提交后不能由本人批准。": "High-risk tasks, retention cleanup and similar operations must be submitted for approval and approved by another administrator (four-eyes principle). You cannot approve your own request.",
  "高风险任务需要先获得审批：请先创建并批准审批，再填写审批 ID。": "High-risk tasks require approval first: create and approve an approval, then enter its ID.",
  "高风险任务与变更的四眼审批": "Four-eyes approval for high-risk tasks and changes",
  "更新保留策略": "Update retention policy",
  "更新规则": "Update rule",
  "更新路径范围": "Update path scope",
  "更新模板": "Update template",
  "更新人": "Updated by",
  "更新身份提供方": "Update identity provider",
  "更新时间": "Updated",
  "更新组织": "Update organization",
  "公司": "Company",
  "构建号": "Build ID",
  "关闭": "Close",
  "关闭提示": "Dismiss",
  "关联审批": "Linked approval",
  "关联审批尚未批准，无法创建任务。": "The linked approval is not approved yet; the task cannot be created.",
  "管理员": "Administrator",
  "管理员的关键操作会追加写入带哈希链的审计日志，可在审计页校验完整性。": "Key administrator operations are appended to the hash-chained audit log; verify its integrity on the Audit page.",
  "管理员二次确认": "Admin re-confirmation",
  "规则": "Rules",
  "规则变更": "Rule change",
  "规则库": "Rule library",
  "规则快照（rule_snapshot）": "Rule snapshot (rule_snapshot)",
  "规则模板": "Rules & templates",
  "规则内容": "Rule content",
  "规则内容无效，请检查名称与定义。": "Invalid rule content; check the name and definition.",
  "规则新版本": "New rule version",
  "规则与模板": "Rules & templates",
  "规则与模板的版本、启用状态与组织/角色范围": "Versions, enabled state and organization/role scope of rules and templates",
  "规则与模板库": "Rule & template library",
  "哈希链校验失败": "Hash chain verification failed",
  "后端未配置许可证验签密钥，暂时无法激活。": "The backend has no license verification key configured; activation is unavailable.",
  "后以 AES-GCM 加密存储。": ".",
  "换取 Agent 令牌。": " to exchange for an Agent token.",
  "恢复": "Restore",
  "恢复备份": "Restore backup",
  "恢复备份失败": "Restore backup failed",
  "恢复表行数": "Restored table rows",
  "恢复此备份": "Restore this backup",
  "恢复方式": "Restore method",
  "恢复将用该备份覆盖控制面": "Restoring will overwrite the control plane with this backup",
  "恢复接口会先校验 SHA256、大小、格式版本、表结构与管理员账号。恢复期间请勿执行其他写操作。": "The restore API first verifies SHA256, size, format version, table structure and administrator accounts. Do not run other write operations during restore.",
  "恢复来源": "Restore source",
  "恢复码": "Recovery codes",
  "恢复前安全备份": "Pre-restore safety backup",
  "恢复失败并已回滚，数据库保持原状；请检查后端日志。": "Restore failed and was rolled back; the database is unchanged. Check backend logs.",
  "恢复时间": "Restored at",
  "恢复需管理员二次确认（核对 SHA256）或已批准的四眼审批；恢复前自动创建安全备份，仅恢复元数据表，不覆盖审计哈希链。审计事件永不物理删除，可按组织导出：报表页选择“审计”并指定组织。": "Restore requires admin re-confirmation (SHA256 check) or an approved four-eyes approval; a safety backup is created automatically before restoring, only metadata tables are restored, and the audit hash chain is not overwritten. Audit events are never physically deleted and can be exported per organization: select “Audit” on the Reports page and choose an organization.",
  "会话": "Sessions",
  "会话保留天数": "Session retention days",
  "会话管理": "Session management",
  "会话已失效": "Session expired",
  "会话已失效，请重新登录。": "Session expired; please sign in again.",
  "会话有效期": "Session lifetime",
  "活跃": "Active",
  "活跃会话": "Active sessions",
  "或": "or",
  "或使用企业账号登录": "Or sign in with an enterprise account",
  "或使用已批准的四眼审批 ID（可选，填写后优先）": "Or use an approved four-eyes approval ID (optional; takes precedence when filled)",
  "激活时间": "Activated at",
  "激活许可证": "Activate license",
  "计划哈希": "Plan hash",
  "记住账号": "Remember account",
  "加入时间": "Joined at",
  "加载备份": "Load backup",
  "加载路径范围": "Load path scope",
  "加载失败": "Failed to load",
  "加载失败，请点击上方“重试”。": "Failed to load; click “Retry” above.",
  "加载失败，请稍后重试。": "Failed to load; please try again later.",
  "加载中…": "Loading…",
  "将立即对控制面核心数据表创建一致性备份，并记录 SHA256、大小与表行数。备份文件包含凭据哈希，请妥善保管备份目录；备份期间可能占用一定 I/O。": "Creates a consistency backup of the core control-plane tables and records its SHA256, size and table row counts. Backup files contain credential hashes; store the backup directory securely. Backups may use noticeable I/O.",
  "将账号": "Remove account",
  "角色": "Role",
  "角色范围": "Role scope",
  "角色可见性": "Role visibility",
  "接口不可用（HTTP 404）": "API unavailable (HTTP 404)",
  "接口不支持（HTTP 405）": "API does not support this operation (HTTP 405)",
  "仅限 RenameHub 授权用户使用": "For authorized RenameHub users only",
  "紧急": "Critical",
  "紧急（100）": "Critical (100)",
  "进行中": "In progress",
  "禁止": "Forbidden",
  "拒绝": "Reject",
  "拒绝访问": "Access denied",
  "拒绝后该审批事项不会生效，申请人可修改后重新提交。": "After rejection this approval will not take effect; the requester can modify and resubmit.",
  "拒绝审批": "Reject approval",
  "绝对路径，例如 D:\\数据\\财务 或 \\\\server\\share": "Absolute path, e.g. D:\\Data\\Finance or \\\\server\\share",
  "开始绑定身份验证器": "Start binding authenticator",
  "开始备份": "Start backup",
  "开始时间": "Started at",
  "可用": "Available",
  "空闲": "Idle",
  "控制面数据备份、保留天数与清理策略": "Control-plane data backups, retention days and cleanup policy",
  "控制台导航": "Console navigation",
  "控制台构建、运行环境与说明": "Console build, runtime environment and notes",
  "控制台离线": "Console offline",
  "控制台提供多角色登录（管理员、运维、审计员）、会话管理、审计哈希链与 Agent 管理。": "The console provides multi-role sign-in (administrator, operator, auditor), session management, audit hash chain and Agent management.",
  "控制台已注册账号": "Accounts registered in the console",
  "控制台运行状态与最近活动": "Console status and recent activity",
  "控制台在线": "Console online",
  "口令": "Password",
  "口令至少 6 位。": "Password must be at least 6 characters.",
  "宽限天数": "Grace days",
  "来源": "Source",
  "来源 IP": "Source IP",
  "来源IP": "Source IP",
  "类型": "Type",
  "离线": "Offline",
  "离线许可证": "Offline license",
  "离线许可证状态、到期时间与授权功能": "Offline license status, expiry and licensed features",
  "立即备份": "Back up now",
  "立即启用": "Enable now",
  "例如 10": "e.g. 10",
  "例如 24": "e.g. 24",
  "例如 3": "e.g. 3",
  "例如 30": "e.g. 30",
  "例如 365": "e.g. 365",
  "例如 90": "e.g. 90",
  "例如：财务, 归档, 2026": "e.g. Finance, Archive, 2026",
  "例如：财务部 / 2026 归档项目": "e.g. Finance / 2026 Archive Project",
  "例如：财务部 Windows 端点": "e.g. Finance Windows endpoint",
  "例如：财务归档标准命名": "e.g. Finance archive standard naming",
  "例如：财务目录 2026 归档重命名": "e.g. Finance folder 2026 archive rename",
  "例如：发布前备份 / 月度归档": "e.g. Pre-release backup / Monthly archive",
  "例如：运维管理员": "e.g. Operations admin",
  "例如：张三": "e.g. Zhang San",
  "例如：D:\\数据\\财务\\2026": "e.g. D:\\Data\\Finance\\2026",
  "两步验证": "Two-factor authentication",
  "两步验证会话已失效，请重新登录。": "The two-factor authentication session expired; please sign in again.",
  "两步验证挑战已失效，请重新登录。": "The two-factor authentication challenge expired; please sign in again.",
  "两步验证已启用。请立即保存以下一次性恢复码；关闭后无法再次查看，每个恢复码只能使用一次。": "Two-factor authentication is enabled. Save the one-time recovery codes below now; they cannot be viewed again after closing, and each code works only once.",
  "两步验证已停用，恢复码已全部作废。": "Two-factor authentication is disabled; all recovery codes are invalidated.",
  "两步验证支持 TOTP 动态码与一次性恢复码；可通过右上角“安全设置”绑定、重置恢复码或停用。TOTP 密钥在配置": "Two-factor authentication supports TOTP codes and one-time recovery codes; bind it, regenerate recovery codes or disable it via “Security settings” in the top right. TOTP secrets are stored with AES-GCM encryption after configuring",
  "两次输入的口令不一致。": "The two passwords do not match.",
  "领取任务": "Claim task",
  "领取时间": "Claimed at",
  "留空并保存将清除该账号的路径范围；清空后按后端策略可能表示不限制。": "Saving with an empty list clears this account's path scope; depending on backend policy an empty scope may mean unrestricted.",
  "路径": "Path",
  "路径包含非法的 .. 穿越。": "Path contains an illegal .. traversal.",
  "路径范围": "Path scope",
  "路径范围变更": "Path scope change",
  "路径范围格式无效：必须是绝对路径且不能包含 ..。": "Invalid path scope format: entries must be absolute paths and cannot contain ..",
  "路径范围用于限制该账号可操作的目标路径。每行填写一个允许访问的绝对路径（例如": "Path scope limits the target paths this account can operate on. Enter one allowed absolute path per line (for example",
  "路径格式无效。": "Invalid path format.",
  "没有可添加的账号": "No accounts available to add",
  "没有匹配的审计记录": "No matching audit records",
  "密钥（手动录入）": "Secret key (manual entry)",
  "密钥存储": "Secret storage",
  "描述": "Description",
  "描述（可选）": "Description (optional)",
  "名称": "Name",
  "模板": "Templates",
  "模板变更": "Template change",
  "模板变量": "Template variables",
  "模板变量 JSON（可选）": "Template variables JSON (optional)",
  "模板变量必须是合法 JSON。": "Template variables must be valid JSON.",
  "模板库": "Template library",
  "模板内容": "Template content",
  "模板内容，例如命名模板或 JSON 结构": "Template content, e.g. a naming template or JSON structure",
  "模板内容无效，请检查名称与内容。": "Invalid template content; check the name and content.",
  "模板新版本": "New template version",
  "默认关闭（可选）": "Off by default (optional)",
  "目标 Agent（可选）": "Target Agent (optional)",
  "目标路径": "Target path",
  "目标路径（可选）": "Target path (optional)",
  "目标路径超出 Agent 注册的根目录范围。": "Target path is outside the root directories registered by the Agent.",
  "目标路径超出当前账号或 Agent 的路径范围。": "Target path is outside the current account's or Agent's path scope.",
  "目录服务暂时不可用，请稍后重试或联系管理员。": "The directory service is temporarily unavailable; try again later or contact an administrator.",
  "目录口令": "Directory password",
  "目录账号或邮箱": "Directory account or email",
  "排队": "Queued",
  "排队中": "Queued",
  "批准": "Approve",
  "批准后该审批事项生效；请确认申请内容与影响范围。": "After approval this approval takes effect; confirm the request and its impact.",
  "批准审批": "Approve approval",
  "普通": "Normal",
  "普通（50）": "Normal (50)",
  "其他": "Other",
  "企业功能": "Enterprise features",
  "企业功能页（组织、审批、任务、规则与模板、许可证、报表、备份）按角色显示；仅管理员可执行写操作，运维与审计员只读。": "Enterprise pages (organizations, approvals, tasks, rules & templates, license, reports, backups) are shown by role; only administrators can perform write operations, while operators and auditors are read-only.",
  "启用": "Enable",
  "启用 MFA": "Enable MFA",
  "启用定期清理策略": "Enable scheduled cleanup policy",
  "启用后，登录时需要输入身份验证器（如 Microsoft Authenticator、Google Authenticator）中的 6 位动态码，或使用一次性恢复码。TOTP 密钥只会在绑定步骤中显示一次。": "When enabled, sign-in requires the 6-digit code from an authenticator app (such as Microsoft Authenticator or Google Authenticator) or a one-time recovery code. The TOTP secret is shown only once during binding.",
  "启用失败，请重试。": "Enable failed; please try again.",
  "签发 MFA 挑战": "Issue MFA challenge",
  "签发时间": "Issued at",
  "签名算法": "Signature algorithm",
  "签名校验": "Signature verification",
  "强制删除（同时删除成员关系与组织内规则/模板）": "Force delete (also delete memberships and in-organization rules/templates)",
  "强制删除需要输入与组织名称完全一致的确认文本。": "Force delete requires confirmation text that exactly matches the organization name.",
  "清理保留数据": "Clean up retained data",
  "请勾选确认恢复。": "Tick the confirmation to restore.",
  "请立即保存以下一次性注册码。关闭后无法再次查看，只能吊销并重新创建 Agent。": "Save the one-time registration code below now. It cannot be viewed again after closing; you would have to revoke and recreate the Agent.",
  "请立即保存这些恢复码；关闭后无法再次查看，每个恢复码只能使用一次。": "Save these recovery codes now; they cannot be viewed again after closing, and each code works only once.",
  "请求人": "Requester",
  "请求失败": "Request failed",
  "请输入 6 位动态码。": "Enter the 6-digit code.",
  "请输入 Agent 名称。": "Enter the Agent name.",
  "请输入 LDAP 账号和口令。": "Enter the LDAP account and password.",
  "请输入备份 SHA256 以完成二次确认。": "Enter the backup SHA256 to complete re-confirmation.",
  "请输入初始口令。": "Enter the initial password.",
  "请输入当前动态码、恢复码或账号口令。": "Enter the current code, recovery code or account password.",
  "请输入动态码或恢复码。": "Enter the code or recovery code.",
  "请输入口令": "Enter password",
  "请输入名称。": "Enter a name.",
  "请输入任务名称。": "Enter a task name.",
  "请输入新口令。": "Enter the new password.",
  "请输入一个尚未使用的一次性恢复码（格式 XXXXX-XXXXX）。每个恢复码只能使用一次；使用后请尽快在“安全设置”中重新生成。": "Enter an unused one-time recovery code (format XXXXX-XXXXX). Each recovery code works only once; regenerate codes in “Security settings” soon after use.",
  "请输入账号": "Enter account",
  "请输入账号。": "Enter an account.",
  "请输入账号和口令。": "Enter the account and password.",
  "请输入组织名称。": "Enter the organization name.",
  "请输入组织名称以确认": "Enter the organization name to confirm",
  "请填写申请理由。": "Enter a request reason.",
  "请选择要添加的账号。": "Select an account to add.",
  "请用身份验证器扫描或手动录入以下密钥（或使用 otpauth 链接），然后输入当前 6 位动态码完成绑定。密钥只显示一次。": "Scan or manually enter the following secret key in your authenticator app (or use the otpauth link), then enter the current 6-digit code to finish binding. The key is shown only once.",
  "请粘贴离线许可证内容。": "Paste the offline license content.",
  "取消": "Cancel",
  "取消后该任务不会再被 Agent 领取或执行；已取消的任务不能恢复，可重新创建任务。正在执行中的任务取消后，Agent 应停止后续操作。": "After cancellation the task will no longer be claimed or executed by an Agent; cancelled tasks cannot be restored—create a new task instead. For a running task, the Agent should stop further operations after cancellation.",
  "取消人": "Cancelled by",
  "取消任务": "Cancel task",
  "取消时间": "Cancelled at",
  "全部角色": "All roles",
  "全部事件": "All events",
  "全部组织": "All organizations",
  "全局": "Global",
  "全局（不绑定组织）": "Global (no organization)",
  "全局（未绑定组织）": "Global (unbound organization)",
  "全局角色": "Global role",
  "全局强制：所有账号": "Enforced globally: all accounts",
  "权限不足，当前角色无法执行该操作。": "Insufficient permissions; the current role cannot perform this operation.",
  "权限不足或功能未授权": "Insufficient permissions or feature not licensed",
  "缺少用户标识，无法编辑路径范围": "Missing user identifier; cannot edit path scope",
  "确定": "OK",
  "确认吊销": "Confirm revocation",
  "确认拒绝": "Confirm rejection",
  "确认口令": "Confirm password",
  "确认批准": "Confirm approval",
  "确认取消": "Confirm cancellation",
  "确认删除": "Confirm deletion",
  "确认新口令": "Confirm new password",
  "确认移除": "Confirm removal",
  "确认终止": "Confirm termination",
  "任务": "Tasks",
  "任务 ID": "Task ID",
  "任务、审批、审计与许可证摘要及导出": "Task, approval, audit and license summaries and exports",
  "任务保留天数": "Task retention days",
  "任务不存在或已不可见。": "The task does not exist or is no longer visible.",
  "任务参数 JSON（可选）": "Task payload JSON (optional)",
  "任务参数（payload）": "Task payload",
  "任务参数必须是合法 JSON。": "Task payload must be valid JSON.",
  "任务创建后进入队列，由目标 Agent 或任一已授权 Agent 领取执行。高风险任务需先获得“高风险任务”审批，且审批的目标路径与 JSON 负载必须与本表单完全一致。": "Tasks enter the queue after creation and are claimed by the target Agent or any authorized Agent. High-risk tasks require a “High-risk task” approval first, and the approval's target path and JSON payload must exactly match this form.",
  "任务队列": "Task queue",
  "任务计划与审批内容不一致，请重新提交审批。": "The task plan does not match the approval content; submit a new approval.",
  "任务类型": "Task type",
  "任务列表": "Task list",
  "任务名称": "Task name",
  "任务内容无效，请检查标题、类型与参数。": "Invalid task content; check the title, type and payload.",
  "任务排队、派发、重试、取消与 Agent 回执": "Task queueing, dispatch, retry, cancellation and Agent receipts",
  "任务派发": "Task dispatch",
  "任务派发信息不可用": "Task dispatch information is unavailable",
  "任务失败": "Task failed",
  "任务完成": "Task completed",
  "任务由控制面排队并派发给已授权 Agent；可查看 Agent 回执结果、重试失败任务或取消未完成任务。": "The control plane queues tasks and dispatches them to authorized Agents; you can view Agent receipts, retry failed tasks or cancel unfinished tasks.",
  "如恢复结果不符合预期，可使用“恢复前安全备份”再次恢复以回退。": "If the restore result is unexpected, restore the “Pre-restore safety backup” to roll back.",
  "如你是唯一管理员：请在运行控制台的服务器上执行下面的命令重置；重置后旧会话立即失效。": "If you are the only administrator: run the command below on the server hosting the console; existing sessions are invalidated immediately after the reset.",
  "如系统里还有其他管理员：请管理员登录后进入“用户”页，对你的账号点击“重置口令”。": "If there are other administrators: ask an administrator to sign in, open the “Users” page and click “Reset password” for your account.",
  "若报表接口或许可证功能未启用，页面会给出明确错误提示，不会生成空白或伪造文件。": "If the reports API or license feature is not enabled, the page shows a clear error and never generates blank or fake files.",
  "删除": "Delete",
  "删除该行": "Delete this row",
  "删除规则": "Delete rule",
  "删除模板": "Delete template",
  "删除身份提供方": "Delete identity provider",
  "删除组织": "Delete organization",
  "上级组织（可选）": "Parent organization (optional)",
  "上级组织无效。": "Invalid parent organization.",
  "上限状态": "Limit status",
  "尚未启用两步验证": "Two-factor authentication is not enabled yet",
  "尚无 Agent 回执结果。任务被 Agent 领取并执行后，结果会显示在这里。": "No Agent receipt yet. Once an Agent claims and executes the task, the result appears here.",
  "设置各类数据的保留天数与备份保留份数；超过保留期的数据将在清理任务中处理（审计事件因哈希链永不物理删除）。": "Set retention days for each data type and the number of backup copies to keep; data past retention is handled by cleanup jobs (audit events are never physically deleted because of the hash chain).",
  "申请理由": "Request reason",
  "申请人": "Requester",
  "身份提供方拒绝了本次登录。": "The identity provider denied this sign-in.",
  "身份与登录安全": "Identity & sign-in security",
  "审计": "Audit",
  "审计保留天数": "Audit retention days",
  "审计链保留": "Audit chain retention",
  "审计链校验": "Audit chain verification",
  "审计日志": "Audit log",
  "审计事件": "Audit events",
  "审计员": "Auditor",
  "审计员（只读审计）": "Auditor (read-only audit)",
  "审批": "Approvals",
  "审批 ID（高风险任务填写）": "Approval ID (for high-risk tasks)",
  "审批保留天数": "Approval retention days",
  "审批动作": "Approval action",
  "审批负载 JSON（可选）": "Approval payload JSON (optional)",
  "审批负载（payload）": "Approval payload",
  "审批负载必须是合法 JSON。": "Approval payload must be valid JSON.",
  "审批决定": "Approval decision",
  "审批列表": "Approval list",
  "审批人": "Approver",
  "审批时间": "Approved at",
  "审批事项": "Approval item",
  "审批详情": "Approval details",
  "审批意见": "Approval comment",
  "审批意见（可选）": "Approval comment (optional)",
  "生成恢复码": "Generate recovery codes",
  "生成恢复码失败，请重试。": "Failed to generate recovery codes; please try again.",
  "生成时间": "Generated at",
  "生成注册码": "Generate registration code",
  "剩余天数": "Days remaining",
  "失败": "Failed",
  "时间": "Time",
  "使用 LDAP / AD 账号登录": "Sign in with LDAP / AD account",
  "使用 OIDC 单点登录": "Sign in with OIDC SSO",
  "使用 SAML 单点登录": "Sign in with SAML SSO",
  "使用恢复码": "Use recovery code",
  "使用情况": "Usage",
  "使用审批": "Use approval",
  "使用一次性恢复码": "Use a one-time recovery code",
  "事件": "Event",
  "是": "Yes",
  "收集最新版本": "Collect Latest",
  "收起": "Collapse",
  "受控规则定义（DSL 或 JSON），例如：prefix: 2026_ / replace: ...": "Controlled rule definition (DSL or JSON), e.g. prefix: 2026_ / replace: ...",
  "授权功能": "Licensed features",
  "授权租户/组织": "Licensed tenant / organization",
  "输入 SHA256 以确认": "Enter SHA256 to confirm",
  "数据库": "Database",
  "刷新": "Refresh",
  "刷新状态": "Refresh status",
  "说明": "Notes",
  "说明（可选）": "Notes (optional)",
  "说明操作目的、影响范围与风险控制措施": "Describe the purpose, impact scope and risk controls",
  "四眼审批": "Four-eyes approval",
  "四眼提示": "Four-eyes notice",
  "四眼原则：不能审批自己提交的申请": "Four-eyes principle: you cannot approve your own request",
  "四眼原则：不能审批自己提交的申请，请由其他管理员审批。": "Four-eyes principle: you cannot approve your own request; another administrator must approve it.",
  "四眼原则：审批须由申请人以外的管理员批准或拒绝；计划或范围变化后需要重新提交审批。": "Four-eyes principle: approvals must be approved or rejected by an administrator other than the requester; resubmit after plan or scope changes.",
  "搜索审计日志": "Search audit log",
  "搜索账号、事件或 IP": "Search account, event or IP",
  "所属组织": "Organization",
  "所属组织（可选）": "Organization (optional)",
  "所有账号均已是该组织成员。": "All accounts are already members of this organization.",
  "提交内容未通过校验。": "Submitted content failed validation.",
  "提交审批": "Submit approval",
  "提交时间": "Submitted at",
  "添加成员": "Add member",
  "添加中…": "Adding…",
  "填写审批意见或拒绝原因": "Enter an approval comment or rejection reason",
  "停用": "Disable",
  "停用 MFA": "Disable MFA",
  "停用两步验证": "Disable two-factor authentication",
  "停用两步验证需要输入当前动态码、恢复码或账号口令。": "Disabling two-factor authentication requires the current code, recovery code or account password.",
  "停用失败，请重试。": "Disable failed; please try again.",
  "通过": "Passed",
  "退出登录": "Sign out",
  "完成时间": "Completed at",
  "忘记密码": "Forgot password",
  "忘记密码？": "Forgot password?",
  "未分配": "Unassigned",
  "未过期的登录会话": "Login sessions that have not expired",
  "未激活": "Not activated",
  "未检测到本机工作台（127.0.0.1:18420）。请先启动 RenameHub 桌面端或本机服务，再点击“本机工作台”。": "Local workbench not detected (127.0.0.1:18420). Start the RenameHub desktop app or local service first, then click “Local workbench”.",
  "未检测到本机工作台（127.0.0.1:18420）。请先启动 RenameHub 桌面端或本机服务，再点击右上角“本机工作台”。": "Local workbench not detected (127.0.0.1:18420). Start the RenameHub desktop app or local service first, then click “Local workbench” in the top right.",
  "未命名任务": "Untitled task",
  "未命名组织": "Untitled organization",
  "未配置 RH_MFA_ENCRYPTION_KEY：TOTP 密钥以明文存储，请管理员尽快配置环境密钥": "RH_MFA_ENCRYPTION_KEY is not configured: TOTP secrets are stored in plaintext; configure the environment key as soon as possible",
  "未配置密钥（明文存储；请设置 RH_MFA_ENCRYPTION_KEY）": "No key configured (plaintext storage; set RH_MFA_ENCRYPTION_KEY)",
  "未启用": "Not enabled",
  "未启用（仅本地账号登录）": "Not enabled (local account sign-in only)",
  "未实现（仅数据模型与只读接口）": "Not implemented (data model and read-only API only)",
  "未使用": "Unused",
  "未提供功能清单": "No feature list provided",
  "未通过": "Failed",
  "未通过（请立即检查审计页）": "Failed (check the Audit page immediately)",
  "未修改任何字段。": "No fields were modified.",
  "未找到该备份，请刷新列表。": "Backup not found; refresh the list.",
  "未找到该记录，请刷新列表。": "Record not found; refresh the list.",
  "未找到该任务，请刷新后重试": "Task not found; refresh and try again",
  "未找到该任务，请刷新列表。": "Task not found; refresh the list.",
  "未找到该审批记录，请刷新列表。": "Approval record not found; refresh the list.",
  "未找到该组织，请刷新列表。": "Organization not found; refresh the list.",
  "文件存在": "File exists",
  "文件名": "File name",
  "文件命名治理平台": "File Naming Governance Platform",
  "文件重命名由 Windows 电脑上的 RenameHub 本机工作台执行，文件内容不出本机。": "File renaming is performed by the RenameHub local workbench on the Windows computer; file contents never leave the machine.",
  "我确认使用该备份恢复控制面元数据": "I confirm restoring the control-plane metadata from this backup",
  "我已保存": "I have saved them",
  "我知道了": "Got it",
  "无（顶级组织）": "None (top-level organization)",
  "无法加载安全设置": "Failed to load security settings",
  "无法加载账号列表": "Failed to load account list",
  "无法连接控制台": "Cannot connect to the console",
  "无法连接身份提供方，请稍后重试。": "Cannot connect to the identity provider; please try again later.",
  "无法新建任务": "Cannot create a task",
  "无法找回原口令，只能重置": "The original password cannot be recovered; it can only be reset",
  "无数据": "No data",
  "无效": "Invalid",
  "席位/端点限制": "Seat / endpoint limits",
  "系统": "System",
  "系统信息": "System information",
  "系统中暂无其他可添加的账号。": "There are no other accounts available to add.",
  "下载": "Download",
  "下载备份": "Download backup",
  "显示口令": "Show password",
  "显示名称": "Display name",
  "显示名称（可选）": "Display name (optional)",
  "详情": "Details",
  "项目": "Project",
  "校验": "Verify",
  "校验备份": "Verify backup",
  "校验哈希链": "Verify hash chain",
  "校验时间": "Verified at",
  "校验完整性": "Verify integrity",
  "校验中…": "Verifying…",
  "新建 Agent": "New Agent",
  "新建规则": "New rule",
  "新建后版本为 v1；可在列表中启用/停用、编辑生成新版本或查看版本历史。": "New items start at v1; enable/disable them in the list, edit to create a new version, or view version history.",
  "新建模板": "New template",
  "新建任务": "New task",
  "新建审批": "New approval",
  "新建账号": "New account",
  "新建组织": "New organization",
  "新口令": "New password",
  "新账号默认角色为“运维”：可查看概览与会话，不能管理用户、Agent 或审计。管理员仍可在控制台创建任意角色账号。": "New accounts default to the “Operator” role: they can view the overview and sessions, but cannot manage users, Agents or audit. Administrators can still create accounts with any role in the console.",
  "修改组织名称、标识、描述或类型；名称与 slug 必须唯一。上级组织调整会校验循环与存在性。": "Edit the organization name, slug, description or type; name and slug must be unique. Parent changes validate cycles and existence.",
  "需他人审批": "Needs another approver",
  "需要二次确认：请勾选确认并输入与备份一致的 SHA256，或填写已批准的四眼审批 ID。": "Re-confirmation required: tick the confirmation and enter the SHA256 matching the backup, or enter an approved four-eyes approval ID.",
  "需要指定组织。": "An organization must be specified.",
  "许可证": "License",
  "许可证 Agent 数量已达上限，无法创建更多 Agent。": "The license's Agent limit has been reached; no more Agents can be created.",
  "许可证编号": "License ID",
  "许可证端点数量已达上限，无法注册更多 Agent 端点。": "The license's endpoint limit has been reached; no more Agent endpoints can be registered.",
  "许可证过期后仍可激活，但状态会显示为“已过期”，且无法创建新任务；已有任务不受影响。签名错误、格式错误或后端未配置验签密钥时会在此处显示原因。": "An expired license can still be activated, but its status shows “Expired” and new tasks cannot be created; existing tasks are unaffected. Signature, format or missing-backend-key errors are shown here.",
  "许可证内容不是合法 JSON，请检查后重试。": "The license content is not valid JSON; check it and try again.",
  "许可证签名或格式无效，请检查许可证内容。": "The license signature or format is invalid; check the license content.",
  "许可证上限超限": "License limit exceeded",
  "许可证上限拒绝": "Rejected by license limit",
  "许可证无效、已过期或被篡改，请检查后重试。": "The license is invalid, expired or tampered with; check it and try again.",
  "许可证无效或被篡改，请管理员重新激活离线许可证。": "The license is invalid or tampered with; ask an administrator to reactivate the offline license.",
  "许可证席位已用尽，无法创建或自动开通更多账号。": "License seats are exhausted; no more accounts can be created or auto-provisioned.",
  "许可证席位已用尽，无法自动开通单点登录账号，请联系管理员。": "License seats are exhausted; the SSO account cannot be auto-provisioned. Contact an administrator.",
  "许可证席位已用尽，无法自动开通账号，请联系管理员。": "License seats are exhausted; the account cannot be auto-provisioned. Contact an administrator.",
  "许可证已过期，无法创建新任务；已有任务仍可查询与处理。": "The license has expired; new tasks cannot be created, but existing tasks can still be viewed and handled.",
  "许可证已过期：已有任务仍可查询、领取、完成或取消，但无法创建新任务。请管理员更新并重新激活离线许可证。": "The license has expired: existing tasks can still be viewed, claimed, completed or cancelled, but new tasks cannot be created. Ask an administrator to renew and reactivate the offline license.",
  "许可证已激活": "License activated",
  "许可证状态": "License status",
  "许可证资源上限已满，操作被拒绝。": "License resource limits are full; the operation was rejected.",
  "选择要添加的账号": "Select an account to add",
  "验证并登录": "Verify and sign in",
  "验证并激活": "Verify and activate",
  "验证成功，已登录": "Verified and signed in",
  "验证失败，请稍后重试。": "Verification failed; please try again later.",
  "验证中…": "Verifying…",
  "要求启用 MFA": "MFA required",
  "一次性恢复码": "One-time recovery codes",
  "一次性注册码": "One-time registration code",
  "移除": "Remove",
  "移除。该账号的历史操作记录与路径范围不受影响。": ". This account's history and path scope are unaffected.",
  "移除成员": "Remove member",
  "移动": "Move",
  "已保存保留策略": "Retention policy saved",
  "已存在同名规则。": "A rule with the same name already exists.",
  "已存在同名记录或操作冲突。": "A record with the same name exists or the operation conflicts.",
  "已存在同名模板。": "A template with the same name already exists.",
  "已存在同名组织。": "An organization with the same name already exists.",
  "已存在相同的待审批申请，请勿重复提交。": "An identical pending approval already exists; do not submit it again.",
  "已达到最大重试次数": "Maximum retries reached",
  "已达到最大重试次数。": "Maximum retries reached.",
  "已吊销": "Revoked",
  "已过期": "Expired",
  "已激活": "Activated",
  "已加载当前策略": "Current policy loaded",
  "已检测到本机工作台。点击右上角“本机工作台”即可进入。": "Local workbench detected. Click “Local workbench” in the top right to open it.",
  "已拒绝": "Rejected",
  "已领取": "Claimed",
  "已批准": "Approved",
  "已批准该审批": "Approval approved",
  "已批准的 high_risk_task 审批 ID": "Approved high_risk_task approval ID",
  "已启用": "Enabled",
  "已启用（AES-GCM 加密存储）": "Enabled (AES-GCM encrypted storage)",
  "已启用两步验证": "Two-factor authentication enabled",
  "已取消": "Cancelled",
  "已使用": "Used",
  "已提交审批，等待其他管理员处理": "Approval submitted; waiting for another administrator",
  "已停用": "Disabled",
  "已停用两步验证": "Two-factor authentication disabled",
  "已完成": "Completed",
  "已用于任务": "Used for a task",
  "已终止该会话": "Session terminated",
  "已重新生成恢复码，旧的恢复码已全部失效。请立即保存新恢复码；关闭后无法再次查看。": "Recovery codes regenerated; all old codes are invalid. Save the new codes now; they cannot be viewed again after closing.",
  "已注册账号": "Registered accounts",
  "异常": "Error",
  "隐藏口令": "Hide password",
  "用户": "Users",
  "用途、适用场景或变更说明": "Purpose, use case or change notes",
  "优先级": "Priority",
  "优先级必须为 0–100 的整数。": "Priority must be an integer between 0 and 100.",
  "有效": "Valid",
  "有效期（小时，可选）": "Validity (hours, optional)",
  "有效期必须为 1–720 之间的整数小时。": "Validity must be an integer number of hours between 1 and 720.",
  "有效性": "Validity",
  "元数据表": "Metadata tables",
  "元数据已恢复；审计事件未被覆盖。": "Metadata restored; audit events were not overwritten.",
  "允许": "Allow",
  "运维": "Operator",
  "运维（只读会话）": "Operator (read-only sessions)",
  "运行时长": "Uptime",
  "运行信息": "Runtime information",
  "再次输入口令": "Re-enter password",
  "再次输入新口令": "Re-enter new password",
  "在线": "Online",
  "暂无 Agent": "No Agents",
  "暂无备份，可点击“立即备份”创建。": "No backups yet; click “Back up now” to create one.",
  "暂无备份。": "No backups yet.",
  "暂无活动记录": "No activity records",
  "暂无角色分布": "No role distribution",
  "暂无历史版本记录。": "No version history yet.",
  "暂无任务，可点击“新建任务”创建并派发给 Agent。": "No tasks yet; click “New task” to create one and dispatch it to an Agent.",
  "暂无任务。": "No tasks yet.",
  "暂无任务派发记录": "No task dispatch records",
  "暂无任务派发记录，可在“任务队列”新建任务。": "No task dispatch records; create a task in “Task queue”.",
  "暂无审计记录": "No audit records",
  "暂无审批记录，可点击“新建审批”提交四眼审批。": "No approvals yet; click “New approval” to submit a four-eyes approval.",
  "暂无审批记录。": "No approvals yet.",
  "暂无事件": "No events",
  "暂无数据": "No data",
  "暂无摘要数据": "No summary data",
  "暂无账号": "No accounts",
  "暂无状态分布": "No status distribution",
  "暂无组织，可点击“新建组织”创建。": "No organizations yet; click “New organization” to create one.",
  "暂无组织。": "No organizations yet.",
  "摘要按数据类型汇总当前可见记录数；导出时先在右上角选择数据类型，再点击“导出 CSV”或“导出 JSON”。": "The summary aggregates currently visible records by data type; to export, first choose the data type at the top right, then click “Export CSV” or “Export JSON”.",
  "摘要明细": "Summary details",
  "粘贴上方 64 位 SHA256": "Paste the 64-character SHA256 above",
  "粘贴由 RenameHub 签发的离线许可证（JSON 文本或签名对象）。激活只在本控制面生效，不会上传文件；签名验证在后端完成。": "Paste the offline license issued by RenameHub (JSON text or signed object). Activation only takes effect on this control plane and uploads no files; signature verification is done by the backend.",
  "展平整理": "Flatten",
  "账号": "Account",
  "账号不存在。": "The account does not exist.",
  "账号或口令不正确，请重试。": "Incorrect account or password; please try again.",
  "账号列表": "Account list",
  "账号锁定": "Account locked",
  "账号与口令保存在控制台后端数据库；口令只保存不可逆的 bcrypt 哈希，因此": "Accounts and passwords are stored in the console backend database; passwords are stored only as irreversible bcrypt hashes, so",
  "正常": "Normal",
  "正在登录…": "Signing in…",
  "正在读取各数据类型": "Loading each data type",
  "正在加载账号…": "Loading accounts…",
  "正在连接": "Connecting",
  "支持 OIDC / SAML 单点登录与 LDAP / AD 账号登录；单点登录账号默认按运维角色自动建号（可在提供方配置中关闭或改为审计员）。": "Supports OIDC / SAML SSO and LDAP / AD sign-in; SSO accounts are auto-provisioned as operators by default (this can be disabled or changed to auditor in the provider settings).",
  "执行策略": "Execution policy",
  "执行恢复": "Restore",
  "执行中": "Running",
  "值": "Value",
  "只读": "Read-only",
  "只读成员": "Read-only member",
  "指标": "Metric",
  "指定的 Agent 不存在。": "The specified Agent does not exist.",
  "指定的 Agent 未激活或已吊销。": "The specified Agent is not active or has been revoked.",
  "至少 6 位": "At least 6 characters",
  "终止": "Terminate",
  "终止会话": "Terminate session",
  "终止会话失败，请重试。": "Failed to terminate the session; please try again.",
  "重命名": "Rename",
  "重试": "Retry",
  "重试次数": "Retries",
  "重试任务": "Retry task",
  "重新生成恢复码": "Regenerate recovery codes",
  "重置 MFA": "Reset MFA",
  "重置后，该账号需要使用新口令重新登录。": "After resetting, the account must sign in again with the new password.",
  "重置口令": "Reset password",
  "注册 Agent": "Register Agent",
  "注册并登录": "Register and sign in",
  "注册码前缀": "Registration code prefix",
  "注册账号": "Register account",
  "状态": "Status",
  "资源不存在或接口不可用。": "The resource does not exist or the API is unavailable.",
  "自动分配 / 暂不指定": "Auto-assign / Unspecified",
  "自助注册": "Self-registration",
  "组织": "Organizations",
  "组织、成员与用户路径范围管理": "Organizations, members and user path-scope management",
  "组织标识（slug，小写字母/数字/连字符）": "Organization slug (lowercase letters/digits/hyphens)",
  "组织标识必须为 2-64 位小写字母、数字或连字符。": "The organization slug must be 2-64 lowercase letters, digits or hyphens.",
  "组织改名": "Rename organization",
  "组织管理员": "Organization admin",
  "组织角色": "Organization role",
  "组织角色无效。": "Invalid organization role.",
  "组织列表": "Organization list",
  "组织名称": "Organization name",
  "组织仍有待审批记录，不能强制删除；请先批准或拒绝。": "The organization still has pending approvals and cannot be force-deleted; approve or reject them first.",
  "组织仍有关联成员、任务、审批或规则/模板；请先清理，或使用强制删除并输入组织名称确认。": "The organization still has members, tasks, approvals or rules/templates; clean them up first, or use force delete and enter the organization name to confirm.",
  "组织仍有排队、执行中或已领取的任务，不能强制删除；请先完成或取消任务。": "The organization still has queued, running or claimed tasks and cannot be force-deleted; complete or cancel them first.",
  "组织仍有下级组织，不能删除；请先删除或移动下级组织。": "The organization still has sub-organizations and cannot be deleted; delete or move them first.",
  "组织信息无效。": "Invalid organization information.",
  "组织信息已更新": "Organization updated",
  "组织用途或备注": "Organization purpose or notes",
  "组织与成员": "Organizations & members",
  "最大重试次数（可选）": "Max retries (optional)",
  "最大重试次数必须为 0–20 之间的整数。": "Max retries must be an integer between 0 and 20.",
  "最后活动": "Last activity",
  "最近活动": "Recent activity",
  "最近心跳": "Last heartbeat",
  "作者": "Author",
  "Agent 管理": "Agent management",
  "Agent 回执结果": "Agent receipt",
  "Agent 回执结果（result）": "Agent receipt (result)",
  "Agent 激活": "Agent activation",
  "Agent 使用一次性注册码换取令牌，管理员可随时吊销；当前版本未实现 mTLS。": "Agents exchange a one-time registration code for a token, which administrators can revoke at any time; mTLS is not implemented in this version.",
  "Agent 使用一次性注册码换取令牌，管理员可随时吊销；可选启用 mTLS 客户端证书校验（需在控制面配置 CA 与强制开关）。": "Agents exchange a one-time registration code for a token, which administrators can revoke at any time; optional mTLS client-certificate verification can be enabled (configure a CA and the enforcement switch on the control plane).",
  "Agent 输出（output）": "Agent output (output)",
  "Agent 注册码（仅显示一次）": "Agent registration code (shown only once)",
  "aria-label=\"显示口令\"": "aria-label=\"Show password\"",
  "CSV 适合在表格软件中复核，JSON 适合归档或二次处理；文件由控制面按当前账号权限生成。": "CSV is convenient for review in spreadsheet software, JSON for archiving or further processing; files are generated by the control plane according to the current account's permissions.",
  "D:\\数据\\财务": "D:\\Data\\Finance",
  "data-own=\"1\" title=\"四眼原则：不能审批自己提交的申请\"": "data-own=\"1\" title=\"Four-eyes principle: you cannot approve your own request\"",
  "LDAP 登录": "LDAP sign-in",
  "LDAP 登录失败，请稍后重试。": "LDAP sign-in failed; please try again later.",
  "LDAP 登录未启用。": "LDAP sign-in is not enabled.",
  "LDAP 口令": "LDAP password",
  "LDAP 账号": "LDAP account",
  "LDAP 账号或口令不正确，请重试。": "Incorrect LDAP account or password; please try again.",
  "MFA 初始化": "MFA setup",
  "MFA 密钥加密": "MFA secret encryption",
  "MFA 强制策略": "MFA enforcement policy",
  "MFA 校验失败": "MFA verification failed",
  "MFA 验证通过": "MFA verified",
  "MFA、恢复码与登录安全": "MFA, recovery codes and sign-in security",
  "otpauth 链接": "otpauth link",
  "RenameHub 标识": "RenameHub logo",
  "RenameHub 控制台": "RenameHub Console",
  "rh-server -reset-password <账号> -new-password <新口令>": "rh-server -reset-password <account> -new-password <new-password>",
  "SHA256 匹配": "SHA256 matches",
  "SSO 登录成功": "SSO sign-in succeeded",
  "SSO 登录失败": "SSO sign-in failed",
  "SSO 账号关联": "SSO account linked",
  "SSO 自动建号": "SSO auto-provisioned",
  "title=\"显示口令\"": "title=\"Show password\"",
  "Token 前缀": "Token prefix",
  "TOTP 密钥已使用 AES-GCM 加密存储": "TOTP secrets are stored encrypted with AES-GCM",
  "WebAuthn / Passkey 验证尚未实现，请使用 TOTP 或恢复码。": "WebAuthn / Passkey verification is not implemented yet; use TOTP or recovery codes.",
  "WebAuthn / Passkey 在本版本仅提供数据模型与只读接口，尚未启用登录验证；请使用 TOTP 或恢复码。": "WebAuthn / Passkey in this version only provides the data model and read-only API; login verification is not enabled yet. Use TOTP or recovery codes.",
  "支持 Passkey 注册与登录（需管理员在身份提供方配置中启用 WebAuthn）；未启用时请使用 TOTP 或恢复码": "Passkey registration and sign-in are supported (enable WebAuthn in the identity provider settings); use TOTP or recovery codes when it is not enabled",
  "WebAuthn 未实现": "WebAuthn not implemented"
};
  var TERMS = {
  "规则": "rule",
  "模板": "template",
  "审批": "approval",
  "组织": "organization",
  "任务": "task",
  "账号": "account",
  "备份": "backup",
  "成员": "member",
  "用户": "user",
  "会话": "session",
  "审计": "audit",
  "许可证": "license",
  "角色": "role",
  "报表": "report",
  "路径范围": "path scope",
  "版本历史": "version history",
  "规则列表": "rule list",
  "模板列表": "template list",
  "审批列表": "approval list",
  "组织列表": "organization list",
  "任务列表": "task list",
  "账号列表": "account list",
  "备份列表": "backup list",
  "成员列表": "member list",
  "离线许可证": "offline license",
  "批准": "Approve",
  "拒绝": "Reject",
  "批准审批": "Approval decision",
  "拒绝审批": "Rejection decision",
  "启用": "Enable",
  "停用": "Disable",
  "更新": "Update",
  "新建": "New",
  "创建": "Create",
  "编辑": "Edit",
  "删除": "Delete"
};
  var RULES = [
  [
    "^删除后该(.+?)将从列表与版本历史中移除，已引用它的历史任务仍保留当时的规则快照。此操作不可撤销。$",
    "After deletion this {0} is removed from the list and version history; historical jobs that referenced it keep their rule snapshot. This cannot be undone.",
    false
  ],
  [
    "^(.+?) 已启用两步验证。请输入身份验证器中的 6 位动态码，或勾选下方使用一次性恢复码。$",
    "{0} has two-factor authentication enabled. Enter the 6-digit code from your authenticator app, or tick below to use a recovery code.",
    true
  ],
  [
    "^保存后版本号由后端自增（当前 v(.+?)），历史版本保留在“版本历史”中。$",
    "The backend increments the version on save (currently v{0}); history is kept in “Version history”.",
    false
  ],
  [
    "^无法获取许可证状态：(.+?) 若尚未激活，请管理员粘贴离线许可证完成激活。$",
    "Cannot get license status: {0}. If no license is activated yet, ask an administrator to paste the offline license.",
    false
  ],
  [
    "^共 (.+?) 个任务 · 排队 (.+?) · 执行中 (.+?) · 已完成 (.+?) · 失败 (.+?)(.*)$",
    "{0} task(s) · {1} queued · {2} running · {3} completed · {4} failed{5}",
    true
  ],
  [
    "^已达上限：(.+?)（创建新用户/Agent/端点将被拒绝；0 表示不限）$",
    "Limit reached: {0} (new users/Agents/endpoints will be rejected; 0 means unlimited)",
    false
  ],
  [
    "^已使用一次性恢复码，剩余 (.+?) 个；请尽快在“安全设置”中重新生成。$",
    "One-time recovery code used; {0} remaining. Regenerate codes in “Security settings” soon.",
    false
  ],
  [
    "^(.+?) 角色可见性由 RBAC 控制，组织范围通过“所属组织”设置。$",
    "{0} Role visibility is controlled by RBAC; organization scope is set via “Organization”.",
    true
  ],
  [
    "^部分数据类型加载失败（(.+?)），摘要仅包含成功加载的数据。$",
    "Some data types failed to load ({0}); the summary includes only successfully loaded data.",
    false
  ],
  [
    "^登录失败次数过多，账号已临时锁定，请 (.+?) 秒后重试。$",
    "Too many failed sign-ins; the account is temporarily locked. Try again in {0} seconds.",
    false
  ],
  [
    "^共 (.+?) 条 · 待审批 (.+?) · 已批准 (.+?) · 已拒绝 (.+?)(.*)$",
    "{0} total · {1} pending · {2} approved · {3} rejected{4}",
    true
  ],
  [
    "^(.+?)：接口不可用或资源不存在（HTTP 404）$",
    "{0}: API unavailable or resource not found (HTTP 404)",
    true
  ],
  [
    "^服务暂时不可用，请稍后重试（HTTP (.+?)）。$",
    "Service temporarily unavailable; please try again later (HTTP {0}).",
    false
  ],
  [
    "^(.+?)：接口不支持该操作（HTTP 405）。$",
    "{0}: API does not support this operation (HTTP 405).",
    true
  ],
  [
    "^(.+?)：网络请求失败，请检查控制面是否在线。$",
    "{0}: network request failed; check whether the control plane is online.",
    true
  ],
  [
    "^待审批 (.+?) · 已批准 (.+?) · 已拒绝 (.*)$",
    "{0} pending · {1} approved · {2} rejected",
    true
  ],
  [
    "^完成 (.+?) · 失败 (.+?) · 排队/执行 (.*)$",
    "{0} completed · {1} failed · {2} queued/running",
    true
  ],
  [
    "^席位 (.+?) · Agent (.+?) · 端点 (.*)$",
    "Seats {0} · Agents {1} · Endpoints {2}",
    false
  ],
  [
    "^(.+?) · RenameHub 控制台$",
    "{0} · RenameHub Console",
    true
  ],
  [
    "^路径范围无效：(.+?) 不能包含 \\.\\.。$",
    "Invalid path scope: {0} cannot contain ..",
    false
  ],
  [
    "^哈希链异常：第 (.+?) 条（ID (.+?)）$",
    "Hash chain broken at record {0} (ID {1})",
    false
  ],
  [
    "^路径范围无效：(.+?) 不是绝对路径。$",
    "Invalid path scope: {0} is not an absolute path.",
    false
  ],
  [
    "^已保存 (.+?) 的路径范围（(.+?) 条）$",
    "Saved path scope for {0} ({1} entries)",
    false
  ],
  [
    "^(.+?)：会话已失效，请重新登录。$",
    "{0}: session expired; please sign in again.",
    true
  ],
  [
    "^暂无(.+?)，可点击“新建(.+?)”创建。$",
    "No {0} yet; click “New {1}” to create one.",
    false
  ],
  [
    "^(.+?) …（内容过长，已截断）$",
    "{0} … (content too long, truncated)",
    true
  ],
  [
    "^没有匹配当前筛选条件的(.+?)。$",
    "No {0} match the current filter.",
    false
  ],
  [
    "^摘要已加载（(.+?)/(.+?) 类数据）$",
    "Summary loaded ({0}/{1} data types)",
    false
  ],
  [
    "^吊销 Agent · (.*)$",
    "Revoke Agent · {0}",
    false
  ],
  [
    "^共 (.+?) 条，筛选后 (.+?) 条$",
    "Showing {1} of {0} records",
    false
  ],
  [
    "^恢复码剩余 (.+?) / (.+?) 个$",
    "{0} of {1} recovery codes remaining",
    true
  ],
  [
    "^请求失败（HTTP (.+?)）$",
    "Request failed (HTTP {0})",
    false
  ],
  [
    "^共 (.+?) 个 Agent$",
    "{0} Agent(s)",
    true
  ],
  [
    "^已导出 (.+?) 条审计记录$",
    "Exported {0} audit records",
    false
  ],
  [
    "^已吊销 Agent (.*)$",
    "Revoked Agent {0}",
    false
  ],
  [
    "^已更新(.+?)（版本号自增）$",
    "Updated {0} (version incremented)",
    false
  ],
  [
    "^（本次读取 (.+?) 行）$",
    "({0} rows read this time)",
    false
  ],
  [
    "^哈希链完整（(.+?) 条）$",
    "Hash chain intact ({0} records)",
    false
  ],
  [
    "^有效期至 (.+?)。请通过$",
    "Valid until {0}. Use",
    false
  ],
  [
    "^共 (.+?) 个活跃会话$",
    "{0} active session(s)",
    true
  ],
  [
    "^已用于任务 (.+?)（(.+?)）$",
    "Used for task {0} ({1})",
    false
  ],
  [
    "^已重置 (.+?) 的口令$",
    "Reset password for {0}",
    false
  ],
  [
    "^，筛选后 (.+?) 条$",
    ", {0} filtered",
    false
  ],
  [
    "^(.+?) 小时 (.+?) 分钟$",
    "{0}h {1}m",
    true
  ],
  [
    "^(.+?)：请稍后重试。$",
    "{0}: please try again later.",
    true
  ],
  [
    "^(.+?)版本历史 · (.*)$",
    "{0} version history · {1}",
    true
  ],
  [
    "^备份详情 · (.*)$",
    "Backup details · {0}",
    false
  ],
  [
    "^恢复备份 · (.*)$",
    "Restore backup · {0}",
    false
  ],
  [
    "^路径范围 · (.*)$",
    "Path scope · {0}",
    false
  ],
  [
    "^取消任务 · (.*)$",
    "Cancel task · {0}",
    false
  ],
  [
    "^任务结果 · (.*)$",
    "Task result · {0}",
    false
  ],
  [
    "^删除组织 · (.*)$",
    "Delete organization · {0}",
    false
  ],
  [
    "^事件类型 (.+?) 种$",
    "{0} event type(s)",
    true
  ],
  [
    "^校验备份 · (.*)$",
    "Verify backup · {0}",
    false
  ],
  [
    "^移除成员 · (.*)$",
    "Remove member · {0}",
    false
  ],
  [
    "^已注册并登录 (.*)$",
    "Registered and signed in as {0}",
    false
  ],
  [
    "^重置口令 · (.*)$",
    "Reset password · {0}",
    false
  ],
  [
    "^组织成员 · (.*)$",
    "Organization members · {0}",
    false
  ],
  [
    "^组织改名 · (.*)$",
    "Rename organization · {0}",
    false
  ],
  [
    "^(.+?) 天 (.+?) 小时$",
    "{0}d {1}h",
    true
  ],
  [
    "^按角色强制：(.*)$",
    "Enforced by role: {0}",
    false
  ],
  [
    "^共 (.+?) 个备份(.*)$",
    "{0} backup(s){1}",
    true
  ],
  [
    "^共 (.+?) 个账号$",
    "{0} account(s)",
    true
  ],
  [
    "^共 (.+?) 个组织(.*)$",
    "{0} organization(s){1}",
    true
  ],
  [
    "^共 (.+?) 条规则(.*)$",
    "{0} rule(s){1}",
    true
  ],
  [
    "^共 (.+?) 条模板(.*)$",
    "{0} template(s){1}",
    true
  ],
  [
    "^共 (.+?) 条记录$",
    "{0} record(s)",
    true
  ],
  [
    "^请求失败（(.+?)）$",
    "Request failed ({0})",
    false
  ],
  [
    "^请输入(.+?)内容。$",
    "Enter the {0} content.",
    false
  ],
  [
    "^已创建任务 (.*)$",
    "Created task {0}",
    false
  ],
  [
    "^已创建账号 (.*)$",
    "Created account {0}",
    false
  ],
  [
    "^已创建组织 (.*)$",
    "Created organization {0}",
    false
  ],
  [
    "^已过期 (.+?) 天$",
    "Expired {0} day(s) ago",
    false
  ],
  [
    "^已取消任务 (.*)$",
    "Cancelled task {0}",
    false
  ],
  [
    "^已删除组织 (.*)$",
    "Deleted organization {0}",
    false
  ],
  [
    "^已提交重试：(.*)$",
    "Retry submitted: {0}",
    false
  ],
  [
    "^已添加成员 (.*)$",
    "Added member {0}",
    false
  ],
  [
    "^已下载备份：(.*)$",
    "Downloaded backup: {0}",
    false
  ],
  [
    "^已移除成员 (.*)$",
    "Removed member {0}",
    false
  ],
  [
    "^组织 ID：(.*)$",
    "Organization ID: {0}",
    false
  ],
  [
    "^(.+?)详情 · (.*)$",
    "{0} details · {1}",
    true
  ],
  [
    "^编辑(.+?) · (.*)$",
    "Edit {0} · {1}",
    false
  ],
  [
    "^成员 (.+?) 人$",
    "{0} member(s)",
    true
  ],
  [
    "^加载失败：(.*)$",
    "Failed to load: {0}",
    false
  ],
  [
    "^删除(.+?) · (.*)$",
    "Delete {0} · {1}",
    false
  ],
  [
    "^生成时间 (.*)$",
    "Generated at {0}",
    false
  ],
  [
    "^已导出(.+?) (.+?)：(.*)$",
    "Exported {0} {1}: {2}",
    false
  ],
  [
    "^(.+?) (.+?) 导出$",
    "{0} {1} export",
    true
  ],
  [
    "^(.+?)版本历史$",
    "{0} version history",
    true
  ],
  [
    "^创建人：(.*)$",
    "Created by: {0}",
    false
  ],
  [
    "^更新人 (.*)$",
    "Updated by {0}",
    false
  ],
  [
    "^更新于 (.*)$",
    "Updated at {0}",
    false
  ],
  [
    "^已启用：(.*)$",
    "Enabled: {0}",
    false
  ],
  [
    "^已删除(.+?) (.*)$",
    "Deleted {0} {1}",
    false
  ],
  [
    "^已新建(.+?) (.*)$",
    "Created {0} {1}",
    false
  ],
  [
    "^已运行 (.*)$",
    "Uptime {0}",
    false
  ],
  [
    "^(.+?) 分钟$",
    "{0} min",
    true
  ],
  [
    "^(.+?) 小时$",
    "{0} hours",
    true
  ],
  [
    "^到期 (.*)$",
    "Expires {0}",
    false
  ],
  [
    "^角色 (.*)$",
    "Role {0}",
    false
  ],
  [
    "^类型：(.*)$",
    "Type: {0}",
    false
  ],
  [
    "^目标：(.*)$",
    "Target: {0}",
    false
  ],
  [
    "^审批 (.*)$",
    "Approval {0}",
    false
  ],
  [
    "^剩余 (.*)$",
    "{0} remaining",
    true
  ],
  [
    "^事件 (.*)$",
    "Event {0}",
    false
  ],
  [
    "^未命名(.*)$",
    "Untitled {0}",
    false
  ],
  [
    "^席位 (.*)$",
    "Seats {0}",
    false
  ],
  [
    "^暂无(.+?)。$",
    "No {0} yet.",
    false
  ],
  [
    "^状态 (.*)$",
    "Status {0}",
    false
  ],
  [
    "^组织：(.*)$",
    "Organization: {0}",
    false
  ],
  [
    "^作者 (.*)$",
    "Author {0}",
    false
  ],
  [
    "^(.+?) 天$",
    "{0} days",
    true
  ],
  [
    "^(.+?)列表$",
    "{0} list",
    true
  ],
  [
    "^(.+?)失败$",
    "{0} failed",
    true
  ],
  [
    "^(.+?)总数$",
    "{0} total",
    true
  ],
  [
    "^(.+?)内容$",
    "{0} content",
    true
  ],
  [
    "^创建(.*)$",
    "Create {0}",
    false
  ],
  [
    "^更新(.*)$",
    "Update {0}",
    false
  ],
  [
    "^删除(.*)$",
    "Delete {0}",
    false
  ],
  [
    "^新建(.*)$",
    "New {0}",
    false
  ],
  [
    "^共 (\\d+) 条(规则|模板)(.*)$",
    "{0} {1}{2}",
    true
  ],
  [
    "^，筛选后 (\\d+) 条(.*)$",
    ", {0} filtered{1}",
    false
  ],
  [
    "^(.*?)· 角色可见性由 RBAC 控制(.*)$",
    "{0}· Role visibility is controlled by RBAC{1}",
    true
  ],
  [
    "^共 (\\d+) 条，筛选后 (\\d+) 条$",
    "Showing {1} of {0} records",
    false
  ],
  [
    "^已批准该审批$",
    "Approval approved",
    false
  ],
  [
    "^已拒绝该审批$",
    "Approval rejected",
    false
  ],
  [
    "^批准审批 · (.+)$",
    "Approve approval · {0}",
    false
  ],
  [
    "^拒绝审批 · (.+)$",
    "Reject approval · {0}",
    false
  ],
  [
    "^批准审批：(.+)$",
    "Approval decision: {0}",
    false
  ],
  [
    "^拒绝审批：(.+)$",
    "Rejection decision: {0}",
    false
  ],
  [
    "^已启用(.+?)（版本号自增）$",
    "Enabled {0} (version incremented)",
    false
  ],
  [
    "^已停用(.+?)（版本号自增）$",
    "Disabled {0} (version incremented)",
    false
  ],
  [
    "^已更新(.+?)（版本号自增）$",
    "Updated {0} (version incremented)",
    false
  ],
  [
    "^已新建(.+?)（版本号自增）$",
    "Created {0} (version incremented)",
    false
  ],
  [
    "^暂无规则，可点击“新建规则”创建。$",
    "No rules yet; click “New rule” to create one.",
    false
  ],
  [
    "^暂无模板，可点击“新建模板”创建。$",
    "No templates yet; click “New template” to create one.",
    false
  ],
  [
    "^备份详情 · (.+)$",
    "Backup details · {0}",
    false
  ],
  [
    "^审批 action=backup_restore，payload\\.backup_id=(.+)$",
    "Approval action=backup_restore, payload.backup_id={0}",
    false
  ],
  [
    "^已导出(.+?) (.+?)：(.+)$",
    "Exported {0} {1}: {2}",
    false
  ],
  [
    "^已新建(.+?) (.+)$",
    "Created {0} {1}",
    false
  ],
  [
    "^已删除(.+?) (.+)$",
    "Deleted {0} {1}",
    false
  ],
  [
    "^已保存 (.+?) 的路径范围（(.+?) 条）$",
    "Saved path scope for {0} ({1} entries)",
    false
  ],
  [
    "^已重置 (.+?) 的口令$",
    "Reset password for {0}",
    false
  ],
  [
    "^已吊销 Agent (.+)$",
    "Revoked Agent {0}",
    false
  ],
  [
    "^已注册并登录 (.+)$",
    "Registered and signed in as {0}",
    false
  ],
  [
    "^已提交重试：(.+)$",
    "Retry submitted: {0}",
    false
  ],
  [
    "^已用于任务 (.+?)（(.+?)）$",
    "Used for task {0} ({1})",
    false
  ],
  [
    "^审批 (\\d+)$",
    "Approval {0}",
    false
  ],
  [
    "^审批 (.+)$",
    "Approval {0}",
    false
  ],
  [
    "^编辑(.+)$",
    "Edit {0}",
    false
  ],
  [
    "^(.+?)：(.+)$",
    "{0}: {1}",
    true
  ],
  [
    "^(.+?)；(.+)$",
    "{0}; {1}",
    true
  ],
  [
    "^(管理员|运维|审计员|只读|客户端) (\\d+)$",
    "{0} {1}",
    false
  ],
  [
    "^角色 (.+)$",
    "Role {0}",
    false
  ],
  [
    "^(.+?) · (.+)$",
    "{0} · {1}",
    false
  ],
  [
    "^(.+?)（(.+?)）$",
    "{0} ({1})",
    false
  ]
];
  var ATTRS = ["placeholder", "title", "aria-label", "alt"];
  var SKIP_TAGS = { SCRIPT: 1, STYLE: 1, NOSCRIPT: 1, TEMPLATE: 1 };

  var compiled = [];
  for (var ri = 0; ri < RULES.length; ri += 1) {
    var rule = RULES[ri];
    try {
      compiled.push([new RegExp(rule[0]), rule[1], rule[2] === true]);
    } catch (error) {
      // Ignore an invalid rule instead of breaking the whole console.
    }
  }

  var currentLocale = "zh";
  try {
    var stored = localStorage.getItem(STORAGE_KEY);
    if (stored === "en") currentLocale = "en";
  } catch (error) {
    // Storage may be unavailable; keep zh.
  }

  var observer = null;
  var applying = false;
  var attrOriginals = new WeakMap();

  function hasHan(text) {
    return /[\u4e00-\u9fff]/.test(text);
  }

  function normalize(text) {
    return String(text).replace(/\s+/g, " ").trim();
  }

  function translateGroup(value, depth) {
    var raw = String(value);
    var match = /^(\s*)([\s\S]*?)(\s*)$/.exec(raw);
    if (!match) return value;
    var lead = match[1];
    var text = normalize(match[2]);
    var trail = match[3];
    if (!text) return value;
    if (Object.prototype.hasOwnProperty.call(TERMS, text)) return lead + TERMS[text] + trail;
    if (Object.prototype.hasOwnProperty.call(DICT, text)) return lead + DICT[text] + trail;
    if (!hasHan(text) || (depth || 0) > 6) return value;
    var ruled = applyRules(text, (depth || 0) + 1);
    return ruled === null ? value : lead + ruled + trail;
  }

  function applyRules(key, depth) {
    for (var i = 0; i < compiled.length; i += 1) {
      var match = compiled[i][0].exec(key);
      if (!match) continue;
      var groups = [];
      for (var g = 1; g < match.length; g += 1) {
        groups.push(match[g] == null ? "" : match[g]);
      }
      var template = compiled[i][1];
      var out = template.replace(/\{(\d+)\}/g, function (_, index) {
        return translateGroup(groups[Number(index)], depth);
      });
      if (compiled[i][2] && out) out = out.charAt(0).toUpperCase() + out.slice(1);
      return out;
    }
    return null;
  }

  function translate(raw) {
    if (currentLocale !== "en") return raw;
    var text = String(raw);
    if (!hasHan(text)) return raw;
    var match = /^(\s*)([\s\S]*?)(\s*)$/.exec(text);
    if (!match) return raw;
    var lead = match[1];
    var middle = match[2];
    var trail = match[3];
    var key = normalize(middle);
    if (!key) return raw;
    var out;
    if (Object.prototype.hasOwnProperty.call(DICT, key)) out = DICT[key];
    else out = applyRules(key, 0);
    if (out === null || out === undefined) return raw;
    if (/^[.,;:!?)]/.test(out)) lead = "";
    return lead + out + trail;
  }

  function isSkipped(node) {
    var el = node && node.nodeType === 1 ? node : node && node.parentElement;
    while (el && el !== document.documentElement) {
      if (el.tagName && SKIP_TAGS[el.tagName]) return true;
      if (el.getAttribute && el.getAttribute("data-rh-i18n-skip") === "1") return true;
      el = el.parentElement;
    }
    return false;
  }

  function translateTextNode(node) {
    if (!node || node.nodeType !== 3 || isSkipped(node)) return;
    if (currentLocale === "en") {
      var raw = node.nodeValue;
      if (!hasHan(raw)) return;
      node.__rhI18nZh = raw;
      var next = translate(raw);
      if (next !== raw) node.nodeValue = next;
    } else if (node.__rhI18nZh !== undefined && node.nodeValue !== node.__rhI18nZh) {
      node.nodeValue = node.__rhI18nZh;
    }
  }

  function translateAttr(el, attr) {
    if (!el || el.nodeType !== 1 || isSkipped(el)) return;
    var raw = el.getAttribute(attr);
    if (raw == null) return;
    var store = attrOriginals.get(el);
    if (!store) {
      store = {};
      attrOriginals.set(el, store);
    }
    if (currentLocale === "en") {
      if (!hasHan(raw)) return;
      store[attr] = raw;
      var next = translate(raw);
      if (next !== raw) el.setAttribute(attr, next);
    } else if (store[attr] !== undefined && raw !== store[attr]) {
      el.setAttribute(attr, store[attr]);
    }
  }

  function applyToRoot(root) {
    if (!root) return;
    if (root.nodeType === 3) {
      translateTextNode(root);
      return;
    }
    if (root.nodeType !== 1 && root.nodeType !== 9 && root.nodeType !== 11) return;
    var doc = root.ownerDocument || document;
    var walker = doc.createTreeWalker(root, NodeFilter.SHOW_TEXT | NodeFilter.SHOW_ELEMENT, {
      acceptNode: function (node) {
        if (node.nodeType === 1 && SKIP_TAGS[node.tagName]) return NodeFilter.FILTER_REJECT;
        return NodeFilter.FILTER_ACCEPT;
      },
    });
    var node = walker.nextNode();
    while (node) {
      if (node.nodeType === 3) {
        translateTextNode(node);
      } else {
        for (var i = 0; i < ATTRS.length; i += 1) translateAttr(node, ATTRS[i]);
      }
      node = walker.nextNode();
    }
  }

  function refresh() {
    applying = true;
    try {
      applyToRoot(document.documentElement);
    } finally {
      if (observer) observer.takeRecords();
      applying = false;
    }
  }

  function startObserver() {
    if (observer || typeof MutationObserver === "undefined") return;
    observer = new MutationObserver(function (mutations) {
      if (applying) return;
      for (var i = 0; i < mutations.length; i += 1) {
        var mutation = mutations[i];
        if (mutation.type === "childList") {
          for (var a = 0; a < mutation.addedNodes.length; a += 1) {
            applyToRoot(mutation.addedNodes[a]);
          }
        } else if (mutation.type === "characterData") {
          if (currentLocale === "en") {
            if (hasHan(mutation.target.nodeValue || "")) translateTextNode(mutation.target);
            else if (mutation.target.__rhI18nZh !== undefined) mutation.target.__rhI18nZh = mutation.target.nodeValue;
          }
        } else if (mutation.type === "attributes") {
          var el = mutation.target;
          var attr = mutation.attributeName;
          if (ATTRS.indexOf(attr) < 0) continue;
          if (currentLocale === "en") {
            translateAttr(el, attr);
          } else {
            var store = attrOriginals.get(el);
            if (store && store[attr] !== undefined && el.getAttribute(attr) !== store[attr]) {
              el.setAttribute(attr, store[attr]);
            }
          }
        }
      }
      if (observer) observer.takeRecords();
    });
    observer.observe(document.documentElement, {
      childList: true,
      subtree: true,
      characterData: true,
      attributes: true,
      attributeFilter: ATTRS,
    });
  }

  function ensureToggle(container, position) {
    if (!container) return null;
    var existing = container.querySelector("[data-lang-toggle]");
    if (existing) return existing;
    var button = document.createElement("button");
    button.type = "button";
    button.className = "btn btn-sm lang-toggle";
    button.setAttribute("data-lang-toggle", "1");
    button.setAttribute("data-rh-i18n-skip", "1");
    button.addEventListener("click", function () {
      toggle();
    });
    if (position === "prepend") container.insertBefore(button, container.firstChild);
    else container.appendChild(button);
    return button;
  }

  function updateToggles() {
    var buttons = document.querySelectorAll("[data-lang-toggle]");
    var en = currentLocale === "en";
    for (var i = 0; i < buttons.length; i += 1) {
      var button = buttons[i];
      button.textContent = en ? "中文" : "English";
      var label = en ? "Switch to Chinese" : "切换到英文";
      button.setAttribute("aria-label", label);
      button.setAttribute("title", label);
    }
  }

  function initToggles() {
    ensureToggle(document.querySelector(".login-top-right"), "prepend");
    ensureToggle(document.querySelector(".cp-header-right"), "append");
    updateToggles();
  }

  function setLocale(next) {
    if (next !== "zh" && next !== "en") return;
    currentLocale = next;
    try {
      localStorage.setItem(STORAGE_KEY, next);
    } catch (error) {
      // Keep the in-memory locale when storage is blocked.
    }
    document.documentElement.lang = next === "en" ? "en" : "zh-CN";
    refresh();
    updateToggles();
  }

  function toggle() {
    setLocale(currentLocale === "en" ? "zh" : "en");
  }

  function init() {
    document.documentElement.lang = currentLocale === "en" ? "en" : "zh-CN";
    initToggles();
    if (currentLocale === "en") refresh();
    startObserver();
  }

  window.RHI18n = {
    get locale() {
      return currentLocale;
    },
    getLocale: function () {
      return currentLocale;
    },
    setLocale: setLocale,
    toggle: toggle,
    translate: translate,
    t: translate,
    refresh: refresh,
    apply: applyToRoot,
  };

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
