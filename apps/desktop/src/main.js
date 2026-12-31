"use strict";

const {
  app,
  BrowserWindow,
  dialog,
  Menu,
  Tray,
  ipcMain,
  nativeImage,
  shell,
} = require("electron");
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const http = require("node:http");
const path = require("node:path");
const { pathToFileURL } = require("node:url");
const {
  SERVICE_NAME,
  detectElevated,
  getServiceStatus,
  resolveServicePaths,
  runServiceAction,
} = require("./service-control");

const APP_NAME = "RenameHub";
const APP_ID = "com.renamehub.desktop";
const DEFAULT_HUB_PORT = 18420;
const DEFAULT_HUB_HOST = "127.0.0.1";
const LAN_CONFIG_FILE = "lan-access.json";
const LAN_STATE_FILE = "lan-access-state.json";
const LAN_ENV_TRUTHY = new Set(["1", "true", "on", "yes"]);
const LAN_ENV_FALSY = new Set(["0", "false", "off", "no"]);
const isE2E = process.env.RENAMEHUB_E2E === "1";
const isE2EHooks = process.env.RENAMEHUB_E2E_HOOKS === "1";
const explicitUrl = (process.env.RENAMEHUB_URL || "").trim().replace(/\/+$/, "");
const hubPort = parsePort(process.env.RENAMEHUB_HUB_PORT, DEFAULT_HUB_PORT);
let hubUrl = explicitUrl || `http://${DEFAULT_HUB_HOST}:${hubPort}`;

let mainWindow = null;
let tray = null;
let ownedHub = null;
let isQuitting = false;
let lastHubSpawnError = null;
let lanAccessState = {
  requested: false,
  confirmed: false,
  source: "default",
  bindAddress: "",
  effectiveHost: DEFAULT_HUB_HOST,
  mode: "loopback",
  authRequired: false,
  tls: "none",
  tlsProxy: false,
  fallback: false,
  fallbackReason: "",
  reason: "default-loopback",
  attached: false,
};
let lanPollTimer = null;
let lanPollSnapshot = { mode: "loopback", bindAddress: "" };
let trayCreated = false;
let trayClickCount = 0;
let trayDoubleClickCount = 0;
let elevatedPromise = null;

app.setName(APP_NAME);
app.setAppUserModelId(APP_ID);
if (process.env.RENAMEHUB_USER_DATA) {
  app.setPath("userData", path.resolve(process.env.RENAMEHUB_USER_DATA));
}

function parsePort(value, fallback) {
  const parsed = Number.parseInt(value || "", 10);
  if (Number.isInteger(parsed) && parsed > 0 && parsed < 65536) {
    return parsed;
  }
  return fallback;
}

function normalizeHost(value) {
  return String(value || "").trim();
}

function isLoopbackHost(host) {
  const value = normalizeHost(host).toLowerCase();
  if (value === "localhost" || value === "::1") {
    return true;
  }
  return /^127\.\d{1,3}\.\d{1,3}\.\d{1,3}$/.test(value);
}

function isValidLanBindAddress(host) {
  const value = normalizeHost(host);
  if (!value || isLoopbackHost(value)) {
    return false;
  }
  if (!/^\d{1,3}(\.\d{1,3}){3}$/.test(value)) {
    return false;
  }
  return value.split(".").every((part) => {
    const parsed = Number.parseInt(part, 10);
    return Number.isInteger(parsed) && parsed >= 0 && parsed <= 255;
  });
}

// LAN access is an explicit, default-off opt-in. The desktop app only passes a
// non-loopback --host to the Local Hub when the per-user config (or the
// RENAMEHUB_LAN_* environment pair) explicitly enables and confirms it. The
// Hub itself currently accepts loopback hosts only; see packaging/windows/LAN-ACCESS.md.
function resolveLanAccess() {
  const configPath = path.join(app.getPath("userData"), LAN_CONFIG_FILE);
  const envAccess = String(process.env.RENAMEHUB_LAN_ACCESS || "").trim().toLowerCase();
  const envConfirm = String(process.env.RENAMEHUB_LAN_CONFIRM || "").trim().toLowerCase();
  const envBind = normalizeHost(process.env.RENAMEHUB_LAN_BIND);
  let configPresent = false;
  let configData = null;
  let configError = "";
  if (fs.existsSync(configPath)) {
    configPresent = true;
    try {
      configData = JSON.parse(fs.readFileSync(configPath, "utf8"));
    } catch (error) {
      configError = error.message;
    }
  }
  let requested = false;
  let confirmed = false;
  let bindAddress = "";
  let requireAuthentication = false;
  let source = "default";
  let configEnabled = false;
  let envAccessMode = "";
  if (LAN_ENV_FALSY.has(envAccess)) {
    source = "env-disabled";
    envAccessMode = "disabled";
  } else if (LAN_ENV_TRUTHY.has(envAccess)) {
    requested = true;
    confirmed = LAN_ENV_TRUTHY.has(envConfirm);
    bindAddress = envBind;
    requireAuthentication = true;
    source = "env";
    envAccessMode = "enabled";
  } else if (configPresent && configData && typeof configData === "object") {
    requested = configData.enabled === true;
    configEnabled = requested;
    confirmed = configData.confirmed === true;
    bindAddress = normalizeHost(configData.bindAddress);
    requireAuthentication = configData.requireAuthentication === true;
    source = "config";
    if (configData.requireAuthentication !== true) {
      configError = configError || "config requireAuthentication must be true";
      confirmed = false;
    }
  } else if (configPresent && configError) {
    source = "config-invalid";
  }
  const resolved = {
    requested,
    confirmed,
    bindAddress,
    requireAuthentication,
    source,
    configEnabled,
    envAccessMode,
    configPath,
    configPresent,
    configError,
    host: DEFAULT_HUB_HOST,
    connectHost: DEFAULT_HUB_HOST,
    reason: "default-loopback",
  };
  if (!requested) {
    return resolved;
  }
  if (!confirmed) {
    resolved.reason = "unconfirmed";
    return resolved;
  }
  if (!isValidLanBindAddress(bindAddress)) {
    resolved.reason = "invalid-bind-address";
    return resolved;
  }
  resolved.host = bindAddress;
  // Binding 0.0.0.0 still accepts loopback connections; a specific LAN address
  // requires the desktop app to connect through that address.
  resolved.connectHost = bindAddress === "0.0.0.0" ? DEFAULT_HUB_HOST : bindAddress;
  resolved.reason = "enabled";
  return resolved;
}

