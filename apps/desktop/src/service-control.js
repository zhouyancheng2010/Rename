"use strict";

// Windows service (RenameHubAgent) inspection and control helpers for the
// desktop shell. Everything that needs administrator rights is executed through
// PowerShell so the same code path can be re-run elevated with a UAC prompt.
// The module has no Electron dependency so it can be unit-tested with Node.

const { spawn } = require("node:child_process");
const path = require("node:path");

const SERVICE_NAME = "RenameHubAgent";
const SERVICE_ACTIONS = new Set(["start", "stop", "restart", "repair"]);
const UAC_CANCELLED_EXIT_CODE = 1223;

function decode(buffer) {
  if (buffer === null || buffer === undefined) {
    return "";
  }
  return Buffer.isBuffer(buffer) ? buffer.toString("utf8") : String(buffer);
}

/**
 * Runs a command without a shell and resolves with its exit code and output.
 * Never rejects: spawn failures are reported through `error`.
 */
function runCommand(command, args, { timeoutMs = 15000, env = process.env, cwd } = {}) {
  return new Promise((resolve) => {
    let stdout = "";
    let stderr = "";
    let settled = false;
    let timer = null;
    let child;
    const finish = (result) => {
      if (settled) {
        return;
      }
      settled = true;
      if (timer) {
        clearTimeout(timer);
      }
      resolve({ stdout, stderr, ...result });
    };
    try {
      child = spawn(command, args, {
        cwd,
        env,
        windowsHide: true,
        stdio: ["ignore", "pipe", "pipe"],
      });
    } catch (error) {
      finish({ code: -1, error: error.message });
      return;
    }
    child.stdout.on("data", (chunk) => {
      stdout += decode(chunk);
    });
    child.stderr.on("data", (chunk) => {
      stderr += decode(chunk);
    });
    child.once("error", (error) => {
      finish({ code: -1, error: error.message });
    });
    child.once("close", (code, signal) => {
      finish({ code: code === null ? -1 : code, signal: signal || "", error: "" });
    });
    if (timeoutMs > 0) {
      timer = setTimeout(() => {
        try {
          child.kill();
        } catch {
          // Best effort.
        }
        finish({ code: -1, error: `command timed out after ${timeoutMs}ms` });
      }, timeoutMs);
      if (typeof timer.unref === "function") {
        timer.unref();
      }
    }
  });
}

function parseRhServiceStatus(stdout) {
  const text = String(stdout || "");
  const result = {
    installed: false,
    state: "not-installed",
    pid: 0,
    hubHealthy: false,
  };
  if (/not installed/i.test(text)) {
    return result;
  }
  const match = /service:\s*([A-Z_]+)(?:\s*\(pid\s*(\d+)\))?/i.exec(text);
  if (!match) {
    return result;
  }
  result.installed = true;
  result.state = match[1].toUpperCase();
  result.pid = match[2] ? Number.parseInt(match[2], 10) : 0;
  const health = /hub_health:\s*(ok|unhealthy)/i.exec(text);
  result.hubHealthy = Boolean(health && health[1].toLowerCase() === "ok");
  return result;
}

function parseScQuery(stdout) {
  const text = String(stdout || "");
  const result = { installed: false, state: "not-installed", pid: 0 };
  if (!/SERVICE_NAME\s*:/i.test(text)) {
    return result;
  }
  result.installed = true;
  const state = /STATE\s*:\s*\d+\s+([A-Z_]+)/i.exec(text);
  result.state = state ? state[1].toUpperCase() : "UNKNOWN";
  const pid = /PID\s*:\s*(\d+)/i.exec(text);
  result.pid = pid ? Number.parseInt(pid[1], 10) : 0;
  return result;
}

function parseScQc(stdout) {
  const text = String(stdout || "");
  const result = {
    startType: "unknown",
    displayName: "",
    binaryPath: "",
    account: "",
  };
  const start = /START_TYPE\s*:\s*\d+\s+([A-Z_]+)(?:\s*\(([^)]*)\))?/i.exec(text);
  if (start) {
    const kind = start[1].toUpperCase();
    const flag = (start[2] || "").toUpperCase();
    if (kind === "AUTO_START") {
      result.startType = flag.includes("DELAYED") ? "delayed-auto" : "auto";
    } else if (kind === "DEMAND_START") {
      result.startType = "demand";
    } else if (kind === "DISABLED") {
      result.startType = "disabled";
    } else {
      result.startType = kind.toLowerCase();
    }
  }
  const display = /DISPLAY_NAME\s*:\s*(.*)/i.exec(text);
  if (display) {
    result.displayName = display[1].trim();
  }
  const binary = /BINARY_PATH_NAME\s*:\s*(.*)/i.exec(text);
  if (binary) {
    result.binaryPath = binary[1].trim();
  }
  const account = /SERVICE_START_NAME\s*:\s*(.*)/i.exec(text);
  if (account) {
    result.account = account[1].trim();
  }
  return result;
}

