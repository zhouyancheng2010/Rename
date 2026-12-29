"use strict";

(function () {
  const tokenKey = "renamehub.session";
  const expiresKey = "renamehub.session.expires";
  const apiBase = "/api/v1";
  const localWorkbenchUrl = "http://127.0.0.1:18420/#/workbench";
  const skipAutoWorkbench = new URLSearchParams(window.location.search).has("noauto");

  const el = {
    cpApp: document.getElementById("cpApp"),
    brandVersion: document.getElementById("brandVersion"),
    topHealth: document.getElementById("topHealth"),
    healthText: document.getElementById("healthText"),
    topBuild: document.getElementById("topBuild"),
    loginView: document.getElementById("loginView"),
    consoleView: document.getElementById("consoleView"),
    loginError: document.getElementById("loginError"),
    loginErrorText: document.getElementById("loginErrorText"),
    loginForm: document.getElementById("loginForm"),
    name: document.getElementById("name"),
    password: document.getElementById("password"),
    togglePassword: document.getElementById("togglePassword"),
    loginButton: document.getElementById("loginButton"),
    loginButtonText: document.getElementById("loginButtonText"),
    loginSpinner: document.getElementById("loginSpinner"),
    welcomeTitle: document.getElementById("welcomeTitle"),
    welcomeSub: document.getElementById("welcomeSub"),
    userAvatar: document.getElementById("userAvatar"),
    userDisplay: document.getElementById("userDisplay"),
    userRole: document.getElementById("userRole"),
    consoleUser: document.getElementById("consoleUser"),
    logout: document.getElementById("logout"),
    workbenchHint: document.getElementById("workbenchHint"),
    statHealth: document.getElementById("statHealth"),
    statHealthDot: document.getElementById("statHealthDot"),
    statUptime: document.getElementById("statUptime"),
    statDb: document.getElementById("statDb"),
    statVersion: document.getElementById("statVersion"),
    statBuild: document.getElementById("statBuild"),
    statRole: document.getElementById("statRole"),
    statExpires: document.getElementById("statExpires"),
    infoName: document.getElementById("infoName"),
    infoDisplay: document.getElementById("infoDisplay"),
    infoRole: document.getElementById("infoRole"),
    infoExpires: document.getElementById("infoExpires"),
    footBuild: document.getElementById("footBuild"),
  };

  class ApiError extends Error {
    constructor(code, message, status) {
      super(message || code);
      this.name = "ApiError";
      this.code = code || "request_failed";
      this.status = status || 0;
    }
  }

  async function api(path, options = {}) {
    const headers = new Headers(options.headers || {});
    if (options.body && !headers.has("Content-Type")) {
      headers.set("Content-Type", "application/json");
    }
    const token = sessionStorage.getItem(tokenKey);
    if (token) {
      headers.set("Authorization", `Bearer ${token}`);
    }

    let response;
    try {
      response = await fetch(apiBase + path, { ...options, headers });
    } catch {
      throw new ApiError("network_error", "无法连接控制面，请确认服务正在运行。", 0);
    }

    let body;
    try {
      body = await response.json();
    } catch {
      throw new ApiError("invalid_response", "控制面返回了无法解析的响应。", response.status);
    }
    if (!response.ok || !body || body.ok !== true) {
      throw new ApiError(
        (body && body.code) || "request_failed",
        (body && body.message) || `HTTP ${response.status}`,
        response.status,
      );
    }
    return body.data;
  }

  function roleLabel(role) {
    switch (role) {
      case "admin":
        return "管理员";
      case "qs":
        return "质量审核";
      case "dev":
        return "开发者";
      default:
        return role || "成员";
    }
  }

  function formatDate(value) {
    if (!value) {
      return "—";
    }
    const date = new Date(value);
    if (Number.isNaN(date.getTime())) {
      return "—";
    }
    return new Intl.DateTimeFormat("zh-CN", {
      year: "numeric",
      month: "2-digit",
      day: "2-digit",
      hour: "2-digit",
      minute: "2-digit",
      hour12: false,
    }).format(date);
  }

  function formatUptime(seconds) {
    const total = Math.max(0, Number(seconds) || 0);
    if (total < 60) {
      return `${Math.floor(total)} 秒`;
    }
    if (total < 3600) {
      return `${Math.floor(total / 60)} 分钟`;
    }
    const hours = Math.floor(total / 3600);
    const minutes = Math.floor((total % 3600) / 60);
    if (hours < 24) {
      return minutes > 0 ? `${hours} 小时 ${minutes} 分钟` : `${hours} 小时`;
    }
    const days = Math.floor(hours / 24);
    const restHours = hours % 24;
    return restHours > 0 ? `${days} 天 ${restHours} 小时` : `${days} 天`;
  }

  function todayLabel() {
    return new Intl.DateTimeFormat("zh-CN", {
      year: "numeric",
      month: "long",
      day: "numeric",
      weekday: "long",
    }).format(new Date());
  }

  function setHealth(health, failed) {
    const online = Boolean(health && health.status === "ok");
    el.topHealth.dataset.state = online ? "online" : failed ? "offline" : "checking";
    el.healthText.textContent = online ? "控制面在线" : failed ? "控制面离线" : "正在检查控制面";

    if (online) {
      const version = health.version || "—";
      const build = health.build_id || "—";
      el.brandVersion.textContent = `v${version}`;
      el.topBuild.textContent = `v${version} · ${build}`;
      el.statHealth.textContent = "在线";
      el.statHealthDot.className = "status-dot is-online";
      el.statDb.textContent = health.db === "ok" ? "正常" : health.db || "未知";
      el.statVersion.textContent = `v${version}`;
      el.statBuild.textContent = `build ${build}`;
      el.statUptime.textContent = `已运行 ${formatUptime(health.uptime_s)}`;
      el.footBuild.textContent = `v${version} · ${build}`;
      return;
    }

    el.topBuild.textContent = "控制面不可用";
    el.statHealth.textContent = failed ? "离线" : "检查中";
    el.statHealthDot.className = failed ? "status-dot is-offline" : "status-dot";
    el.statDb.textContent = failed ? "不可用" : "—";
    el.statUptime.textContent = failed ? "无法获取运行状态" : "—";
    el.footBuild.textContent = "控制面不可用";
  }

  async function loadHealth() {
    try {
      const health = await api("/health");
      setHealth(health, false);
    } catch {
      setHealth(null, true);
    }
  }

  function showLoginError(message) {
    el.loginErrorText.textContent = message;
    el.loginError.hidden = false;
  }

  function clearLoginError() {
    el.loginError.hidden = true;
    el.loginErrorText.textContent = "";
  }

  function setLoading(loading) {
    el.loginButton.disabled = loading;
    el.loginSpinner.hidden = !loading;
    el.loginButtonText.textContent = loading ? "正在登录…" : "登录控制台";
  }

  function showLogin() {
    el.cpApp.classList.remove("is-console");
    el.consoleUser.hidden = true;
    el.consoleView.hidden = true;
    el.loginView.hidden = false;
    window.requestAnimationFrame(() => {
      if (el.name && !el.name.value) {
        el.name.focus();
      }
    });
  }

  function showConsole(user, expiresAt) {
    const displayName = user.display_name || user.name || "管理员";
    const role = roleLabel(user.role);
    const expires = expiresAt || sessionStorage.getItem(expiresKey) || "";

    el.welcomeTitle.textContent = `欢迎回来，${displayName}`;
    el.welcomeSub.textContent = `${todayLabel()} · 控制面运行正常，当前会话已认证`;
    el.userAvatar.textContent = (displayName || "A").trim().slice(0, 1).toUpperCase();
    el.userDisplay.textContent = displayName;
    el.userRole.textContent = `${user.name || "—"} · ${role}`;

    el.statRole.textContent = role;
    el.statExpires.textContent = expires ? `到期 ${formatDate(expires)}` : "会话有效期内";
    el.infoName.textContent = user.name || "—";
    el.infoDisplay.textContent = displayName;
    el.infoRole.textContent = `${role}（${user.role || "—"}）`;
    el.infoExpires.textContent = formatDate(expires);

    el.loginView.hidden = true;
    el.consoleUser.hidden = false;
    el.consoleView.hidden = false;
    el.cpApp.classList.add("is-console");
    loadHealth();
    void maybeEnterWorkbench();
  }

  function probeLocalHubWithFetch() {
    return new Promise((resolve) => {
      const controller = new AbortController();
      const timer = window.setTimeout(() => {
        controller.abort();
        resolve(false);
      }, 1400);
      fetch("http://127.0.0.1:18420/api/v1/health", {
        mode: "no-cors",
        cache: "no-store",
        signal: controller.signal,
      })
        .then(() => {
          window.clearTimeout(timer);
          resolve(true);
        })
        .catch(() => {
          window.clearTimeout(timer);
          resolve(false);
        });
    });
  }

  function probeLocalHubWithImage() {
    return new Promise((resolve) => {
      const image = new Image();
      const timer = window.setTimeout(() => resolve(false), 1400);
      image.onload = () => {
        window.clearTimeout(timer);
        resolve(true);
      };
      image.onerror = () => {
        window.clearTimeout(timer);
        resolve(false);
      };
      image.src = `http://127.0.0.1:18420/assets/favicon.svg?probe=${Date.now()}`;
    });
  }

  async function probeLocalHub() {
    if (await probeLocalHubWithFetch()) {
      return true;
    }
    return probeLocalHubWithImage();
  }

  async function maybeEnterWorkbench() {
    const available = await probeLocalHub();
    if (el.workbenchHint) {
      el.workbenchHint.classList.toggle("is-local", available);
      const text = el.workbenchHint.querySelector("span");
      if (text) {
        text.textContent = available
          ? "已检测到本机 RenameHub 工作台。若未自动跳转，请点击右上角“进入本机工作台”。"
          : "未检测到本机工作台（127.0.0.1:18420）。请先启动 RenameHub 桌面端或本机服务，再点击“进入本机工作台”。";
      }
    }
    if (!available) {
      return;
    }
    if (skipAutoWorkbench) {
      return;
    }
    try {
      if (sessionStorage.getItem("renamehub.autoWorkbench") === "1") {
        return;
      }
      sessionStorage.setItem("renamehub.autoWorkbench", "1");
      window.location.assign(localWorkbenchUrl);
    } catch {
      // If navigation is blocked, the visible workbench button remains available.
    }
  }

  async function refreshSession() {
    const token = sessionStorage.getItem(tokenKey);
    if (!token) {
      showLogin();
      return;
    }
    try {
      const user = await api("/auth/me");
      showConsole(user, sessionStorage.getItem(expiresKey));
    } catch (error) {
      sessionStorage.removeItem(tokenKey);
      sessionStorage.removeItem(expiresKey);
      showLogin();
      if (error instanceof ApiError && error.code === "unauthorized") {
        showLoginError("会话已过期，请重新登录。");
      }
    }
  }

  function mapLoginError(error) {
    if (!(error instanceof ApiError)) {
      return "登录失败，请稍后重试。";
    }
    switch (error.code) {
      case "invalid_credentials":
        return "账号或口令不正确，请重新输入。";
      case "invalid_json":
        return "登录请求无效，请刷新页面后重试。";
      case "unauthorized":
        return "会话已失效，请重新登录。";
      case "db_unavailable":
        return "数据库暂不可用，请稍后重试。";
      case "network_error":
        return "无法连接控制面，请确认服务正在运行。";
      case "internal_error":
        return "控制面暂时无法完成登录，请稍后重试。";
      default:
        return error.message || "登录失败，请稍后重试。";
    }
  }

  el.loginForm.addEventListener("submit", async (event) => {
    event.preventDefault();
    clearLoginError();
    const name = el.name.value.trim();
    const password = el.password.value;
    if (!name || !password) {
      showLoginError("请输入账号和口令。");
      (name ? el.password : el.name).focus();
      return;
    }
    setLoading(true);
    try {
      const data = await api("/auth/login", {
        method: "POST",
        body: JSON.stringify({ name, pass: password }),
      });
      sessionStorage.setItem(tokenKey, data.token);
      if (data.expires_at) {
        sessionStorage.setItem(expiresKey, data.expires_at);
      }
      el.password.value = "";
      showConsole(data.user, data.expires_at);
    } catch (error) {
      showLoginError(mapLoginError(error));
      el.password.select();
    } finally {
      setLoading(false);
    }
  });

  el.logout.addEventListener("click", async () => {
    el.logout.disabled = true;
    try {
      await api("/auth/logout", { method: "POST", body: "{}" });
    } catch {
      // The local session is cleared even if the server session already expired.
    } finally {
      sessionStorage.removeItem(tokenKey);
      sessionStorage.removeItem(expiresKey);
      el.logout.disabled = false;
      el.password.value = "";
      clearLoginError();
      showLogin();
      loadHealth();
    }
  });

  el.togglePassword.addEventListener("click", () => {
    const showing = el.password.type === "text";
    el.password.type = showing ? "password" : "text";
    el.togglePassword.dataset.visible = showing ? "false" : "true";
    const label = showing ? "显示口令" : "隐藏口令";
    el.togglePassword.setAttribute("aria-label", label);
    el.togglePassword.setAttribute("title", label);
    el.password.focus();
  });

  el.name.addEventListener("input", clearLoginError);
  el.password.addEventListener("input", clearLoginError);

  loadHealth();
  refreshSession();
  window.setInterval(() => {
    if (!document.hidden) {
      loadHealth();
    }
  }, 15000);
})();