function writeLanAccessState() {
  try {
    const statePath = path.join(app.getPath("userData"), LAN_STATE_FILE);
    const payload = { ...lanAccessState, updatedAt: new Date().toISOString() };
    fs.writeFileSync(statePath, `${JSON.stringify(payload, null, 2)}\n`, "utf8");
  } catch (error) {
    log(`could not write LAN access state: ${error.message}`);
  }
}

function applyLanAccess(resolved, attached) {
  lanAccessState = {
    requested: resolved.requested,
    confirmed: resolved.confirmed,
    source: resolved.source,
    bindAddress: resolved.lan ? resolved.bindAddress : "",
    effectiveHost: resolved.lan ? resolved.bindAddress : DEFAULT_HUB_HOST,
    mode: resolved.lan ? "lan" : "loopback",
    authRequired: Boolean(resolved.lan),
    tls: "none",
    tlsProxy: false,
    fallback: false,
    fallbackReason: "",
    reason: attached ? "attached-existing-hub" : resolved.reason,
    attached: Boolean(attached),
    configPath: resolved.configPath,
    configPresent: resolved.configPresent,
    configError: resolved.configError || "",
  };
  if (attached) {
    if (resolved.requested) {
      log(
        "LAN access requested, but an existing Local Hub was attached; the desktop app does not control its bind address",
      );
    } else {
      log("LAN access: disabled (loopback only)");
    }
  } else if (!resolved.lan) {
    if (resolved.requested) {
      log(
        `LAN access requested via ${resolved.source} but refused (${resolved.reason}); staying on ${DEFAULT_HUB_HOST}`,
      );
    } else {
      log("LAN access: disabled (loopback only)");
    }
  } else {
    log(
      `LAN access ENABLED via ${resolved.source}: binding ${resolved.bindAddress}. Login is required. WARNING: LAN access is HTTP only (no TLS in this build); use only on a trusted network behind a firewall or a TLS reverse proxy.`,
    );
  }
  writeLanAccessState();
  refreshTrayMenu();
}

function getLanStatusLabel() {
  if (lanAccessState.attached) {
    return lanAccessState.mode === "lan"
      ? `局域网访问：已开启（由已运行的 Hub 决定，绑定 ${lanAccessState.bindAddress || "?"}）`
      : "局域网访问：由已运行的 Hub 决定（当前回环）";
  }
  if (lanAccessState.fallback) {
    return `局域网访问：已请求但回退到 ${DEFAULT_HUB_HOST}`;
  }
  if (lanAccessState.mode === "lan") {
    return `局域网访问：已开启（绑定 ${lanAccessState.bindAddress}，需登录）`;
  }
  if (lanAccessState.requested) {
    return "局域网访问：请求被拒绝（保持 127.0.0.1）";
  }
  return "局域网访问：已关闭（默认，仅 127.0.0.1）";
}

function readHubLanConfig(hubDataDir) {
  try {
    const configPath = path.join(hubDataDir, "lan-access.json");
    if (!fs.existsSync(configPath)) {
      return null;
    }
    const data = JSON.parse(fs.readFileSync(configPath, "utf8"));
    if (!data || typeof data !== "object") {
      return null;
    }
    const enabled =
      data.enabled === true &&
      data.confirmed === true &&
      data.requireAuthentication === true &&
      isValidLanBindAddress(data.bindAddress);
    return {
      enabled,
      bindAddress: normalizeHost(data.bindAddress),
      raw: data,
    };
  } catch (error) {
    log(`could not read Hub LAN config: ${error.message}`);
    return null;
  }
}

function connectHostForBind(bindAddress) {
  return bindAddress === "0.0.0.0" ? DEFAULT_HUB_HOST : bindAddress;
}

