(function () {
  "use strict";

  const tokenKey = "renamehub.session";
  const expiresKey = "renamehub.session.expires";
  const rememberKey = "renamehub.remembered-name";
  const apiBase = "/api/v1";
  const localWorkbenchUrl = "http://127.0.0.1:18420/#/workbench";
  const views = ["overview", "sessions", "audit", "users", "system"];

  const viewMeta = {
    overview: { title: "概览", subtitle: "控制台运行状态与最近活动" },
    sessions: { title: "会话管理", subtitle: "当前未过期的管理员登录会话" },
    audit: { title: "审计日志", subtitle: "管理员登录、退出、会话终止与账号操作记录" },
    users: { title: "用户", subtitle: "控制台已注册账号" },
    system: { title: "系统信息", subtitle: "控制台构建、运行环境与说明" },
  };

  const eventMeta = {
    login_success: { text: "登录成功", className: "badge-success" },
    login_failed: { text: "登录失败", className: "badge-danger" },
    logout: { text: "退出登录", className: "badge" },
    session_revoked: { text: "终止会话", className: "badge-warning" },
    user_created: { text: "创建账号", className: "badge-brand" },
    password_reset: { text: "重置口令", className: "badge-warning" },
  };

  const el = {};
  const state = {
    token: "",
    expiresAt: "",
    user: null,
    activeView: "overview",
    health: null,
    sessions: [],
    users: [],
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
      "auditExport", "usersBody", "usersSummary", "refreshUsers", "createUser",
      "sysVersion", "sysBuild", "sysUptime", "sysDb", "sysTtl", "navSessionCount",
      "pageError", "pageErrorText", "pageErrorRetry", "modal", "modalTitle",
      "modalBody", "modalError", "modalErrorText", "modalClose", "modalCancel",
      "modalConfirm",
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
    return views.includes(raw) ? raw : "overview";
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
    } else {
      el.kpiHealth.textContent = "离线";
      el.kpiHealthDot.className = "status-dot is-offline";
      el.kpiUptime.textContent = "无法连接控制台";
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
    el.consoleView.hidden = true;
    el.loginView.hidden = false;
    document.title = "RenameHub 控制台 · 北京大学";
    setLoginError(message || "");
    if (el.name.value) {
      el.password.focus();
    } else {
      el.name.focus();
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
    if (!views.includes(view)) view = "overview";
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
        await Promise.all([loadHealth(), loadSessions(), loadUsers(), loadAudit()]);
      } else if (state.activeView === "sessions") {
        await loadSessions();
      } else if (state.activeView === "audit") {
        await loadAudit();
      } else if (state.activeView === "users") {
        await loadUsers();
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
        if (!session.current) {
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
  }

  function auditRow(event) {
    const meta = eventInfo(event.event);
    return `<tr>
      <td class="cell-nowrap">${formatDateTime(event.created_at)}</td>
      <td class="cell-strong">${escapeHtml(event.user_name || "—")}</td>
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
      const haystack = `${event.user_name || ""} ${meta.text} ${event.event || ""} ${event.ip || ""}`.toLowerCase();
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
    el.usersBody.innerHTML = state.users
      .map((user) => `<tr>
        <td class="cell-strong">${escapeHtml(user.name)}</td>
        <td>${escapeHtml(user.display_name || "—")}</td>
        <td><span class="badge ${user.role === "admin" ? "badge-brand" : ""}">${escapeHtml(roleLabel(user.role))}</span></td>
        <td class="col-login cell-nowrap">${formatDateTime(user.created_at)}</td>
        <td>${Number(user.active_sessions) || 0}</td>
        <td class="col-action"><button type="button" class="btn-link" data-reset="${escapeHtml(user.id)}" data-name="${escapeHtml(user.name)}">重置口令</button></td>
      </tr>`)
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
          <select id="newUserRole" class="select-input"><option value="admin">管理员</option></select>
        </div>
        <div class="mfield">
          <label for="newUserPassword">初始口令</label>
          <input id="newUserPassword" class="text-input" type="password" autocomplete="new-password" placeholder="至少 8 位" />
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
          <input id="resetPassword" class="text-input" type="password" autocomplete="new-password" placeholder="至少 8 位" />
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
      const target = viewFromHash();
      showConsole(data.user, data.expires_at);
      switchView(target, { updateHash: true, replaceHash: true });
    } catch (error) {
      setLoginError(
        error.status === 401
          ? "账号或口令不正确，请重试。"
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

    el.auditSearch.addEventListener("input", () => {
      state.auditQuery = el.auditSearch.value;
      renderAudit();
    });
    el.auditEventFilter.addEventListener("change", () => {
      state.auditEvent = el.auditEventFilter.value;
      renderAudit();
    });
    el.auditExport.addEventListener("click", exportAuditCsv);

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
    el.createUser.addEventListener("click", openCreateUserModal);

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
  }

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
