"use strict";

const tokenKey = "renamehub.session";
const apiBase = "/api/v1";

const elements = {
  health: document.getElementById("health"),
  build: document.getElementById("build"),
  loginPanel: document.getElementById("loginPanel"),
  sessionPanel: document.getElementById("sessionPanel"),
  loginForm: document.getElementById("loginForm"),
  name: document.getElementById("name"),
  password: document.getElementById("password"),
  logout: document.getElementById("logout"),
  who: document.getElementById("who"),
  output: document.getElementById("output"),
};

function log(value) {
  elements.output.textContent =
    typeof value === "string" ? value : JSON.stringify(value, null, 2);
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
  const response = await fetch(apiBase + path, { ...options, headers });
  const body = await response.json();
  if (!response.ok || !body.ok) {
    const detail = body.message || `HTTP ${response.status}`;
    throw new Error(body.code ? `${body.code}: ${detail}` : detail);
  }
  return body.data;
}

function showSession(user) {
  elements.loginPanel.hidden = true;
  elements.sessionPanel.hidden = false;
  elements.who.textContent = `${user.display_name || user.name}（${user.name} / ${user.role}）`;
}

function showLogin() {
  elements.loginPanel.hidden = false;
  elements.sessionPanel.hidden = true;
}

async function refreshSession() {
  const token = sessionStorage.getItem(tokenKey);
  if (!token) {
    showLogin();
    return;
  }
  try {
    const user = await api("/auth/me");
    showSession(user);
  } catch (error) {
    sessionStorage.removeItem(tokenKey);
    showLogin();
    log(String(error.message || error));
  }
}

async function loadHealth() {
  try {
    const response = await fetch(apiBase + "/health");
    const body = await response.json();
    if (!response.ok || !body.ok) {
      elements.health.textContent = body.message || "控制面不可用";
      return;
    }
    elements.health.textContent = `控制面在线 · db ${body.data.db}`;
    elements.build.textContent = `版本 ${body.data.version} · build ${body.data.build_id}`;
  } catch (error) {
    elements.health.textContent = "控制面不可用";
    log(String(error.message || error));
  }
}

elements.loginForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  try {
    const data = await api("/auth/login", {
      method: "POST",
      body: JSON.stringify({
        name: elements.name.value,
        pass: elements.password.value,
      }),
    });
    sessionStorage.setItem(tokenKey, data.token);
    elements.password.value = "";
    showSession(data.user);
    log({
      message: "登录成功",
      user: data.user,
      expires_at: data.expires_at,
    });
  } catch (error) {
    log(String(error.message || error));
  }
});

elements.logout.addEventListener("click", async () => {
  try {
    await api("/auth/logout", { method: "POST", body: "{}" });
  } catch (error) {
    log(String(error.message || error));
  }
  sessionStorage.removeItem(tokenKey);
  showLogin();
  log("已退出登录");
});

loadHealth();
refreshSession();