// Decides what to ask the Hub to bind. Explicit desktop config/environment
// wins; otherwise the Hub's own persisted opt-in (written by the Settings page
// or toggle-lan-access.ps1) is followed so a runtime toggle survives a restart.
function chooseDesiredLan(resolved, persisted) {
  if (resolved.requested && resolved.confirmed && resolved.reason === "enabled") {
    return {
      lan: true,
      bindAddress: resolved.bindAddress,
      connectHost: connectHostForBind(resolved.bindAddress),
      source: resolved.source,
      requested: true,
      confirmed: true,
      reason: "enabled",
    };
  }
  if (resolved.requested) {
    return {
      lan: false,
      bindAddress: "",
      connectHost: DEFAULT_HUB_HOST,
      source: resolved.source,
      requested: true,
      confirmed: resolved.confirmed,
      reason: resolved.reason,
    };
  }
  if (resolved.source === "env-disabled" || resolved.configPresent) {
    return {
      lan: false,
      bindAddress: "",
      connectHost: DEFAULT_HUB_HOST,
      source: resolved.source,
      requested: false,
      confirmed: false,
      reason: resolved.source === "env-disabled" ? "env-disabled" : "config-disabled",
    };
  }
  if (persisted && persisted.enabled) {
    return {
      lan: true,
      bindAddress: persisted.bindAddress,
      connectHost: connectHostForBind(persisted.bindAddress),
      source: "hub-persisted",
      requested: true,
      confirmed: true,
      reason: "persisted",
    };
  }
  return {
    lan: false,
    bindAddress: "",
    connectHost: DEFAULT_HUB_HOST,
    source: "default",
    requested: false,
    confirmed: false,
    reason: "default-loopback",
  };
}

