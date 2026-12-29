(function () {
  "use strict";

  const tokenKey = "renamehub.session";
  const expiresKey = "renamehub.session.expires";
  const rememberKey = "renamehub.remembered-name";
  const apiBase = "/api/v1";
  const localWorkbenchUrl = "http://127.0.0.1:18420/#/workbench";
  const skipAutoWorkbench = new URLSearchParams(window.location.search).has("noauto");

  const viewMeta = {
    overview: { title: "概览", subtitle: "控制面运行状态与最近活动" },
    sessions: { title: "会话管理", subtitle: "当前未过期的管理员登录会话" },
    audit: { title: "审计日志", subtitle: "管理员登录、退出与会话终止记录" },
    users: { title: "用户", subtitle: "控制台已注册账号" },
    system: { title: "系统信息", subtitle: "控制面构建、运行环境与说明" },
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
    healthTimer: null,
    viewTimer: null,
    localAvailable: false,
  };

  function $(id) {
    return document.getElementById(id);
  }

  function cacheElements() {
    [
      "cpApp", "loginView", "consoleView", "loginForm", "name", "password",
      "remember",
      "togglePassword", "loginButton", "loginSpinner", "loginButtonText",
      "loginError", "loginErrorText", "loginHealth", "loginHealthText",
      "loginBuild", "consoleHealth", "consoleHealthText", "consoleBuild",
      "userAvatar", "userDisplay", "userRole", "logout", "pageTitle",
      "pageSubtitle", "openWorkbench", "workbenchHint", "kpiHealthDot",
      "kpiHealth", "kpiUptime", "kpiDb", "kpiSessions", "kpiUsers",
      "overviewAuditBody", "infoVersion", "infoBuild", "infoUptime",
      "infoExpires", "sessionsBody", "sessionsSummary", "refreshSessions",
      "auditBody", "auditSummary", "refreshAudit", "usersBody",
      "usersSummary", "sysVersion", "sysBuild", "sysUptime", "sysDb",
      "sysTtl", "navSessionCount",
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

  function roleLabel(role) {
    if (role === "admin") return "管理员";
    return role || "—";
  }

  function eventLabel(event) {
    switch (event) {
      case "login_success":
        return { text: "登录成功", className: "badge-success" };
      case "login_failed":
        return { text: "登录失败", className: "badge-danger" };
      case "logout":
        return { text: "退出登录", className: "badge" };
      case "session_revoked":
        return { text: "终止会话", className: "badge-warning" };
      default:
        return { text: event || "—", className: "badge" };
    }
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

  function readSession() {
    try {
      state.token = sessionStorage.getItem(tokenKey) || "";
      state.expiresAt = sessionStorage.getItem(expiresKey) || "";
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
        sessionStorage.setItem(tokenKey, state.token);
        sessionStorage.setItem(expiresKey, state.expiresAt);
      } else {
        sessionStorage.removeItem(tokenKey);
        sessionStorage.removeItem(expiresKey);
      }
    } catch (error) {
      // Session storage may be unavailable in hardened browsers.
    }
  }

  function setHealthPill(pill, text, dataState) {
    if (!pill) return;
    pill.dataset.state = dataState;
    const label = text || pill.querySelector("span:last-child");
    if (label && typeof text === "string") {
      const textNode = pill.querySelector("span:last-child");
      if (textNode) textNode.textContent = text;
    }
  }

  function updateHealthUI(health, online) {
    const dataState = online ? "online" : "offline";
    const text = online ? "控制面在线" : "控制面离线";
    setHealthPill(el.loginHealth, text, dataState);
    setHealthPill(el.consoleHealth, text, dataState);
    if (online && health) {
      const build = `${health.version || "—"} · ${health.build_id || "—"}`;
      el.loginBuild.textContent = build;
      el.consoleBuild.textContent = build;
      el.kpiHealth.textContent = "在线";
      el.kpiHealthDot.className = "status-dot is-online";
      el.kpiUptime.textContent = `已运行 ${formatUptime(health.uptime_s)}`;
      el.infoVersion.textContent = health.version || "—";
      el.infoBuild.textContent = health.build_id || "—";
      el.infoUptime.textContent = formatUptime(health.uptime_s);
      el.sysVersion.textContent = health.version || "—";
      el.sysBuild.textContent = health.build_id || "—";
      el.sysUptime.textContent = formatUptime(health.uptime_s);
      el.sysDb.textContent = health.db === "ok" ? "正常" : "异常";
      el.kpiDb.textContent = health.db === "ok" ? "正常" : "异常";
    } else {
      el.kpiHealth.textContent = "离线";
      el.kpiHealthDot.className = "status-dot is-offline";
      el.kpiUptime.textContent = "无法连接控制面";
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

  function showLogin() {
    state.user = null;
    el.consoleView.hidden = true;
    el.loginView.hidden = false;
    stopTimers();
    document.title = "RenameHub 控制台 · 北京大学";
    if (!el.name.value) {
      el.name.focus();
    } else {
      el.password.focus();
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
    switchView("overview");
    startTimers();
    void loadHealth();
    void probeLocalWorkbench();
    void maybeEnterWorkbench();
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

  function switchView(view) {
    if (!viewMeta[view]) view = "overview";
    state.activeView = view;
    document.querySelectorAll(".cp-nav-item").forEach((item) => {
      item.classList.toggle("is-active", item.dataset.view === view);
    });
    document.querySelectorAll(".cp-view").forEach((section) => {
      section.hidden = section.id !== `view-${view}`;
    });
    el.pageTitle.textContent = viewMeta[view].title;
    el.pageSubtitle.textContent = viewMeta[view].subtitle;
    document.title = `${viewMeta[view].title} · RenameHub 控制台`;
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
    } catch (error) {
      handleApiError(error);
    }
  }

  function handleApiError(error) {
    if (error && error.status === 401) {
      writeSession("", "");
      showLogin();
      setLoginError("会话已失效，请重新登录。");
      return;
    }
    console.error(error);
  }

  async function loadSessions() {
    const data = await api("/sessions");
    state.sessions = data.sessions || [];
    renderSessions();
    const activeCount = state.sessions.length;
    el.kpiSessions.textContent = String(activeCount);
    el.navSessionCount.textContent = String(activeCount);
    el.navSessionCount.hidden = activeCount === 0;
    el.sessionsSummary.textContent = `共 ${activeCount} 个活跃会话`;
  }

  function renderSessions() {
    if (state.sessions.length === 0) {
      el.sessionsBody.innerHTML = '<tr><td class="empty-cell" colspan="7">当前没有活跃会话</td></tr>';
      return;
    }
    el.sessionsBody.innerHTML = state.sessions
      .map((session) => {
        const current = session.current
          ? '<span class="badge badge-success">当前会话</span>'
          : '<span class="badge">活跃</span>';
        const action = session.current
          ? '<span class="cell-muted">—</span>'
          : `<button type="button" class="btn-link-danger" data-revoke="${escapeHtml(session.id)}">终止</button>`;
        return `<tr>
          <td class="cell-strong">${escapeHtml(session.display_name || session.user_name)}<span class="cell-muted">（${escapeHtml(session.user_name)}）</span></td>
          <td>${escapeHtml(roleLabel(session.role))}</td>
          <td class="cell-nowrap">${formatDateTime(session.created_at)}</td>
          <td class="cell-nowrap">${formatDateTime(session.last_seen_at)}</td>
          <td class="cell-nowrap">${formatDateTime(session.expires_at)}</td>
          <td>${current}</td>
          <td class="col-action">${action}</td>
        </tr>`;
      })
      .join("");
  }

  async function loadAudit() {
    const data = await api("/audit?limit=100");
    state.events = data.events || [];
    renderAudit();
    el.auditSummary.textContent = `最近 ${state.events.length} 条记录`;
  }

  function auditRow(event) {
    const meta = eventLabel(event.event);
    return `<tr>
      <td class="cell-nowrap">${formatDateTime(event.created_at)}</td>
      <td class="cell-strong">${escapeHtml(event.user_name || "—")}</td>
      <td><span class="badge ${meta.className}">${meta.text}</span></td>
      <td class="cell-nowrap">${escapeHtml(event.ip || "—")}</td>
    </tr>`;
  }

  function renderAudit() {
    const rows = state.events.slice(0, 5);
    el.overviewAuditBody.innerHTML = rows.length
      ? rows.map(auditRow).join("")
      : '<tr><td class="empty-cell" colspan="4">暂无登录记录</td></tr>';
    el.auditBody.innerHTML = state.events.length
      ? state.events.map(auditRow).join("")
      : '<tr><td class="empty-cell" colspan="4">暂无审计记录</td></tr>';
  }

  async function loadUsers() {
    const data = await api("/users");
    state.users = data.users || [];
    renderUsers();
    el.kpiUsers.textContent = String(state.users.length);
    el.usersSummary.textContent = `共 ${state.users.length} 个账号`;
  }

  function renderUsers() {
    if (state.users.length === 0) {
      el.usersBody.innerHTML = '<tr><td class="empty-cell" colspan="5">暂无账号</td></tr>';
      return;
    }
    el.usersBody.innerHTML = state.users
      .map((user) => `<tr>
        <td class="cell-strong">${escapeHtml(user.name)}</td>
        <td>${escapeHtml(user.display_name || "—")}</td>
        <td><span class="badge ${user.role === "admin" ? "badge-brand" : ""}">${escapeHtml(roleLabel(user.role))}</span></td>
        <td class="cell-nowrap">${formatDateTime(user.created_at)}</td>
        <td>${Number(user.active_sessions) || 0}</td>
      </tr>`)
      .join("");
  }

  async function revokeSession(id) {
    if (!window.confirm("确定终止该会话？对应浏览器将立即退出登录。")) {
      return;
    }
    try {
      await api(`/sessions/${encodeURIComponent(id)}`, { method: "DELETE" });
      await Promise.all([loadSessions(), loadAudit()]);
    } catch (error) {
      if (error.status === 401) {
        handleApiError(error);
        return;
      }
      window.alert(error.message || "终止会话失败");
    }
  }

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
          ? "已检测到本机 RenameHub 工作台。若未自动跳转，请点击右上角“本机工作台”。"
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

  async function maybeEnterWorkbench() {
    if (skipAutoWorkbench) return;
    const available = await probeLocalHub();
    if (!available) return;
    try {
      if (sessionStorage.getItem("renamehub.autoWorkbench") === "1") {
        return;
      }
      sessionStorage.setItem("renamehub.autoWorkbench", "1");
      window.location.assign(localWorkbenchUrl);
    } catch (error) {
      // Navigation blocked; the workbench button remains available.
    }
  }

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
        // Local storage may be unavailable in hardened browsers.
      }
      try {
        sessionStorage.removeItem("renamehub.autoWorkbench");
      } catch (error) {
        // Ignore storage errors.
      }
      el.password.value = "";
      showConsole(data.user, data.expires_at);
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
    try {
      sessionStorage.removeItem("renamehub.autoWorkbench");
    } catch (error) {
      // Ignore storage errors.
    }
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
    document.querySelectorAll(".cp-nav-item").forEach((item) => {
      item.addEventListener("click", () => switchView(item.dataset.view));
    });
    document.querySelectorAll("[data-goto]").forEach((button) => {
      button.addEventListener("click", () => switchView(button.dataset.goto));
    });
    el.refreshSessions.addEventListener("click", () => {
      void loadSessions().catch(handleApiError);
    });
    el.refreshAudit.addEventListener("click", () => {
      void loadAudit().catch(handleApiError);
    });
    el.sessionsBody.addEventListener("click", (event) => {
      const target = event.target.closest("[data-revoke]");
      if (target) {
        void revokeSession(target.dataset.revoke);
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
      // Local storage may be unavailable in hardened browsers.
    }
    void loadHealth();
    setInterval(() => {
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