function quotePowerShell(value) {
  return String(value ?? "").replace(/'/g, "''");
}

function encodePowerShell(script) {
  return Buffer.from(String(script), "utf16le").toString("base64");
}

/**
 * Builds the PowerShell invocation for a service action. `repair` re-registers
 * the service with the packaged rh-service.exe so it points at the current app.
 */
function buildActionScript({
  action,
  serviceName = SERVICE_NAME,
  rhServiceExe = "",
  hubExe = "",
  webRoot = "",
}) {
  if (!SERVICE_ACTIONS.has(action)) {
    throw new Error(`Unsupported service action: ${action}`);
  }
  const name = quotePowerShell(serviceName);
  let inner;
  if (action === "start") {
    inner = `Start-Service -Name '${name}' -ErrorAction Stop`;
  } else if (action === "stop") {
    inner = `Stop-Service -Name '${name}' -Force -ErrorAction Stop`;
  } else if (action === "restart") {
    inner = `Restart-Service -Name '${name}' -Force -ErrorAction Stop`;
  } else {
    if (!rhServiceExe || !hubExe || !webRoot) {
      throw new Error("repair requires rhServiceExe, hubExe and webRoot");
    }
    inner = [
      `& '${quotePowerShell(rhServiceExe)}' install --hub '${quotePowerShell(hubExe)}' --web-root '${quotePowerShell(webRoot)}'`,
      "if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }",
    ].join("; ");
  }
  return `$ErrorActionPreference = 'Stop'; try { ${inner}; exit 0 } catch { Write-Error $_.Exception.Message; exit 1 }`;
}

function buildActionInvocation(options, { elevated = false } = {}) {
  const script = buildActionScript(options);
  const encoded = encodePowerShell(script);
  if (!elevated) {
    return {
      mode: "direct",
      command: "powershell.exe",
      args: [
        "-NoProfile",
        "-NonInteractive",
        "-ExecutionPolicy",
        "Bypass",
        "-EncodedCommand",
        encoded,
      ],
    };
  }
  const launcher = [
    "$ErrorActionPreference = 'Stop'",
    "try {",
    `  $p = Start-Process -FilePath 'powershell.exe' -ArgumentList @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-EncodedCommand','${encoded}') -Verb RunAs -Wait -PassThru`,
    "  exit $p.ExitCode",
    "} catch {",
    `  exit ${UAC_CANCELLED_EXIT_CODE}`,
    "}",
  ].join("; ");
  return {
    mode: "elevated",
    command: "powershell.exe",
    args: [
      "-NoProfile",
      "-NonInteractive",
      "-ExecutionPolicy",
      "Bypass",
      "-EncodedCommand",
      encodePowerShell(launcher),
    ],
  };
}

function classifyFailure(code, output) {
  const text = String(output || "");
  if (code === UAC_CANCELLED_EXIT_CODE || /canceled by the user|操作已被用户取消|已取消/i.test(text)) {
    return { errorCode: "cancelled", needsAdmin: true };
  }
  if (
    code === 5 ||
    /access is denied|拒绝访问|requires elevation|elevation|administrator privileges/i.test(text)
  ) {
    return { errorCode: "access-denied", needsAdmin: true };
  }
  if (
    /cannot find any service|找不到任何服务|service .* does not exist|not installed|未安装/i.test(text)
  ) {
    return { errorCode: "not-installed", needsAdmin: false };
  }
  return { errorCode: "command-failed", needsAdmin: false };
}

async function detectElevated({ run = runCommand } = {}) {
  const script =
    "([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)";
  const result = await run(
    "powershell.exe",
    ["-NoProfile", "-NonInteractive", "-Command", script],
    { timeoutMs: 8000 },
  );
  return result.code === 0 && /true/i.test(result.stdout);
}

async function getServiceStatus({
  run = runCommand,
  serviceName = SERVICE_NAME,
  rhServiceExe = "",
  timeoutMs = 6000,
} = {}) {
  const status = {
    serviceName,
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
    error: "",
  };
  let queried = false;
  if (rhServiceExe) {
    const result = await run(rhServiceExe, ["status"], { timeoutMs });
    if (result.code === 0 || result.code === 3) {
      status.toolAvailable = true;
      queried = true;
      const parsed = parseRhServiceStatus(`${result.stdout}\n${result.stderr}`);
      Object.assign(status, parsed);
    } else if (result.error) {
      status.error = result.error;
    }
  }
  if (!queried) {
    const query = await run("sc.exe", ["query", serviceName], { timeoutMs });
    const parsed = parseScQuery(`${query.stdout}\n${query.stderr}`);
    if (query.code === 1060 || parsed.state === "not-installed") {
      status.installed = false;
      status.state = "not-installed";
    } else if (query.code === 0 || parsed.installed) {
      Object.assign(status, parsed);
    } else if (query.error || query.code !== 0) {
      status.error = status.error || query.error || (query.stderr || "").trim();
    }
  }
  if (status.installed) {
    const config = await run("sc.exe", ["qc", serviceName], { timeoutMs });
    if (config.code === 0) {
      Object.assign(status, parseScQc(`${config.stdout}\n${config.stderr}`));
    }
  }
  return status;
}

async function runServiceAction({
  action,
  elevated = false,
  isAdmin = false,
  run = runCommand,
  serviceName = SERVICE_NAME,
  rhServiceExe = "",
  hubExe = "",
  webRoot = "",
  timeoutMs = 45000,
} = {}) {
  if (!SERVICE_ACTIONS.has(action)) {
    return {
      ok: false,
      action,
      errorCode: "unsupported-action",
      message: `Unsupported service action: ${action}`,
      needsAdmin: false,
      cancelled: false,
      exitCode: -1,
      detail: "",
      status: null,
    };
  }
  if (!isAdmin && !elevated) {
    return {
      ok: false,
      action,
      errorCode: "needs-admin",
      message: "Administrator privileges are required to control the RenameHubAgent service.",
      needsAdmin: true,
      cancelled: false,
      exitCode: -1,
      detail: "",
      status: null,
    };
  }
  let invocation;
  try {
    invocation = buildActionInvocation(
      { action, serviceName, rhServiceExe, hubExe, webRoot },
      { elevated: !isAdmin && elevated },
    );
  } catch (error) {
    return {
      ok: false,
      action,
      errorCode: "invalid-request",
      message: error.message,
      needsAdmin: false,
      cancelled: false,
      exitCode: -1,
      detail: "",
      status: null,
    };
  }
  const result = await run(invocation.command, invocation.args, { timeoutMs });
  const output = `${result.stdout || ""}\n${result.stderr || ""}`.trim();
  const detail = output.slice(-2000);
  if (result.code === 0) {
    const status = await getServiceStatus({ run, serviceName, rhServiceExe });
    return {
      ok: true,
      action,
      errorCode: "",
      message: `Service action '${action}' completed.`,
      needsAdmin: false,
      cancelled: false,
      exitCode: 0,
      detail,
      status,
      elevated: invocation.mode === "elevated",
    };
  }
  const alreadyRunning = /already running|已在运行/i.test(output);
  const alreadyStopped = /already stopped|已经停止|已停止/i.test(output);
  if (action === "start" && alreadyRunning) {
    const status = await getServiceStatus({ run, serviceName, rhServiceExe });
    return {
      ok: true,
      action,
      errorCode: "already-running",
      message: "The RenameHubAgent service is already running.",
      needsAdmin: false,
      cancelled: false,
      exitCode: result.code,
      detail,
      status,
      elevated: invocation.mode === "elevated",
    };
  }
  if (action === "stop" && alreadyStopped) {
    const status = await getServiceStatus({ run, serviceName, rhServiceExe });
    return {
      ok: true,
      action,
      errorCode: "already-stopped",
      message: "The RenameHubAgent service is already stopped.",
      needsAdmin: false,
      cancelled: false,
      exitCode: result.code,
      detail,
      status,
      elevated: invocation.mode === "elevated",
    };
  }
  const failure = classifyFailure(result.code, output);
  return {
    ok: false,
    action,
    errorCode: failure.errorCode,
    message: result.error || detail || `Service action '${action}' failed (exit ${result.code}).`,
    needsAdmin: failure.needsAdmin,
    cancelled: failure.errorCode === "cancelled",
    exitCode: result.code,
    detail,
    status: null,
    elevated: invocation.mode === "elevated",
  };
}

/** Resolves the service tooling and Hub paths for packaged and dev layouts. */
function resolveServicePaths({
  isPackaged,
  resourcesPath,
  repoRoot,
  launchInfo,
  env = process.env,
}) {
  const overrides = {
    rhServiceExe: env.RENAMEHUB_SERVICE_EXE || "",
    hubExe: env.RENAMEHUB_SERVICE_HUB_EXE || env.RENAMEHUB_HUB_EXE || "",
    webRoot: env.RENAMEHUB_SERVICE_WEB_ROOT || env.RENAMEHUB_WEB_ROOT || "",
  };
  if (isPackaged) {
    const appRoot = path.dirname(resourcesPath);
    return {
      rhServiceExe: overrides.rhServiceExe || path.join(appRoot, "rh-service.exe"),
      hubExe: overrides.hubExe || path.join(resourcesPath, "hub", "rh-hub.exe"),
      webRoot: overrides.webRoot || path.join(resourcesPath, "hub", "web"),
    };
  }
  const launch = launchInfo || {};
  return {
    rhServiceExe:
      overrides.rhServiceExe || path.join(repoRoot, "build", "bin", "Release", "rh-service.exe"),
    hubExe: overrides.hubExe || launch.exe || path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe"),
    webRoot: overrides.webRoot || launch.webRoot || path.join(repoRoot, "build", "web"),
  };
}

module.exports = {
  SERVICE_NAME,
  SERVICE_ACTIONS,
  UAC_CANCELLED_EXIT_CODE,
  runCommand,
  parseRhServiceStatus,
  parseScQuery,
  parseScQc,
  buildActionScript,
  buildActionInvocation,
  detectElevated,
  getServiceStatus,
  runServiceAction,
  resolveServicePaths,
};