function delay(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

function getRepoRoot() {
  return path.resolve(__dirname, "..", "..", "..");
}

function getIconPath(extension) {
  return path.join(__dirname, "..", "assets", `icon.${extension}`);
}

function getLogDir() {
  const dir = path.join(app.getPath("userData"), "logs");
  fs.mkdirSync(dir, { recursive: true });
  return dir;
}

function getHubLaunchInfo() {
  if (explicitUrl) {
    return null;
  }
  if (app.isPackaged) {
    const hubRoot = path.join(process.resourcesPath, "hub");
    return {
      exe: path.join(hubRoot, "rh-hub.exe"),
      webRoot: path.join(hubRoot, "web"),
      dataDir: path.resolve(
        process.env.RENAMEHUB_DATA_DIR || path.join(app.getPath("userData"), "data"),
      ),
      cwd: hubRoot,
    };
  }
  const repoRoot = getRepoRoot();
  return {
    exe: path.resolve(
      process.env.RENAMEHUB_HUB_EXE ||
        path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe"),
    ),
    webRoot: path.resolve(
      process.env.RENAMEHUB_WEB_ROOT || path.join(repoRoot, "build", "web"),
    ),
    dataDir: path.resolve(
      process.env.RENAMEHUB_DATA_DIR || path.join(repoRoot, "build", "dev-data"),
    ),
    cwd: repoRoot,
  };
}

function getDataDir() {
  const launchInfo = getHubLaunchInfo();
  if (launchInfo) {
    return launchInfo.dataDir;
  }
  return path.join(app.getPath("userData"), "data");
}

function getServicePaths() {
  return resolveServicePaths({
    isPackaged: app.isPackaged,
    resourcesPath: process.resourcesPath,
    repoRoot: getRepoRoot(),
    launchInfo: getHubLaunchInfo(),
    env: process.env,
  });
}

function isProcessElevated() {
  if (!elevatedPromise) {
    elevatedPromise = detectElevated().catch(() => false);
  }
  return elevatedPromise;
}

function registerServiceIpc() {
  ipcMain.handle("renamehub:service-status", async () => {
    try {
      const paths = getServicePaths();
      const status = await getServiceStatus({
        serviceName: SERVICE_NAME,
        rhServiceExe: paths.rhServiceExe,
      });
      return {
        ...status,
        isAdmin: await isProcessElevated(),
        paths,
      };
    } catch (error) {
      log(`service status failed: ${error.message}`);
      return {
        serviceName: SERVICE_NAME,
        installed: false,
        state: "unknown",
        pid: 0,
        hubHealthy: false,
        startType: "unknown",
        displayName: "",
        binaryPath: "",
        account: "",
        toolAvailable: false,
        checkedAt: new Date().toISOString(),
        error: error.message,
        isAdmin: false,
        paths: getServicePaths(),
      };
    }
  });
  ipcMain.handle("renamehub:service-action", async (_event, action, options) => {
    const requestedAction = typeof action === "string" ? action : "";
    const elevate = Boolean(options && options.elevate === true);
    const paths = getServicePaths();
    const isAdmin = await isProcessElevated();
    const result = await runServiceAction({
      action: requestedAction,
      elevated: elevate,
      isAdmin,
      serviceName: SERVICE_NAME,
      rhServiceExe: paths.rhServiceExe,
      hubExe: paths.hubExe,
      webRoot: paths.webRoot,
    });
    log(
      `service action=${requestedAction} elevate=${elevate} ok=${result.ok} code=${result.exitCode} errorCode=${result.errorCode}`,
    );
    if (result.ok && (requestedAction === "start" || requestedAction === "restart" || requestedAction === "repair")) {
      // Give the Hub a moment to come up, then refresh the tray LAN label.
      await delay(600);
      await syncHubLanState({ manageUrl: false }).catch(() => null);
    }
    return { ...result, isAdmin, paths };
  });
}

function log(message) {
  try {
    const line = `[${new Date().toISOString()}] ${message}\n`;
    fs.appendFileSync(path.join(getLogDir(), "desktop.log"), line);
  } catch {
    // Logging must never block startup.
  }
}

// `/api/v1/auth/status` is public in both modes, so it doubles as the readiness
// probe for loopback and LAN Hubs (LAN `/api/v1/health` requires a session).
function fetchHubAuthStatus(url, timeoutMs = 1500) {
  return new Promise((resolve) => {
    const request = http.get(`${url}/api/v1/auth/status`, { timeout: timeoutMs }, (response) => {
      let body = "";
      response.setEncoding("utf8");
      response.on("data", (chunk) => {
        body += chunk;
        if (body.length > 8192) {
          request.destroy();
        }
      });
      response.on("end", () => {
        try {
          const payload = JSON.parse(body);
          if (response.statusCode === 200 && payload.ok === true && payload.data) {
            resolve(payload.data);
            return;
          }
        } catch {
          // Fall through to null.
        }
        resolve(null);
      });
    });
    request.on("timeout", () => {
      request.destroy();
      resolve(null);
    });
    request.on("error", () => resolve(null));
  });
}

async function checkHealth(url) {
  const status = await fetchHubAuthStatus(url, 1500);
  if (status) {
    return true;
  }
  // Backward compatibility with older Hub builds that only expose /health.
  return new Promise((resolve) => {
    const request = http.get(`${url}/api/v1/health`, { timeout: 1500 }, (response) => {
      let body = "";
      response.setEncoding("utf8");
      response.on("data", (chunk) => {
        body += chunk;
        if (body.length > 4096) {
          request.destroy();
        }
      });
      response.on("end", () => {
        try {
          const payload = JSON.parse(body);
          resolve(response.statusCode === 200 && payload.ok === true);
        } catch {
          resolve(false);
        }
      });
    });
    request.on("timeout", () => {
      request.destroy();
      resolve(false);
    });
    request.on("error", () => resolve(false));
  });
}

function stopOwnedHub() {
  if (!ownedHub) {
    return;
  }
  const child = ownedHub;
  ownedHub = null;
  if (child.exitCode === null && child.signalCode === null) {
    log(`stopping Local Hub child pid=${child.pid}`);
    try {
      child.kill();
    } catch (error) {
      log(`failed to stop Local Hub: ${error.message}`);
    }
  }
}

function extractSelectionFile(argv) {
  const list = Array.isArray(argv) ? argv : [];
  for (let index = 0; index < list.length; index += 1) {
    const argument = String(list[index] || "");
    if (argument === "--selection-file" && list[index + 1]) {
      return String(list[index + 1]);
    }
    if (argument.startsWith("--selection-file=")) {
      return argument.slice("--selection-file=".length);
    }
  }
  return "";
}

function readSelectionPaths(filePath) {
  if (!filePath) {
    return [];
  }
  try {
    const text = fs.readFileSync(filePath, "utf8");
    try {
      fs.unlinkSync(filePath);
    } catch {
      // The temp file is best-effort cleanup.
    }
    const parsed = JSON.parse(text);
    if (!Array.isArray(parsed)) {
      return [];
    }
    return parsed
      .filter((entry) => typeof entry === "string" && entry.trim().length > 0)
      .map((entry) => entry.trim())
      .slice(0, 1000);
  } catch (error) {
    log(`could not read selection file: ${error.message}`);
    return [];
  }
}

function fetchHubToken() {
  return new Promise((resolve) => {
    const request = http.get(`${hubUrl}/`, { timeout: 1500 }, (response) => {
      let body = "";
      response.setEncoding("utf8");
      response.on("data", (chunk) => {
        body += chunk;
        if (body.length > 8192) {
          request.destroy();
        }
      });
      response.on("end", () => {
        const match = /name="rh-token" content="([0-9a-f]+)"/.exec(body);
        resolve(match ? match[1] : "");
      });
    });
    request.on("timeout", () => {
      request.destroy();
      resolve("");
    });
    request.on("error", () => resolve(""));
  });
}

async function pushSelectionToHub(paths) {
  if (!Array.isArray(paths) || paths.length === 0) {
    return false;
  }
  try {
    const payload = JSON.stringify({ paths });
    const target = new URL(`${hubUrl}/api/v1/selection`);
    const headers = {
      "Content-Type": "application/json",
      "Content-Length": Buffer.byteLength(payload),
      Origin: hubUrl,
    };
    if (lanAccessState.mode === "lan") {
      // LAN mode has no embedded page token; reuse the session cookie of the
      // Electron window (the user has signed in there).
      const cookie = await getHubSessionCookie();
      if (!cookie) {
        throw new Error("LAN session is not available; sign in to the workbench first");
      }
      headers.Cookie = `rh_session=${cookie}`;
    } else {
      const token = await fetchHubToken();
      if (!token) {
        throw new Error("Local Hub token was not available");
      }
      headers["X-RH-Token"] = token;
    }
    await new Promise((resolve, reject) => {
      const request = http.request(
        {
          hostname: target.hostname,
          port: target.port || 80,
          path: target.pathname,
          method: "POST",
          headers,
          timeout: 4000,
        },
        (response) => {
          response.resume();
          response.on("end", () => {
            if (response.statusCode && response.statusCode >= 400) {
              reject(new Error(`selection rejected with HTTP ${response.statusCode}`));
              return;
            }
            resolve();
          });
        },
      );
      request.on("timeout", () => request.destroy(new Error("selection request timed out")));
      request.on("error", reject);
      request.end(payload);
    });
    log(`selection forwarded to Local Hub: ${paths.length} path(s)`);
    return true;
  } catch (error) {
    log(`selection forwarding failed: ${error.message}`);
    return false;
  }
}

async function getHubSessionCookie() {
  if (!mainWindow || mainWindow.isDestroyed()) {
    return "";
  }
  try {
    const cookies = await mainWindow.webContents.session.cookies.get({ url: hubUrl });
    const cookie = cookies.find((entry) => entry.name === "rh_session");
    return cookie ? cookie.value : "";
  } catch (error) {
    log(`could not read LAN session cookie: ${error.message}`);
    return "";
  }
}

async function openWithSelection(paths) {
  if (!mainWindow || mainWindow.isDestroyed()) {
    return;
  }
  const forwarded = await pushSelectionToHub(paths);
  const target = forwarded
    ? `${hubUrl}/#/files?selection=1&t=${Date.now()}`
    : `${hubUrl}/#/files`;
  await mainWindow.loadURL(target);
  showMainWindow();
  log(`workbench loaded after Explorer selection: ${paths.length} path(s)`);
}

function launchHubProcess(host, launchInfo, lanMode) {
  const logDir = getLogDir();
  const stdoutPath = path.join(logDir, "local-hub.stdout.log");
  const stderrPath = path.join(logDir, "local-hub.stderr.log");
  let stderrOffset = 0;
  try {
    stderrOffset = fs.statSync(stderrPath).size;
  } catch {
    stderrOffset = 0;
  }
  const stdout = fs.openSync(stdoutPath, "a");
  const stderr = fs.openSync(stderrPath, "a");
  let child;
  try {
    const args = [
      "--host",
      host,
      "--port",
      String(hubPort),
      "--web-root",
      launchInfo.webRoot,
      "--data-dir",
      launchInfo.dataDir,
    ];
    if (lanMode) {
      args.push("--allow-lan", "--lan-confirm", "ENABLE LAN ACCESS");
    } else {
      args.push("--loopback-only");
    }
    child = spawn(
      launchInfo.exe,
      args,
      {
        cwd: launchInfo.cwd,
        windowsHide: true,
        stdio: ["ignore", stdout, stderr],
      },
    );
  } finally {
    fs.closeSync(stdout);
    fs.closeSync(stderr);
  }
  ownedHub = child;
  lastHubSpawnError = null;
  child.once("error", (error) => {
    lastHubSpawnError = error;
    log(`Local Hub spawn error: ${error.message}`);
  });
  child.once("exit", (code, signal) => {
    log(`Local Hub exited code=${code} signal=${signal}`);
    if (ownedHub === child) {
      ownedHub = null;
    }
  });
  log(
    `starting Local Hub pid=${child.pid} host=${host} port=${hubPort} mode=${lanMode ? "lan" : "loopback"} data=${launchInfo.dataDir}`,
  );
  return { child, stderrPath, stderrOffset };
}

function readLogFrom(filePath, offset, maxChars = 800) {
  try {
    const buffer = fs.readFileSync(filePath);
    const start = Math.max(0, Math.min(offset, buffer.length));
    return buffer.subarray(start).toString("utf8").trim().slice(-maxChars);
  } catch {
    return "";
  }
}

async function waitForHubReady(launch, timeoutMs = 25000) {
  const { child, stderrPath, stderrOffset } = launch;
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await checkHealth(hubUrl)) {
      return;
    }
    if (lastHubSpawnError) {
      throw lastHubSpawnError;
    }
    if (child.exitCode !== null || child.signalCode !== null) {
      const tail = readLogFrom(stderrPath, stderrOffset);
      throw new Error(
        `本机 Hub 启动失败，退出码 ${child.exitCode ?? "未知"}${tail ? `：${tail}` : ""}`,
      );
    }
    await delay(350);
  }
  throw new Error("本机 Hub 启动超时，请查看日志目录。");
}

