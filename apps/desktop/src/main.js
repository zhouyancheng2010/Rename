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

const APP_NAME = "RenameHub";
const APP_ID = "com.renamehub.desktop";
const DEFAULT_HUB_PORT = 18420;
const isE2E = process.env.RENAMEHUB_E2E === "1";
const explicitUrl = (process.env.RENAMEHUB_URL || "").trim().replace(/\/+$/, "");
const hubPort = parsePort(process.env.RENAMEHUB_HUB_PORT, DEFAULT_HUB_PORT);
const hubUrl = explicitUrl || `http://127.0.0.1:${hubPort}`;

let mainWindow = null;
let tray = null;
let ownedHub = null;
let isQuitting = false;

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

function log(message) {
  try {
    const line = `[${new Date().toISOString()}] ${message}\n`;
    fs.appendFileSync(path.join(getLogDir(), "desktop.log"), line);
  } catch {
    // Logging must never block startup.
  }
}

function checkHealth(url) {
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
    const token = await fetchHubToken();
    if (!token) {
      throw new Error("Local Hub token was not available");
    }
    const payload = JSON.stringify({ paths });
    const target = new URL(`${hubUrl}/api/v1/selection`);
    await new Promise((resolve, reject) => {
      const request = http.request(
        {
          hostname: target.hostname,
          port: target.port || 80,
          path: target.pathname,
          method: "POST",
          headers: {
            "Content-Type": "application/json",
            "Content-Length": Buffer.byteLength(payload),
            "X-RH-Token": token,
          },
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

async function ensureHub() {
  if (await checkHealth(hubUrl)) {
    log(`attached to existing Local Hub at ${hubUrl}`);
    return;
  }
  if (explicitUrl) {
    throw new Error(`无法连接已配置的 RenameHub 服务：${hubUrl}`);
  }

  const launchInfo = getHubLaunchInfo();
  if (!launchInfo) {
    throw new Error("没有配置本机 Hub 启动参数。");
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
  const logDir = getLogDir();
  const stdout = fs.openSync(path.join(logDir, "local-hub.stdout.log"), "a");
  const stderr = fs.openSync(path.join(logDir, "local-hub.stderr.log"), "a");
  let spawnError = null;
  let child;
  try {
    child = spawn(
      launchInfo.exe,
      [
        "--host",
        "127.0.0.1",
        "--port",
        String(hubPort),
        "--web-root",
        launchInfo.webRoot,
        "--data-dir",
        launchInfo.dataDir,
      ],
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
  child.once("error", (error) => {
    spawnError = error;
    log(`Local Hub spawn error: ${error.message}`);
  });
  child.once("exit", (code, signal) => {
    log(`Local Hub exited code=${code} signal=${signal}`);
    if (ownedHub === child) {
      ownedHub = null;
    }
  });
  log(`starting Local Hub pid=${child.pid} port=${hubPort} data=${launchInfo.dataDir}`);

  try {
    const deadline = Date.now() + 25000;
    while (Date.now() < deadline) {
      if (await checkHealth(hubUrl)) {
        return;
      }
      if (spawnError) {
        throw spawnError;
      }
      if (child.exitCode !== null || child.signalCode !== null) {
        throw new Error(`本机 Hub 启动失败，退出码 ${child.exitCode ?? "未知"}。`);
      }
      await delay(350);
    }
    throw new Error("本机 Hub 启动超时，请查看日志目录。");
  } catch (error) {
    stopOwnedHub();
    throw error;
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

function createTray() {
  const trayIconPath = getIconPath("ico");
  if (!fs.existsSync(trayIconPath)) {
    log("tray icon is missing");
    return;
  }
  tray = new Tray(nativeImage.createFromPath(trayIconPath));
  tray.setToolTip(APP_NAME);
  tray.setContextMenu(
    Menu.buildFromTemplate([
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
    ]),
  );
  tray.on("click", showMainWindow);
  tray.on("double-click", showMainWindow);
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

async function onReady() {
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
}

const hasSingleInstanceLock = app.requestSingleInstanceLock();
if (!hasSingleInstanceLock) {
  app.quit();
} else {
  app.on("second-instance", async (_event, commandLine) => {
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
    isQuitting = true;
    stopOwnedHub();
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
