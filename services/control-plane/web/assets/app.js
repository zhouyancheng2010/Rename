(function () {
  "use strict";

  const tokenKey = "renamehub.session";
  const expiresKey = "renamehub.session.expires";
  const rememberKey = "renamehub.remembered-name";
  const apiBase = "/api/v1";
  const localWorkbenchUrl = "http://127.0.0.1:18420/#/files";
  const enterpriseViews = ["organizations", "approvals", "tasks", "rules", "license", "reports", "backups"];
  const views = ["overview", "sessions", "audit", "users", "agents", ...enterpriseViews, "system"];

  const viewMeta = {
    overview: { title: "概览", subtitle: "控制台运行状态与最近活动" },
    sessions: { title: "会话管理", subtitle: "当前未过期的登录会话" },
    audit: { title: "审计日志", subtitle: "登录、会话、账号与 Agent 操作的追加式审计记录" },
    users: { title: "用户", subtitle: "控制台已注册账号" },
    agents: { title: "Agent 管理", subtitle: "端点 Agent 的一次性注册码、令牌前缀与吊销" },
    organizations: { title: "组织与成员", subtitle: "组织、成员与用户路径范围管理" },
    approvals: { title: "审批", subtitle: "高风险任务与变更的四眼审批" },
    tasks: { title: "任务队列", subtitle: "任务排队、派发、重试、取消与 Agent 回执" },
    rules: { title: "规则与模板库", subtitle: "规则与模板的版本、启用状态与组织/角色范围" },
    license: { title: "许可证", subtitle: "离线许可证状态、到期时间与授权功能" },
    reports: { title: "报表", subtitle: "任务、审批、审计与许可证摘要及导出" },
    backups: { title: "备份与保留", subtitle: "控制面数据备份、保留天数与清理策略" },
    system: { title: "系统信息", subtitle: "控制台构建、运行环境与说明" },
  };

  const eventMeta = {
    login_success: { text: "登录成功", className: "badge-success" },
    login_failed: { text: "登录失败", className: "badge-danger" },
    login_locked: { text: "账号锁定", className: "badge-danger" },
    logout: { text: "退出登录", className: "badge" },
    session_revoked: { text: "终止会话", className: "badge-warning" },
    user_created: { text: "创建账号", className: "badge-brand" },
    user_registered: { text: "自助注册", className: "badge-brand" },
    password_reset: { text: "重置口令", className: "badge-warning" },
    access_denied: { text: "拒绝访问", className: "badge-warning" },
    agent_created: { text: "注册 Agent", className: "badge-brand" },
    agent_registered: { text: "Agent 激活", className: "badge-success" },
    agent_revoked: { text: "吊销 Agent", className: "badge-warning" },
    organization_created: { text: "创建组织", className: "badge-brand" },
    organization_updated: { text: "更新组织", className: "badge-brand" },
    organization_deleted: { text: "删除组织", className: "badge-warning" },
    organization_member_added: { text: "添加成员", className: "badge-brand" },
    organization_member_removed: { text: "移除成员", className: "badge-warning" },
    user_scopes_updated: { text: "更新路径范围", className: "badge-warning" },
    member_added: { text: "添加成员", className: "badge-brand" },
    member_removed: { text: "移除成员", className: "badge-warning" },
    scope_updated: { text: "更新路径范围", className: "badge-warning" },
    approval_requested: { text: "提交审批", className: "badge-brand" },
    approval_created: { text: "提交审批", className: "badge-brand" },
    approval_approved: { text: "批准审批", className: "badge-success" },
    approval_rejected: { text: "拒绝审批", className: "badge-danger" },
    approval_used: { text: "使用审批", className: "badge-success" },
    approval_decided: { text: "审批决定", className: "badge-success" },
    license_activated: { text: "激活许可证", className: "badge-success" },
    rule_created: { text: "新建规则", className: "badge-brand" },
    rule_updated: { text: "更新规则", className: "badge-brand" },
    rule_deleted: { text: "删除规则", className: "badge-warning" },
    rule_version_created: { text: "规则新版本", className: "badge-brand" },
    template_created: { text: "新建模板", className: "badge-brand" },
    template_updated: { text: "更新模板", className: "badge-brand" },
    template_deleted: { text: "删除模板", className: "badge-warning" },
    template_version_created: { text: "模板新版本", className: "badge-brand" },
    backup_created: { text: "创建备份", className: "badge-brand" },
    backup_downloaded: { text: "下载备份", className: "badge" },
    retention_updated: { text: "更新保留策略", className: "badge-warning" },
    retention_cleanup: { text: "清理保留数据", className: "badge-warning" },
    report_exported: { text: "导出报表", className: "badge-brand" },
    task_created: { text: "创建任务", className: "badge-brand" },
    task_claimed: { text: "领取任务", className: "badge-brand" },
    task_retried: { text: "重试任务", className: "badge-warning" },
    task_cancelled: { text: "取消任务", className: "badge-warning" },
    task_completed: { text: "任务完成", className: "badge-success" },
    task_failed: { text: "任务失败", className: "badge-danger" },
    mfa_setup: { text: "MFA 初始化", className: "badge" },
    mfa_enabled: { text: "启用 MFA", className: "badge-success" },
    mfa_disabled: { text: "停用 MFA", className: "badge-warning" },
    mfa_reset: { text: "重置 MFA", className: "badge-warning" },
    mfa_verify_failed: { text: "MFA 校验失败", className: "badge-danger" },
    auth_provider_updated: { text: "更新身份提供方", className: "badge-brand" },
    auth_provider_deleted: { text: "删除身份提供方", className: "badge-warning" },
  };

  const roleCapabilities = {
    admin: {
      views: [...views],
      manageUsers: true,
      revokeSessions: true,
      manageAgents: true,
      verifyAudit: true,
      manageOrgs: true,
      manageScopes: true,
      manageApprovals: true,
      manageLicense: true,
      manageRules: true,
      manageTemplates: true,
      manageBackups: true,
      manageTasks: true,
      exportReports: true,
    },
    operator: {
      views: ["overview", "sessions", "organizations", "approvals", "tasks", "rules", "license", "system"],
      manageUsers: false,
      revokeSessions: false,
      manageAgents: false,
      verifyAudit: false,
      manageOrgs: false,
      manageScopes: false,
      manageApprovals: false,
      manageLicense: false,
      manageRules: false,
      manageTemplates: false,
      manageBackups: false,
      manageTasks: false,
      exportReports: false,
    },
    auditor: {
      views: ["overview", "audit", ...enterpriseViews, "system"],
      manageUsers: false,
      revokeSessions: false,
      manageAgents: false,
      verifyAudit: true,
      manageOrgs: false,
      manageScopes: false,
      manageApprovals: false,
      manageLicense: false,
      manageRules: false,
      manageTemplates: false,
      manageBackups: false,
      manageTasks: false,
      exportReports: true,
    },
  };

  function capabilities() {
    const role = state.user && state.user.role;
    return roleCapabilities[role] || {
      views: ["overview", "system"],
      manageUsers: false,
      revokeSessions: false,
      manageAgents: false,
      verifyAudit: false,
      manageOrgs: false,
      manageScopes: false,
      manageApprovals: false,
      manageLicense: false,
      manageRules: false,
      manageTemplates: false,
      manageBackups: false,
      manageTasks: false,
      exportReports: false,
    };
  }

  function allowedViews() {
    return capabilities().views;
  }

  const el = {};
  const state = {
    token: "",
    expiresAt: "",
    user: null,
    activeView: "overview",
    health: null,
    sessions: [],
    users: [],
    agents: [],
    events: [],
    localAvailable: false,
    pendingRevokeId: "",
    auditQuery: "",
    auditEvent: "",
    healthTimer: null,
    viewTimer: null,
    loginHealthTimer: null,
  };

  let modalSubmit = null;
  let toastTimer = null;

  function $(id) {
    return document.getElementById(id);
  }

  function cacheElements() {
    [
      "cpApp", "loginView", "consoleView", "loginForm", "name", "password",
      "remember", "togglePassword", "loginButton", "loginSpinner", "loginButtonText",
      "loginError", "loginErrorText", "loginHealth", "loginHealthText",
      "consoleHealth", "consoleHealthText", "userAvatar", "userDisplay", "userRole",
      "logout", "pageTitle", "pageSubtitle", "openWorkbench", "workbenchHint",
      "kpiHealthDot", "kpiHealth", "kpiUptime", "kpiDb", "kpiSessions", "kpiUsers",
      "overviewAuditBody", "infoVersion", "infoUptime", "infoExpires", "infoTtl",
      "sessionsBody", "sessionsSummary", "refreshSessions", "auditBody",
      "auditSummary", "refreshAudit", "auditSearch", "auditEventFilter",
      "auditExport", "auditVerify", "auditChainStatus",
      "usersBody", "usersSummary", "refreshUsers", "createUser",
      "agentsBody", "agentsSummary", "refreshAgents", "createAgent",
      "sysVersion", "sysBuild", "sysUptime", "sysDb", "sysTtl", "navSessionCount",
      "pageError", "pageErrorText", "pageErrorRetry", "modal", "modalTitle",
      "modalBody", "modalError", "modalErrorText", "modalClose", "modalCancel",
      "modalConfirm", "openRegister", "openRecover", "loginLinksSep",
    ].forEach((id) => {
      el[id] = $(id);
    });
  }

  function escapeHtml(value) {
    return String(value == null ? "" : value)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;")
      .replace(/'/g, "&#39;");
  }

  function formatDateTime(value) {
    if (!value) return "—";
    const date = new Date(value);
    if (Number.isNaN(date.getTime())) return "—";
    const pad = (n) => String(n).padStart(2, "0");
    return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
  }

  function formatUptime(seconds) {
    const total = Math.max(0, Math.floor(Number(seconds) || 0));
    const days = Math.floor(total / 86400);
    const hours = Math.floor((total % 86400) / 3600);
    const minutes = Math.floor((total % 3600) / 60);
    if (days > 0) return `${days} 天 ${hours} 小时`;
    if (hours > 0) return `${hours} 小时 ${minutes} 分钟`;
    return `${Math.max(1, minutes)} 分钟`;
  }

  function formatTtl(hours) {
    const value = Number(hours);
    if (!Number.isFinite(value) || value <= 0) return "—";
    if (value >= 24) {
      const days = value / 24;
      return `${Number.isInteger(days) ? days : days.toFixed(1)} 天`;
    }
    return `${value} 小时`;
  }

  function roleLabel(role) {
    if (role === "admin") return "管理员";
    if (role === "operator") return "运维";
    if (role === "auditor") return "审计员";
    return role || "—";
  }

  function eventInfo(event) {
    return eventMeta[event] || { text: event || "—", className: "badge" };
  }

  function showToast(message) {
    let toast = $("toast");
    if (!toast) {
      toast = document.createElement("div");
      toast.id = "toast";
      toast.className = "toast";
      toast.setAttribute("role", "status");
      document.body.appendChild(toast);
    }
    toast.textContent = message;
    toast.hidden = false;
    window.clearTimeout(toastTimer);
    toastTimer = window.setTimeout(() => {
      toast.hidden = true;
    }, 2600);
  }

  async function api(path, options) {
    const config = Object.assign({ method: "GET", headers: {} }, options || {});
    if (state.token) {
      config.headers.Authorization = `Bearer ${state.token}`;
    }
    if (config.body && typeof config.body !== "string") {
      config.headers["Content-Type"] = "application/json";
      config.body = JSON.stringify(config.body);
    }
    const response = await fetch(apiBase + path, config);
    let payload = null;
    try {
      payload = await response.json();
    } catch (error) {
      payload = null;
    }
    if (!response.ok) {
      const error = new Error((payload && payload.message) || `请求失败（${response.status}）`);
      error.status = response.status;
      error.code = payload && payload.code;
      error.retryAfter = payload && payload.retry_after_seconds;
      throw error;
    }
    return payload && payload.data !== undefined ? payload.data : payload;
  }

  /* ----------------------------- session ----------------------------- */

  function readSession() {
    try {
      state.token = localStorage.getItem(tokenKey) || "";
      state.expiresAt = localStorage.getItem(expiresKey) || "";
    } catch (error) {
      state.token = "";
      state.expiresAt = "";
    }
  }

  function writeSession(token, expiresAt) {
    state.token = token || "";
    state.expiresAt = expiresAt || "";
    try {
      if (state.token) {
        localStorage.setItem(tokenKey, state.token);
        localStorage.setItem(expiresKey, state.expiresAt);
      } else {
        localStorage.removeItem(tokenKey);
        localStorage.removeItem(expiresKey);
      }
    } catch (error) {
      // Storage may be unavailable in hardened browsers.
    }
  }

  /* ----------------------------- routing ----------------------------- */

  function viewFromHash() {
    const raw = String(window.location.hash || "").replace(/^#\/?/, "").split("?")[0];
    return allowedViews().includes(raw) ? raw : "overview";
  }

  function setHash(view, replace) {
    const target = `#/${view}`;
    if (window.location.hash === target) return;
    if (replace) {
      window.history.replaceState(null, "", target);
    } else {
      window.location.hash = target;
    }
  }

  /* ----------------------------- health ------------------------------ */

  function setHealthPill(pill, text, dataState) {
    if (!pill) return;
    pill.dataset.state = dataState;
    const textNode = pill.querySelector("span:last-child");
    if (textNode) textNode.textContent = text;
  }

  function updateHealthUI(health, online) {
    const dataState = online ? "online" : "offline";
    const text = online ? "控制台在线" : "控制台离线";
    setHealthPill(el.loginHealth, text, dataState);
    setHealthPill(el.consoleHealth, text, dataState);
    if (online && health) {
      el.kpiHealth.textContent = "在线";
      el.kpiHealthDot.className = "status-dot is-online";
      el.kpiUptime.textContent = `已运行 ${formatUptime(health.uptime_s)}`;
      el.infoVersion.textContent = health.version || "—";
      el.infoUptime.textContent = formatUptime(health.uptime_s);
      el.sysVersion.textContent = health.version || "—";
      el.sysBuild.textContent = health.build_id || "—";
      el.sysUptime.textContent = formatUptime(health.uptime_s);
      el.sysDb.textContent = health.db === "ok" ? "正常" : "异常";
      el.kpiDb.textContent = health.db === "ok" ? "正常" : "异常";
      const ttl = formatTtl(health.session_ttl_hours);
      el.sysTtl.textContent = ttl;
      el.infoTtl.textContent = ttl;
      if (el.openRegister) {
        el.openRegister.hidden = !health.registration_enabled;
      }
      if (el.loginLinksSep) {
        el.loginLinksSep.hidden = !health.registration_enabled;
      }
    } else {
      el.kpiHealth.textContent = "离线";
      el.kpiHealthDot.className = "status-dot is-offline";
      el.kpiUptime.textContent = "无法连接控制台";
      if (el.openRegister) el.openRegister.hidden = true;
      if (el.loginLinksSep) el.loginLinksSep.hidden = true;
    }
  }

  async function loadHealth() {
    try {
      const health = await api("/health");
      state.health = health;
      updateHealthUI(health, true);
      return health;
    } catch (error) {
      updateHealthUI(null, false);
      return null;
    }
  }

  /* -------------------------- error / loading ------------------------ */

  function showPageError(message) {
    if (!el.pageError) return;
    el.pageErrorText.textContent = message;
    el.pageError.hidden = false;
  }

  function hidePageError() {
    if (el.pageError) el.pageError.hidden = true;
  }

  function loadingRow(colspan) {
    return `<tr><td class="empty-cell" colspan="${colspan}">加载中…</td></tr>`;
  }

  function errorRow(colspan) {
    return `<tr><td class="empty-cell" colspan="${colspan}">加载失败，请点击上方“重试”。</td></tr>`;
  }

  function handleAuthError(error) {
    if (error && error.status === 401) {
      writeSession("", "");
      showLogin("会话已失效，请重新登录。");
      return true;
    }
    return false;
  }

  /* ----------------------------- login ------------------------------- */

  function setLoginError(message) {
    if (!message) {
      el.loginError.hidden = true;
      el.loginErrorText.textContent = "";
      return;
    }
    el.loginErrorText.textContent = message;
    el.loginError.hidden = false;
  }

  function setLoginBusy(busy) {
    el.loginButton.disabled = busy;
    el.loginSpinner.hidden = !busy;
    el.loginButtonText.textContent = busy ? "正在登录…" : "登录";
  }

  function stopTimers() {
    if (state.healthTimer) {
      clearInterval(state.healthTimer);
      state.healthTimer = null;
    }
    if (state.viewTimer) {
      clearInterval(state.viewTimer);
      state.viewTimer = null;
    }
  }

  function showLogin(message) {
    state.user = null;
    stopTimers();
    if (window.RHEnterprise && window.RHEnterprise.reset) {
      window.RHEnterprise.reset();
    }
    el.consoleView.hidden = true;
    el.loginView.hidden = false;
    document.title = "RenameHub 控制台";
    setLoginError(message || "");
    if (el.name.value) {
      el.password.focus();
    } else {
      el.name.focus();
    }
  }

  function applyRoleVisibility() {
    const caps = capabilities();
    document.querySelectorAll(".cp-nav-item").forEach((item) => {
      item.hidden = !caps.views.includes(item.dataset.view);
    });
    if (el.createUser) el.createUser.hidden = !caps.manageUsers;
    if (el.createAgent) el.createAgent.hidden = !caps.manageAgents;
    if (el.auditVerify) el.auditVerify.hidden = !caps.verifyAudit;
    if (el.auditChainStatus) el.auditChainStatus.hidden = !caps.verifyAudit;
    if (window.RHEnterprise && window.RHEnterprise.applyVisibility) {
      window.RHEnterprise.applyVisibility(caps);
    }
  }

  function showConsole(user, expiresAt) {
    state.user = user;
    state.expiresAt = expiresAt || state.expiresAt;
    el.loginView.hidden = true;
    el.consoleView.hidden = false;
    el.userDisplay.textContent = user.display_name || user.name || "管理员";
    el.userRole.textContent = `${roleLabel(user.role)} · ${user.name || ""}`;
    el.userAvatar.textContent = (user.display_name || user.name || "A").trim().charAt(0).toUpperCase() || "A";
    el.infoExpires.textContent = formatDateTime(state.expiresAt);
    setLoginError("");
    applyRoleVisibility();
    const initial = viewFromHash();
    switchView(initial, { updateHash: true });
    startTimers();
    void loadHealth();
    void probeLocalWorkbench();
  }

  function startTimers() {
    stopTimers();
    state.healthTimer = setInterval(() => {
      void loadHealth();
    }, 20000);
    state.viewTimer = setInterval(() => {
      if (document.hidden) return;
      void refreshActiveView();
    }, 20000);
  }

  /* ----------------------------- views ------------------------------- */

  function switchView(view, options) {
    const opts = options || {};
    if (!allowedViews().includes(view)) view = "overview";
    state.activeView = view;
    document.querySelectorAll(".cp-nav-item").forEach((item) => {
      const active = item.dataset.view === view;
      item.classList.toggle("is-active", active);
      if (active) {
        item.setAttribute("aria-current", "page");
      } else {
        item.removeAttribute("aria-current");
      }
    });
    document.querySelectorAll(".cp-view").forEach((section) => {
      section.hidden = section.id !== `view-${view}`;
    });
    el.pageTitle.textContent = viewMeta[view].title;
    el.pageSubtitle.textContent = viewMeta[view].subtitle;
    document.title = `${viewMeta[view].title} · RenameHub 控制台`;
    if (opts.updateHash !== false) {
      setHash(view, opts.replaceHash === true);
    }
    hidePageError();
    void refreshActiveView();
  }

  async function refreshActiveView() {
    try {
      if (state.activeView === "overview") {
        const caps = capabilities();
        const tasks = [loadHealth()];
        if (caps.views.includes("sessions")) tasks.push(loadSessions());
        if (caps.views.includes("users")) tasks.push(loadUsers());
        if (caps.views.includes("audit")) tasks.push(loadAudit());
        await Promise.all(tasks);
        if (!caps.views.includes("sessions")) {
          el.kpiSessions.textContent = "—";
          el.navSessionCount.hidden = true;
        }
        if (!caps.views.includes("users")) {
          el.kpiUsers.textContent = "—";
        }
        if (!caps.views.includes("audit")) {
          el.overviewAuditBody.innerHTML = '<tr><td class="empty-cell" colspan="4">当前角色不可查看审计日志</td></tr>';
        }
      } else if (state.activeView === "sessions") {
        await loadSessions();
      } else if (state.activeView === "audit") {
        await loadAudit();
      } else if (state.activeView === "users") {
        await loadUsers();
      } else if (state.activeView === "agents") {
        await loadAgents();
        if (window.RHEnterprise && window.RHEnterprise.loadAgentDispatch) {
          await window.RHEnterprise.loadAgentDispatch();
        }
      } else if (window.RHEnterprise && window.RHEnterprise.hasView && window.RHEnterprise.hasView(state.activeView)) {
        await window.RHEnterprise.refresh(state.activeView);
      } else if (state.activeView === "system") {
        await loadHealth();
      }
      if (state.activeView !== "overview") {
        hidePageError();
      } else {
        hidePageError();
      }
    } catch (error) {
      if (handleAuthError(error)) return;
      showPageError(error.message || "加载失败，请稍后重试。");
    }
  }

  /* ---------------------------- sessions ----------------------------- */

  async function loadSessions() {
    if (state.sessions.length === 0) {
      el.sessionsBody.innerHTML = loadingRow(8);
    }
    try {
      const data = await api("/sessions");
      state.sessions = data.sessions || [];
    } catch (error) {
      state.sessions = [];
      el.sessionsBody.innerHTML = errorRow(8);
      el.sessionsSummary.textContent = "加载失败";
      throw error;
    }
    renderSessions();
    const activeCount = state.sessions.length;
    el.kpiSessions.textContent = String(activeCount);
    el.navSessionCount.textContent = String(activeCount);
    el.navSessionCount.hidden = activeCount === 0;
    el.sessionsSummary.textContent = `共 ${activeCount} 个活跃会话`;
  }

  function isIdleSession(session) {
    if (session.current) return false;
    const lastSeen = new Date(session.last_seen_at).getTime();
    if (Number.isNaN(lastSeen)) return false;
    return Date.now() - lastSeen > 30 * 60 * 1000;
  }

  function renderSessions() {
    if (state.sessions.length === 0) {
      el.sessionsBody.innerHTML = '<tr><td class="empty-cell" colspan="8">当前没有活跃会话</td></tr>';
      return;
    }
    el.sessionsBody.innerHTML = state.sessions
      .map((session) => {
        let status = '<span class="badge">活跃</span>';
        if (session.current) {
          status = '<span class="badge badge-success">当前会话</span>';
        } else if (isIdleSession(session)) {
          status = '<span class="badge badge-warning">空闲</span>';
        }
        let action = '<span class="cell-muted">—</span>';
        if (capabilities().revokeSessions && !session.current) {
          if (state.pendingRevokeId === session.id) {
            action = `<span class="inline-confirm">
              <button type="button" class="btn-link-danger" data-revoke-confirm="${escapeHtml(session.id)}">确认终止</button>
              <button type="button" class="btn-link" data-revoke-cancel>取消</button>
            </span>`;
          } else {
            action = `<button type="button" class="btn-link-danger" data-revoke="${escapeHtml(session.id)}">终止</button>`;
          }
        }
        const source = session.ip
          ? `<span class="cell-nowrap" title="${escapeHtml(session.user_agent || "")}">${escapeHtml(session.ip)}</span>`
          : '<span class="cell-muted">—</span>';
        return `<tr>
          <td class="cell-strong">${escapeHtml(session.display_name || session.user_name)}<span class="cell-muted user-name">（${escapeHtml(session.user_name)}）</span></td>
          <td class="col-role cell-nowrap">${escapeHtml(roleLabel(session.role))}</td>
          <td class="col-login cell-nowrap">${formatDateTime(session.created_at)}</td>
          <td class="col-last cell-nowrap">${formatDateTime(session.last_seen_at)}</td>
          <td class="col-expires cell-nowrap">${formatDateTime(session.expires_at)}</td>
          <td class="col-source">${source}</td>
          <td>${status}</td>
          <td class="col-action">${action}</td>
        </tr>`;
      })
      .join("");
  }

  async function revokeSession(id) {
    try {
      await api(`/sessions/${encodeURIComponent(id)}`, { method: "DELETE" });
      state.pendingRevokeId = "";
      showToast("已终止该会话");
      await Promise.all([loadSessions(), loadAudit()]);
    } catch (error) {
      if (handleAuthError(error)) return;
      state.pendingRevokeId = "";
      renderSessions();
      showPageError(error.message || "终止会话失败，请重试。");
    }
  }

  /* ----------------------------- audit ------------------------------- */

  async function loadAudit() {
    if (state.events.length === 0) {
      el.auditBody.innerHTML = loadingRow(4);
    }
    try {
      const data = await api("/audit?limit=200");
      state.events = data.events || [];
    } catch (error) {
      state.events = [];
      el.auditBody.innerHTML = errorRow(4);
      el.auditSummary.textContent = "加载失败";
      throw error;
    }
    renderAudit();
    void verifyAuditChain();
  }

  async function verifyAuditChain() {
    if (!capabilities().verifyAudit || !el.auditChainStatus) return;
    el.auditChainStatus.classList.remove("is-ok", "is-bad");
    el.auditChainStatus.textContent = "校验中…";
    try {
      const data = await api("/audit/verify");
      if (data.valid) {
        el.auditChainStatus.textContent = `哈希链完整（${data.total} 条）`;
        el.auditChainStatus.classList.add("is-ok");
      } else {
        el.auditChainStatus.textContent = `哈希链异常：第 ${data.first_invalid_index} 条（ID ${data.first_invalid_id}）`;
        el.auditChainStatus.classList.add("is-bad");
      }
    } catch (error) {
      if (handleAuthError(error)) return;
      el.auditChainStatus.textContent = "哈希链校验失败";
      el.auditChainStatus.classList.add("is-bad");
    }
  }

  function auditRow(event) {
    const meta = eventInfo(event.event);
    const target = event.target && event.target !== event.user_name
      ? `<span class="cell-muted user-name"> → ${escapeHtml(event.target)}</span>`
      : "";
    return `<tr>
      <td class="cell-nowrap">${formatDateTime(event.created_at)}</td>
      <td class="cell-strong">${escapeHtml(event.user_name || "—")}${target}</td>
      <td><span class="badge ${meta.className}">${meta.text}</span></td>
      <td class="cell-nowrap">${escapeHtml(event.ip || "—")}</td>
    </tr>`;
  }

  function filteredEvents() {
    const query = state.auditQuery.trim().toLowerCase();
    return state.events.filter((event) => {
      if (state.auditEvent && event.event !== state.auditEvent) return false;
      if (!query) return true;
      const meta = eventInfo(event.event);
      const haystack = `${event.user_name || ""} ${meta.text} ${event.event || ""} ${event.target || ""} ${event.ip || ""}`.toLowerCase();
      return haystack.includes(query);
    });
  }

  function renderAudit() {
    const filtered = filteredEvents();
    const recent = state.events.slice(0, 5);
    el.overviewAuditBody.innerHTML = recent.length
      ? recent.map(auditRow).join("")
      : '<tr><td class="empty-cell" colspan="4">暂无活动记录</td></tr>';
    el.auditBody.innerHTML = filtered.length
      ? filtered.map(auditRow).join("")
      : `<tr><td class="empty-cell" colspan="4">${state.events.length ? "没有匹配的审计记录" : "暂无审计记录"}</td></tr>`;
    const total = state.events.length;
    const shown = filtered.length;
    el.auditSummary.textContent = shown === total ? `共 ${total} 条记录` : `共 ${total} 条，筛选后 ${shown} 条`;
  }

  function exportAuditCsv() {
    const rows = filteredEvents();
    const header = ["时间", "账号", "事件", "来源IP"];
    const lines = [header.join(",")];
    for (const event of rows) {
      const meta = eventInfo(event.event);
      const cells = [
        formatDateTime(event.created_at),
        event.user_name || "",
        meta.text,
        event.ip || "",
      ].map((cell) => `"${String(cell).replace(/"/g, '""')}"`);
      lines.push(cells.join(","));
    }
    const blob = new Blob(["\ufeff" + lines.join("\r\n")], { type: "text/csv;charset=utf-8" });
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = `renamehub-audit-${new Date().toISOString().slice(0, 10)}.csv`;
    document.body.appendChild(link);
    link.click();
    link.remove();
    URL.revokeObjectURL(url);
    showToast(`已导出 ${rows.length} 条审计记录`);
  }

  /* ----------------------------- users ------------------------------- */

  async function loadUsers() {
    if (state.users.length === 0) {
      el.usersBody.innerHTML = loadingRow(6);
    }
    try {
      const data = await api("/users");
      state.users = data.users || [];
    } catch (error) {
      state.users = [];
      el.usersBody.innerHTML = errorRow(6);
      el.usersSummary.textContent = "加载失败";
      throw error;
    }
    renderUsers();
    el.kpiUsers.textContent = String(state.users.length);
    el.usersSummary.textContent = `共 ${state.users.length} 个账号`;
  }

  function renderUsers() {
    if (state.users.length === 0) {
      el.usersBody.innerHTML = '<tr><td class="empty-cell" colspan="6">暂无账号</td></tr>';
      return;
    }
    const canManage = capabilities().manageUsers;
    const canManageScopes = capabilities().manageScopes;
    el.usersBody.innerHTML = state.users
      .map((user) => {
        const actions = [];
        if (canManage) {
          actions.push(`<button type="button" class="btn-link" data-reset="${escapeHtml(user.id)}" data-name="${escapeHtml(user.name)}">重置口令</button>`);
        }
        if (canManageScopes) {
          actions.push(`<button type="button" class="btn-link" data-scope="${escapeHtml(user.id)}" data-name="${escapeHtml(user.name)}">路径范围</button>`);
        }
        return `<tr>
        <td class="cell-strong">${escapeHtml(user.name)}</td>
        <td>${escapeHtml(user.display_name || "—")}</td>
        <td><span class="badge ${user.role === "admin" ? "badge-brand" : ""}">${escapeHtml(roleLabel(user.role))}</span></td>
        <td class="col-login cell-nowrap">${formatDateTime(user.created_at)}</td>
        <td>${Number(user.active_sessions) || 0}</td>
        <td class="col-action">${actions.length ? `<span class="action-group">${actions.join("")}</span>` : '<span class="cell-muted">—</span>'}</td>
      </tr>`;
      })
      .join("");
  }

  /* ----------------------------- modal ------------------------------- */

  function showModalError(message) {
    if (!message) {
      el.modalError.hidden = true;
      el.modalErrorText.textContent = "";
      return;
    }
    el.modalErrorText.textContent = message;
    el.modalError.hidden = false;
  }

  function openModal(options) {
    el.modalTitle.textContent = options.title;
    el.modalBody.innerHTML = options.body;
    el.modalConfirm.textContent = options.confirmText || "确定";
    el.modalConfirm.className = `btn ${options.danger ? "btn-danger" : "btn-primary"}`;
    el.modalConfirm.disabled = false;
    el.modalCancel.textContent = options.cancelText || "取消";
    el.modalCancel.hidden = options.hideCancel === true;
    const dialog = el.modal.querySelector(".modal");
    if (dialog) dialog.classList.toggle("modal-wide", options.wide === true);
    showModalError("");
    modalSubmit = options.onSubmit || null;
    el.modal.hidden = false;
    const firstInput = el.modalBody.querySelector("input, select");
    if (firstInput) firstInput.focus();
  }

  function closeModal() {
    el.modal.hidden = true;
    modalSubmit = null;
    el.modalBody.innerHTML = "";
    el.modalCancel.hidden = false;
    const dialog = el.modal.querySelector(".modal");
    if (dialog) dialog.classList.remove("modal-wide");
    showModalError("");
  }

  async function confirmModal() {
    if (!modalSubmit) return;
    showModalError("");
    el.modalConfirm.disabled = true;
    try {
      const result = await modalSubmit();
      if (result !== false) {
        closeModal();
      }
    } catch (error) {
      showModalError(error.message || "操作失败，请重试。");
    } finally {
      el.modalConfirm.disabled = false;
    }
  }

  function openCreateUserModal() {
    openModal({
      title: "新建账号",
      confirmText: "创建账号",
      body: `
        <div class="mfield">
          <label for="newUserName">账号</label>
          <input id="newUserName" class="text-input" autocomplete="off" placeholder="2-32 位字母、数字、点、下划线或连字符" />
        </div>
        <div class="mfield">
          <label for="newUserDisplay">显示名称</label>
          <input id="newUserDisplay" class="text-input" autocomplete="off" placeholder="例如：运维管理员" />
        </div>
        <div class="mfield">
          <label for="newUserRole">角色</label>
          <select id="newUserRole" class="select-input">
            <option value="operator" selected>运维（只读会话）</option>
            <option value="auditor">审计员（只读审计）</option>
            <option value="admin">管理员</option>
          </select>
        </div>
        <div class="mfield">
          <label for="newUserPassword">初始口令</label>
          <input id="newUserPassword" class="text-input" type="password" autocomplete="new-password" placeholder="至少 6 位" />
        </div>`,
      onSubmit: async () => {
        const name = $("newUserName").value.trim();
        const display = $("newUserDisplay").value.trim();
        const role = $("newUserRole").value;
        const password = $("newUserPassword").value;
        if (!name) throw new Error("请输入账号。");
        if (!password) throw new Error("请输入初始口令。");
        await api("/users", {
          method: "POST",
          body: { name, display_name: display, role, password },
        });
        showToast(`已创建账号 ${name}`);
        await Promise.all([loadUsers(), loadAudit()]);
      },
    });
  }

  function openResetPasswordModal(userId, userName) {
    openModal({
      title: `重置口令 · ${userName}`,
      confirmText: "重置口令",
      danger: true,
      body: `
        <p class="modal-note">重置后，该账号需要使用新口令重新登录。</p>
        <div class="mfield">
          <label for="resetPassword">新口令</label>
          <input id="resetPassword" class="text-input" type="password" autocomplete="new-password" placeholder="至少 6 位" />
        </div>
        <div class="mfield">
          <label for="resetPasswordConfirm">确认新口令</label>
          <input id="resetPasswordConfirm" class="text-input" type="password" autocomplete="new-password" placeholder="再次输入新口令" />
        </div>`,
      onSubmit: async () => {
        const password = $("resetPassword").value;
        const confirm = $("resetPasswordConfirm").value;
        if (!password) throw new Error("请输入新口令。");
        if (password !== confirm) throw new Error("两次输入的口令不一致。");
        await api(`/users/${encodeURIComponent(userId)}/password`, {
          method: "POST",
          body: { password },
        });
        showToast(`已重置 ${userName} 的口令`);
        await loadAudit();
      },
    });
  }

  function openRegisterModal() {
    openModal({
      title: "注册账号",
      confirmText: "注册并登录",
      body: `
        <p class="modal-note">新账号默认角色为“运维”：可查看概览与会话，不能管理用户、Agent 或审计。管理员仍可在控制台创建任意角色账号。</p>
        <div class="mfield">
          <label for="regName">账号</label>
          <input id="regName" class="text-input" autocomplete="username" placeholder="2-32 位字母、数字、点、下划线或连字符" />
        </div>
        <div class="mfield">
          <label for="regDisplay">显示名称（可选）</label>
          <input id="regDisplay" class="text-input" autocomplete="off" placeholder="例如：张三" />
        </div>
        <div class="mfield">
          <label for="regPassword">口令</label>
          <input id="regPassword" class="text-input" type="password" autocomplete="new-password" placeholder="至少 6 位" />
        </div>
        <div class="mfield">
          <label for="regPasswordConfirm">确认口令</label>
          <input id="regPasswordConfirm" class="text-input" type="password" autocomplete="new-password" placeholder="再次输入口令" />
        </div>`,
      onSubmit: async () => {
        const name = $("regName").value.trim();
        const display = $("regDisplay").value.trim();
        const password = $("regPassword").value;
        const confirm = $("regPasswordConfirm").value;
        if (!name) throw new Error("请输入账号。");
        if (password.length < 6) throw new Error("口令至少 6 位。");
        if (password !== confirm) throw new Error("两次输入的口令不一致。");
        await api("/auth/register", {
          method: "POST",
          body: { name, display_name: display, password },
        });
        const data = await api("/auth/login", {
          method: "POST",
          body: { name, pass: password },
        });
        writeSession(data.token, data.expires_at);
        try {
          if (el.remember.checked) {
            localStorage.setItem(rememberKey, name);
          }
        } catch (error) {
          // Storage may be unavailable in hardened browsers.
        }
        el.password.value = "";
        showConsole(data.user, data.expires_at);
        switchView(viewFromHash(), { updateHash: true, replaceHash: true });
        showToast(`已注册并登录 ${name}`);
      },
    });
  }

  function openRecoverModal() {
    openModal({
      title: "忘记密码",
      confirmText: "我知道了",
      body: `
        <p class="modal-note">账号与口令保存在控制台后端数据库；口令只保存不可逆的 bcrypt 哈希，因此<strong>无法找回原口令，只能重置</strong>。</p>
        <ul class="modal-list">
          <li>如系统里还有其他管理员：请管理员登录后进入“用户”页，对你的账号点击“重置口令”。</li>
          <li>如你是唯一管理员：请在运行控制台的服务器上执行下面的命令重置；重置后旧会话立即失效。</li>
        </ul>
        <pre class="modal-code">rh-server -reset-password &lt;账号&gt; -new-password &lt;新口令&gt;</pre>
        <p class="modal-note">本机控制台可运行 build\\bin\\control-plane\\rh-server.exe；NAS 部署可在容器内执行。新口令至少 6 位。</p>`,
      onSubmit: () => {},
    });
  }

  /* ----------------------------- agents ------------------------------ */

  function agentStatusBadge(status) {
    if (status === "active") return '<span class="badge badge-success">已激活</span>';
    if (status === "revoked") return '<span class="badge badge-danger">已吊销</span>';
    if (status === "pending") return '<span class="badge badge-warning">待注册</span>';
    return `<span class="badge">${escapeHtml(status || "—")}</span>`;
  }

  async function loadAgents() {
    if (state.agents.length === 0) {
      el.agentsBody.innerHTML = loadingRow(7);
    }
    try {
      const data = await api("/agents");
      state.agents = data.agents || [];
    } catch (error) {
      state.agents = [];
      el.agentsBody.innerHTML = errorRow(7);
      el.agentsSummary.textContent = "加载失败";
      throw error;
    }
    renderAgents();
    el.agentsSummary.textContent = `共 ${state.agents.length} 个 Agent`;
  }

  function renderAgents() {
    if (state.agents.length === 0) {
      el.agentsBody.innerHTML = '<tr><td class="empty-cell" colspan="7">暂无 Agent</td></tr>';
      return;
    }
    el.agentsBody.innerHTML = state.agents
      .map((agent) => {
        const action = agent.status === "revoked"
          ? '<span class="cell-muted">—</span>'
          : `<button type="button" class="btn-link-danger" data-agent-revoke="${escapeHtml(agent.id)}" data-agent-name="${escapeHtml(agent.name)}">吊销</button>`;
        const description = agent.description
          ? `<span class="cell-muted user-name"> ${escapeHtml(agent.description)}</span>`
          : "";
        return `<tr>
          <td class="cell-strong">${escapeHtml(agent.name)}${description}</td>
          <td>${agentStatusBadge(agent.status)}</td>
          <td class="mono">${escapeHtml(agent.registration_code_prefix || "—")}</td>
          <td class="mono">${escapeHtml(agent.token_prefix || "—")}</td>
          <td class="col-login cell-nowrap">${formatDateTime(agent.created_at)}</td>
          <td class="col-last cell-nowrap">${formatDateTime(agent.last_seen_at)}</td>
          <td class="col-action">${action}</td>
        </tr>`;
      })
      .join("");
  }

  function showAgentCreatedModal(data) {
    const agent = data.agent || {};
    openModal({
      title: "Agent 注册码（仅显示一次）",
      confirmText: "我已保存",
      body: `
        <p class="modal-note">请立即保存以下一次性注册码。关闭后无法再次查看，只能吊销并重新创建 Agent。</p>
        <div class="mfield">
          <label>Agent</label>
          <div class="cell-strong">${escapeHtml(agent.name || "—")} <span class="cell-muted mono">${escapeHtml(agent.id || "")}</span></div>
        </div>
        <div class="mfield">
          <label>一次性注册码</label>
          <code class="mono agent-secret">${escapeHtml(data.registration_code || "")}</code>
        </div>
        <p class="modal-note">有效期至 ${formatDateTime(data.registration_code_expires_at)}。请通过 <code>POST /api/v1/agents/register</code> 换取 Agent 令牌。</p>`,
      onSubmit: async () => true,
    });
  }

  function openCreateAgentModal() {
    openModal({
      title: "新建 Agent",
      confirmText: "生成注册码",
      body: `
        <div class="mfield">
          <label for="newAgentName">名称</label>
          <input id="newAgentName" class="text-input" autocomplete="off" placeholder="2-64 位字母、数字、点、下划线或连字符" />
        </div>
        <div class="mfield">
          <label for="newAgentDescription">说明（可选）</label>
          <input id="newAgentDescription" class="text-input" autocomplete="off" placeholder="例如：财务部 Windows 端点" />
        </div>
        <p class="modal-note">创建后只显示一次一次性注册码；Agent 通过注册接口换取令牌。</p>`,
      onSubmit: async () => {
        const name = $("newAgentName").value.trim();
        const description = $("newAgentDescription").value.trim();
        if (!name) throw new Error("请输入 Agent 名称。");
        const data = await api("/agents", {
          method: "POST",
          body: { name, description },
        });
        await Promise.all([loadAgents(), loadAudit()]);
        showAgentCreatedModal(data);
        return false;
      },
    });
  }

  function openRevokeAgentModal(agentId, agentName) {
    openModal({
      title: `吊销 Agent · ${agentName}`,
      confirmText: "确认吊销",
      danger: true,
      body: '<p class="modal-note">吊销后该 Agent 的令牌立即失效，未使用的注册码也无法再注册。此操作不可撤销。</p>',
      onSubmit: async () => {
        await api(`/agents/${encodeURIComponent(agentId)}/revoke`, {
          method: "POST",
          body: "{}",
        });
        showToast(`已吊销 Agent ${agentName}`);
        await Promise.all([loadAgents(), loadAudit()]);
      },
    });
  }

  /* ------------------------ local workbench -------------------------- */

  async function probeLocalHub() {
    const controller = new AbortController();
    const timer = window.setTimeout(() => controller.abort(), 1400);
    try {
      await fetch("http://127.0.0.1:18420/api/v1/health", {
        mode: "no-cors",
        cache: "no-store",
        signal: controller.signal,
      });
      window.clearTimeout(timer);
      return true;
    } catch (error) {
      window.clearTimeout(timer);
      return false;
    }
  }

  async function probeLocalWorkbench() {
    const available = await probeLocalHub();
    state.localAvailable = available;
    if (el.workbenchHint) {
      el.workbenchHint.classList.toggle("is-local", available);
      el.workbenchHint.classList.remove("is-warning");
      const text = el.workbenchHint.querySelector("span");
      if (text) {
        text.textContent = available
          ? "已检测到本机工作台。点击右上角“本机工作台”即可进入。"
          : "未检测到本机工作台（127.0.0.1:18420）。请先启动 RenameHub 桌面端或本机服务，再点击右上角“本机工作台”。";
      }
    }
    return available;
  }

  function handleWorkbenchClick(event) {
    if (state.localAvailable) {
      return;
    }
    event.preventDefault();
    void probeLocalWorkbench().then((available) => {
      if (available) {
        window.open(localWorkbenchUrl, "_blank", "noopener");
        return;
      }
      if (el.workbenchHint) {
        el.workbenchHint.classList.add("is-warning");
        el.workbenchHint.scrollIntoView({ behavior: "smooth", block: "center" });
        const text = el.workbenchHint.querySelector("span");
        if (text) {
          text.textContent = "未检测到本机工作台（127.0.0.1:18420）。请先启动 RenameHub 桌面端或本机服务，再点击“本机工作台”。";
        }
      }
    });
  }

  /* ----------------------------- auth flow --------------------------- */

  async function handleLoginSubmit(event) {
    event.preventDefault();
    const name = el.name.value.trim();
    const password = el.password.value;
    if (!name || !password) {
      setLoginError("请输入账号和口令。");
      return;
    }
    setLoginError("");
    setLoginBusy(true);
    try {
      const data = await api("/auth/login", {
        method: "POST",
        body: { name, pass: password },
      });
      writeSession(data.token, data.expires_at);
      try {
        if (el.remember.checked) {
          localStorage.setItem(rememberKey, name);
        } else {
          localStorage.removeItem(rememberKey);
        }
      } catch (error) {
        // Storage may be unavailable in hardened browsers.
      }
      el.password.value = "";
      showConsole(data.user, data.expires_at);
      switchView(viewFromHash(), { updateHash: true, replaceHash: true });
    } catch (error) {
      const retrySeconds = Math.max(1, Math.ceil(Number(error.retryAfter) || 0));
      setLoginError(
        error.status === 401
          ? "账号或口令不正确，请重试。"
          : error.code === "login_locked"
            ? `登录失败次数过多，账号已临时锁定，请 ${retrySeconds} 秒后重试。`
          : error.message || "登录失败，请稍后重试。",
      );
      el.password.select();
    } finally {
      setLoginBusy(false);
    }
  }

  async function handleLogout() {
    try {
      await api("/auth/logout", { method: "POST", body: "{}" });
    } catch (error) {
      // Even if the server call fails, clear the local session.
    }
    writeSession("", "");
    window.history.replaceState(null, "", window.location.pathname);
    showLogin();
  }

  async function restoreSession() {
    readSession();
    if (!state.token) {
      showLogin();
      return;
    }
    if (state.expiresAt) {
      const expires = new Date(state.expiresAt);
      if (!Number.isNaN(expires.getTime()) && expires.getTime() <= Date.now()) {
        writeSession("", "");
        showLogin();
        return;
      }
    }
    try {
      const user = await api("/auth/me");
      showConsole(user, state.expiresAt);
    } catch (error) {
      writeSession("", "");
      showLogin();
    }
  }

  /* ----------------------------- events ------------------------------ */

  function bindEvents() {
    el.loginForm.addEventListener("submit", handleLoginSubmit);
    el.togglePassword.addEventListener("click", () => {
      const showing = el.password.type === "text";
      el.password.type = showing ? "password" : "text";
      el.togglePassword.dataset.visible = showing ? "false" : "true";
      const label = showing ? "显示口令" : "隐藏口令";
      el.togglePassword.setAttribute("aria-label", label);
      el.togglePassword.setAttribute("title", label);
      el.password.focus();
    });
    el.logout.addEventListener("click", handleLogout);
    el.openWorkbench.addEventListener("click", handleWorkbenchClick);

    document.querySelectorAll("[data-goto]").forEach((button) => {
      button.addEventListener("click", () => {
        window.location.hash = `#/${button.dataset.goto}`;
      });
    });

    window.addEventListener("hashchange", () => {
      if (el.consoleView.hidden) return;
      switchView(viewFromHash(), { updateHash: false });
    });

    el.pageErrorRetry.addEventListener("click", () => {
      void refreshActiveView();
    });

    el.refreshSessions.addEventListener("click", () => {
      void refreshActiveView();
    });
    el.refreshAudit.addEventListener("click", () => {
      void refreshActiveView();
    });
    el.refreshUsers.addEventListener("click", () => {
      void refreshActiveView();
    });
    el.refreshAgents.addEventListener("click", () => {
      void refreshActiveView();
    });
    el.createAgent.addEventListener("click", openCreateAgentModal);

    el.auditSearch.addEventListener("input", () => {
      state.auditQuery = el.auditSearch.value;
      renderAudit();
    });
    el.auditEventFilter.addEventListener("change", () => {
      state.auditEvent = el.auditEventFilter.value;
      renderAudit();
    });
    el.auditExport.addEventListener("click", exportAuditCsv);
    el.auditVerify.addEventListener("click", () => {
      void verifyAuditChain();
    });

    el.sessionsBody.addEventListener("click", (event) => {
      const revoke = event.target.closest("[data-revoke]");
      if (revoke) {
        state.pendingRevokeId = revoke.dataset.revoke;
        renderSessions();
        return;
      }
      if (event.target.closest("[data-revoke-cancel]")) {
        state.pendingRevokeId = "";
        renderSessions();
        return;
      }
      const confirm = event.target.closest("[data-revoke-confirm]");
      if (confirm) {
        void revokeSession(confirm.dataset.revokeConfirm);
      }
    });

    el.usersBody.addEventListener("click", (event) => {
      const reset = event.target.closest("[data-reset]");
      if (reset) {
        openResetPasswordModal(reset.dataset.reset, reset.dataset.name || "账号");
      }
    });
    el.agentsBody.addEventListener("click", (event) => {
      const revoke = event.target.closest("[data-agent-revoke]");
      if (revoke) {
        openRevokeAgentModal(revoke.dataset.agentRevoke, revoke.dataset.agentName || "Agent");
      }
    });
    el.createUser.addEventListener("click", openCreateUserModal);
    el.openRegister.addEventListener("click", openRegisterModal);
    el.openRecover.addEventListener("click", openRecoverModal);

    el.modalClose.addEventListener("click", closeModal);
    el.modalCancel.addEventListener("click", closeModal);
    el.modalConfirm.addEventListener("click", () => {
      void confirmModal();
    });
    el.modal.addEventListener("click", (event) => {
      if (event.target === el.modal) closeModal();
    });
    document.addEventListener("keydown", (event) => {
      if (event.key === "Escape" && !el.modal.hidden) {
        closeModal();
      }
    });
    if (window.RHEnterprise && window.RHEnterprise.bind) {
      window.RHEnterprise.bind();
    }
  }

  // Shared bridge for the enterprise module (assets/enterprise.js). It only
  // exposes UI helpers and the current session token; all authorization
  // decisions remain on the control-plane backend.
  window.RHCore = {
    state: state,
    apiBase: apiBase,
    api: api,
    capabilities: capabilities,
    allowedViews: allowedViews,
    escapeHtml: escapeHtml,
    formatDateTime: formatDateTime,
    formatUptime: formatUptime,
    roleLabel: roleLabel,
    showToast: showToast,
    showPageError: showPageError,
    hidePageError: hidePageError,
    openModal: openModal,
    closeModal: closeModal,
    showModalError: showModalError,
    handleAuthError: handleAuthError,
    switchView: switchView,
    refreshActiveView: refreshActiveView,
    getToken: function () {
      return state.token;
    },
    getUser: function () {
      return state.user;
    },
  };

  function init() {
    cacheElements();
    bindEvents();
    try {
      const remembered = localStorage.getItem(rememberKey);
      if (remembered) {
        el.name.value = remembered;
        el.remember.checked = true;
      }
    } catch (error) {
      // Storage may be unavailable in hardened browsers.
    }
    void loadHealth();
    state.loginHealthTimer = setInterval(() => {
      if (el.loginView.hidden) return;
      void loadHealth();
    }, 30000);
    void restoreSession();
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