async function applyHubStatus(
  status,
  { attached = null, manageUrl = true, reloadOnChange = false, fallbackReason = "" } = {},
) {
  if (!status) {
    return null;
  }
  const lan = status.mode === "lan";
  const bindAddress = lan ? String(status.bind_address || "") : "";
  const previousMode = lanAccessState.mode;
  const previousBind = lanAccessState.bindAddress;
  const modeChanged = previousMode !== (lan ? "lan" : "loopback");
  const bindChanged = previousBind !== bindAddress;
  const nextHost = lan ? connectHostForBind(bindAddress) : DEFAULT_HUB_HOST;
  const nextUrl = `http://${nextHost}:${hubPort}`;
  const urlChanged = nextUrl !== hubUrl;
  lanAccessState = {
    ...lanAccessState,
    attached: attached === null ? lanAccessState.attached : Boolean(attached),
    mode: lan ? "lan" : "loopback",
    authRequired: status.auth_required === true,
    tls: status.tls || "none",
    tlsProxy: status.tls_proxy === true,
    bindAddress,
    effectiveHost: lan ? bindAddress || DEFAULT_HUB_HOST : DEFAULT_HUB_HOST,
    fallback: lan ? false : Boolean(fallbackReason || lanAccessState.fallback),
    fallbackReason: lan ? "" : String(fallbackReason || lanAccessState.fallbackReason || ""),
  };
  if (manageUrl && !explicitUrl) {
    hubUrl = nextUrl;
  }
  writeLanAccessState();
  refreshTrayMenu();
  if (
    reloadOnChange &&
    (modeChanged || bindChanged || urlChanged) &&
    mainWindow &&
    !mainWindow.isDestroyed()
  ) {
    log(
      `Hub LAN state changed: mode=${lanAccessState.mode} bind=${bindAddress || DEFAULT_HUB_HOST}`,
    );
    if (!explicitUrl && urlChanged) {
      hubUrl = nextUrl;
      mainWindow
        .loadURL(hubUrl)
        .catch((error) => log(`failed to load workbench after LAN change: ${error.message}`));
    } else {
      mainWindow.webContents.reload();
    }
  }
  return { modeChanged, bindChanged, urlChanged };
}

