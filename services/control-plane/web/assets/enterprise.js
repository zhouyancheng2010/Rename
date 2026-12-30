/* RenameHub control-plane enterprise console module.
 *
 * Loaded after app.js; talks to the control plane through window.RHCore and
 * follows the enterprise API contract (services/control-plane/internal/httpapi/
 * API_ENTERPRISE.md). Every list loader tolerates 404/403/missing fields and
 * renders a readable inline error instead of throwing, so the console keeps
 * working against older control-plane builds.
 */
(function () {
  "use strict";

  const core = window.RHCore;
  if (!core) return;

  const apiBase = core.apiBase || "/api/v1";
  const ENTERPRISE_VIEWS = ["organizations", "approvals", "tasks", "rules", "license", "reports", "backups"];
  const enc = encodeURIComponent;
  const $ = (id) => document.getElementById(id);
  const esc = (value) => core.escapeHtml(value);

  const routes = {
    orgs: "/organizations",
    org: (id) => `/organizations/${enc(id)}`,
    orgMembers: (id) => `/organizations/${enc(id)}/members`,
    orgMember: (id, userId) => `/organizations/${enc(id)}/members/${enc(userId)}`,
    userScopes: (id) => `/users/${enc(id)}/scopes`,
    approvals: "/approvals",
    approval: (id) => `/approvals/${enc(id)}`,
    approvalDecide: (id) => `/approvals/${enc(id)}/decide`,
    license: "/license",
    licenseActivate: "/license/activate",
    rules: "/rules",
    rule: (id) => `/rules/${enc(id)}`,
    ruleVersions: (id) => `/rules/${enc(id)}/versions`,
    templates: "/templates",
    template: (id) => `/templates/${enc(id)}`,
    templateVersions: (id) => `/templates/${enc(id)}/versions`,
    reportsExport: "/reports/export",
    backups: "/backups",
    backup: (id) => `/backups/${enc(id)}`,
    backupVerify: (id) => `/backups/${enc(id)}/verify`,
    backupDownload: (id) => `/backups/${enc(id)}/download`,
    backupRestore: (id) => `/backups/${enc(id)}/restore`,
    retention: "/retention",
    tasks: "/tasks",
    taskRetry: (id) => `/tasks/${enc(id)}/retry`,
    taskCancel: (id) => `/tasks/${enc(id)}/cancel`,
  };

  const REPORT_KINDS = [
    { key: "tasks", label: "任务" },
    { key: "approvals", label: "审批" },
    { key: "audit", label: "审计" },
    { key: "users", label: "用户" },
    { key: "sessions", label: "会话" },
    { key: "agents", label: "Agent" },
  ];

  const REPORT_KIND_LABELS = REPORT_KINDS.reduce((acc, item) => {
    acc[item.key] = item.label;
    return acc;
  }, {});

  const APPROVAL_ACTIONS = [
    { value: "high_risk_task", label: "高风险任务" },
    { value: "retention_cleanup", label: "保留清理" },
    { value: "backup_restore", label: "恢复备份" },
    { value: "rule_change", label: "规则变更" },
    { value: "template_change", label: "模板变更" },
    { value: "path_scope_change", label: "路径范围变更" },
    { value: "other", label: "其他" },
  ];

  const TASK_TYPES = [
    { value: "rename", label: "重命名" },
    { value: "move", label: "移动" },
    { value: "copy", label: "复制" },
    { value: "flatten", label: "展平整理" },
    { value: "collect", label: "收集最新版本" },
    { value: "other", label: "其他" },
  ];

  const FEATURE_LABELS = {
    reports: "报表导出",
    backups: "备份",
    sso: "单点登录",
    tasks: "任务队列",
    audit: "审计",
  };

  const ORG_KIND_LABELS = { company: "公司", department: "部门", project: "项目" };
  const ORG_ROLE_LABELS = { org_admin: "组织管理员", member: "成员", viewer: "只读成员" };

  const es = {
    bound: false,
    alerts: {},
    orgs: [],
    orgsLoaded: false,
    selectedOrgId: "",
    orgMembers: [],
    orgMembersLoading: false,
    orgMembersError: "",
    orgUsers: [],
    orgUsersLoaded: false,
    orgUsersError: "",
    approvals: [],
    approvalsLoaded: false,
    tasks: [],
    tasksLoaded: false,
    taskAgents: [],
    taskAgentsLoaded: false,
    rules: { rules: [], templates: [] },
    rulesLoaded: { rules: false, templates: false },
    rulesTab: "rules",
    rulesOrgFilter: "",
    rulesRoleFilter: "",
    license: null,
    licenseLoaded: false,
    licenseError: "",
    reports: null,
    reportsLoaded: false,
    backups: [],
    backupsLoaded: false,
    retention: null,
    retentionLoaded: false,
    retentionError: "",
    retentionDirty: false,
    agentDispatch: { tasks: [], error: "" },
    agentDispatchLoaded: false,
  };

  /* ----------------------------- helpers ----------------------------- */

  function hasView(view) {
    return ENTERPRISE_VIEWS.includes(view);
  }

  function can(capability) {
    const caps = core.capabilities();
    return !!(caps && caps[capability]);
  }

  function lower(value) {
    return String(value == null ? "" : value).trim().toLowerCase();
  }

  function pick(obj, keys, fallback) {
    if (!obj || typeof obj !== "object") return fallback;
    for (const key of keys) {
      const value = obj[key];
      if (value !== undefined && value !== null && value !== "") return value;
    }
    return fallback;
  }

  function listOf(data, ...keys) {
    if (Array.isArray(data)) return data;
    if (!data || typeof data !== "object") return [];
    const candidates = [...keys, "items", "list", "rows", "records", "data"];
    for (const key of candidates) {
      const value = data[key];
      if (Array.isArray(value)) return value;
      if (value && typeof value === "object") {
        for (const inner of ["items", "list", "rows", "records", "data"]) {
          if (Array.isArray(value[inner])) return value[inner];
        }
      }
    }
    return [];
  }

  function idOf(obj) {
    if (!obj || typeof obj !== "object") return "";
    return String(pick(obj, ["id", "ID", "uuid", "key", "name"], ""));
  }

  function nameOf(value, fallback) {
    if (value === undefined || value === null || value === "") return fallback || "—";
    if (typeof value === "string" || typeof value === "number") return String(value);
    if (typeof value === "object") {
      return String(pick(value, ["display_name", "name", "user_name", "username", "title", "label", "id"], fallback || "—"));
    }
    return String(value);
  }

  function prettyValue(value) {
    if (value === undefined || value === null) return "";
    if (typeof value === "string") {
      const trimmed = value.trim();
      if (trimmed.startsWith("{") || trimmed.startsWith("[")) {
        try {
          return JSON.stringify(JSON.parse(trimmed), null, 2);
        } catch (error) {
          return value;
        }
      }
      return value;
    }
    try {
      return JSON.stringify(value, null, 2);
    } catch (error) {
      return String(value);
    }
  }

  function clampText(value, max) {
    const text = String(value == null ? "" : value);
    if (text.length <= max) return text;
    return `${text.slice(0, max)}\n…（内容过长，已截断）`;
  }

  function formatBytes(value) {
    if (value === undefined || value === null || value === "") return "—";
    if (typeof value === "string" && !/^\d+(\.\d+)?$/.test(value.trim())) return value;
    let size = Number(value);
    if (!Number.isFinite(size)) return String(value);
    if (size < 1024) return `${size} B`;
    const units = ["KB", "MB", "GB", "TB"];
    let index = -1;
    do {
      size /= 1024;
      index += 1;
    } while (size >= 1024 && index < units.length - 1);
    return `${size.toFixed(size >= 10 ? 1 : 2)} ${units[index]}`;
  }

  function loadingRow(colspan) {
    return `<tr><td class="empty-cell" colspan="${colspan}">加载中…</td></tr>`;
  }

  function errorRow(colspan, message) {
    return `<tr><td class="empty-cell" colspan="${colspan}">${esc(message || "加载失败，请稍后重试。")}</td></tr>`;
  }

  function emptyRow(colspan, message) {
    return `<tr><td class="empty-cell" colspan="${colspan}">${esc(message || "暂无数据")}</td></tr>`;
  }

  function badge(label, cls) {
    return `<span class="badge ${cls || ""}">${esc(label)}</span>`;
  }

  function updateNavCount(id, count) {
    const node = $(id);
    if (!node) return;
    const value = Number(count) || 0;
    node.textContent = String(value);
    node.hidden = value <= 0;
  }

  /* --------------------------- error handling ------------------------ */

  const ERROR_MESSAGES = {
    self_approval_forbidden: "四眼原则：不能审批自己提交的申请，请由其他管理员审批。",
    approval_already_decided: "该审批已处理，请刷新列表后查看。",
    approval_expired: "该审批已过期，请重新提交。",
    approval_duplicate: "已存在相同的待审批申请，请勿重复提交。",
    approval_required: "高风险任务需要先获得审批：请先创建并批准审批，再填写审批 ID。",
    approval_not_approved: "关联审批尚未批准，无法创建任务。",
    approval_plan_mismatch: "任务计划与审批内容不一致，请重新提交审批。",
    approval_already_used: "该审批已被其他任务使用，请重新提交审批。",
    license_expired: "许可证已过期，无法创建新任务；已有任务仍可查询与处理。",
    license_feature_denied: "当前许可证未包含该功能。",
    license_invalid: "许可证签名或格式无效，请检查许可证内容。",
    invalid_license: "许可证内容不是合法 JSON，请检查后重试。",
    license_verification_unconfigured: "后端未配置许可证验签密钥，暂时无法激活。",
    invalid_path_scope: "路径范围格式无效：必须是绝对路径且不能包含 ..。",
    path_scope_denied: "目标路径超出当前账号或 Agent 的路径范围。",
    agent_root_mismatch: "目标路径超出 Agent 注册的根目录范围。",
    invalid_path: "路径格式无效。",
    path_traversal: "路径包含非法的 .. 穿越。",
    task_not_found: "任务不存在或已不可见。",
    task_not_retryable: "该任务当前状态不可重试（仅失败任务可重试）。",
    max_retries_exceeded: "已达到最大重试次数。",
    task_not_cancellable: "该任务当前状态不可取消。",
    agent_not_found: "指定的 Agent 不存在。",
    agent_inactive: "指定的 Agent 未激活或已吊销。",
    invalid_priority: "优先级必须为 0–100 的整数。",
    invalid_task: "任务内容无效，请检查标题、类型与参数。",
    organization_exists: "已存在同名组织。",
    invalid_organization: "组织信息无效。",
    invalid_parent: "上级组织无效。",
    member_exists: "该账号已是组织成员。",
    user_not_found: "账号不存在。",
    invalid_org_role: "组织角色无效。",
    organization_required: "需要指定组织。",
    last_org_admin: "不能移除组织最后一个管理员。",
    rule_exists: "已存在同名规则。",
    template_exists: "已存在同名模板。",
    invalid_rule: "规则内容无效，请检查名称与定义。",
    invalid_template: "模板内容无效，请检查名称与内容。",
    invalid_retention: "保留天数或保留份数超出允许范围（天数 1–3650，份数 1–1000）。",
    backup_failed: "备份创建失败，请检查后端日志与备份目录权限。",
    invalid_label: "备份标签无效。",
    confirmation_required: "需要二次确认：请勾选确认并输入与备份一致的 SHA256，或填写已批准的四眼审批 ID。",
    confirmation_mismatch: "二次确认信息与备份不一致，请核对备份 ID 与 SHA256。",
    backup_checksum_mismatch: "备份文件与记录的 SHA256/大小不一致，已拒绝恢复。",
    backup_invalid: "备份文件结构、版本或内容不合法，无法恢复（例如缺少管理员账号）。",
    backup_unavailable: "备份文件缺失或无法读取，无法恢复。",
    restore_failed: "恢复失败并已回滚，数据库保持原状；请检查后端日志。",
    organization_in_use: "组织仍有关联成员、任务、审批或规则/模板；请先清理，或使用强制删除并输入组织名称确认。",
    organization_has_children: "组织仍有下级组织，不能删除；请先删除或移动下级组织。",
    organization_has_active_tasks: "组织仍有排队、执行中或已领取的任务，不能强制删除；请先完成或取消任务。",
    organization_has_pending_approvals: "组织仍有待审批记录，不能强制删除；请先批准或拒绝。",
    license_seat_limit_exceeded: "许可证席位已用尽，无法创建或自动开通更多账号。",
    license_agent_limit_exceeded: "许可证 Agent 数量已达上限，无法创建更多 Agent。",
    license_endpoint_limit_exceeded: "许可证端点数量已达上限，无法注册更多 Agent 端点。",
    license_limit_denied: "许可证资源上限已满，操作被拒绝。",
    invalid_sso_code: "单点登录一次性凭证已失效，请重新发起登录。",
    webauthn_not_implemented: "WebAuthn / Passkey 验证尚未实现，请使用 TOTP 或恢复码。",
    invalid_kind: "报表数据类型无效。",
    invalid_format: "报表导出格式无效。",
    forbidden: "权限不足，当前角色无法执行该操作。",
    unauthorized: "会话已失效，请重新登录。",
  };

  function translateMessage(raw) {
    const text = String(raw || "").trim();
    if (!text) return "";
    if (/own approval|self[- ]?approv|approve (your|own)|requester cannot|creator cannot|cannot approve own/i.test(text)) {
      return "四眼原则：不能审批自己提交的申请，请由其他管理员审批。";
    }
    if (/license.*(invalid|expired|tamper|signature)|invalid license|license signature|license expired/i.test(text)) {
      return "许可证无效、已过期或被篡改，请检查后重试。";
    }
    if (/already exists|duplicate|conflict/i.test(text)) return "已存在同名记录或操作冲突。";
    if (/not found|endpoint not found/i.test(text)) return "资源不存在或接口不可用。";
    if (/insufficient|forbidden|permission|not allowed/i.test(text)) return "权限不足，当前角色无法执行该操作。";
    if (/absolute|path scope|invalid path/i.test(text)) return "路径范围格式无效：必须是绝对路径且不能包含 ..。";
    if (/priority/i.test(text)) return "优先级必须为 0–100 的整数。";
    if (/retry/i.test(text)) return "该任务当前状态不可重试。";
    if (/cancel/i.test(text)) return "该任务当前状态不可取消。";
    return text;
  }

  function errorMessage(error, subject) {
    const prefix = subject ? `${subject}失败` : "操作失败";
    if (!error) return `${prefix}：请稍后重试。`;
    const code = error.code ? String(error.code) : "";
    if (code && ERROR_MESSAGES[code]) return `${prefix}：${ERROR_MESSAGES[code]}`;
    const detail = translateMessage(error.message);
    const status = error.status;
    if (status === 401) return `${prefix}：会话已失效，请重新登录。`;
    if (status === 403) return `${prefix}：${detail || "权限不足，当前角色无法执行该操作。"}`;
    if (status === 404) {
      if (detail && !/接口不可用|资源不存在/.test(detail)) return `${prefix}：${detail}（HTTP 404）`;
      return `${prefix}：接口不可用或资源不存在（HTTP 404）`;
    }
    if (status === 405) return `${prefix}：接口不支持该操作（HTTP 405）。`;
    if (status === 409) return `${prefix}：${detail || "操作冲突，请刷新后重试。"}`;
    if (status === 422 || status === 400) return `${prefix}：${detail || "提交内容未通过校验。"}`;
    if (status === 503) return `${prefix}：${detail || "服务暂时不可用，请稍后重试（HTTP 503）。"}`;
    if (status >= 500) return `${prefix}：${detail || `服务暂时不可用，请稍后重试（HTTP ${status}）。`}`;
    if (!status) return `${prefix}：网络请求失败，请检查控制面是否在线。`;
    return `${prefix}：${detail || `请求失败（HTTP ${status}）`}`;
  }

  function setAlert(prefix, message, source) {
    const alert = $(`${prefix}Alert`);
    const text = $(`${prefix}AlertText`);
    if (!alert || !text) {
      core.showToast(message);
      return;
    }
    text.textContent = message;
    alert.hidden = false;
    es.alerts[prefix] = source || "action";
  }

  function clearAlert(prefix, source) {
    const alert = $(`${prefix}Alert`);
    if (!alert) return;
    if (source && es.alerts[prefix] && es.alerts[prefix] !== source) return;
    alert.hidden = true;
    const text = $(`${prefix}AlertText`);
    if (text) text.textContent = "";
    delete es.alerts[prefix];
  }

  function isAdmin() {
    const user = core.getUser();
    return !!(user && user.role === "admin");
  }

  function readonlySuffix(capability) {
    return can(capability) ? "" : " · 只读";
  }

  /* ---------------------------- org helpers -------------------------- */

  function orgDisplayName(org) {
    if (!org || typeof org !== "object") return "—";
    const name = nameOf(pick(org, ["name", "title", "display_name"], idOf(org)), "未命名组织");
    const kind = lower(pick(org, ["kind", "type"], ""));
    const kindLabel = ORG_KIND_LABELS[kind] || "";
    return kindLabel ? `${name}（${kindLabel}）` : name;
  }

  function orgNameById(id) {
    const raw = String(id || "");
    if (!raw) return "";
    const org = es.orgs.find((item) => String(idOf(item)) === raw);
    return org ? nameOf(pick(org, ["name", "title", "display_name"], raw), raw) : raw;
  }

  function orgOptionsHtml(selected, globalLabel) {
    const value = String(selected || "");
    const options = [`<option value=""${value === "" ? " selected" : ""}>${esc(globalLabel || "全局（不绑定组织）")}</option>`];
    const seen = new Set([""]);
    for (const org of es.orgs) {
      const id = idOf(org);
      if (!id || seen.has(id)) continue;
      seen.add(id);
      options.push(`<option value="${esc(id)}"${id === value ? " selected" : ""}>${esc(orgDisplayName(org))}</option>`);
    }
    if (value && !seen.has(value)) {
      options.push(`<option value="${esc(value)}" selected>${esc(value)}</option>`);
    }
    return options.join("");
  }

  function memberCountOf(org) {
    const direct = pick(org, ["member_count", "memberCount", "members_count"], undefined);
    if (direct !== undefined) return Number(direct) || 0;
    if (Array.isArray(org.members)) return org.members.length;
    return null;
  }

  function orgRoleLabel(value) {
    const raw = lower(value);
    return ORG_ROLE_LABELS[raw] || (raw ? raw : "成员");
  }

  function orgRoleBadge(value) {
    const raw = lower(value);
    if (raw === "org_admin") return badge(orgRoleLabel(raw), "badge-brand");
    if (raw === "viewer") return badge(orgRoleLabel(raw), "badge");
    return badge(orgRoleLabel(raw), "badge-success");
  }

  /* ------------------------- organizations view ---------------------- */

  async function ensureOrgs() {
    if (es.orgsLoaded) {
      populateRulesOrgFilter();
      return;
    }
    try {
      const data = await core.api(routes.orgs);
      es.orgs = listOf(data, "organizations", "orgs", "tenants");
      es.orgsLoaded = true;
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.orgs = [];
      es.orgsLoaded = true;
    }
    populateRulesOrgFilter();
  }

  async function loadOrgs(options) {
    const opts = options || {};
    const tbody = $("orgsBody");
    if (!tbody) return;
    if (!es.orgsLoaded) tbody.innerHTML = loadingRow(5);
    try {
      const data = await core.api(routes.orgs);
      es.orgs = listOf(data, "organizations", "orgs", "tenants");
      es.orgsLoaded = true;
      clearAlert("orgs", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.orgs = [];
      es.orgsLoaded = true;
      const message = errorMessage(error, "组织列表");
      tbody.innerHTML = errorRow(5, message);
      $("orgsSummary").textContent = "加载失败";
      setAlert("orgs", message, "load");
      populateRulesOrgFilter();
      return;
    }
    renderOrgs();
    populateRulesOrgFilter();
    const selected = es.orgs.find((org) => String(idOf(org)) === String(es.selectedOrgId));
    if (selected) {
      showOrgDetail();
      if (opts.reloadMembers !== false) await loadOrgMembers();
    } else {
      es.selectedOrgId = "";
      hideOrgDetail();
    }
  }

  function renderOrgs() {
    const tbody = $("orgsBody");
    if (!tbody) return;
    const canManage = can("manageOrgs");
    $("orgsSummary").textContent = `共 ${es.orgs.length} 个组织${readonlySuffix("manageOrgs")}`;
    if (!es.orgs.length) {
      tbody.innerHTML = emptyRow(5, canManage ? "暂无组织，可点击“新建组织”创建。" : "暂无组织。");
      return;
    }
    tbody.innerHTML = es.orgs
      .map((org) => {
        const id = idOf(org);
        const name = nameOf(pick(org, ["name", "title", "display_name"], id), "未命名组织");
        const kind = lower(pick(org, ["kind", "type"], ""));
        const desc = pick(org, ["description", "desc", "note"], "");
        const count = memberCountOf(org);
        const selected = es.selectedOrgId && String(es.selectedOrgId) === String(id);
        const actions = [`<button type="button" class="btn-link" data-org-view="${esc(id)}">${selected ? "收起" : "成员"}</button>`];
        if (canManage) {
          actions.push(`<button type="button" class="btn-link" data-org-rename="${esc(id)}" data-name="${esc(name)}">改名</button>`);
          actions.push(`<button type="button" class="btn-link-danger" data-org-delete="${esc(id)}" data-name="${esc(name)}">删除</button>`);
        }
        return `<tr class="${selected ? "is-selected" : ""}">
          <td><div class="cell-strong">${esc(name)}${kind && ORG_KIND_LABELS[kind] ? ` ${badge(ORG_KIND_LABELS[kind], "badge-brand")}` : ""}</div>${id && id !== name ? `<div class="cell-sub mono">${esc(id)}</div>` : ""}</td>
          <td class="cell-wrap">${desc ? esc(desc) : '<span class="cell-muted">—</span>'}</td>
          <td>${count === null ? "—" : count}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(pick(org, ["created_at", "created"], ""))}</td>
          <td class="col-action"><span class="action-group">${actions.join("")}</span></td>
        </tr>`;
      })
      .join("");
  }

  function hideOrgDetail() {
    const card = $("orgDetailCard");
    if (card) card.hidden = true;
    const form = $("orgMemberForm");
    if (form) form.hidden = true;
    es.orgMembers = [];
    es.orgMembersError = "";
    es.orgMembersLoading = false;
  }

  function showOrgDetail() {
    const org = es.orgs.find((item) => String(idOf(item)) === String(es.selectedOrgId));
    const card = $("orgDetailCard");
    if (!card) return;
    if (!org) {
      card.hidden = true;
      return;
    }
    card.hidden = false;
    const id = idOf(org);
    const name = nameOf(pick(org, ["name", "title", "display_name"], id), "组织");
    const desc = pick(org, ["description", "desc", "note"], "");
    const kind = lower(pick(org, ["kind", "type"], ""));
    const count = memberCountOf(org);
    $("orgDetailTitle").textContent = `组织成员 · ${name}`;
    const meta = [`组织 ID：${id || "—"}`];
    if (kind && ORG_KIND_LABELS[kind]) meta.push(`类型：${ORG_KIND_LABELS[kind]}`);
    if (desc) meta.push(desc);
    if (count !== null) meta.push(`成员 ${count} 人`);
    const createdBy = pick(org, ["created_by"], "");
    if (createdBy) meta.push(`创建人：${nameOf(createdBy, "")}`);
    $("orgDetailMeta").textContent = meta.join(" · ");
    const canManage = can("manageOrgs");
    const form = $("orgMemberForm");
    if (form) form.hidden = !canManage;
    if (canManage) populateOrgUsersSelect();
    renderOrgMembers();
  }

  async function selectOrg(orgId) {
    const id = String(orgId || "");
    if (!id) return;
    if (String(es.selectedOrgId) === id) {
      es.selectedOrgId = "";
      hideOrgDetail();
      renderOrgs();
      return;
    }
    es.selectedOrgId = id;
    es.orgMembers = [];
    es.orgMembersError = "";
    es.orgMembersLoading = true;
    renderOrgs();
    showOrgDetail();
    const jobs = [loadOrgMembers()];
    if (can("manageOrgs") && (!es.orgUsersLoaded || es.orgUsersError)) jobs.push(loadOrgUsers());
    await Promise.all(jobs);
    if (String(es.selectedOrgId) !== id) return;
    populateOrgUsersSelect();
    renderOrgMembers();
  }

  function memberUserId(member) {
    const direct = pick(member, ["user_id", "userId", "uid", "account_id"], "");
    if (direct) return String(direct);
    const uname = nameOf(pick(member, ["user_name", "username", "name", "account"], ""), "");
    if (uname) {
      const found = es.orgUsers.find((user) => String(pick(user, ["name", "user_name", "username"], "")) === uname);
      if (found && idOf(found)) return idOf(found);
    }
    return String(pick(member, ["id"], ""));
  }

  async function loadOrgMembers() {
    if (!es.selectedOrgId) return;
    const orgId = es.selectedOrgId;
    const tbody = $("orgMembersBody");
    if (!tbody) return;
    es.orgMembersLoading = true;
    es.orgMembersError = "";
    tbody.innerHTML = loadingRow(6);
    let members = [];
    let failure = null;
    try {
      const data = await core.api(routes.orgMembers(orgId));
      members = listOf(data, "members", "users", "items");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      if (error && error.status === 404) {
        const org = es.orgs.find((item) => String(idOf(item)) === String(orgId));
        if (org && Array.isArray(org.members)) members = org.members;
        else failure = error;
      } else {
        failure = error;
      }
    }
    if (String(es.selectedOrgId) !== String(orgId)) return;
    es.orgMembersLoading = false;
    if (failure) {
      es.orgMembers = [];
      es.orgMembersError = errorMessage(failure, "成员列表");
      tbody.innerHTML = errorRow(6, es.orgMembersError);
      return;
    }
    es.orgMembers = members;
    es.orgMembersError = "";
    renderOrgMembers();
  }

  function renderOrgMembers() {
    const tbody = $("orgMembersBody");
    if (!tbody) return;
    if (es.orgMembersError) {
      tbody.innerHTML = errorRow(6, es.orgMembersError);
      return;
    }
    if (es.orgMembersLoading) {
      tbody.innerHTML = loadingRow(6);
      return;
    }
    const canManage = can("manageOrgs");
    if (!es.orgMembers.length) {
      tbody.innerHTML = emptyRow(6, canManage ? "该组织暂无成员，可在上方选择账号添加。" : "该组织暂无成员。");
      return;
    }
    tbody.innerHTML = es.orgMembers
      .map((member) => {
        const uid = memberUserId(member);
        const uname = nameOf(pick(member, ["user_name", "username", "name", "account"], ""), "");
        const display = nameOf(pick(member, ["display_name", "displayName", "user_display_name"], ""), "—");
        const globalRole = lower(pick(member, ["role", "user_role", "global_role"], ""));
        const orgRole = lower(pick(member, ["org_role", "orgRole", "member_role"], "member"));
        const joined = pick(member, ["added_at", "joined_at", "created_at", "created"], "");
        const actions = [];
        if (canManage && uid) {
          actions.push(`<button type="button" class="btn-link" data-org-member-scope="${esc(uid)}" data-name="${esc(uname || display)}">路径范围</button>`);
          actions.push(`<button type="button" class="btn-link-danger" data-org-member-remove="${esc(uid)}" data-name="${esc(uname || display)}">移除</button>`);
        }
        return `<tr>
          <td class="cell-strong">${esc(uname || "—")}${uid ? `<span class="cell-muted user-name mono"> ${esc(uid)}</span>` : ""}</td>
          <td>${esc(display)}</td>
          <td>${globalRole ? badge(core.roleLabel(globalRole), globalRole === "admin" ? "badge-brand" : "") : '<span class="cell-muted">—</span>'}</td>
          <td>${orgRoleBadge(orgRole)}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(joined)}</td>
          <td class="col-action">${actions.length ? `<span class="action-group">${actions.join("")}</span>` : '<span class="cell-muted">—</span>'}</td>
        </tr>`;
      })
      .join("");
  }

  async function loadOrgUsers() {
    if (!can("manageOrgs")) return;
    es.orgUsersError = "";
    try {
      const data = await core.api("/users");
      es.orgUsers = listOf(data, "users", "items");
      es.orgUsersLoaded = true;
      es.orgUsersError = "";
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.orgUsers = [];
      es.orgUsersLoaded = true;
      es.orgUsersError = errorMessage(error, "账号列表");
    }
    populateOrgUsersSelect();
  }

  function populateOrgUsersSelect() {
    const select = $("orgMemberUser");
    const hint = $("orgMemberHint");
    if (!select) return;
    const current = select.value;
    if (!can("manageOrgs")) {
      select.innerHTML = '<option value="">只读</option>';
      if (hint) hint.hidden = true;
      return;
    }
    if (es.orgUsersError) {
      select.innerHTML = '<option value="">无法加载账号列表</option>';
      if (hint) {
        hint.hidden = false;
        hint.textContent = es.orgUsersError;
      }
      return;
    }
    if (!es.orgUsersLoaded) {
      select.innerHTML = '<option value="">正在加载账号…</option>';
      if (hint) hint.hidden = true;
      return;
    }
    const memberIds = new Set(es.orgMembers.map((member) => memberUserId(member)).filter(Boolean));
    const candidates = es.orgUsers.filter((user) => !memberIds.has(idOf(user)));
    if (!candidates.length) {
      select.innerHTML = '<option value="">没有可添加的账号</option>';
      if (hint) {
        hint.hidden = false;
        hint.textContent = es.orgUsers.length ? "所有账号均已是该组织成员。" : "系统中暂无其他可添加的账号。";
      }
      return;
    }
    if (hint) hint.hidden = true;
    select.innerHTML = candidates
      .map((user) => {
        const uid = idOf(user);
        const name = nameOf(pick(user, ["name", "user_name", "username"], uid), uid);
        const display = pick(user, ["display_name", "displayName"], "");
        const role = core.roleLabel(pick(user, ["role"], ""));
        const label = display ? `${display}（${name} · ${role}）` : `${name} · ${role}`;
        return `<option value="${esc(uid)}">${esc(label)}</option>`;
      })
      .join("");
    if ([...select.options].some((option) => option.value === current)) select.value = current;
  }

  function openCreateOrgModal() {
    if (!can("manageOrgs")) return;
    const parentOptions = [`<option value="">无（顶级组织）</option>`]
      .concat(
        es.orgs.map((org) => {
          const id = idOf(org);
          return id ? `<option value="${esc(id)}">${esc(orgDisplayName(org))}</option>` : "";
        }),
      )
      .join("");
    core.openModal({
      title: "新建组织",
      confirmText: "创建组织",
      body: `
        <div class="mfield">
          <label for="newOrgName">组织名称</label>
          <input id="newOrgName" class="text-input" autocomplete="off" placeholder="例如：财务部 / 2026 归档项目" />
        </div>
        <div class="mfield">
          <label for="newOrgDesc">描述（可选）</label>
          <input id="newOrgDesc" class="text-input" autocomplete="off" placeholder="组织用途或备注" />
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newOrgKind">类型</label>
            <select id="newOrgKind" class="select-input">
              <option value="company">公司</option>
              <option value="department" selected>部门</option>
              <option value="project">项目</option>
            </select>
          </div>
          <div class="mfield">
            <label for="newOrgParent">上级组织（可选）</label>
            <select id="newOrgParent" class="select-input">${parentOptions}</select>
          </div>
        </div>
        <p class="modal-note">创建后可在组织列表中点击“成员”添加账号；成员仅能访问所属组织的数据。</p>`,
      onSubmit: async () => {
        const name = $("newOrgName").value.trim();
        const description = $("newOrgDesc").value.trim();
        const kind = $("newOrgKind").value;
        const parentId = $("newOrgParent").value;
        if (!name) throw new Error("请输入组织名称。");
        const body = { name, description, kind };
        if (parentId) body.parent_id = parentId;
        try {
          await core.api(routes.orgs, { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "创建组织"));
        }
        clearAlert("orgs");
        core.showToast(`已创建组织 ${name}`);
        await loadOrgs();
        return true;
      },
    });
  }

  async function addOrgMember() {
    if (!can("manageOrgs") || !es.selectedOrgId) return;
    const select = $("orgMemberUser");
    const uid = select ? select.value : "";
    const roleSelect = $("orgMemberRole");
    const orgRole = roleSelect ? roleSelect.value : "member";
    if (!uid) {
      setAlert("orgs", "请选择要添加的账号。", "action");
      return;
    }
    const user = es.orgUsers.find((item) => idOf(item) === uid);
    const uname = user ? nameOf(pick(user, ["name", "user_name", "username"], ""), "") : "";
    const button = $("orgAddMember");
    if (button) {
      button.disabled = true;
      button.textContent = "添加中…";
    }
    try {
      await core.api(routes.orgMembers(es.selectedOrgId), {
        method: "POST",
        body: { user_id: uid, org_role: orgRole },
      });
      clearAlert("orgs");
      core.showToast(`已添加成员 ${uname || uid}`);
      await loadOrgMembers();
      await loadOrgs({ reloadMembers: false });
      es.orgUsersLoaded = false;
      await loadOrgUsers();
      populateOrgUsersSelect();
      renderOrgMembers();
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("orgs", errorMessage(error, "添加成员"), "action");
    } finally {
      if (button) {
        button.disabled = false;
        button.textContent = "添加成员";
      }
    }
  }

  function confirmRemoveOrgMember(uid, name) {
    if (!can("manageOrgs") || !es.selectedOrgId) return;
    const orgName = orgNameById(es.selectedOrgId);
    core.openModal({
      title: `移除成员 · ${name}`,
      confirmText: "确认移除",
      danger: true,
      body: `<p class="modal-note">将账号 <strong>${esc(name)}</strong> 从组织 <strong>${esc(orgName)}</strong> 移除。该账号的历史操作记录与路径范围不受影响。</p>`,
      onSubmit: async () => {
        try {
          await core.api(routes.orgMember(es.selectedOrgId, uid), { method: "DELETE" });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "移除成员"));
        }
        clearAlert("orgs");
        core.showToast(`已移除成员 ${name}`);
        await loadOrgMembers();
        await loadOrgs({ reloadMembers: false });
        es.orgUsersLoaded = false;
        await loadOrgUsers();
        populateOrgUsersSelect();
        renderOrgMembers();
        return true;
      },
    });
  }

  function openOrgRenameModal(id) {
    if (!can("manageOrgs")) return;
    const org = es.orgs.find((item) => String(idOf(item)) === String(id));
    if (!org) {
      setAlert("orgs", "未找到该组织，请刷新列表。", "action");
      return;
    }
    const name = String(pick(org, ["name", "title"], ""));
    const slug = String(pick(org, ["slug"], ""));
    const desc = String(pick(org, ["description"], ""));
    const kind = lower(pick(org, ["kind"], "company"));
    core.openModal({
      title: `组织改名 · ${name || id}`,
      confirmText: "保存修改",
      body: `
        <p class="modal-note">修改组织名称、标识、描述或类型；名称与 slug 必须唯一。上级组织调整会校验循环与存在性。</p>
        <div class="mfield">
          <label for="orgEditName">组织名称</label>
          <input id="orgEditName" class="text-input" maxlength="80" value="${esc(name)}" />
        </div>
        <div class="mfield">
          <label for="orgEditSlug">组织标识（slug，小写字母/数字/连字符）</label>
          <input id="orgEditSlug" class="text-input" maxlength="64" value="${esc(slug)}" />
        </div>
        <div class="mfield">
          <label for="orgEditDesc">描述（可选）</label>
          <input id="orgEditDesc" class="text-input" maxlength="500" value="${esc(desc)}" />
        </div>
        <div class="mfield">
          <label for="orgEditKind">类型</label>
          <select id="orgEditKind" class="select-input">
            <option value="company"${kind === "company" ? " selected" : ""}>公司</option>
            <option value="department"${kind === "department" ? " selected" : ""}>部门</option>
            <option value="project"${kind === "project" ? " selected" : ""}>项目</option>
          </select>
        </div>`,
      onSubmit: async () => {
        const newName = $("orgEditName").value.trim();
        const newSlug = $("orgEditSlug").value.trim().toLowerCase();
        const newDesc = $("orgEditDesc").value.trim();
        const newKind = $("orgEditKind").value;
        if (!newName) throw new Error("请输入组织名称。");
        if (newSlug && !/^[a-z0-9][a-z0-9-]{1,63}$/.test(newSlug)) {
          throw new Error("组织标识必须为 2-64 位小写字母、数字或连字符。");
        }
        const body = {};
        if (newName !== name) body.name = newName;
        if (newSlug && newSlug !== slug) body.slug = newSlug;
        if (newDesc !== desc) body.description = newDesc;
        if (newKind !== kind) body.kind = newKind;
        if (!Object.keys(body).length) throw new Error("未修改任何字段。");
        try {
          await core.api(routes.org(id), { method: "PUT", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "组织改名"));
        }
        clearAlert("orgs");
        core.showToast("组织信息已更新");
        await loadOrgs();
        return true;
      },
    });
  }

  function confirmDeleteOrg(id) {
    if (!can("manageOrgs")) return;
    const org = es.orgs.find((item) => String(idOf(item)) === String(id));
    if (!org) {
      setAlert("orgs", "未找到该组织，请刷新列表。", "action");
      return;
    }
    const name = String(pick(org, ["name", "title"], ""));
    core.openModal({
      title: `删除组织 · ${name || id}`,
      confirmText: "删除组织",
      danger: true,
      wide: true,
      body: `
        <p class="modal-note">安全策略：存在下级组织时禁止删除；存在成员、任务、审批或规则/模板时默认拒绝。勾选“强制删除”并输入组织名称后，将同时删除成员关系与组织内规则/模板；历史任务、审批与审计事件保留。</p>
        <p class="modal-note">存在排队/执行中任务或待审批记录时，即使强制删除也会被拒绝，请先处理。</p>
        <div class="mfield">
          <label for="orgDeleteConfirm">请输入组织名称以确认</label>
          <input id="orgDeleteConfirm" class="text-input" autocomplete="off" placeholder="${esc(name)}" />
        </div>
        <label class="remember" for="orgForceDelete">
          <input id="orgForceDelete" type="checkbox" />
          <span>强制删除（同时删除成员关系与组织内规则/模板）</span>
        </label>`,
      onSubmit: async () => {
        const force = $("orgForceDelete").checked;
        const confirmName = $("orgDeleteConfirm").value.trim();
        const body = {};
        if (force) {
          if (!confirmName || confirmName !== name) {
            throw new Error("强制删除需要输入与组织名称完全一致的确认文本。");
          }
          body.force = true;
          body.confirm_name = confirmName;
        }
        try {
          await core.api(routes.org(id), { method: "DELETE", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "删除组织"));
        }
        clearAlert("orgs");
        core.showToast(`已删除组织 ${name || id}`);
        if (String(es.selectedOrgId) === String(id)) {
          es.selectedOrgId = "";
          hideOrgDetail();
        }
        await loadOrgs();
        return true;
      },
    });
  }

  /* --------------------------- path scopes --------------------------- */

  function parseScopeRows(data) {
    let items = [];
    if (Array.isArray(data)) items = data;
    else if (data && typeof data === "object") {
      for (const key of ["path_scopes", "scopes", "roots", "paths", "items", "list"]) {
        if (Array.isArray(data[key])) {
          items = data[key];
          break;
        }
      }
    }
    return items
      .map((item) => {
        if (typeof item === "string") return item;
        if (item && typeof item === "object") {
          const path = pick(item, ["path", "prefix", "root", "dir", "directory", "value", "pattern"], "");
          if (path) return String(path);
        }
        return null;
      })
      .filter(Boolean);
  }

  function scopeRowHtml(path) {
    return `<div class="scope-row" data-scope-row>
      <input type="text" class="text-input scope-path" spellcheck="false" autocomplete="off" placeholder="绝对路径，例如 D:\\数据\\财务 或 \\\\server\\share" value="${esc(path || "")}" aria-label="路径" />
      <button type="button" class="icon-btn" data-scope-remove aria-label="删除该行" title="删除该行">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" aria-hidden="true"><path d="M6 6l12 12M18 6 6 18" /></svg>
      </button>
    </div>`;
  }

  function addScopeRow() {
    const list = $("scopeList");
    if (!list) return;
    list.insertAdjacentHTML("beforeend", scopeRowHtml(""));
    const rows = list.querySelectorAll("[data-scope-row]");
    const last = rows[rows.length - 1];
    if (last) {
      const input = last.querySelector("input");
      if (input) input.focus();
    }
  }

  function removeScopeRow(button) {
    const list = $("scopeList");
    if (!list) return;
    const row = button.closest("[data-scope-row]");
    if (!row) return;
    const rows = list.querySelectorAll("[data-scope-row]");
    if (rows.length <= 1) {
      const input = row.querySelector("input");
      if (input) input.value = "";
      return;
    }
    row.remove();
  }

  function isAbsoluteScopePath(path) {
    const value = String(path || "").trim();
    if (!value) return false;
    if (/^\//.test(value)) return true;
    if (/^[A-Za-z]:[\\/]/.test(value)) return true;
    if (/^\\\\[^\\/]+[\\/][^\\/]+/.test(value)) return true;
    return false;
  }

  function hasTraversal(path) {
    return /(^|[\\/])\.\.([\\/]|$)/.test(String(path || ""));
  }

  async function openScopeModal(userId, userName) {
    const uid = String(userId || "");
    const uname = String(userName || "账号");
    if (!uid) {
      core.showToast("缺少用户标识，无法编辑路径范围");
      return;
    }
    let paths;
    try {
      const data = await core.api(routes.userScopes(uid));
      paths = parseScopeRows(data);
      core.hidePageError();
    } catch (error) {
      if (core.handleAuthError(error)) return;
      const message = errorMessage(error, "加载路径范围");
      core.showPageError(message);
      core.showToast(message);
      return;
    }
    if (!paths.length) paths = [""];
    core.openModal({
      title: `路径范围 · ${uname}`,
      confirmText: "保存范围",
      wide: true,
      body: `
        <p class="modal-note">路径范围用于限制该账号可操作的目标路径。每行填写一个允许访问的绝对路径（例如 <code>D:\\数据\\财务</code> 或 <code>\\\\server\\share</code>），禁止包含 <code>..</code>；保存后立即生效。当前后端仅支持允许根，不支持拒绝规则。</p>
        <div class="scope-list" id="scopeList">${paths.map(scopeRowHtml).join("")}</div>
        <div class="scope-actions">
          <button type="button" class="btn btn-sm" data-scope-add>+ 添加路径</button>
          <span class="form-hint">留空并保存将清除该账号的路径范围；清空后按后端策略可能表示不限制。</span>
        </div>`,
      onSubmit: async () => {
        const list = $("scopeList");
        const items = [];
        if (list) {
          const rowNodes = list.querySelectorAll("[data-scope-row]");
          for (const row of rowNodes) {
            const input = row.querySelector(".scope-path");
            const path = input ? input.value.trim() : "";
            if (!path) continue;
            if (!isAbsoluteScopePath(path)) {
              throw new Error(`路径范围无效：${path} 不是绝对路径。`);
            }
            if (hasTraversal(path)) {
              throw new Error(`路径范围无效：${path} 不能包含 ..。`);
            }
            items.push(path);
          }
        }
        try {
          await core.api(routes.userScopes(uid), { method: "PUT", body: { path_scopes: items } });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "保存路径范围"));
        }
        core.showToast(`已保存 ${uname} 的路径范围（${items.length} 条）`);
        return true;
      },
    });
  }

  /* ----------------------------- approvals --------------------------- */

  function approvalStatusInfo(approval) {
    let key = lower(pick(approval, ["status", "state"], "pending"));
    if (approval && approval.expired === true && (key === "pending" || key === "")) key = "expired";
    if (!key || ["pending", "open", "awaiting", "waiting", "requested", "submitted"].includes(key)) {
      return { key: "pending", label: "待审批", cls: "badge-warning" };
    }
    if (["approved", "approve", "accepted", "granted"].includes(key)) return { key: "approved", label: "已批准", cls: "badge-success" };
    if (["rejected", "reject", "denied", "declined"].includes(key)) return { key: "rejected", label: "已拒绝", cls: "badge-danger" };
    if (key === "expired") return { key: "expired", label: "已过期", cls: "badge-warning" };
    if (["cancelled", "canceled", "withdrawn"].includes(key)) return { key: "cancelled", label: "已取消", cls: "badge" };
    return { key, label: String(pick(approval, ["status", "state"], "—")), cls: "badge" };
  }

  function approvalAction(approval) {
    return String(pick(approval, ["action", "type"], ""));
  }

  function approvalActionLabel(action) {
    const raw = lower(action);
    const found = APPROVAL_ACTIONS.find((item) => item.value === raw);
    if (found) return found.label;
    return action ? String(action) : "其他";
  }

  function approvalTitle(approval) {
    const action = approvalAction(approval);
    const title = pick(approval, ["title", "name", "summary"], "");
    if (title && String(title) !== action) return String(title);
    if (action) return approvalActionLabel(action);
    return `审批 ${idOf(approval)}`.trim();
  }

  function approvalRequester(approval) {
    const value = pick(
      approval,
      ["requested_by", "requester", "created_by", "requested_by_name", "requester_name", "created_by_name", "user_name"],
      "",
    );
    return nameOf(value, "—");
  }

  function approvalRequesterIds(approval) {
    const ids = [];
    for (const key of ["requested_by", "requester", "created_by", "requested_by_id", "requester_id", "created_by_id", "user_id"]) {
      const value = approval[key];
      if (value === undefined || value === null || value === "") continue;
      if (typeof value === "object") {
        const id = pick(value, ["id", "name", "user_name"], "");
        if (id) ids.push(String(id));
        const name = pick(value, ["name", "user_name"], "");
        if (name) ids.push(String(name));
      } else {
        ids.push(String(value));
      }
    }
    return ids;
  }

  function isOwnApproval(approval) {
    const user = core.getUser();
    if (!user) return false;
    if (approval && (approval.is_own === true || approval.is_requester === true)) return true;
    const mine = [user.id, user.name, user.display_name].filter(Boolean).map(String);
    return approvalRequesterIds(approval).some((value) => mine.includes(value));
  }

  function approvalTarget(approval) {
    const path = pick(approval, ["target_path"], "");
    if (path) return String(path);
    const target = pick(approval, ["target", "target_id"], "");
    if (target) return nameOf(target, "");
    return "";
  }

  function approvalOrg(approval) {
    const orgId = pick(approval, ["organization_id"], "");
    if (orgId) return orgNameById(orgId);
    const direct = pick(approval, ["organization_name", "org_name"], "");
    return direct ? String(direct) : "";
  }

  function approvalDecidedBy(approval) {
    const value = pick(approval, ["decided_by", "approver", "reviewer", "decided_by_name", "approved_by"], "");
    return value ? nameOf(value, "") : "";
  }

  function approvalDecidedAt(approval) {
    return pick(approval, ["decided_at", "reviewed_at", "approved_at"], "");
  }

  function approvalComment(approval) {
    return String(pick(approval, ["decision_comment", "review_comment", "comment", "remark"], ""));
  }

  function approvalReason(approval) {
    return String(pick(approval, ["reason", "description", "note", "detail"], ""));
  }

  function approvalCreatedAt(approval) {
    return pick(approval, ["created_at", "requested_at", "created"], "");
  }

  async function loadApprovals() {
    const tbody = $("approvalsBody");
    if (!tbody) return;
    if (!es.approvalsLoaded) tbody.innerHTML = loadingRow(6);
    try {
      const data = await core.api(routes.approvals);
      es.approvals = listOf(data, "approvals", "items");
      es.approvalsLoaded = true;
      clearAlert("approvals", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.approvals = [];
      es.approvalsLoaded = true;
      const message = errorMessage(error, "审批列表");
      tbody.innerHTML = errorRow(6, message);
      $("approvalsSummary").textContent = "加载失败";
      updateNavCount("navApprovalCount", 0);
      setAlert("approvals", message, "load");
      return;
    }
    renderApprovals();
  }

  function renderApprovals() {
    const tbody = $("approvalsBody");
    if (!tbody) return;
    const canManage = can("manageApprovals");
    const pending = es.approvals.filter((item) => approvalStatusInfo(item).key === "pending").length;
    const approved = es.approvals.filter((item) => approvalStatusInfo(item).key === "approved").length;
    const rejected = es.approvals.filter((item) => approvalStatusInfo(item).key === "rejected").length;
    $("approvalsSummary").textContent = `共 ${es.approvals.length} 条 · 待审批 ${pending} · 已批准 ${approved} · 已拒绝 ${rejected}${readonlySuffix("manageApprovals")}`;
    updateNavCount("navApprovalCount", pending);
    if (!es.approvals.length) {
      tbody.innerHTML = emptyRow(6, canManage ? "暂无审批记录，可点击“新建审批”提交四眼审批。" : "暂无审批记录。");
      return;
    }
    tbody.innerHTML = es.approvals
      .map((approval) => {
        const id = idOf(approval);
        const info = approvalStatusInfo(approval);
        const title = approvalTitle(approval);
        const action = approvalAction(approval);
        const actionLabel = approvalActionLabel(action);
        const own = isOwnApproval(approval);
        const target = approvalTarget(approval);
        const org = approvalOrg(approval);
        const subParts = [];
        if (title !== actionLabel) subParts.push(actionLabel);
        if (target) subParts.push(`目标：${target}`);
        if (org) subParts.push(`组织：${org}`);
        if (approval.used_at || approval.consumed === true) subParts.push("已用于任务");
        const decidedBy = approvalDecidedBy(approval);
        const decidedAt = approvalDecidedAt(approval);
        const actions = [`<button type="button" class="btn-link" data-approval-view="${esc(id)}">详情</button>`];
        if (canManage && info.key === "pending") {
          if (own) {
            actions.push('<span class="badge badge-brand" title="四眼原则：不能审批自己提交的申请">需他人审批</span>');
          }
          const ownAttr = own ? ' data-own="1" title="四眼原则：不能审批自己提交的申请"' : "";
          actions.push(`<button type="button" class="btn-link" data-approval-decide="approved" data-id="${esc(id)}" data-title="${esc(title)}"${ownAttr}>批准</button>`);
          actions.push(`<button type="button" class="btn-link-danger" data-approval-decide="rejected" data-id="${esc(id)}" data-title="${esc(title)}"${ownAttr}>拒绝</button>`);
        }
        return `<tr>
          <td><div class="cell-strong">${esc(title)}</div>${subParts.length ? `<div class="cell-sub">${esc(subParts.join(" · "))}</div>` : ""}</td>
          <td>${badge(info.label, info.cls)}${own && info.key === "pending" ? ' <span class="badge badge-brand">本人提交</span>' : ""}</td>
          <td>${esc(approvalRequester(approval))}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(approvalCreatedAt(approval))}</td>
          <td>${decidedBy ? `${esc(decidedBy)}${decidedAt ? `<span class="cell-sub"> ${esc(core.formatDateTime(decidedAt))}</span>` : ""}` : '<span class="cell-muted">—</span>'}</td>
          <td class="col-action"><span class="action-group">${actions.join("")}</span></td>
        </tr>`;
      })
      .join("");
  }

  async function openApprovalDetail(id) {
    let approval = es.approvals.find((item) => idOf(item) === String(id)) || null;
    // Prefer the single-item endpoint (GET /approvals/{id}) so the detail view
    // reflects the latest state even if the list is stale.
    try {
      const data = await core.api(routes.approval(id));
      const fetched = data && data.approval ? data.approval : data;
      if (fetched && typeof fetched === "object") {
        approval = Object.assign({}, approval || {}, fetched);
      }
    } catch (error) {
      if (core.handleAuthError(error)) return;
      if (!approval) {
        setAlert("approvals", errorMessage(error, "审批详情"), "action");
        return;
      }
    }
    if (!approval) {
      setAlert("approvals", "未找到该审批记录，请刷新列表。", "action");
      return;
    }
    const info = approvalStatusInfo(approval);
    const own = isOwnApproval(approval);
    const rows = [
      ["审批事项", approvalTitle(approval)],
      ["状态", `${info.label}${approval.expired === true ? "（已过期）" : ""}`],
      ["审批动作", approvalActionLabel(approvalAction(approval))],
      ["申请人", approvalRequester(approval)],
      ["提交时间", core.formatDateTime(approvalCreatedAt(approval))],
      ["到期时间", core.formatDateTime(pick(approval, ["expires_at"], ""))],
      ["所属组织", approvalOrg(approval) || "—"],
      ["目标路径", approvalTarget(approval) || "—"],
      ["申请理由", approvalReason(approval) || "—"],
      ["审批人", approvalDecidedBy(approval) || "—"],
      ["审批时间", core.formatDateTime(approvalDecidedAt(approval))],
      ["审批意见", approvalComment(approval) || "—"],
      ["计划哈希", pick(approval, ["plan_hash"], "") || "—"],
      ["使用情况", approval.used_at ? `已用于任务 ${pick(approval, ["used_by_task_id"], "")}（${core.formatDateTime(approval.used_at)}）` : approval.consumed === true ? "已使用" : "未使用"],
    ];
    if (own && info.key === "pending") rows.push(["四眼提示", "本人提交的审批需由其他管理员审批，不能自批。"]);
    const payload = approval.payload;
    const body = `
      <dl class="kv kv-detail">${rows
        .map(([label, value]) => `<div><dt>${esc(label)}</dt><dd>${esc(value)}</dd></div>`)
        .join("")}</dl>
      ${
        payload === undefined || payload === null || payload === ""
          ? ""
          : `<div class="result-section"><h3>审批负载（payload）</h3><pre class="code-block">${esc(clampText(prettyValue(payload), 20000))}</pre></div>`
      }`;
    core.openModal({
      title: "审批详情",
      confirmText: "关闭",
      hideCancel: true,
      wide: true,
      body,
      onSubmit: async () => true,
    });
  }

  async function openCreateApprovalModal() {
    if (!can("manageApprovals")) return;
    await ensureOrgs();
    core.openModal({
      title: "新建审批",
      confirmText: "提交审批",
      wide: true,
      body: `
        <p class="modal-note">高风险任务、保留清理等操作需先提交审批，并由其他管理员批准（四眼原则）。提交后不能由本人批准。</p>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newApprovalAction">审批动作</label>
            <select id="newApprovalAction" class="select-input">
              ${APPROVAL_ACTIONS.map((item) => `<option value="${esc(item.value)}">${esc(item.label)}</option>`).join("")}
            </select>
          </div>
          <div class="mfield">
            <label for="newApprovalOrg">所属组织（可选）</label>
            <select id="newApprovalOrg" class="select-input">${orgOptionsHtml("", "全局（不绑定组织）")}</select>
          </div>
        </div>
        <div class="mfield">
          <label for="newApprovalTarget">目标路径（可选）</label>
          <input id="newApprovalTarget" class="text-input mono" autocomplete="off" spellcheck="false" placeholder="例如：D:\\数据\\财务\\2026" />
        </div>
        <div class="mfield">
          <label for="newApprovalReason">申请理由</label>
          <textarea id="newApprovalReason" class="text-input text-area" rows="3" placeholder="说明操作目的、影响范围与风险控制措施"></textarea>
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newApprovalExpires">有效期（小时，可选）</label>
            <input id="newApprovalExpires" class="text-input" type="number" min="1" max="720" step="1" placeholder="例如 24" />
          </div>
          <div class="mfield">
            <label for="newApprovalPayload">审批负载 JSON（可选）</label>
            <input id="newApprovalPayload" class="text-input mono" autocomplete="off" spellcheck="false" placeholder='{"overwrite":true}' />
          </div>
        </div>`,
      onSubmit: async () => {
        const action = $("newApprovalAction").value;
        const orgId = $("newApprovalOrg").value;
        const targetPath = $("newApprovalTarget").value.trim();
        const reason = $("newApprovalReason").value.trim();
        const expiresRaw = $("newApprovalExpires").value.trim();
        const payloadRaw = $("newApprovalPayload").value.trim();
        if (!reason) throw new Error("请填写申请理由。");
        let payload;
        if (payloadRaw) {
          try {
            payload = JSON.parse(payloadRaw);
          } catch (error) {
            throw new Error("审批负载必须是合法 JSON。");
          }
        }
        let expiresInHours;
        if (expiresRaw) {
          expiresInHours = Number(expiresRaw);
          if (!Number.isInteger(expiresInHours) || expiresInHours < 1 || expiresInHours > 720) {
            throw new Error("有效期必须为 1–720 之间的整数小时。");
          }
        }
        const body = { action, reason };
        if (orgId) body.organization_id = orgId;
        if (targetPath) body.target_path = targetPath;
        if (payload !== undefined) body.payload = payload;
        if (expiresInHours !== undefined) body.expires_in_hours = expiresInHours;
        try {
          await core.api(routes.approvals, { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "提交审批"));
        }
        clearAlert("approvals");
        core.showToast("已提交审批，等待其他管理员处理");
        await loadApprovals();
        return true;
      },
    });
  }

  function showApprovalSelfError() {
    const message = "四眼原则：不能审批自己提交的申请，请由其他管理员审批。";
    setAlert("approvals", message, "action");
    core.showToast("不能审批自己提交的申请");
    const alert = $("approvalsAlert");
    if (alert && alert.scrollIntoView) alert.scrollIntoView({ block: "nearest" });
  }

  function handleApprovalDecide(id, decision, title, ownFlag) {
    if (!can("manageApprovals")) return;
    const approval = es.approvals.find((item) => idOf(item) === String(id));
    const own = ownFlag === true || (approval && isOwnApproval(approval));
    if (own) {
      showApprovalSelfError();
      return;
    }
    const approve = decision === "approved" || decision === "approve";
    const decisionValue = approve ? "approved" : "rejected";
    const actionLabel = approve ? "批准" : "拒绝";
    core.openModal({
      title: `${actionLabel}审批 · ${title || id}`,
      confirmText: approve ? "确认批准" : "确认拒绝",
      danger: !approve,
      wide: true,
      body: `<p class="modal-note">${approve ? "批准后该审批事项生效；请确认申请内容与影响范围。" : "拒绝后该审批事项不会生效，申请人可修改后重新提交。"}</p>
        <div class="mfield">
          <label for="approvalComment">审批意见（可选）</label>
          <textarea id="approvalComment" class="text-input text-area" rows="3" placeholder="填写审批意见或拒绝原因"></textarea>
        </div>`,
      onSubmit: async () => {
        const comment = $("approvalComment").value.trim();
        const body = { decision: decisionValue };
        if (comment) body.comment = comment;
        try {
          await core.api(routes.approvalDecide(id), { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, `${actionLabel}审批`));
        }
        clearAlert("approvals");
        core.showToast(`已${actionLabel}该审批`);
        await loadApprovals();
        return true;
      },
    });
  }

  /* ------------------------------ tasks ------------------------------ */

  function taskStatusInfo(task) {
    const raw = lower(pick(task, ["status", "state"], "queued"));
    if (["queued", "pending", "waiting", "created", "scheduled"].includes(raw)) {
      return { key: "queued", label: "排队中", cls: "badge-warning" };
    }
    if (["claimed", "dispatched", "leased"].includes(raw)) {
      return { key: "claimed", label: "已领取", cls: "badge-brand" };
    }
    if (["running", "in_progress", "processing", "active"].includes(raw)) {
      return { key: "running", label: "执行中", cls: "badge-brand" };
    }
    if (["completed", "success", "succeeded", "done", "finished", "ok"].includes(raw)) {
      return { key: "completed", label: "已完成", cls: "badge-success" };
    }
    if (["failed", "error", "failure", "dead", "timeout"].includes(raw)) {
      return { key: "failed", label: "失败", cls: "badge-danger" };
    }
    if (["cancelled", "canceled", "aborted"].includes(raw)) {
      return { key: "cancelled", label: "已取消", cls: "badge" };
    }
    return { key: raw || "unknown", label: raw || "—", cls: "badge" };
  }

  function taskStatusBadge(task) {
    const info = taskStatusInfo(task);
    return badge(info.label, info.cls);
  }

  function taskTitle(task) {
    return String(pick(task, ["title", "name", "task_name"], idOf(task) || "未命名任务"));
  }

  function taskTypeLabel(task) {
    const raw = lower(pick(task, ["type"], ""));
    if (!raw) return "—";
    const found = TASK_TYPES.find((item) => item.value === raw);
    return found ? found.label : raw;
  }

  function taskAgentName(task) {
    const direct = pick(task, ["agent_name"], "");
    if (direct) return String(direct);
    const id = String(pick(task, ["agent_id"], ""));
    if (!id) return "";
    const agents = (core.state.agents || []).concat(es.taskAgents);
    const agent = agents.find((item) => idOf(item) === id);
    if (agent) return nameOf(pick(agent, ["name", "display_name"], id), id);
    return id;
  }

  function priorityLabel(value) {
    if (value === undefined || value === null || value === "") return "—";
    const numeric = Number(value);
    if (Number.isFinite(numeric)) {
      let label = "普通";
      if (numeric <= 20) label = "低";
      else if (numeric <= 50) label = "普通";
      else if (numeric <= 80) label = "高";
      else label = "紧急";
      return `${label}（${numeric}）`;
    }
    const raw = lower(value);
    if (["low", "normal", "medium", "high", "urgent", "critical"].includes(raw)) {
      const map = { low: "低", normal: "普通", medium: "普通", high: "高", urgent: "紧急", critical: "紧急" };
      return `${map[raw]}（${value}）`;
    }
    return String(value);
  }

  function taskRetryCount(task) {
    const value = Number(pick(task, ["retry_count", "retries"], 0));
    return Number.isFinite(value) ? value : 0;
  }

  function taskMaxRetries(task) {
    const raw = pick(task, ["max_retries"], undefined);
    if (raw === undefined || raw === null || raw === "") return null;
    const value = Number(raw);
    return Number.isFinite(value) ? value : null;
  }

  function taskRetryText(task) {
    const max = taskMaxRetries(task);
    return max === null ? String(taskRetryCount(task)) : `${taskRetryCount(task)}/${max}`;
  }

  function taskOrgName(task) {
    const orgId = pick(task, ["organization_id"], "");
    if (!orgId) return "";
    const direct = pick(task, ["organization_name", "org_name"], "");
    return direct ? String(direct) : orgNameById(orgId);
  }

  async function ensureTaskAgents() {
    if (es.taskAgentsLoaded) return;
    try {
      const data = await core.api("/agents");
      es.taskAgents = listOf(data, "agents", "items");
      es.taskAgentsLoaded = true;
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.taskAgents = [];
      es.taskAgentsLoaded = true;
    }
  }

  async function loadTasks() {
    const tbody = $("tasksBody");
    if (!tbody) return;
    if (!es.tasksLoaded) tbody.innerHTML = loadingRow(7);
    try {
      const data = await core.api(routes.tasks);
      es.tasks = listOf(data, "tasks", "items");
      es.tasksLoaded = true;
      clearAlert("tasks", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.tasks = [];
      es.tasksLoaded = true;
      const message = errorMessage(error, "任务列表");
      tbody.innerHTML = errorRow(7, message);
      $("tasksSummary").textContent = "加载失败";
      updateNavCount("navTaskCount", 0);
      setAlert("tasks", message, "load");
      return;
    }
    renderTasks();
  }

  function renderTasks() {
    const tbody = $("tasksBody");
    if (!tbody) return;
    const canManage = can("manageTasks");
    const counts = { queued: 0, claimed: 0, running: 0, completed: 0, failed: 0, cancelled: 0 };
    for (const task of es.tasks) {
      const key = taskStatusInfo(task).key;
      if (Object.prototype.hasOwnProperty.call(counts, key)) counts[key] += 1;
    }
    const active = counts.queued + counts.claimed + counts.running;
    updateNavCount("navTaskCount", active);
    $("tasksSummary").textContent = `共 ${es.tasks.length} 个任务 · 排队 ${counts.queued} · 执行中 ${counts.claimed + counts.running} · 已完成 ${counts.completed} · 失败 ${counts.failed}${readonlySuffix("manageTasks")}`;
    if (!es.tasks.length) {
      tbody.innerHTML = emptyRow(7, canManage ? "暂无任务，可点击“新建任务”创建并派发给 Agent。" : "暂无任务。");
      return;
    }
    tbody.innerHTML = es.tasks
      .map((task) => {
        const id = idOf(task);
        const info = taskStatusInfo(task);
        const title = taskTitle(task);
        const agentName = taskAgentName(task);
        const actions = [`<button type="button" class="btn-link" data-task-view="${esc(id)}">查看结果</button>`];
        if (canManage && info.key === "failed") {
          const max = taskMaxRetries(task);
          const retries = taskRetryCount(task);
          if (max !== null && retries >= max) {
            actions.push('<button type="button" class="btn-link" disabled title="已达到最大重试次数">重试</button>');
          } else {
            actions.push(`<button type="button" class="btn-link" data-task-retry="${esc(id)}" data-title="${esc(title)}">重试</button>`);
          }
        }
        if (canManage && ["queued", "claimed", "running"].includes(info.key)) {
          actions.push(`<button type="button" class="btn-link-danger" data-task-cancel="${esc(id)}" data-title="${esc(title)}">取消</button>`);
        }
        const subParts = [taskTypeLabel(task)];
        if (taskOrgName(task)) subParts.push(taskOrgName(task));
        if (pick(task, ["target_path"], "")) subParts.push(String(pick(task, ["target_path"], "")));
        return `<tr>
          <td><div class="cell-strong">${esc(title)}</div><div class="cell-sub">${esc(subParts.join(" · "))}${id ? ` · <span class="mono">${esc(id)}</span>` : ""}</div></td>
          <td>${badge(info.label, info.cls)}</td>
          <td class="col-priority cell-nowrap">${esc(priorityLabel(pick(task, ["priority"], "")))}</td>
          <td class="cell-nowrap">${agentName ? esc(agentName) : '<span class="cell-muted">未分配</span>'}</td>
          <td class="col-attempts cell-nowrap">${esc(taskRetryText(task))}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(pick(task, ["created_at", "created"], ""))}</td>
          <td class="col-action"><span class="action-group">${actions.join("")}</span></td>
        </tr>`;
      })
      .join("");
  }

  function openTaskResultModal(task) {
    const info = taskStatusInfo(task);
    const result = pick(task, ["result"], undefined);
    const output = pick(task, ["output"], undefined);
    const errorText = pick(task, ["error"], "");
    const payload = pick(task, ["payload"], undefined);
    const snapshot = pick(task, ["rule_snapshot"], undefined);
    const rows = [
      ["任务 ID", idOf(task) || "—"],
      ["名称", taskTitle(task)],
      ["状态", info.label],
      ["类型", taskTypeLabel(task)],
      ["优先级", priorityLabel(pick(task, ["priority"], ""))],
      ["Agent", taskAgentName(task) || "未分配"],
      ["所属组织", taskOrgName(task) || "全局"],
      ["目标路径", pick(task, ["target_path"], "") || "—"],
      ["规则", pick(task, ["rule_id"], "") ? `${pick(task, ["rule_id"], "")}${pick(task, ["rule_version"], "") !== "" ? `（v${pick(task, ["rule_version"], "")}）` : ""}` : "—"],
      ["关联审批", pick(task, ["approval_id"], "") || "—"],
      ["请求人", nameOf(pick(task, ["requested_by"], ""), "—")],
      ["重试次数", taskRetryText(task)],
      ["创建时间", core.formatDateTime(pick(task, ["created_at", "created"], ""))],
      ["领取时间", core.formatDateTime(pick(task, ["claimed_at"], ""))],
      ["开始时间", core.formatDateTime(pick(task, ["started_at"], ""))],
      ["完成时间", core.formatDateTime(pick(task, ["completed_at"], ""))],
      ["取消时间", core.formatDateTime(pick(task, ["cancelled_at"], ""))],
      ["取消人", pick(task, ["cancelled_by"], "") || "—"],
    ];
    if (errorText) rows.push(["错误信息", errorText]);
    const sections = [];
    const hasResult = result !== undefined && result !== null && result !== "";
    const hasOutput = output !== undefined && output !== null && output !== "";
    if (hasResult) {
      sections.push(`<div class="result-section"><h3>Agent 回执结果（result）</h3><pre class="code-block">${esc(clampText(prettyValue(result), 30000))}</pre></div>`);
    }
    if (hasOutput && String(output) !== String(result)) {
      sections.push(`<div class="result-section"><h3>Agent 输出（output）</h3><pre class="code-block">${esc(clampText(prettyValue(output), 30000))}</pre></div>`);
    }
    if (!hasResult && !hasOutput) {
      sections.push('<div class="result-section"><h3>Agent 回执结果</h3><p class="modal-note">尚无 Agent 回执结果。任务被 Agent 领取并执行后，结果会显示在这里。</p></div>');
    }
    if (payload !== undefined && payload !== null && payload !== "") {
      sections.push(`<div class="result-section"><h3>任务参数（payload）</h3><pre class="code-block">${esc(clampText(prettyValue(payload), 20000))}</pre></div>`);
    }
    if (snapshot !== undefined && snapshot !== null && snapshot !== "") {
      sections.push(`<div class="result-section"><h3>规则快照（rule_snapshot）</h3><pre class="code-block">${esc(clampText(prettyValue(snapshot), 20000))}</pre></div>`);
    }
    const body = `<dl class="kv kv-detail">${rows
      .map(([label, value]) => `<div><dt>${esc(label)}</dt><dd>${esc(value)}</dd></div>`)
      .join("")}</dl>${sections.join("")}`;
    core.openModal({
      title: `任务结果 · ${taskTitle(task)}`,
      confirmText: "关闭",
      hideCancel: true,
      wide: true,
      body,
      onSubmit: async () => true,
    });
  }

  function findTask(id) {
    const target = String(id || "");
    return es.tasks.find((task) => idOf(task) === target) || es.agentDispatch.tasks.find((task) => idOf(task) === target);
  }

  function openTaskResultById(id, fromDispatch) {
    const task = findTask(id);
    if (!task) {
      if (fromDispatch) core.showToast("未找到该任务，请刷新后重试");
      else setAlert("tasks", "未找到该任务，请刷新列表。", "action");
      return;
    }
    openTaskResultModal(task);
  }

  async function openCreateTaskModal() {
    if (!can("manageTasks")) return;
    await Promise.all([ensureOrgs(), ensureTaskAgents()]);
    const agentOptions = ['<option value="">自动分配 / 暂不指定</option>']
      .concat(
        es.taskAgents.map((agent) => {
          const id = idOf(agent);
          if (!id) return "";
          const name = nameOf(pick(agent, ["name", "display_name"], id), id);
          const status = lower(pick(agent, ["status"], ""));
          const statusLabel = status === "active" ? "已激活" : status === "revoked" ? "已吊销" : status === "pending" ? "待注册" : status;
          return `<option value="${esc(id)}">${esc(name)}${statusLabel ? `（${esc(statusLabel)}）` : ""}</option>`;
        }),
      )
      .join("");
    core.openModal({
      title: "新建任务",
      confirmText: "创建任务",
      wide: true,
      body: `
        <p class="modal-note">任务创建后进入队列，由目标 Agent 或任一已授权 Agent 领取执行。高风险任务需先获得“高风险任务”审批，且审批的目标路径与 JSON 负载必须与本表单完全一致。</p>
        <div class="mfield">
          <label for="newTaskTitle">任务名称</label>
          <input id="newTaskTitle" class="text-input" autocomplete="off" placeholder="例如：财务目录 2026 归档重命名" />
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newTaskType">任务类型</label>
            <select id="newTaskType" class="select-input">
              ${TASK_TYPES.map((item) => `<option value="${esc(item.value)}">${esc(item.label)}</option>`).join("")}
            </select>
          </div>
          <div class="mfield">
            <label for="newTaskPriority">优先级</label>
            <select id="newTaskPriority" class="select-input">
              <option value="20">低（20）</option>
              <option value="50" selected>普通（50）</option>
              <option value="80">高（80）</option>
              <option value="100">紧急（100）</option>
            </select>
          </div>
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newTaskAgent">目标 Agent（可选）</label>
            <select id="newTaskAgent" class="select-input">${agentOptions}</select>
          </div>
          <div class="mfield">
            <label for="newTaskOrg">所属组织（可选）</label>
            <select id="newTaskOrg" class="select-input">${orgOptionsHtml("", "不绑定组织（全局）")}</select>
          </div>
        </div>
        <div class="mfield">
          <label for="newTaskTarget">目标路径（可选）</label>
          <input id="newTaskTarget" class="text-input mono" autocomplete="off" spellcheck="false" placeholder="例如：D:\\数据\\财务\\2026" />
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="newTaskMaxRetries">最大重试次数（可选）</label>
            <input id="newTaskMaxRetries" class="text-input" type="number" min="0" max="20" step="1" placeholder="例如 3" />
          </div>
          <div class="mfield">
            <label for="newTaskRisk">风险等级</label>
            <select id="newTaskRisk" class="select-input">
              <option value="normal">普通</option>
              <option value="high">高风险（需审批）</option>
            </select>
          </div>
        </div>
        <div class="mfield">
          <label for="newTaskApproval">审批 ID（高风险任务填写）</label>
          <input id="newTaskApproval" class="text-input mono" autocomplete="off" spellcheck="false" placeholder="已批准的 high_risk_task 审批 ID" />
        </div>
        <div class="mfield">
          <label for="newTaskPayload">任务参数 JSON（可选）</label>
          <textarea id="newTaskPayload" class="text-input text-area mono" rows="4" spellcheck="false" placeholder='{"overwrite":false,"paths":["D:\\\\数据\\\\财务"]}'></textarea>
        </div>`,
      onSubmit: async () => {
        const title = $("newTaskTitle").value.trim();
        if (!title) throw new Error("请输入任务名称。");
        const type = $("newTaskType").value;
        const priority = Number($("newTaskPriority").value);
        if (!Number.isInteger(priority) || priority < 0 || priority > 100) {
          throw new Error("优先级必须为 0–100 的整数。");
        }
        const agentId = $("newTaskAgent").value;
        const orgId = $("newTaskOrg").value;
        const targetPath = $("newTaskTarget").value.trim();
        const maxRetriesRaw = $("newTaskMaxRetries").value.trim();
        const riskLevel = $("newTaskRisk").value;
        const approvalId = $("newTaskApproval").value.trim();
        const payloadRaw = $("newTaskPayload").value.trim();
        let payload;
        if (payloadRaw) {
          try {
            payload = JSON.parse(payloadRaw);
          } catch (error) {
            throw new Error("任务参数必须是合法 JSON。");
          }
        }
        const body = { title, type, priority };
        if (targetPath) body.target_path = targetPath;
        if (agentId) body.agent_id = agentId;
        if (orgId) body.organization_id = orgId;
        if (maxRetriesRaw !== "") {
          const maxRetries = Number(maxRetriesRaw);
          if (!Number.isInteger(maxRetries) || maxRetries < 0 || maxRetries > 20) {
            throw new Error("最大重试次数必须为 0–20 之间的整数。");
          }
          body.max_retries = maxRetries;
        }
        if (payload !== undefined) body.payload = payload;
        if (riskLevel === "high") {
          body.risk_level = "high";
          body.requires_approval = true;
        }
        if (approvalId) body.approval_id = approvalId;
        try {
          await core.api(routes.tasks, { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "创建任务"));
        }
        clearAlert("tasks");
        core.showToast(`已创建任务 ${title}`);
        await loadTasks();
        return true;
      },
    });
  }

  async function retryTask(id, title) {
    if (!can("manageTasks")) return;
    try {
      await core.api(routes.taskRetry(id), { method: "POST", body: {} });
      clearAlert("tasks");
      core.showToast(`已提交重试：${title || id}`);
      await loadTasks();
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("tasks", errorMessage(error, "重试任务"), "action");
    }
  }

  function confirmCancelTask(id, title) {
    if (!can("manageTasks")) return;
    core.openModal({
      title: `取消任务 · ${title || id}`,
      confirmText: "确认取消",
      danger: true,
      body: `<p class="modal-note">取消后该任务不会再被 Agent 领取或执行；已取消的任务不能恢复，可重新创建任务。正在执行中的任务取消后，Agent 应停止后续操作。</p>`,
      onSubmit: async () => {
        try {
          await core.api(routes.taskCancel(id), { method: "POST", body: {} });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "取消任务"));
        }
        clearAlert("tasks");
        core.showToast(`已取消任务 ${title || id}`);
        await loadTasks();
        return true;
      },
    });
  }

  async function loadAgentDispatch() {
    const body = $("agentDispatchBody");
    const strip = $("agentDispatchSummary");
    if (!body) return;
    if (!es.agentDispatchLoaded) body.innerHTML = loadingRow(4);
    try {
      const data = await core.api(routes.tasks);
      es.agentDispatch = { tasks: listOf(data, "tasks", "items"), error: "" };
      es.agentDispatchLoaded = true;
      renderAgentDispatch();
    } catch (error) {
      if (core.handleAuthError(error)) return;
      const message = errorMessage(error, "任务派发");
      es.agentDispatch = { tasks: [], error: message };
      es.agentDispatchLoaded = true;
      if (strip) strip.textContent = "任务派发信息不可用";
      body.innerHTML = errorRow(4, message);
      updateNavCount("navTaskCount", 0);
    }
  }

  function renderAgentDispatch() {
    const body = $("agentDispatchBody");
    const strip = $("agentDispatchSummary");
    if (!body) return;
    const tasks = es.agentDispatch.tasks;
    const counts = { queued: 0, claimed: 0, running: 0, completed: 0, failed: 0, cancelled: 0 };
    for (const task of tasks) {
      const key = taskStatusInfo(task).key;
      if (Object.prototype.hasOwnProperty.call(counts, key)) counts[key] += 1;
    }
    const active = counts.queued + counts.claimed + counts.running;
    updateNavCount("navTaskCount", active);
    if (strip) {
      const chips = [
        `排队 <strong>${counts.queued}</strong>`,
        `执行中 <strong>${counts.claimed + counts.running}</strong>`,
        `已完成 <strong>${counts.completed}</strong>`,
        `失败 <strong>${counts.failed}</strong>`,
        `已取消 <strong>${counts.cancelled}</strong>`,
      ];
      strip.innerHTML =
        chips.map((text) => `<span class="stat-chip">${text}</span>`).join("") +
        (tasks.length ? "" : '<span class="cell-muted">暂无任务派发记录</span>');
    }
    if (!tasks.length) {
      body.innerHTML = emptyRow(4, "暂无任务派发记录，可在“任务队列”新建任务。");
      return;
    }
    const recent = tasks
      .slice()
      .sort((a, b) => {
        const ta = new Date(pick(a, ["created_at", "created"], 0)).getTime() || 0;
        const tb = new Date(pick(b, ["created_at", "created"], 0)).getTime() || 0;
        return tb - ta;
      })
      .slice(0, 5);
    body.innerHTML = recent
      .map((task) => {
        const id = idOf(task);
        const info = taskStatusInfo(task);
        return `<tr>
          <td><button type="button" class="btn-link cell-strong" data-dispatch-view="${esc(id)}">${esc(taskTitle(task))}</button></td>
          <td>${badge(info.label, info.cls)}</td>
          <td>${taskAgentName(task) ? esc(taskAgentName(task)) : '<span class="cell-muted">未分配</span>'}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(pick(task, ["created_at", "created"], ""))}</td>
        </tr>`;
      })
      .join("");
  }

  /* -------------------------- rules & templates ---------------------- */

  function ruleLabel(kind) {
    return kind === "templates" ? "模板" : "规则";
  }

  function rulesBase(kind) {
    return kind === "templates" ? routes.templates : routes.rules;
  }

  function ruleItemRoute(kind, id) {
    return kind === "templates" ? routes.template(id) : routes.rule(id);
  }

  function ruleVersionsRoute(kind, id) {
    return kind === "templates" ? routes.templateVersions(id) : routes.ruleVersions(id);
  }

  function ruleIsEnabled(rule) {
    const raw = pick(rule, ["enabled", "active", "is_active", "status"], undefined);
    if (raw === undefined || raw === null || raw === "") return true;
    if (typeof raw === "boolean") return raw;
    if (typeof raw === "number") return raw !== 0;
    const value = lower(raw);
    if (["disabled", "inactive", "off", "false", "0", "archived"].includes(value)) return false;
    return true;
  }

  function ruleVersion(rule) {
    const raw = pick(rule, ["version", "current_version", "rev"], 1);
    return raw === "" ? "1" : String(raw);
  }

  function ruleOrgId(rule) {
    return String(pick(rule, ["organization_id", "org_id", "organizationId"], ""));
  }

  function ruleOrgName(rule) {
    const orgId = ruleOrgId(rule);
    if (!orgId) return "";
    const direct = pick(rule, ["organization_name", "org_name"], "");
    return direct ? String(direct) : orgNameById(orgId);
  }

  function ruleContent(rule, kind) {
    const keys = kind === "templates" ? ["template", "content", "definition", "body"] : ["definition", "dsl", "content", "body"];
    const value = pick(rule, keys, "");
    if (value === "") return "";
    return typeof value === "string" ? value : prettyValue(value);
  }

  function ruleTags(rule) {
    const raw = pick(rule, ["tags"], []);
    if (Array.isArray(raw)) return raw.map((tag) => String(tag)).filter(Boolean);
    if (typeof raw === "string" && raw.trim()) {
      return raw
        .split(/[,，]/)
        .map((tag) => tag.trim())
        .filter(Boolean);
    }
    return [];
  }

  function ruleVariables(rule) {
    const raw = pick(rule, ["variables"], undefined);
    if (raw === undefined || raw === null || raw === "") return "";
    return typeof raw === "string" ? prettyValue(raw) : prettyValue(raw);
  }

  function ruleRoleValues(rule) {
    const raw = pick(rule, ["roles", "role", "audience", "visible_roles", "allowed_roles", "visibility"], undefined);
    if (raw === undefined || raw === null || raw === "") return [];
    if (Array.isArray(raw)) return raw.map(lower).filter(Boolean);
    if (typeof raw === "string") {
      if (["all", "*", "any", "everyone", "public"].includes(lower(raw))) return ["all"];
      return raw
        .split(/[,，\s]+/)
        .map(lower)
        .filter(Boolean);
    }
    return [];
  }

  function ruleRoleLabel(rule) {
    const values = ruleRoleValues(rule);
    if (!values.length || values.includes("all")) return "按 RBAC";
    return values.map((value) => core.roleLabel(value)).join("、");
  }

  function ruleRoleMatches(rule, role) {
    const values = ruleRoleValues(rule);
    if (!values.length) return true;
    if (values.includes("all")) return true;
    return values.includes(role);
  }

  function ruleOrgMatches(rule, filter) {
    if (!filter) return true;
    const orgId = ruleOrgId(rule);
    if (filter === "__global__") return orgId === "";
    return orgId === filter;
  }

  function populateRulesOrgFilter() {
    const select = $("rulesOrgFilter");
    if (!select) return;
    const current = es.rulesOrgFilter || select.value || "";
    const known = new Map();
    for (const org of es.orgs) {
      const id = idOf(org);
      if (id) known.set(id, orgDisplayName(org));
    }
    for (const kind of ["rules", "templates"]) {
      for (const rule of es.rules[kind] || []) {
        const id = ruleOrgId(rule);
        if (id && !known.has(id)) known.set(id, id);
      }
    }
    const options = ['<option value="">全部组织</option>', '<option value="__global__">全局（未绑定组织）</option>'];
    for (const [id, name] of known) options.push(`<option value="${esc(id)}">${esc(name)}</option>`);
    select.innerHTML = options.join("");
    const valid = [...select.options].some((option) => option.value === current);
    select.value = valid ? current : "";
    es.rulesOrgFilter = select.value;
  }

  function updateRulesCreateButton() {
    const kind = es.rulesTab;
    const allowed = kind === "templates" ? can("manageTemplates") : can("manageRules");
    const button = $("createRule");
    if (button) button.hidden = !allowed;
    const text = $("createRuleText");
    if (text) text.textContent = kind === "templates" ? "新建模板" : "新建规则";
  }

  async function loadRules(kind) {
    const k = kind === "templates" ? "templates" : "rules";
    const tbody = $("rulesBody");
    if (!tbody) return;
    if (!es.rulesLoaded[k]) tbody.innerHTML = loadingRow(7);
    try {
      const data = await core.api(rulesBase(k));
      es.rules[k] = listOf(data, k === "templates" ? "templates" : "rules", "items");
      es.rulesLoaded[k] = true;
      clearAlert("rules", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.rules[k] = [];
      es.rulesLoaded[k] = true;
      if (es.rulesTab === k) {
        const message = errorMessage(error, `${ruleLabel(k)}列表`);
        tbody.innerHTML = errorRow(7, message);
        $("rulesSummary").textContent = "加载失败";
        setAlert("rules", message, "load");
      }
      return;
    }
    if (es.rulesTab === k) renderRules();
  }

  function renderRules() {
    const tbody = $("rulesBody");
    if (!tbody) return;
    const kind = es.rulesTab;
    const label = ruleLabel(kind);
    const list = es.rules[kind] || [];
    const canManage = kind === "templates" ? can("manageTemplates") : can("manageRules");
    const roleData = list.some((rule) => ruleRoleValues(rule).length > 0);
    const roleFilter = $("rulesRoleFilter");
    if (roleFilter) {
      roleFilter.hidden = !roleData;
      if (!roleData && es.rulesRoleFilter) {
        es.rulesRoleFilter = "";
        roleFilter.value = "";
      }
    }
    populateRulesOrgFilter();
    updateRulesCreateButton();
    const filtered = list.filter((rule) => {
      if (!ruleOrgMatches(rule, es.rulesOrgFilter)) return false;
      if (roleData && es.rulesRoleFilter && !ruleRoleMatches(rule, es.rulesRoleFilter)) return false;
      return true;
    });
    const roleNote = roleData ? "" : " · 角色可见性由 RBAC 控制";
    $("rulesSummary").textContent = `共 ${list.length} 条${label}${filtered.length !== list.length ? `，筛选后 ${filtered.length} 条` : ""}${roleNote}${readonlySuffix(kind === "templates" ? "manageTemplates" : "manageRules")}`;
    if (!list.length) {
      tbody.innerHTML = emptyRow(7, canManage ? `暂无${label}，可点击“新建${label}”创建。` : `暂无${label}。`);
      return;
    }
    if (!filtered.length) {
      tbody.innerHTML = emptyRow(7, `没有匹配当前筛选条件的${label}。`);
      return;
    }
    tbody.innerHTML = filtered
      .map((rule) => {
        const id = idOf(rule);
        const name = nameOf(pick(rule, ["name", "title"], id), `未命名${label}`);
        const desc = pick(rule, ["description", "desc", "note"], "");
        const enabled = ruleIsEnabled(rule);
        const orgName = ruleOrgName(rule);
        const tags = ruleTags(rule);
        const actions = [`<button type="button" class="btn-link" data-rule-action="view" data-kind="${kind}" data-id="${esc(id)}">查看</button>`];
        if (canManage) {
          actions.push(`<button type="button" class="btn-link" data-rule-action="edit" data-kind="${kind}" data-id="${esc(id)}">编辑</button>`);
          actions.push(`<button type="button" class="btn-link" data-rule-action="versions" data-kind="${kind}" data-id="${esc(id)}">版本</button>`);
          actions.push(`<button type="button" class="btn-link" data-rule-action="toggle" data-kind="${kind}" data-id="${esc(id)}">${enabled ? "停用" : "启用"}</button>`);
          actions.push(`<button type="button" class="btn-link-danger" data-rule-action="delete" data-kind="${kind}" data-id="${esc(id)}">删除</button>`);
        }
        return `<tr>
          <td><div class="cell-strong">${esc(name)}</div>${desc ? `<div class="cell-sub">${esc(desc)}</div>` : ""}${tags.length ? `<div class="cell-sub">${tags.map((tag) => `<span class="chip chip-sm">${esc(tag)}</span>`).join("")}</div>` : ""}</td>
          <td class="cell-nowrap"><span class="badge">v${esc(ruleVersion(rule))}</span></td>
          <td>${enabled ? badge("已启用", "badge-success") : badge("已停用", "")}</td>
          <td>${orgName ? esc(orgName) : '<span class="cell-muted">全局</span>'}</td>
          <td>${roleData ? esc(ruleRoleLabel(rule)) : '<span class="cell-muted">按 RBAC</span>'}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(pick(rule, ["updated_at", "created_at", "created"], ""))}</td>
          <td class="col-action"><span class="action-group">${actions.join("")}</span></td>
        </tr>`;
      })
      .join("");
  }

  function switchRulesTab(kind) {
    const k = kind === "templates" ? "templates" : "rules";
    if (es.rulesTab === k) return;
    es.rulesTab = k;
    document.querySelectorAll("[data-rules-tab]").forEach((button) => {
      const active = button.dataset.rulesTab === k;
      button.classList.toggle("is-active", active);
      button.setAttribute("aria-selected", active ? "true" : "false");
    });
    clearAlert("rules");
    updateRulesCreateButton();
    void loadRules(k);
  }

  function openRuleViewModal(kind, rule) {
    const label = ruleLabel(kind);
    const name = nameOf(pick(rule, ["name", "title"], idOf(rule)), `未命名${label}`);
    const enabled = ruleIsEnabled(rule);
    const tags = ruleTags(rule);
    const rows = [
      ["名称", name],
      ["描述", pick(rule, ["description", "desc", "note"], "") || "—"],
      ["版本", `v${ruleVersion(rule)}`],
      ["状态", enabled ? "已启用" : "已停用"],
      ["所属组织", ruleOrgName(rule) || "全局（未绑定组织）"],
      ["角色可见性", ruleRoleLabel(rule)],
      ["作者", nameOf(pick(rule, ["author", "created_by"], ""), "—")],
      ["更新人", nameOf(pick(rule, ["updated_by"], ""), "—")],
      ["创建时间", core.formatDateTime(pick(rule, ["created_at", "created"], ""))],
      ["更新时间", core.formatDateTime(pick(rule, ["updated_at"], ""))],
    ];
    const content = ruleContent(rule, kind);
    const variables = kind === "templates" ? ruleVariables(rule) : "";
    const body = `<dl class="kv kv-detail">${rows
      .map(([key, value]) => `<div><dt>${esc(key)}</dt><dd>${esc(value)}</dd></div>`)
      .join("")}</dl>
      ${tags.length ? `<div class="chip-list">${tags.map((tag) => `<span class="chip">${esc(tag)}</span>`).join("")}</div>` : ""}
      <div class="result-section"><h3>${esc(label)}内容</h3>${content ? `<pre class="code-block">${esc(clampText(content, 30000))}</pre>` : '<p class="modal-note">（空）</p>'}</div>
      ${
        kind === "templates"
          ? `<div class="result-section"><h3>模板变量</h3>${variables ? `<pre class="code-block">${esc(clampText(variables, 12000))}</pre>` : '<p class="modal-note">（未定义变量）</p>'}</div>`
          : ""
      }`;
    core.openModal({
      title: `${label}详情 · ${name}`,
      confirmText: "关闭",
      hideCancel: true,
      wide: true,
      body,
      onSubmit: async () => true,
    });
  }

  function openRuleFormModal(kind, rule, mode) {
    const isTemplate = kind === "templates";
    const label = ruleLabel(kind);
    const editing = mode === "edit" && !!rule;
    const name = editing ? String(pick(rule, ["name", "title"], "")) : "";
    const description = editing ? String(pick(rule, ["description", "desc", "note"], "")) : "";
    const orgId = editing ? ruleOrgId(rule) : "";
    const enabled = editing ? ruleIsEnabled(rule) : true;
    const content = editing ? ruleContent(rule, kind) : "";
    const tags = editing ? ruleTags(rule).join(", ") : "";
    const variables = editing && isTemplate ? ruleVariables(rule) : "";
    const contentPlaceholder = isTemplate
      ? "模板内容，例如命名模板或 JSON 结构"
      : "受控规则定义（DSL 或 JSON），例如：prefix: 2026_ / replace: ...";
    core.openModal({
      title: editing ? `编辑${label} · ${name || idOf(rule)}` : `新建${label}`,
      confirmText: editing ? "保存（生成新版本）" : `创建${label}`,
      wide: true,
      body: `
        <p class="modal-note">${editing ? `保存后版本号由后端自增（当前 v${esc(ruleVersion(rule))}），历史版本保留在“版本历史”中。` : `新建后版本为 v1；可在列表中启用/停用、编辑生成新版本或查看版本历史。`} 角色可见性由 RBAC 控制，组织范围通过“所属组织”设置。</p>
        <div class="mfield">
          <label for="ruleName">名称</label>
          <input id="ruleName" class="text-input" autocomplete="off" placeholder="例如：财务归档标准命名" value="${esc(name)}" />
        </div>
        <div class="mfield">
          <label for="ruleDescription">描述（可选）</label>
          <input id="ruleDescription" class="text-input" autocomplete="off" placeholder="用途、适用场景或变更说明" value="${esc(description)}" />
        </div>
        <div class="mfield-row">
          <div class="mfield">
            <label for="ruleOrg">所属组织</label>
            <select id="ruleOrg" class="select-input">${orgOptionsHtml(orgId, "全局（不绑定组织）")}</select>
          </div>
          <div class="mfield">
            <label>状态</label>
            <label class="remember rule-enabled" for="ruleEnabled">
              <input id="ruleEnabled" type="checkbox"${enabled ? " checked" : ""} />
              <span>启用</span>
            </label>
          </div>
        </div>
        <div class="mfield">
          <label for="ruleContent">${esc(label)}内容</label>
          <textarea id="ruleContent" class="text-input text-area mono" rows="8" spellcheck="false" placeholder="${esc(contentPlaceholder)}">${esc(content)}</textarea>
        </div>
        ${
          isTemplate
            ? `<div class="mfield">
                <label for="ruleVariables">模板变量 JSON（可选）</label>
                <textarea id="ruleVariables" class="text-input text-area mono" rows="3" spellcheck="false" placeholder='{"date":"2026","dept":"财务"}'>${esc(variables)}</textarea>
              </div>`
            : ""
        }
        <div class="mfield">
          <label for="ruleTags">标签（可选，逗号分隔）</label>
          <input id="ruleTags" class="text-input" autocomplete="off" placeholder="例如：财务, 归档, 2026" value="${esc(tags)}" />
        </div>`,
      onSubmit: async () => {
        const nextName = $("ruleName").value.trim();
        const nextDescription = $("ruleDescription").value.trim();
        const nextOrg = $("ruleOrg").value;
        const nextEnabled = $("ruleEnabled").checked;
        const nextContent = $("ruleContent").value;
        const nextTags = $("ruleTags").value
          .split(/[,，]/)
          .map((tag) => tag.trim())
          .filter(Boolean);
        if (!nextName) throw new Error("请输入名称。");
        if (!nextContent.trim()) throw new Error(`请输入${label}内容。`);
        const payload = {
          name: nextName,
          description: nextDescription,
          organization_id: nextOrg,
          enabled: nextEnabled,
          tags: nextTags,
        };
        if (isTemplate) {
          const variablesRaw = $("ruleVariables").value.trim();
          let parsedVariables = {};
          if (variablesRaw) {
            try {
              parsedVariables = JSON.parse(variablesRaw);
            } catch (error) {
              throw new Error("模板变量必须是合法 JSON。");
            }
          }
          payload.template = nextContent;
          payload.variables = parsedVariables;
        } else {
          payload.definition = nextContent;
        }
        try {
          if (editing) {
            await core.api(ruleItemRoute(kind, idOf(rule)), { method: "PUT", body: payload });
          } else {
            await core.api(rulesBase(kind), { method: "POST", body: payload });
          }
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, editing ? `更新${label}` : `新建${label}`));
        }
        clearAlert("rules");
        core.showToast(editing ? `已更新${label}（版本号自增）` : `已新建${label} ${nextName}`);
        await loadRules(kind);
        return true;
      },
    });
  }

  async function openRuleVersions(kind, rule) {
    const label = ruleLabel(kind);
    const id = idOf(rule);
    let versions;
    try {
      const data = await core.api(ruleVersionsRoute(kind, id));
      versions = listOf(data, "versions", "items");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("rules", errorMessage(error, `${label}版本历史`), "action");
      return;
    }
    versions = versions
      .slice()
      .sort((a, b) => Number(pick(b, ["version"], 0)) - Number(pick(a, ["version"], 0)));
    let body;
    if (!versions.length) {
      body = '<p class="modal-note">暂无历史版本记录。</p>';
    } else {
      body = versions
        .map((version) => {
          const content = ruleContent(version, kind);
          const enabled = ruleIsEnabled(version);
          const tags = ruleTags(version);
          const author = nameOf(pick(version, ["author", "updated_by", "created_by"], ""), "—");
          const updatedBy = nameOf(pick(version, ["updated_by"], ""), "");
          const meta = [`作者 ${author}`];
          if (updatedBy && updatedBy !== author) meta.push(`更新人 ${updatedBy}`);
          meta.push(core.formatDateTime(pick(version, ["created_at", "updated_at"], "")));
          return `<section class="version-card">
            <div class="version-head">
              <span class="badge">v${esc(ruleVersion(version))}</span>
              <strong>${esc(nameOf(pick(version, ["name", "title"], idOf(rule)), "—"))}</strong>
              ${enabled ? badge("已启用", "badge-success") : badge("已停用", "")}
            </div>
            <div class="cell-sub">${esc(meta.join(" · "))}</div>
            ${tags.length ? `<div class="chip-list">${tags.map((tag) => `<span class="chip chip-sm">${esc(tag)}</span>`).join("")}</div>` : ""}
            ${content ? `<pre class="code-block">${esc(clampText(content, 20000))}</pre>` : '<p class="modal-note">（该版本无内容记录）</p>'}
          </section>`;
        })
        .join("");
    }
    core.openModal({
      title: `${label}版本历史 · ${nameOf(pick(rule, ["name", "title"], id), id)}`,
      confirmText: "关闭",
      hideCancel: true,
      wide: true,
      body,
      onSubmit: async () => true,
    });
  }

  async function toggleRule(kind, rule) {
    const label = ruleLabel(kind);
    if (!can(kind === "templates" ? "manageTemplates" : "manageRules")) return;
    const id = idOf(rule);
    const next = !ruleIsEnabled(rule);
    try {
      await core.api(ruleItemRoute(kind, id), { method: "PUT", body: { enabled: next } });
      clearAlert("rules");
      core.showToast(`已${next ? "启用" : "停用"}${label}（版本号自增）`);
      await loadRules(kind);
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("rules", errorMessage(error, `${next ? "启用" : "停用"}${label}`), "action");
    }
  }

  function openDeleteRuleModal(kind, rule) {
    const label = ruleLabel(kind);
    if (!can(kind === "templates" ? "manageTemplates" : "manageRules")) return;
    const id = idOf(rule);
    const name = nameOf(pick(rule, ["name", "title"], id), `未命名${label}`);
    core.openModal({
      title: `删除${label} · ${name}`,
      confirmText: "确认删除",
      danger: true,
      body: `<p class="modal-note">删除后该${label}将从列表与版本历史中移除，已引用它的历史任务仍保留当时的规则快照。此操作不可撤销。</p>`,
      onSubmit: async () => {
        try {
          await core.api(ruleItemRoute(kind, id), { method: "DELETE" });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, `删除${label}`));
        }
        clearAlert("rules");
        core.showToast(`已删除${label} ${name}`);
        await loadRules(kind);
        return true;
      },
    });
  }

  async function handleRuleAction(action, kind, id) {
    const k = kind === "templates" ? "templates" : "rules";
    const list = es.rules[k] || [];
    const rule = list.find((item) => idOf(item) === String(id));
    if (!rule) {
      setAlert("rules", "未找到该记录，请刷新列表。", "action");
      return;
    }
    if (action === "view") {
      openRuleViewModal(k, rule);
      return;
    }
    if (action === "edit") {
      await ensureOrgs();
      openRuleFormModal(k, rule, "edit");
      return;
    }
    if (action === "versions") {
      await openRuleVersions(k, rule);
      return;
    }
    if (action === "toggle") {
      await toggleRule(k, rule);
      return;
    }
    if (action === "delete") {
      openDeleteRuleModal(k, rule);
    }
  }

  /* ------------------------------ license ---------------------------- */

  function licenseFeatures(lic) {
    const raw = pick(lic, ["features", "entitlements", "modules"], undefined);
    if (raw === undefined || raw === null || raw === "") return [];
    if (Array.isArray(raw)) return raw.map((item) => ({ name: String(item), on: true }));
    if (typeof raw === "string") {
      return raw
        .split(/[,，\s]+/)
        .filter(Boolean)
        .map((item) => ({ name: item, on: true }));
    }
    if (typeof raw === "object") {
      return Object.entries(raw).map(([name, value]) => ({
        name,
        on: value === true || value === 1 || ["true", "on", "enabled", "yes"].includes(lower(value)),
      }));
    }
    return [];
  }

  function featureLabel(name) {
    const raw = lower(name);
    return FEATURE_LABELS[raw] || name;
  }

  function licenseState(lic) {
    const raw = lower(pick(lic, ["status", "state"], "missing"));
    const expiredFlag = lic && (lic.expired === true || lic.is_expired === true);
    if (expiredFlag || raw === "expired") return { key: "expired", label: "已过期", cls: "badge-danger" };
    if (["active", "valid", "activated", "licensed"].includes(raw)) return { key: "active", label: "已激活", cls: "badge-success" };
    if (["invalid", "tampered"].includes(raw)) return { key: "invalid", label: "无效", cls: "badge-danger" };
    if (!raw || ["missing", "unactivated", "none", "inactive", "unlicensed"].includes(raw)) {
      if (lic && (lic.activated === true || lic.signature_valid === true)) return { key: "active", label: "已激活", cls: "badge-success" };
      return { key: "missing", label: "未激活", cls: "badge-warning" };
    }
    if (lic && lic.valid === false) return { key: "invalid", label: "无效", cls: "badge-danger" };
    return { key: raw, label: raw, cls: "badge" };
  }

  function licenseLimitsText(lic) {
    const parts = [];
    const limits = lic && lic.limits && typeof lic.limits === "object" ? lic.limits : {};
    const seats = pick(limits, ["seats"], pick(lic, ["seats"], ""));
    if (seats !== "" && seats !== null && seats !== undefined) parts.push(`席位 ${nameOf(seats, "")}`);
    for (const [key, label] of [
      ["agents", "Agent"],
      ["endpoints", "端点"],
      ["users", "用户"],
    ]) {
      const value = pick(limits, [key], pick(lic, [key], ""));
      if (value !== "" && value !== null && value !== undefined) parts.push(`${label} ${nameOf(value, "")}`);
    }
    return parts.join(" · ") || "—";
  }

  function licenseDaysText(lic) {
    const raw = pick(lic, ["days_remaining"], undefined);
    if (raw !== undefined && raw !== null && raw !== "") {
      const value = Number(raw);
      if (Number.isFinite(value)) return value < 0 ? `已过期 ${Math.abs(value)} 天` : `${value} 天`;
      return String(raw);
    }
    const expires = pick(lic, ["expires_at", "expiry", "valid_until"], "");
    if (!expires) return "—";
    const ts = new Date(expires).getTime();
    if (Number.isNaN(ts)) return "—";
    const days = Math.ceil((ts - Date.now()) / 86400000);
    return days < 0 ? `已过期 ${Math.abs(days)} 天` : `${days} 天`;
  }

  async function loadLicense() {
    try {
      const data = await core.api(routes.license);
      es.license = data && typeof data === "object" ? data : {};
      es.licenseLoaded = true;
      es.licenseError = "";
      clearAlert("license", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.license = null;
      es.licenseLoaded = true;
      es.licenseError = errorMessage(error, "许可证状态");
      setAlert("license", es.licenseError, "load");
    }
    renderLicense();
  }

  function renderLicense() {
    const content = $("licenseContent");
    const hint = $("licenseUnactivated");
    const hintText = $("licenseUnactivatedText");
    if (!content || !hint || !hintText) return;
    const badgeNode = $("licenseStatusBadge");
    if (es.licenseError) {
      content.hidden = true;
      hint.hidden = false;
      hint.classList.add("is-warning");
      hintText.textContent = `无法获取许可证状态：${es.licenseError} 若尚未激活，请管理员粘贴离线许可证完成激活。`;
      $("licenseSummary").textContent = "加载失败";
      if (badgeNode) badgeNode.innerHTML = "";
      return;
    }
    const lic = es.license || {};
    const info = licenseState(lic);
    const active = info.key === "active";
    content.hidden = false;
    hint.hidden = active;
    if (!active) {
      hint.classList.add("is-warning");
      if (info.key === "expired") {
        hintText.textContent = "许可证已过期：已有任务仍可查询、领取、完成或取消，但无法创建新任务。请管理员更新并重新激活离线许可证。";
      } else if (info.key === "invalid") {
        hintText.textContent = "许可证无效或被篡改，请管理员重新激活离线许可证。";
      } else {
        hintText.textContent = "当前尚未激活许可证。请管理员点击右上角“激活许可证”，粘贴离线许可证完成激活。";
      }
    }
    if (badgeNode) badgeNode.innerHTML = badge(info.label, info.cls);
    const statusText = `${info.label}${lic.valid === false ? "（有效性校验未通过）" : ""}`;
    $("licenseStatus").textContent = statusText;
    $("licenseId").textContent = pick(lic, ["license_id", "id", "serial"], "—");
    $("licenseTenant").textContent = pick(lic, ["tenant", "tenant_name", "licensed_to"], "—");
    $("licenseSeats").textContent = licenseLimitsText(lic);
    $("licenseIssued").textContent = core.formatDateTime(pick(lic, ["issued_at", "issued"], ""));
    const expiresAt = pick(lic, ["expires_at", "expiry", "valid_until"], "");
    $("licenseExpires").textContent = expiresAt ? core.formatDateTime(expiresAt) : "—";
    $("licenseDays").textContent = licenseDaysText(lic);
    const activatedAt = pick(lic, ["activated_at"], "");
    const activatedBy = pick(lic, ["activated_by"], "");
    $("licenseActivatedAt").textContent = activatedAt
      ? `${core.formatDateTime(activatedAt)}${activatedBy ? ` · ${nameOf(activatedBy, "")}` : ""}`
      : "—";

    const featuresEl = $("licenseFeatures");
    const features = licenseFeatures(lic);
    if (featuresEl) {
      if (!features.length) {
        featuresEl.innerHTML = '<span class="cell-muted">未提供功能清单</span>';
      } else {
        featuresEl.innerHTML = features
          .map((item) => `<span class="chip ${item.on ? "is-on" : "is-off"}">${esc(featureLabel(item.name))}${item.on ? "" : "（未授权）"}</span>`)
          .join("");
      }
    }
    const extraEl = $("licenseExtra");
    if (extraEl) {
      const extras = [];
      if (lic.alg) extras.push(["签名算法", String(lic.alg)]);
      if (lic.signature_valid !== undefined) extras.push(["签名校验", lic.signature_valid ? "通过" : "未通过"]);
      if (lic.valid !== undefined) extras.push(["有效性", lic.valid ? "有效" : "无效"]);
      if (lic.grace_days !== undefined && lic.grace_days !== null && lic.grace_days !== "") extras.push(["宽限天数", `${lic.grace_days} 天`]);
      if (lic.new_tasks_allowed !== undefined) extras.push(["新建任务", lic.new_tasks_allowed ? "允许" : "禁止"]);
      const enforcementReason = lic.enforcement && typeof lic.enforcement === "object" ? pick(lic.enforcement, ["reason"], "") : "";
      if (enforcementReason) extras.push(["执行策略", String(enforcementReason)]);
      if (lic.usage && typeof lic.usage === "object") {
        extras.push(["当前用量", `席位 ${Number(lic.usage.seats) || 0} · Agent ${Number(lic.usage.agents) || 0} · 端点 ${Number(lic.usage.endpoints) || 0}`]);
      }
      if (Array.isArray(lic.limits_exceeded) && lic.limits_exceeded.length) {
        extras.push(["上限状态", `已达上限：${lic.limits_exceeded.join("、")}（创建新用户/Agent/端点将被拒绝；0 表示不限）`]);
      }
      if (lic.note) extras.push(["备注", String(lic.note)]);
      extraEl.innerHTML = extras.map(([key, value]) => `<div><dt>${esc(key)}</dt><dd>${esc(value)}</dd></div>`).join("");
      extraEl.hidden = !extras.length;
    }
    const summaryParts = [info.label];
    if (expiresAt) summaryParts.push(`到期 ${core.formatDateTime(expiresAt)}`);
    if (info.key === "active") {
      const days = licenseDaysText(lic);
      if (days !== "—") summaryParts.push(`剩余 ${days}`);
    } else if (info.key === "expired") {
      summaryParts.push("无法新建任务");
    } else if (info.key === "missing") {
      summaryParts.push("待激活");
    }
    if (!can("manageLicense")) summaryParts.push("只读");
    $("licenseSummary").textContent = summaryParts.join(" · ");
  }

  function openActivateLicenseModal() {
    if (!can("manageLicense")) return;
    core.openModal({
      title: "激活许可证",
      confirmText: "验证并激活",
      wide: true,
      body: `
        <p class="modal-note">粘贴由 RenameHub 签发的离线许可证（JSON 文本或签名对象）。激活只在本控制面生效，不会上传文件；签名验证在后端完成。</p>
        <div class="mfield">
          <label for="licenseInput">离线许可证</label>
          <textarea id="licenseInput" class="text-input text-area mono" rows="8" spellcheck="false" placeholder='{"version":1,"license_id":"...","tenant":"...","expires_at":"...","features":["reports","backups"],"signature":"..."}'></textarea>
        </div>
        <p class="modal-note">许可证过期后仍可激活，但状态会显示为“已过期”，且无法创建新任务；已有任务不受影响。签名错误、格式错误或后端未配置验签密钥时会在此处显示原因。</p>`,
      onSubmit: async () => {
        const text = $("licenseInput").value.trim();
        if (!text) throw new Error("请粘贴离线许可证内容。");
        try {
          await core.api(routes.licenseActivate, { method: "POST", body: { license: text } });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "激活许可证"));
        }
        clearAlert("license");
        core.showToast("许可证已激活");
        await loadLicense();
        return true;
      },
    });
  }

  /* ------------------------------ reports ---------------------------- */

  function shortError(error) {
    if (!error) return "请求失败";
    const code = error.code ? String(error.code) : "";
    if (code && ERROR_MESSAGES[code]) return ERROR_MESSAGES[code];
    const status = error.status;
    if (status === 401) return "会话已失效";
    if (status === 403) return "权限不足或功能未授权";
    if (status === 404) return "接口不可用（HTTP 404）";
    if (status === 405) return "接口不支持（HTTP 405）";
    return error.message ? translateMessage(error.message) : "请求失败";
  }

  async function fetchReportKind(kind, limit) {
    const query = `format=json&kind=${enc(kind)}${limit ? `&limit=${limit}` : ""}`;
    const data = await core.api(`${routes.reportsExport}?${query}`);
    if (!data || typeof data !== "object") throw new Error("报表返回内容为空");
    return data;
  }

  function reportRows(data) {
    return data && Array.isArray(data.rows) ? data.rows : [];
  }

  function reportCount(data, rows) {
    const raw = data ? Number(data.count) : NaN;
    return Number.isFinite(raw) ? raw : rows.length;
  }

  function countValues(rows, keys) {
    const map = new Map();
    for (const row of rows) {
      const value = lower(pick(row, keys, ""));
      if (!value) continue;
      map.set(value, (map.get(value) || 0) + 1);
    }
    return map;
  }

  function breakdownFor(key, rows) {
    const entries = [];
    if (key === "tasks") {
      for (const [raw, count] of countValues(rows, ["status", "state"])) {
        entries.push([`状态 ${taskStatusInfo({ status: raw }).label}`, count]);
      }
    } else if (key === "approvals") {
      for (const [raw, count] of countValues(rows, ["status", "state"])) {
        entries.push([`状态 ${approvalStatusInfo({ status: raw }).label}`, count]);
      }
    } else if (key === "users" || key === "sessions") {
      for (const [raw, count] of countValues(rows, ["role"])) {
        entries.push([`角色 ${core.roleLabel(raw)}`, count]);
      }
    } else if (key === "agents") {
      for (const [raw, count] of countValues(rows, ["status"])) {
        const label = raw === "active" ? "已激活" : raw === "revoked" ? "已吊销" : raw === "pending" ? "待注册" : raw;
        entries.push([`状态 ${label}`, count]);
      }
    } else if (key === "audit") {
      const top = [...countValues(rows, ["event"]).entries()].sort((a, b) => b[1] - a[1]).slice(0, 8);
      for (const [raw, count] of top) entries.push([`事件 ${raw}`, count]);
    }
    return entries;
  }

  async function loadReports() {
    const kpis = $("reportsKpis");
    const detail = $("reportsDetailBody");
    if (!kpis || !detail) return;
    if (!es.reportsLoaded) {
      kpis.innerHTML = '<article class="kpi"><span class="kpi-label">报表摘要</span><div class="kpi-value is-text">加载中…</div><span class="kpi-sub">正在读取各数据类型</span></article>';
      detail.innerHTML = loadingRow(2);
    }
    const results = await Promise.all(
      REPORT_KINDS.map(async (item) => {
        try {
          return { key: item.key, data: await fetchReportKind(item.key, 500), error: null };
        } catch (error) {
          return { key: item.key, data: null, error };
        }
      }),
    );
    const authError = results.find((item) => item.error && item.error.status === 401);
    if (authError) {
      core.handleAuthError(authError.error);
      return;
    }
    const kinds = {};
    const errors = {};
    let generatedAt = "";
    for (const item of results) {
      if (item.error) {
        errors[item.key] = item.error;
      } else {
        kinds[item.key] = item.data;
        if (!generatedAt && item.data.generated_at) generatedAt = item.data.generated_at;
      }
    }
    es.reports = { kinds, errors, generatedAt };
    es.reportsLoaded = true;
    const failed = Object.keys(errors);
    if (failed.length === REPORT_KINDS.length) {
      const first = errors[failed[0]];
      const message = errorMessage(first, "报表摘要");
      kpis.innerHTML = "";
      detail.innerHTML = errorRow(2, message);
      $("reportsSummary").textContent = "加载失败";
      setAlert("reports", message, "load");
      return;
    }
    if (failed.length) {
      const parts = failed.map((key) => `${REPORT_KIND_LABELS[key] || key}：${shortError(errors[key])}`);
      setAlert("reports", `部分数据类型加载失败（${parts.join("；")}），摘要仅包含成功加载的数据。`, "load");
    } else {
      clearAlert("reports", "load");
    }
    renderReports();
  }

  function renderReports() {
    const kpis = $("reportsKpis");
    const detail = $("reportsDetailBody");
    if (!kpis || !detail) return;
    const report = es.reports || { kinds: {}, errors: {}, generatedAt: "" };
    const kinds = report.kinds || {};
    const errors = report.errors || {};
    const rowsFor = (key) => reportRows(kinds[key]);
    const countFor = (key) => reportCount(kinds[key], rowsFor(key));
    const failed = (key) => !!errors[key];
    const cards = [];

    function addCard(label, key, subBuilder) {
      if (failed(key)) {
        cards.push({ label, value: "—", sub: "加载失败" });
        return;
      }
      if (!(key in kinds)) {
        cards.push({ label, value: "—", sub: "无数据" });
        return;
      }
      const rows = rowsFor(key);
      cards.push({ label, value: String(countFor(key)), sub: subBuilder ? subBuilder(rows) : "" });
    }

    addCard("任务", "tasks", (rows) => {
      const counts = { completed: 0, failed: 0, queued: 0, claimed: 0, running: 0 };
      for (const [raw, count] of countValues(rows, ["status", "state"])) {
        const key = taskStatusInfo({ status: raw }).key;
        if (Object.prototype.hasOwnProperty.call(counts, key)) counts[key] += count;
      }
      return `完成 ${counts.completed} · 失败 ${counts.failed} · 排队/执行 ${counts.queued + counts.claimed + counts.running}`;
    });
    addCard("审批", "approvals", (rows) => {
      const counts = { pending: 0, approved: 0, rejected: 0, expired: 0 };
      for (const [raw, count] of countValues(rows, ["status", "state"])) {
        const key = approvalStatusInfo({ status: raw }).key;
        if (Object.prototype.hasOwnProperty.call(counts, key)) counts[key] += count;
      }
      return `待审批 ${counts.pending} · 已批准 ${counts.approved} · 已拒绝 ${counts.rejected}`;
    });
    addCard("审计事件", "audit", (rows) => {
      const kindsCount = countValues(rows, ["event"]).size;
      return kindsCount ? `事件类型 ${kindsCount} 种` : "暂无事件";
    });
    addCard("用户", "users", (rows) => {
      const map = countValues(rows, ["role"]);
      if (!map.size) return "暂无角色分布";
      return [...map.entries()].map(([raw, count]) => `${core.roleLabel(raw)} ${count}`).join(" · ");
    });
    addCard("会话", "sessions", (rows) => {
      const map = countValues(rows, ["role"]);
      if (!map.size) return "暂无角色分布";
      return [...map.entries()].map(([raw, count]) => `${core.roleLabel(raw)} ${count}`).join(" · ");
    });
    addCard("Agent", "agents", (rows) => {
      const map = countValues(rows, ["status"]);
      if (!map.size) return "暂无状态分布";
      return [...map.entries()]
        .map(([raw, count]) => {
          const label = raw === "active" ? "已激活" : raw === "revoked" ? "已吊销" : raw === "pending" ? "待注册" : raw;
          return `${label} ${count}`;
        })
        .join(" · ");
    });

    kpis.innerHTML = cards
      .map((card) => `<article class="kpi"><span class="kpi-label">${esc(card.label)}</span><div class="kpi-value">${esc(card.value)}</div><span class="kpi-sub">${esc(card.sub)}</span></article>`)
      .join("");

    const entries = [];
    if (report.generatedAt) entries.push(["生成时间", core.formatDateTime(report.generatedAt)]);
    for (const item of REPORT_KINDS) {
      const key = item.key;
      if (failed(key)) {
        entries.push([`${item.label}总数`, `加载失败：${shortError(errors[key])}`]);
        continue;
      }
      if (!(key in kinds)) {
        entries.push([`${item.label}总数`, "无数据"]);
        continue;
      }
      const rows = rowsFor(key);
      const total = countFor(key);
      entries.push([`${item.label}总数`, `${total}${rows.length !== total ? `（本次读取 ${rows.length} 行）` : ""}`]);
      for (const [label, count] of breakdownFor(key, rows)) entries.push([`${item.label} · ${label}`, String(count)]);
    }
    detail.innerHTML = entries.length
      ? entries.map(([label, value]) => `<tr><td class="cell-wrap">${esc(label)}</td><td class="cell-wrap">${esc(value)}</td></tr>`).join("")
      : emptyRow(2, "暂无摘要数据");

    const failedCount = Object.keys(errors).length;
    const okCount = REPORT_KINDS.length - failedCount;
    const summaryParts = [`摘要已加载（${okCount}/${REPORT_KINDS.length} 类数据）`];
    if (report.generatedAt) summaryParts.push(`生成时间 ${core.formatDateTime(report.generatedAt)}`);
    if (!can("exportReports")) summaryParts.push("只读");
    $("reportsSummary").textContent = summaryParts.join(" · ");
  }

  function filenameFromResponse(response, fallback) {
    const disposition = response.headers.get("Content-Disposition") || "";
    let match = /filename\*=UTF-8''([^;]+)/i.exec(disposition);
    if (match) {
      try {
        return decodeURIComponent(match[1].trim().replace(/^"|"$/g, ""));
      } catch (error) {
        // fall through
      }
    }
    match = /filename="?([^";]+)"?/i.exec(disposition);
    if (match) return match[1].trim();
    return fallback;
  }

  async function downloadFromEndpoint(path, fallbackName) {
    const response = await fetch(`${apiBase}${path}`, {
      method: "GET",
      headers: { Authorization: `Bearer ${core.getToken()}` },
    });
    if (!response.ok) {
      let payload = null;
      try {
        payload = await response.json();
      } catch (error) {
        payload = null;
      }
      const error = new Error((payload && payload.message) || `请求失败（${response.status}）`);
      error.status = response.status;
      error.code = payload && payload.code;
      throw error;
    }
    const blob = await response.blob();
    if (!blob || blob.size === 0) throw new Error("导出内容为空");
    const filename = filenameFromResponse(response, fallbackName);
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = filename;
    document.body.appendChild(link);
    link.click();
    link.remove();
    window.setTimeout(() => URL.revokeObjectURL(url), 1500);
    return filename;
  }

  async function exportReport(format) {
    if (!can("exportReports")) return;
    const kindSelect = $("reportKind");
    const kind = kindSelect ? kindSelect.value : "tasks";
    const label = REPORT_KIND_LABELS[kind] || kind;
    const button = format === "csv" ? $("exportReportsCsv") : $("exportReportsJson");
    const oldText = button ? button.textContent : "";
    if (button) {
      button.disabled = true;
      button.textContent = "导出中…";
    }
    clearAlert("reports");
    try {
      const path = `${routes.reportsExport}?format=${enc(format)}&kind=${enc(kind)}`;
      const filename = await downloadFromEndpoint(path, `renamehub-${kind}-${new Date().toISOString().slice(0, 10)}.${format}`);
      core.showToast(`已导出${label} ${format.toUpperCase()}：${filename}`);
    } catch (error) {
      if (core.handleAuthError(error)) return;
      const message = errorMessage(error, `${label} ${format.toUpperCase()} 导出`);
      setAlert("reports", message, "action");
      core.showToast(message);
    } finally {
      if (button) {
        button.disabled = false;
        button.textContent = oldText;
      }
    }
  }

  /* ------------------------------ backups ---------------------------- */

  function backupStatusInfo(status) {
    const raw = lower(status);
    if (["completed", "success", "succeeded", "ok"].includes(raw)) return { label: "成功", cls: "badge-success" };
    if (["running", "in_progress", "creating"].includes(raw)) return { label: "进行中", cls: "badge-brand" };
    if (["failed", "error"].includes(raw)) return { label: "失败", cls: "badge-danger" };
    if (["pending", "queued"].includes(raw)) return { label: "待处理", cls: "badge-warning" };
    return { label: status ? String(status) : "—", cls: "badge" };
  }

  function formatTableCounts(value) {
    if (value === undefined || value === null || value === "") return "—";
    if (typeof value === "string") return value;
    if (typeof value === "object") {
      const entries = Object.entries(value);
      if (!entries.length) return "—";
      return entries.map(([key, count]) => `${key} ${count}`).join(" · ");
    }
    return String(value);
  }

  const RETENTION_FIELDS = [
    ["retentionAuditDays", "audit_days"],
    ["retentionSessionsDays", "sessions_days"],
    ["retentionTasksDays", "tasks_days"],
    ["retentionApprovalsDays", "approvals_days"],
    ["retentionBackupsDays", "backups_days"],
    ["retentionBackupKeep", "backup_keep_count"],
  ];

  function parseRetention(data) {
    if (!data || typeof data !== "object") return null;
    if (data.retention && typeof data.retention === "object") return data.retention;
    return data;
  }

  function markRetentionDirty() {
    es.retentionDirty = true;
  }

  function updateRetentionEditable() {
    const editable = can("manageBackups") && es.retentionLoaded && !es.retentionError;
    for (const [inputId] of RETENTION_FIELDS) {
      const input = $(inputId);
      if (input) input.disabled = !editable;
    }
    const cleanup = $("retentionCleanupEnabled");
    if (cleanup) cleanup.disabled = !editable;
    const save = $("saveRetention");
    if (save) {
      save.hidden = !can("manageBackups");
      save.disabled = !editable;
    }
  }

  function fillRetention() {
    const note = $("retentionNote");
    if (es.retentionError) {
      if (note) {
        note.classList.add("is-bad");
        note.textContent = es.retentionError;
      }
      return;
    }
    const retention = es.retention || {};
    if (!es.retentionDirty) {
      for (const [inputId, key] of RETENTION_FIELDS) {
        const input = $(inputId);
        if (!input) continue;
        const value = retention[key];
        input.value = value === undefined || value === null ? "" : String(value);
      }
      const cleanup = $("retentionCleanupEnabled");
      if (cleanup) cleanup.checked = retention.cleanup_enabled === true;
    }
    if (note) {
      note.classList.remove("is-bad");
      const parts = [];
      if (retention.updated_at) parts.push(`更新于 ${core.formatDateTime(retention.updated_at)}`);
      if (retention.updated_by) parts.push(`更新人 ${retention.updated_by}`);
      if (!parts.length) parts.push("已加载当前策略");
      if (!can("manageBackups")) parts.push("只读");
      note.textContent = parts.join(" · ");
    }
  }

  async function loadRetention() {
    try {
      const data = await core.api(routes.retention);
      es.retention = parseRetention(data);
      es.retentionLoaded = true;
      es.retentionError = "";
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.retention = null;
      es.retentionLoaded = true;
      es.retentionError = errorMessage(error, "保留策略");
    }
    fillRetention();
    updateRetentionEditable();
  }

  async function saveRetention() {
    if (!can("manageBackups")) return;
    const body = {};
    for (const [inputId, key] of RETENTION_FIELDS) {
      const input = $(inputId);
      if (!input) continue;
      const raw = input.value.trim();
      const value = Number(raw);
      if (!raw || !Number.isInteger(value)) {
        setAlert("backups", "保留天数与保留份数必须为整数。", "action");
        return;
      }
      if (key === "backup_keep_count") {
        if (value < 1 || value > 1000) {
          setAlert("backups", "备份保留份数必须为 1–1000 之间的整数。", "action");
          return;
        }
      } else if (value < 1 || value > 3650) {
        setAlert("backups", "保留天数必须为 1–3650 之间的整数。", "action");
        return;
      }
      body[key] = value;
    }
    const cleanup = $("retentionCleanupEnabled");
    if (cleanup) body.cleanup_enabled = cleanup.checked;
    const button = $("saveRetention");
    if (button) {
      button.disabled = true;
      button.textContent = "保存中…";
    }
    try {
      await core.api(routes.retention, { method: "PUT", body });
      es.retentionDirty = false;
      clearAlert("backups");
      core.showToast("已保存保留策略");
      await loadRetention();
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("backups", errorMessage(error, "保存保留策略"), "action");
    } finally {
      if (button) {
        button.textContent = "保存保留策略";
        button.disabled = false;
      }
      updateRetentionEditable();
    }
  }

  async function loadBackupList() {
    const tbody = $("backupsBody");
    if (!tbody) return;
    if (!es.backupsLoaded) tbody.innerHTML = loadingRow(5);
    try {
      const data = await core.api(routes.backups);
      es.backups = listOf(data, "backups", "items");
      es.backupsLoaded = true;
      clearAlert("backups", "load");
    } catch (error) {
      if (core.handleAuthError(error)) return;
      es.backups = [];
      es.backupsLoaded = true;
      const message = errorMessage(error, "备份列表");
      tbody.innerHTML = errorRow(5, message);
      $("backupsSummary").textContent = "加载失败";
      setAlert("backups", message, "load");
      return;
    }
    renderBackups();
  }

  async function loadBackups() {
    await Promise.all([loadBackupList(), loadRetention()]);
  }

  function renderBackups() {
    const tbody = $("backupsBody");
    if (!tbody) return;
    const canManage = can("manageBackups");
    $("backupsSummary").textContent = `共 ${es.backups.length} 个备份${readonlySuffix("manageBackups")}`;
    if (!es.backups.length) {
      tbody.innerHTML = emptyRow(5, canManage ? "暂无备份，可点击“立即备份”创建。" : "暂无备份。");
      return;
    }
    tbody.innerHTML = es.backups
      .map((backup) => {
        const id = idOf(backup);
        const name = nameOf(pick(backup, ["label", "name", "filename"], id), "备份");
        const filename = pick(backup, ["filename"], "");
        const info = backupStatusInfo(pick(backup, ["status"], ""));
        const size = pick(backup, ["size_bytes", "size"], "");
        const created = pick(backup, ["created_at", "created"], "");
        const actions = [];
        if (id) {
          actions.push(`<button type="button" class="btn-link" data-backup-view="${esc(id)}">详情</button>`);
          actions.push(`<button type="button" class="btn-link" data-backup-verify="${esc(id)}">校验</button>`);
          if (canManage) actions.push(`<button type="button" class="btn-link" data-backup-download="${esc(id)}">下载</button>`);
          if (canManage) actions.push(`<button type="button" class="btn-link-danger" data-backup-restore="${esc(id)}" data-name="${esc(name)}">恢复</button>`);
        }
        return `<tr>
          <td><div class="cell-strong">${esc(name)}</div>${filename ? `<div class="cell-sub mono">${esc(filename)}</div>` : ""}</td>
          <td>${badge(info.label, info.cls)}</td>
          <td class="cell-nowrap">${esc(formatBytes(size))}</td>
          <td class="col-login cell-nowrap">${core.formatDateTime(created)}</td>
          <td class="col-action col-action-wide">${actions.length ? `<span class="action-group">${actions.join("")}</span>` : '<span class="cell-muted">—</span>'}</td>
        </tr>`;
      })
      .join("");
  }

  function openCreateBackupModal() {
    if (!can("manageBackups")) return;
    core.openModal({
      title: "立即备份",
      confirmText: "开始备份",
      body: `
        <p class="modal-note">将立即对控制面核心数据表创建一致性备份，并记录 SHA256、大小与表行数。备份文件包含凭据哈希，请妥善保管备份目录；备份期间可能占用一定 I/O。</p>
        <div class="mfield">
          <label for="newBackupLabel">备份标签（可选）</label>
          <input id="newBackupLabel" class="text-input" autocomplete="off" placeholder="例如：发布前备份 / 月度归档" />
        </div>`,
      onSubmit: async () => {
        const label = $("newBackupLabel").value.trim();
        const body = label ? { label } : {};
        try {
          await core.api(routes.backups, { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "创建备份"));
        }
        clearAlert("backups");
        core.showToast("备份已创建");
        await loadBackups();
        return true;
      },
    });
  }

  async function openBackupDetail(id) {
    let backup = es.backups.find((item) => idOf(item) === String(id)) || null;
    try {
      const data = await core.api(routes.backup(id));
      const fetched = data && data.backup ? data.backup : data;
      if (fetched && typeof fetched === "object") backup = Object.assign({}, backup || {}, fetched);
    } catch (error) {
      if (core.handleAuthError(error)) return;
      if (!backup) {
        setAlert("backups", errorMessage(error, "备份详情"), "action");
        return;
      }
    }
    if (!backup) {
      setAlert("backups", "未找到该备份，请刷新列表。", "action");
      return;
    }
    const backupId = idOf(backup) || String(id);
    const info = backupStatusInfo(pick(backup, ["status"], ""));
    const rows = [
      ["名称", nameOf(pick(backup, ["label", "name", "filename"], backupId), "备份")],
      ["备份 ID", backupId],
      ["文件名", pick(backup, ["filename"], "") || "—"],
      ["状态", info.label],
      ["大小", formatBytes(pick(backup, ["size_bytes", "size"], ""))],
      ["SHA256", pick(backup, ["sha256"], "") || "—"],
      ["表行数", formatTableCounts(pick(backup, ["table_counts"], ""))],
      ["创建人", nameOf(pick(backup, ["created_by"], ""), "—")],
      ["创建时间", core.formatDateTime(pick(backup, ["created_at", "created"], ""))],
    ];
    const actions = [`<button type="button" class="btn btn-sm" data-backup-verify="${esc(backupId)}">校验完整性</button>`];
    if (can("manageBackups")) actions.push(`<button type="button" class="btn btn-sm" data-backup-download="${esc(backupId)}">下载备份</button>`);
    if (can("manageBackups")) actions.push(`<button type="button" class="btn btn-danger btn-sm" data-backup-restore="${esc(backupId)}">恢复此备份</button>`);
    const body = `<dl class="kv kv-detail">${rows
      .map(([label, value]) => `<div><dt>${esc(label)}</dt><dd>${esc(value)}</dd></div>`)
      .join("")}</dl>
      <div class="modal-actions">${actions.join("")}</div>
      <p class="modal-note">备份包含凭据哈希，下载与保管请遵循组织的数据安全要求。恢复需管理员二次确认（核对 SHA256）或已批准的四眼审批（action=backup_restore，payload.backup_id=备份 ID）；恢复前自动创建安全备份，仅恢复元数据表，不覆盖审计哈希链。</p>`;
    core.openModal({
      title: `备份详情 · ${nameOf(pick(backup, ["label", "name", "filename"], backupId), "备份")}`,
      confirmText: "关闭",
      hideCancel: true,
      wide: true,
      body,
      onSubmit: async () => true,
    });
  }

  async function verifyBackup(id) {
    try {
      const data = await core.api(routes.backupVerify(id));
      const rows = [
        ["备份 ID", pick(data, ["backup_id"], id) || id],
        ["文件存在", data.exists === true ? "是" : data.exists === false ? "否" : "—"],
        ["SHA256 匹配", data.sha256_match === true ? "通过" : data.sha256_match === false ? "未通过" : "—"],
        ["大小匹配", data.size_match === true ? "通过" : data.size_match === false ? "未通过" : "—"],
        ["SHA256", pick(data, ["sha256"], "") || "—"],
        ["大小", formatBytes(pick(data, ["size_bytes", "size"], ""))],
        ["校验时间", core.formatDateTime(pick(data, ["verified_at"], ""))],
      ];
      const ok = data.exists !== false && data.sha256_match !== false && data.size_match !== false;
      const body = `<div class="inline-result ${ok ? "is-ok" : "is-bad"}">${ok ? "备份文件校验通过" : "备份文件校验未通过，请检查备份目录与文件完整性"}</div>
        <dl class="kv kv-detail">${rows
          .map(([label, value]) => `<div><dt>${esc(label)}</dt><dd>${esc(value)}</dd></div>`)
          .join("")}</dl>`;
      core.openModal({
        title: `校验备份 · ${id}`,
        confirmText: "关闭",
        hideCancel: true,
        wide: true,
        body,
        onSubmit: async () => true,
      });
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("backups", errorMessage(error, "校验备份"), "action");
    }
  }

  async function downloadBackup(id) {
    if (!can("manageBackups")) return;
    const backup = es.backups.find((item) => idOf(item) === String(id));
    const fallback = backup && pick(backup, ["filename", "name"], "") ? String(pick(backup, ["filename", "name"], "")) : `renamehub-backup-${id}.json`;
    try {
      const filename = await downloadFromEndpoint(routes.backupDownload(id), fallback);
      core.showToast(`已下载备份：${filename}`);
    } catch (error) {
      if (core.handleAuthError(error)) return;
      setAlert("backups", errorMessage(error, "下载备份"), "action");
    }
  }

  async function openBackupRestoreModal(id) {
    if (!can("manageBackups")) return;
    let backup = es.backups.find((item) => idOf(item) === String(id)) || null;
    if (!backup) {
      try {
        const data = await core.api(routes.backup(id));
        backup = data && data.backup ? data.backup : data;
      } catch (error) {
        if (core.handleAuthError(error)) return;
        setAlert("backups", errorMessage(error, "加载备份"), "action");
        return;
      }
    }
    if (!backup) {
      setAlert("backups", "未找到该备份，请刷新列表。", "action");
      return;
    }
    const backupId = idOf(backup) || String(id);
    const sha = String(pick(backup, ["sha256"], ""));
    const label = nameOf(pick(backup, ["label", "name", "filename"], backupId), "备份");
    core.openModal({
      title: `恢复备份 · ${label}`,
      confirmText: "执行恢复",
      danger: true,
      wide: true,
      body: `
        <p class="modal-note">恢复将用该备份覆盖控制面<strong>元数据表</strong>（用户、会话、组织、成员、审批、任务、规则/模板、许可证、保留策略、MFA、身份提供方）；<strong>不会修改审计哈希链</strong>。恢复前会自动创建一个安全备份；恢复失败时事务回滚。</p>
        <p class="modal-note">恢复接口会先校验 SHA256、大小、格式版本、表结构与管理员账号。恢复期间请勿执行其他写操作。</p>
        <div class="mfield"><label>备份 ID</label><div class="secret-box">${esc(backupId)}</div></div>
        <div class="mfield"><label>备份 SHA256（复制/粘贴以二次确认）</label><div class="secret-box" id="restoreSha">${esc(sha)}</div></div>
        <div class="mfield">
          <label for="restoreShaInput">输入 SHA256 以确认</label>
          <input id="restoreShaInput" class="text-input" autocomplete="off" spellcheck="false" placeholder="粘贴上方 64 位 SHA256" />
        </div>
        <label class="remember" for="restoreConfirm">
          <input id="restoreConfirm" type="checkbox" />
          <span>我确认使用该备份恢复控制面元数据</span>
        </label>
        <div class="mfield">
          <label for="restoreApprovalId">或使用已批准的四眼审批 ID（可选，填写后优先）</label>
          <input id="restoreApprovalId" class="text-input" autocomplete="off" placeholder="审批 action=backup_restore，payload.backup_id=${esc(backupId)}" />
        </div>`,
      onSubmit: async () => {
        const approvalId = $("restoreApprovalId").value.trim();
        const confirm = $("restoreConfirm").checked;
        const shaInput = $("restoreShaInput").value.trim().toLowerCase();
        let body;
        if (approvalId) {
          body = { approval_id: approvalId };
        } else {
          if (!confirm) throw new Error("请勾选确认恢复。");
          if (!shaInput) throw new Error("请输入备份 SHA256 以完成二次确认。");
          body = { confirm: true, confirm_sha256: shaInput, confirm_backup_id: backupId };
        }
        let data;
        try {
          data = await core.api(routes.backupRestore(backupId), { method: "POST", body });
        } catch (error) {
          if (core.handleAuthError(error)) {
            core.closeModal();
            return false;
          }
          throw new Error(errorMessage(error, "恢复备份"));
        }
        clearAlert("backups");
        core.showToast("备份已恢复，已自动创建恢复前安全备份");
        await loadBackups();
        const safety = data && data.safety_backup ? data.safety_backup : {};
        const rows = [
          ["恢复来源", backupId],
          ["恢复方式", data && data.mode === "approval" ? "四眼审批" : "管理员二次确认"],
          ["恢复前安全备份", nameOf(pick(safety, ["id"], "—"), "—")],
          ["恢复表行数", formatTableCounts(pick(data, ["tables"], {}))],
          ["当前会话保留", data && data.preserved_session === true ? "是" : "否"],
          ["审计链保留", data && data.audit_chain_preserved === true ? "是" : "否"],
          ["审计链校验", data && data.audit_chain_valid === true ? "通过" : "未通过（请立即检查审计页）"],
          ["恢复时间", core.formatDateTime(pick(data, ["restored_at"], ""))],
        ];
        core.openModal({
          title: "备份恢复完成",
          confirmText: "关闭",
          hideCancel: true,
          wide: true,
          body: `<div class="inline-result is-ok">元数据已恢复；审计事件未被覆盖。</div>
            <dl class="kv kv-detail">${rows
              .map(([labelText, value]) => `<div><dt>${esc(labelText)}</dt><dd>${esc(value)}</dd></div>`)
              .join("")}</dl>
            <p class="modal-note">如恢复结果不符合预期，可使用“恢复前安全备份”再次恢复以回退。</p>`,
          onSubmit: async () => true,
        });
        return false;
      },
    });
  }

  /* ------------------------- lifecycle / wiring ---------------------- */

  function applyVisibility(caps) {
    const c = caps || core.capabilities();
    const hide = (id, hidden) => {
      const node = $(id);
      if (node) node.hidden = !!hidden;
    };
    hide("createOrg", !c.manageOrgs);
    hide("createApproval", !c.manageApprovals);
    hide("createTask", !c.manageTasks);
    hide("createBackup", !c.manageBackups);
    hide("activateLicense", !c.manageLicense);
    hide("exportReportsCsv", !c.exportReports);
    hide("exportReportsJson", !c.exportReports);
    updateRulesCreateButton();
    const form = $("orgMemberForm");
    if (form) form.hidden = !c.manageOrgs || !es.selectedOrgId;
    updateRetentionEditable();
  }

  function reset() {
    es.orgs = [];
    es.orgsLoaded = false;
    es.selectedOrgId = "";
    es.orgMembers = [];
    es.orgMembersLoading = false;
    es.orgMembersError = "";
    es.orgUsers = [];
    es.orgUsersLoaded = false;
    es.orgUsersError = "";
    es.approvals = [];
    es.approvalsLoaded = false;
    es.tasks = [];
    es.tasksLoaded = false;
    es.taskAgents = [];
    es.taskAgentsLoaded = false;
    es.rules = { rules: [], templates: [] };
    es.rulesLoaded = { rules: false, templates: false };
    es.rulesTab = "rules";
    es.rulesOrgFilter = "";
    es.rulesRoleFilter = "";
    es.license = null;
    es.licenseLoaded = false;
    es.licenseError = "";
    es.reports = null;
    es.reportsLoaded = false;
    es.backups = [];
    es.backupsLoaded = false;
    es.retention = null;
    es.retentionLoaded = false;
    es.retentionError = "";
    es.retentionDirty = false;
    es.agentDispatch = { tasks: [], error: "" };
    es.agentDispatchLoaded = false;
    es.alerts = {};
    document.querySelectorAll(".inline-alert").forEach((node) => {
      node.hidden = true;
    });
    updateNavCount("navApprovalCount", 0);
    updateNavCount("navTaskCount", 0);
    document.querySelectorAll("[data-rules-tab]").forEach((button) => {
      const active = button.dataset.rulesTab === "rules";
      button.classList.toggle("is-active", active);
      button.setAttribute("aria-selected", active ? "true" : "false");
    });
    hideOrgDetail();
    updateRulesCreateButton();
  }

  async function refresh(view) {
    if (view === "organizations") {
      await loadOrgs();
      return;
    }
    if (view === "approvals") {
      await ensureOrgs();
      await loadApprovals();
      return;
    }
    if (view === "tasks") {
      await loadTasks();
      return;
    }
    if (view === "rules") {
      await ensureOrgs();
      await loadRules(es.rulesTab);
      return;
    }
    if (view === "license") {
      await loadLicense();
      return;
    }
    if (view === "reports") {
      await loadReports();
      return;
    }
    if (view === "backups") {
      await loadBackups();
    }
  }

  function handleDocumentClick(event) {
    const target = event.target;
    if (!(target instanceof Element)) return;
    const dismiss = target.closest("[data-dismiss]");
    if (dismiss) {
      clearAlert(String(dismiss.dataset.dismiss || "").replace(/Alert$/, ""));
      return;
    }
    if (target.closest("[data-scope-add]")) {
      addScopeRow();
      return;
    }
    const scopeRemove = target.closest("[data-scope-remove]");
    if (scopeRemove) {
      removeScopeRow(scopeRemove);
      return;
    }
    const orgView = target.closest("[data-org-view]");
    if (orgView) {
      void selectOrg(orgView.dataset.orgView);
      return;
    }
    const orgRename = target.closest("[data-org-rename]");
    if (orgRename) {
      openOrgRenameModal(orgRename.dataset.orgRename);
      return;
    }
    const orgDelete = target.closest("[data-org-delete]");
    if (orgDelete) {
      confirmDeleteOrg(orgDelete.dataset.orgDelete);
      return;
    }
    const memberScope = target.closest("[data-org-member-scope]");
    if (memberScope) {
      void openScopeModal(memberScope.dataset.orgMemberScope, memberScope.dataset.name || "账号");
      return;
    }
    const memberRemove = target.closest("[data-org-member-remove]");
    if (memberRemove) {
      confirmRemoveOrgMember(memberRemove.dataset.orgMemberRemove, memberRemove.dataset.name || "账号");
      return;
    }
    const userScope = target.closest("[data-scope]");
    if (userScope) {
      void openScopeModal(userScope.dataset.scope, userScope.dataset.name || "账号");
      return;
    }
    const approvalDecide = target.closest("[data-approval-decide]");
    if (approvalDecide) {
      handleApprovalDecide(
        approvalDecide.dataset.id,
        approvalDecide.dataset.approvalDecide,
        approvalDecide.dataset.title || "",
        approvalDecide.dataset.own === "1",
      );
      return;
    }
    const approvalView = target.closest("[data-approval-view]");
    if (approvalView) {
      void openApprovalDetail(approvalView.dataset.approvalView);
      return;
    }
    const taskView = target.closest("[data-task-view]");
    if (taskView) {
      openTaskResultById(taskView.dataset.taskView, false);
      return;
    }
    const dispatchView = target.closest("[data-dispatch-view]");
    if (dispatchView) {
      openTaskResultById(dispatchView.dataset.dispatchView, true);
      return;
    }
    const taskRetry = target.closest("[data-task-retry]");
    if (taskRetry) {
      void retryTask(taskRetry.dataset.taskRetry, taskRetry.dataset.title || "");
      return;
    }
    const taskCancel = target.closest("[data-task-cancel]");
    if (taskCancel) {
      confirmCancelTask(taskCancel.dataset.taskCancel, taskCancel.dataset.title || "");
      return;
    }
    const ruleAction = target.closest("[data-rule-action]");
    if (ruleAction) {
      void handleRuleAction(ruleAction.dataset.ruleAction, ruleAction.dataset.kind, ruleAction.dataset.id);
      return;
    }
    const backupView = target.closest("[data-backup-view]");
    if (backupView) {
      void openBackupDetail(backupView.dataset.backupView);
      return;
    }
    const backupVerify = target.closest("[data-backup-verify]");
    if (backupVerify) {
      void verifyBackup(backupVerify.dataset.backupVerify);
      return;
    }
    const backupDownload = target.closest("[data-backup-download]");
    if (backupDownload) {
      void downloadBackup(backupDownload.dataset.backupDownload);
      return;
    }
    const backupRestore = target.closest("[data-backup-restore]");
    if (backupRestore) {
      void openBackupRestoreModal(backupRestore.dataset.backupRestore);
    }
  }

  function on(id, event, handler) {
    const node = $(id);
    if (node) node.addEventListener(event, handler);
  }

  function bind() {
    if (es.bound) return;
    es.bound = true;
    on("refreshOrgs", "click", () => {
      clearAlert("orgs");
      void loadOrgs();
    });
    on("createOrg", "click", openCreateOrgModal);
    on("closeOrgDetail", "click", () => {
      es.selectedOrgId = "";
      hideOrgDetail();
      renderOrgs();
    });
    on("orgAddMember", "click", () => {
      void addOrgMember();
    });
    on("refreshApprovals", "click", () => {
      clearAlert("approvals");
      void loadApprovals();
    });
    on("createApproval", "click", () => {
      void openCreateApprovalModal();
    });
    on("refreshTasks", "click", () => {
      clearAlert("tasks");
      void loadTasks();
    });
    on("createTask", "click", () => {
      void openCreateTaskModal();
    });
    on("refreshRules", "click", () => {
      clearAlert("rules");
      void loadRules(es.rulesTab);
    });
    on("createRule", "click", () => {
      void (async () => {
        await ensureOrgs();
        openRuleFormModal(es.rulesTab, null, "create");
      })();
    });
    on("refreshLicense", "click", () => {
      clearAlert("license");
      void loadLicense();
    });
    on("activateLicense", "click", openActivateLicenseModal);
    on("refreshReports", "click", () => {
      clearAlert("reports");
      void loadReports();
    });
    on("exportReportsCsv", "click", () => {
      void exportReport("csv");
    });
    on("exportReportsJson", "click", () => {
      void exportReport("json");
    });
    on("refreshBackups", "click", () => {
      clearAlert("backups");
      void loadBackups();
    });
    on("createBackup", "click", openCreateBackupModal);
    on("saveRetention", "click", () => {
      void saveRetention();
    });
    on("rulesOrgFilter", "change", () => {
      const node = $("rulesOrgFilter");
      es.rulesOrgFilter = node ? node.value : "";
      renderRules();
    });
    on("rulesRoleFilter", "change", () => {
      const node = $("rulesRoleFilter");
      es.rulesRoleFilter = node ? node.value : "";
      renderRules();
    });
    document.querySelectorAll("[data-rules-tab]").forEach((button) => {
      button.addEventListener("click", () => switchRulesTab(button.dataset.rulesTab));
    });
    for (const [inputId] of RETENTION_FIELDS) {
      const input = $(inputId);
      if (input) {
        input.addEventListener("input", markRetentionDirty);
        input.addEventListener("change", markRetentionDirty);
      }
    }
    const cleanup = $("retentionCleanupEnabled");
    if (cleanup) cleanup.addEventListener("change", markRetentionDirty);
    document.addEventListener("click", handleDocumentClick);
  }

  function boot() {
    bind();
    if (core.getUser()) {
      applyVisibility();
      const active = core.state && core.state.activeView;
      if (hasView(active)) void refresh(active);
    }
  }

  window.RHEnterprise = {
    hasView: hasView,
    refresh: refresh,
    loadAgentDispatch: loadAgentDispatch,
    applyVisibility: applyVisibility,
    bind: bind,
    reset: reset,
  };

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", boot);
  } else {
    boot();
  }
})();