async function syncHubLanState({ attached = null, manageUrl = true, fallbackReason = "" } = {}) {
  const status = await fetchHubAuthStatus(hubUrl, 2500);
  if (!status) {
    return null;
  }
  return applyHubStatus(status, { attached, manageUrl, fallbackReason });
}

function startLanStatePolling() {
  stopLanStatePolling();
  lanPollTimer = setInterval(async () => {
    try {
      const loopbackUrl = `http://${DEFAULT_HUB_HOST}:${hubPort}`;
      let status = await fetchHubAuthStatus(hubUrl, 1200);
      if (!status && hubUrl !== loopbackUrl) {
        status = await fetchHubAuthStatus(loopbackUrl, 1200);
      }
      if (!status) {
        return;
      }
      const lan = status.mode === "lan";
      const bindAddress = lan ? String(status.bind_address || "") : "";
      if (
        (lan ? "lan" : "loopback") !== lanAccessState.mode ||
        bindAddress !== lanAccessState.bindAddress ||
        (status.tls || "none") !== lanAccessState.tls ||
        (status.tls_proxy === true) !== lanAccessState.tlsProxy
      ) {
        await applyHubStatus(status, {
          manageUrl: !explicitUrl,
          reloadOnChange: true,
        });
      }
    } catch {
      // Transient errors while the Hub rebinds are expected; the next tick retries.
    }
  }, 3000);
  if (lanPollTimer && typeof lanPollTimer.unref === "function") {
    lanPollTimer.unref();
  }
}

function stopLanStatePolling() {
  if (lanPollTimer) {
    clearInterval(lanPollTimer);
    lanPollTimer = null;
  }
}

async function ensureHub() {
  const resolved = resolveLanAccess();
  if (explicitUrl) {
    if (await checkHealth(hubUrl)) {
      applyLanAccess(
        {
          ...resolved,
          lan: false,
          bindAddress: "",
          connectHost: DEFAULT_HUB_HOST,
        },
        true,
      );
      await syncHubLanState({ attached: true, manageUrl: false });
      startLanStatePolling();
      log(`attached to existing Local Hub at ${hubUrl}`);
      return;
    }
    throw new Error(`无法连接已配置的 RenameHub 服务：${hubUrl}`);
  }

  const launchInfo = getHubLaunchInfo();
  if (!launchInfo) {
    throw new Error("没有配置本机 Hub 启动参数。");
  }
  const hubDataDir = launchInfo.dataDir;
  const persisted = readHubLanConfig(hubDataDir);
  const desired = {
    ...chooseDesiredLan(resolved, persisted),
    configPath: resolved.configPath,
    configPresent: resolved.configPresent,
    configError: resolved.configError || "",
  };
  hubUrl = `http://${desired.connectHost}:${hubPort}`;
  if (await checkHealth(hubUrl)) {
    applyLanAccess(desired, true);
    await syncHubLanState({ attached: true, manageUrl: true });
    startLanStatePolling();
    log(`attached to existing Local Hub at ${hubUrl}`);
    return;
  }
  if (!fs.existsSync(launchInfo.exe)) {
    throw new Error(
      `未找到本机 Hub 可执行文件：${launchInfo.exe}。请先在项目根目录执行 Build All。`,
    );
  }
  if (!fs.existsSync(path.join(launchInfo.webRoot, "index.html"))) {
    throw new Error(
      `未找到前端构建产物：${launchInfo.webRoot}。请先在项目根目录执行 Build All。`,
    );
  }

  fs.mkdirSync(launchInfo.dataDir, { recursive: true });
  applyLanAccess(desired, false);
  let launch = launchHubProcess(
    desired.lan ? desired.bindAddress : DEFAULT_HUB_HOST,
    launchInfo,
    desired.lan,
  );
  try {
    await waitForHubReady(launch);
    await syncHubLanState({ attached: false, manageUrl: true });
    startLanStatePolling();
    return;
  } catch (error) {
    stopOwnedHub();
    if (!desired.lan) {
      throw error;
    }
    // The Hub could not bind the requested LAN address (for example the
    // address is not assigned to this machine). Never leave the user without a
    // workbench: fall back to loopback, record the fallback and warn.
    log(
      `LAN bind on ${desired.bindAddress} failed: ${error.message}; falling back to ${DEFAULT_HUB_HOST}`,
    );
    lanAccessState = {
      ...lanAccessState,
      effectiveHost: DEFAULT_HUB_HOST,
      mode: "loopback",
      authRequired: false,
      bindAddress: "",
      fallback: true,
      fallbackReason: error.message,
    };
    writeLanAccessState();
    refreshTrayMenu();
    hubUrl = `http://${DEFAULT_HUB_HOST}:${hubPort}`;
    launch = launchHubProcess(DEFAULT_HUB_HOST, launchInfo, false);
    try {
      await waitForHubReady(launch);
      await syncHubLanState({
        attached: false,
        manageUrl: true,
        fallbackReason: error.message,
      });
      startLanStatePolling();
    } catch (fallbackError) {
      stopOwnedHub();
      throw fallbackError;
    }
    log(`Local Hub started on ${DEFAULT_HUB_HOST}:${hubPort} after LAN fallback`);
  }
}

function isAllowedAppUrl(url) {
  if (url === hubUrl || url.startsWith(`${hubUrl}/`)) {
    return true;
  }
  try {
    const errorUrl = pathToFileURL(path.join(__dirname, "error.html")).href;
    return url === errorUrl || url.startsWith(`${errorUrl}?`);
  } catch {
    return false;
  }
}

function openExternal(url) {
  if (/^https?:\/\//i.test(url)) {
    void shell.openExternal(url);
  }
}

function showMainWindow() {
  if (!mainWindow || mainWindow.isDestroyed()) {
    return;
  }
  if (mainWindow.isMinimized()) {
    mainWindow.restore();
  }
  mainWindow.show();
  mainWindow.focus();
}

function buildTrayMenuTemplate() {
  return [
    {
      label: "打开重命名工作台",
      click: showMainWindow,
    },
    {
      label: "重新加载工作台",
      click: () => {
        showMainWindow();
        if (mainWindow && !mainWindow.isDestroyed()) {
          mainWindow.webContents.reload();
        }
      },
    },
    { type: "separator" },
    {
      label: getLanStatusLabel(),
      enabled: false,
    },
    {
      label: "打开本机数据目录",
      click: () => {
        void shell.openPath(getDataDir());
      },
    },
    {
      label: "打开日志目录",
      click: () => {
        void shell.openPath(getLogDir());
      },
    },
    { type: "separator" },
    {
      label: "退出 RenameHub",
      click: () => {
        isQuitting = true;
        app.quit();
      },
    },
  ];
}

function buildTrayMenu() {
  return Menu.buildFromTemplate(buildTrayMenuTemplate());
}

function refreshTrayMenu() {
  if (!tray) {
    return;
  }
  try {
    tray.setContextMenu(buildTrayMenu());
  } catch (error) {
    log(`failed to refresh tray menu: ${error.message}`);
  }
}

function createTray() {
  const trayIconPath = getIconPath("ico");
  if (!fs.existsSync(trayIconPath)) {
    log("tray icon is missing");
    return;
  }
  tray = new Tray(nativeImage.createFromPath(trayIconPath));
  tray.setToolTip(APP_NAME);
  tray.setContextMenu(buildTrayMenu());
  tray.on("click", () => {
    trayClickCount += 1;
    log("tray click: showing main window");
    showMainWindow();
  });
  tray.on("double-click", () => {
    trayDoubleClickCount += 1;
    log("tray double-click: showing main window");
    showMainWindow();
  });
  trayCreated = true;
  log("tray icon created");
}

function createWindow() {
  const iconPath = getIconPath("ico");
  const options = {
    width: 1480,
    height: 940,
    minWidth: 1120,
    minHeight: 720,
    show: false,
    title: APP_NAME,
    backgroundColor: "#f5f6f8",
    autoHideMenuBar: true,
    webPreferences: {
      preload: path.join(__dirname, "preload.js"),
      contextIsolation: true,
      nodeIntegration: false,
      sandbox: true,
      spellcheck: false,
    },
  };
  if (fs.existsSync(iconPath)) {
    options.icon = iconPath;
  }

  mainWindow = new BrowserWindow(options);
  mainWindow.setMenuBarVisibility(false);
  mainWindow.on("close", (event) => {
    if (!isE2E && !isQuitting) {
      event.preventDefault();
      mainWindow.hide();
    }
  });
  mainWindow.on("closed", () => {
    log("main window closed");
    mainWindow = null;
  });
  mainWindow.webContents.setWindowOpenHandler(({ url }) => {
    openExternal(url);
    return { action: "deny" };
  });
  mainWindow.webContents.on("will-navigate", (event, url) => {
    if (!isAllowedAppUrl(url)) {
      event.preventDefault();
      openExternal(url);
      log(`blocked in-app navigation to ${url}`);
    }
  });
}

async function showStartupError(error) {
  const message = error && error.message ? error.message : String(error);
  log(`startup failed: ${message}`);
  if (!mainWindow || mainWindow.isDestroyed()) {
    return;
  }
  try {
    await mainWindow.loadFile(path.join(__dirname, "error.html"), {
      query: {
        message,
        url: hubUrl,
        logs: getLogDir(),
      },
    });
    showMainWindow();
  } catch (loadError) {
    log(`failed to render error page: ${loadError.message}`);
  }
}

// Test-only inspection/control surface for the Playwright packaged E2E. It is
// only installed when RENAMEHUB_E2E_HOOKS=1 and never exposes IPC to the
// renderer, so production behaviour is unchanged.
function installE2EHooks() {
  globalThis.__renamehubE2E = {
    state() {
      const window = mainWindow && !mainWindow.isDestroyed() ? mainWindow : null;
      return {
        appName: APP_NAME,
        isPackaged: app.isPackaged,
        userData: app.getPath("userData"),
        hubUrl,
        hubPort,
        explicitUrl: Boolean(explicitUrl),
        lanMode: lanAccessState.mode,
        lanLabel: getLanStatusLabel(),
        ownedHubPid: ownedHub ? ownedHub.pid : null,
        isQuitting,
        trayCreated,
        trayClickCount,
        trayDoubleClickCount,
        trayMenu: buildTrayMenuTemplate().map((item) => ({
          label: item.label || "",
          type: item.type || "normal",
          enabled: item.enabled !== false,
          hasClick: typeof item.click === "function",
        })),
        window: window
          ? {
              visible: window.isVisible(),
              minimized: window.isMinimized(),
              menuBarVisible: window.isMenuBarVisible(),
              menuBarAutoHide: window.isMenuBarAutoHide(),
              bounds: window.getBounds(),
              title: window.getTitle(),
              url: window.webContents.getURL(),
              loading: window.webContents.isLoading(),
            }
          : null,
        logDir: getLogDir(),
        dataDir: getDataDir(),
      };
    },
    invokeTrayItem(label) {
      const item = buildTrayMenuTemplate().find(
        (entry) => entry.label === label && typeof entry.click === "function",
      );
      if (!item) {
        return false;
      }
      item.click();
      return true;
    },
    emitTray(eventName) {
      if (!tray || (eventName !== "click" && eventName !== "double-click")) {
        return false;
      }
      tray.emit(eventName);
      return true;
    },
    hideWindow() {
      if (mainWindow && !mainWindow.isDestroyed()) {
        mainWindow.hide();
        return true;
      }
      return false;
    },
    closeWindow() {
      if (mainWindow && !mainWindow.isDestroyed()) {
        mainWindow.close();
        return true;
      }
      return false;
    },
  };
  log("E2E hooks installed");
}

async function onReady() {
  registerServiceIpc();
  if (isE2EHooks) {
    installE2EHooks();
  }
  ipcMain.handle("renamehub:open-path", async (_event, target) => {
    const allowed = new Set([
      path.resolve(getLogDir()),
      path.resolve(getDataDir()),
    ]);
    if (typeof target !== "string" || !allowed.has(path.resolve(target))) {
      return "路径未授权";
    }
    return shell.openPath(target);
  });
  ipcMain.handle("renamehub:open-folder", async (_event, target) => {
    if (typeof target !== "string" || !path.isAbsolute(target)) {
      return "路径无效";
    }
    return shell.openPath(target);
  });
  // Native Windows Explorer dialogs for picking files and folders. The
  // renderer receives absolute paths, which the local Hub needs for planning
  // and execution.
  ipcMain.handle("renamehub:pick-files", async () => {
    const options = {
      title: "选择要添加的文件",
      buttonLabel: "添加",
      properties: ["openFile", "multiSelections", "dontAddToRecent"],
    };
    const result = mainWindow
      ? await dialog.showOpenDialog(mainWindow, options)
      : await dialog.showOpenDialog(options);
    return result.canceled ? [] : result.filePaths;
  });
  ipcMain.handle("renamehub:pick-folders", async () => {
    const options = {
      title: "选择要添加的文件夹",
      buttonLabel: "添加",
      properties: ["openDirectory", "multiSelections", "dontAddToRecent"],
    };
    const result = mainWindow
      ? await dialog.showOpenDialog(mainWindow, options)
      : await dialog.showOpenDialog(options);
    return result.canceled ? [] : result.filePaths;
  });

  try {
    createTray();
  } catch (error) {
    log(`failed to create tray: ${error.message}`);
  }
  createWindow();

  try {
    await ensureHub();
    const selectionPaths = readSelectionPaths(extractSelectionFile(process.argv));
    if (selectionPaths.length > 0) {
      await openWithSelection(selectionPaths);
    } else {
      await mainWindow.loadURL(hubUrl);
      showMainWindow();
      log(`workbench loaded: ${hubUrl}`);
    }
  } catch (error) {
    await showStartupError(error);
  }
  if (isE2EHooks && process.env.RENAMEHUB_E2E_AUTO_QUIT_MS) {
    const delayMs = Math.max(500, Number.parseInt(process.env.RENAMEHUB_E2E_AUTO_QUIT_MS, 10) || 3000);
    setTimeout(() => {
      log(`E2E auto-quit after ${delayMs}ms`);
      isQuitting = true;
      app.quit();
    }, delayMs);
  }
}

const hasSingleInstanceLock = app.requestSingleInstanceLock();
if (!hasSingleInstanceLock) {
  app.quit();
} else {
  app.on("second-instance", async (_event, commandLine) => {
    log("second-instance activation received; focusing the existing window");
    showMainWindow();
    const selectionPaths = readSelectionPaths(extractSelectionFile(commandLine));
    if (selectionPaths.length === 0 || !mainWindow || mainWindow.isDestroyed()) {
      return;
    }
    try {
      await ensureHub();
      await openWithSelection(selectionPaths);
    } catch (error) {
      log(`second-instance selection failed: ${error.message}`);
    }
  });

  app.on("before-quit", () => {
    log("before-quit");
    isQuitting = true;
    stopLanStatePolling();
    stopOwnedHub();
  });

  app.on("will-quit", () => {
    log("will-quit");
  });

  app.on("quit", (_event, exitCode) => {
    log(`quit exitCode=${exitCode}`);
  });

  app.on("window-all-closed", () => {
    if (isE2E) {
      app.quit();
    }
  });

  app.on("activate", () => {
    showMainWindow();
  });

  app
    .whenReady()
    .then(onReady)
    .catch((error) => {
      log(`fatal startup error: ${error && error.message ? error.message : error}`);
      if (isE2E) {
        console.error(error);
      }
      app.quit();
    });
}
