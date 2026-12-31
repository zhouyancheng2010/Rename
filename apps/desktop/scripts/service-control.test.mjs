// Unit tests for apps/desktop/src/service-control.js (UI-007).
// Run: node --test apps/desktop/scripts/service-control.test.mjs
import assert from "node:assert/strict";
import { createRequire } from "node:module";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const desktopRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const sc = require(path.join(desktopRoot, "src", "service-control.js"));

const RH_RUNNING = "service: RUNNING (pid 1928)\nhub_health: ok\n";
const RH_STOPPED = "service: STOPPED (pid 0)\nhub_health: unhealthy\n";
const SC_QC_DELAYED = `
SERVICE_NAME: RenameHubAgent
        TYPE               : 10  WIN32_OWN_PROCESS
        START_TYPE         : 2   AUTO_START  (DELAYED)
        ERROR_CONTROL      : 1   NORMAL
        BINARY_PATH_NAME   : "D:\\Program Files\\RenameHub\\rh-service.exe" run
        DISPLAY_NAME       : RenameHub Agent
        SERVICE_START_NAME : LocalSystem
`;
const SC_QUERY_RUNNING = `
SERVICE_NAME: RenameHubAgent
        TYPE               : 10  WIN32_OWN_PROCESS
        STATE              : 4  RUNNING
                                (STOPPABLE, NOT_PAUSABLE, ACCEPTS_SHUTDOWN)
        WIN32_EXIT_CODE    : 0  (0x0)
        PID                : 1928
`;
const SC_QUERY_MISSING = `
[SC] EnumQueryServicesStatus:OpenService FAILED 1060:

The specified service does not exist as an installed service.
`;

function decodeCommand(args) {
  const index = args.indexOf("-EncodedCommand");
  assert.ok(index >= 0, "args should contain -EncodedCommand");
  return Buffer.from(args[index + 1], "base64").toString("utf16le");
}

function fakeRun(handler) {
  const calls = [];
  const run = async (command, args, options) => {
    calls.push({ command, args, options });
    return handler(command, args, options);
  };
  return { run, calls };
}

test("parseRhServiceStatus parses running, stopped and missing services", () => {
  assert.deepEqual(sc.parseRhServiceStatus(RH_RUNNING), {
    installed: true,
    state: "RUNNING",
    pid: 1928,
    hubHealthy: true,
  });
  assert.deepEqual(sc.parseRhServiceStatus(RH_STOPPED), {
    installed: true,
    state: "STOPPED",
    pid: 0,
    hubHealthy: false,
  });
  assert.deepEqual(sc.parseRhServiceStatus("service: not installed\n"), {
    installed: false,
    state: "not-installed",
    pid: 0,
    hubHealthy: false,
  });
  assert.equal(sc.parseRhServiceStatus("garbage").installed, false);
});

test("parseScQuery and parseScQc cover running and delayed-auto", () => {
  assert.deepEqual(sc.parseScQuery(SC_QUERY_RUNNING), {
    installed: true,
    state: "RUNNING",
    pid: 1928,
  });
  assert.deepEqual(sc.parseScQuery(SC_QUERY_MISSING), {
    installed: false,
    state: "not-installed",
    pid: 0,
  });
  const config = sc.parseScQc(SC_QC_DELAYED);
  assert.equal(config.startType, "delayed-auto");
  assert.equal(config.displayName, "RenameHub Agent");
  assert.equal(config.binaryPath, '"D:\\Program Files\\RenameHub\\rh-service.exe" run');
  assert.equal(config.account, "LocalSystem");
});

test("getServiceStatus combines rh-service status and sc qc", async () => {
  const { run, calls } = fakeRun(async (command, args) => {
    if (command.endsWith("rh-service.exe") && args[0] === "status") {
      return { code: 0, stdout: RH_RUNNING, stderr: "" };
    }
    if (command === "sc.exe" && args[0] === "qc") {
      return { code: 0, stdout: SC_QC_DELAYED, stderr: "" };
    }
    throw new Error(`unexpected command ${command} ${args.join(" ")}`);
  });
  const status = await sc.getServiceStatus({
    run,
    serviceName: "RenameHubAgent",
    rhServiceExe: "C:\\app\\rh-service.exe",
  });
  assert.equal(status.installed, true);
  assert.equal(status.state, "RUNNING");
  assert.equal(status.pid, 1928);
  assert.equal(status.hubHealthy, true);
  assert.equal(status.startType, "delayed-auto");
  assert.equal(status.toolAvailable, true);
  assert.equal(status.error, "");
  assert.equal(calls.length, 2);
});

test("getServiceStatus reports not-installed from rh-service status exit 3", async () => {
  const { run } = fakeRun(async () => ({
    code: 3,
    stdout: "service: not installed\n",
    stderr: "",
  }));
  const status = await sc.getServiceStatus({
    run,
    rhServiceExe: "C:\\app\\rh-service.exe",
  });
  assert.equal(status.toolAvailable, true);
  assert.equal(status.installed, false);
  assert.equal(status.state, "not-installed");
});

test("getServiceStatus falls back to sc query when rh-service is unavailable", async () => {
  const { run } = fakeRun(async (command, args) => {
    if (command === "sc.exe" && args[0] === "query") {
      return { code: 0, stdout: SC_QUERY_RUNNING, stderr: "" };
    }
    if (command === "sc.exe" && args[0] === "qc") {
      return { code: 0, stdout: SC_QC_DELAYED, stderr: "" };
    }
    throw new Error(`unexpected command ${command} ${args.join(" ")}`);
  });
  const status = await sc.getServiceStatus({ run, rhServiceExe: "" });
  assert.equal(status.installed, true);
  assert.equal(status.state, "RUNNING");
  assert.equal(status.pid, 1928);
  assert.equal(status.startType, "delayed-auto");
  assert.equal(status.toolAvailable, false);
});

test("buildActionScript builds start/stop/restart and quoted repair commands", () => {
  assert.match(
    sc.buildActionScript({ action: "start", serviceName: "RenameHubAgent" }),
    /Start-Service -Name 'RenameHubAgent' -ErrorAction Stop/,
  );
  assert.match(
    sc.buildActionScript({ action: "stop", serviceName: "RenameHubAgent" }),
    /Stop-Service -Name 'RenameHubAgent' -Force -ErrorAction Stop/,
  );
  assert.match(
    sc.buildActionScript({ action: "restart", serviceName: "RenameHubAgent" }),
    /Restart-Service -Name 'RenameHubAgent' -Force -ErrorAction Stop/,
  );
  const repair = sc.buildActionScript({
    action: "repair",
    serviceName: "RenameHubAgent",
    rhServiceExe: "C:\\Program Files\\O'Brien\\rh-service.exe",
    hubExe: "C:\\app\\rh-hub.exe",
    webRoot: "C:\\app\\web",
  });
  assert.match(repair, /'C:\\Program Files\\O''Brien\\rh-service\.exe' install --hub 'C:\\app\\rh-hub\.exe' --web-root 'C:\\app\\web'/);
  assert.match(repair, /\$LASTEXITCODE/);
  assert.throws(() => sc.buildActionScript({ action: "repair" }), /repair requires/);
  assert.throws(() => sc.buildActionScript({ action: "delete" }), /Unsupported/);
});

test("buildActionInvocation encodes direct and elevated commands", () => {
  const direct = sc.buildActionInvocation({ action: "start" });
  assert.equal(direct.mode, "direct");
  assert.equal(direct.command, "powershell.exe");
  assert.match(decodeCommand(direct.args), /Start-Service/);

  const elevated = sc.buildActionInvocation({ action: "stop" }, { elevated: true });
  assert.equal(elevated.mode, "elevated");
  const launcher = decodeCommand(elevated.args);
  assert.match(launcher, /Start-Process/);
  assert.match(launcher, /-Verb RunAs/);
  assert.match(launcher, /-EncodedCommand/);
  const innerEncoded = /'-EncodedCommand','([A-Za-z0-9+/=]+)'/.exec(launcher)[1];
  assert.match(Buffer.from(innerEncoded, "base64").toString("utf16le"), /Stop-Service/);
});

test("runServiceAction asks for elevation when not admin", async () => {
  const { run, calls } = fakeRun(async () => {
    throw new Error("should not run");
  });
  const result = await sc.runServiceAction({ action: "restart", run, isAdmin: false });
  assert.equal(result.ok, false);
  assert.equal(result.needsAdmin, true);
  assert.equal(result.errorCode, "needs-admin");
  assert.equal(calls.length, 0);
});

test("runServiceAction executes a direct admin action and returns fresh status", async () => {
  const { run, calls } = fakeRun(async (command, args) => {
    if (command.endsWith("rh-service.exe") && args[0] === "status") {
      return { code: 0, stdout: RH_STOPPED, stderr: "" };
    }
    if (command === "sc.exe" && args[0] === "qc") {
      return { code: 0, stdout: SC_QC_DELAYED, stderr: "" };
    }
    if (command === "powershell.exe") {
      return { code: 0, stdout: "", stderr: "" };
    }
    throw new Error(`unexpected command ${command}`);
  });
  const result = await sc.runServiceAction({
    action: "start",
    run,
    isAdmin: true,
    serviceName: "RenameHubAgent",
    rhServiceExe: "C:\\app\\rh-service.exe",
  });
  assert.equal(result.ok, true);
  assert.equal(result.action, "start");
  assert.equal(result.status.state, "STOPPED");
  const actionCall = calls.find((call) => call.command === "powershell.exe");
  assert.match(decodeCommand(actionCall.args), /Start-Service -Name 'RenameHubAgent'/);
  assert.doesNotMatch(decodeCommand(actionCall.args), /RunAs/);
});

test("runServiceAction uses UAC elevation and maps a cancelled prompt", async () => {
  const { run, calls } = fakeRun(async (command) => {
    if (command === "powershell.exe") {
      return { code: 1223, stdout: "", stderr: "" };
    }
    throw new Error(`unexpected command ${command}`);
  });
  const result = await sc.runServiceAction({
    action: "restart",
    run,
    isAdmin: false,
    elevated: true,
    rhServiceExe: "C:\\app\\rh-service.exe",
  });
  assert.equal(result.ok, false);
  assert.equal(result.cancelled, true);
  assert.equal(result.needsAdmin, true);
  assert.equal(result.errorCode, "cancelled");
  assert.match(decodeCommand(calls[0].args), /-Verb RunAs/);
});

test("runServiceAction classifies access denied and missing services", async () => {
  const denied = await sc.runServiceAction({
    action: "stop",
    isAdmin: true,
    run: async () => ({ code: 1, stdout: "", stderr: "Access is denied." }),
  });
  assert.equal(denied.ok, false);
  assert.equal(denied.errorCode, "access-denied");
  assert.equal(denied.needsAdmin, true);

  const missing = await sc.runServiceAction({
    action: "start",
    isAdmin: true,
    run: async () => ({
      code: 1,
      stdout: "",
      stderr: "Cannot find any service with service name 'RenameHubAgent'.",
    }),
  });
  assert.equal(missing.ok, false);
  assert.equal(missing.errorCode, "not-installed");
  assert.equal(missing.needsAdmin, false);
});

test("runServiceAction treats already-running and already-stopped as success", async () => {
  const { run } = fakeRun(async (command, args) => {
    if (command === "powershell.exe") {
      return {
        code: 1,
        stdout: "",
        stderr: "Service 'RenameHubAgent' cannot be started because it is already running.",
      };
    }
    if (command.endsWith("rh-service.exe") && args[0] === "status") {
      return { code: 0, stdout: RH_RUNNING, stderr: "" };
    }
    return { code: 0, stdout: SC_QC_DELAYED, stderr: "" };
  });
  const result = await sc.runServiceAction({
    action: "start",
    run,
    isAdmin: true,
    rhServiceExe: "C:\\app\\rh-service.exe",
  });
  assert.equal(result.ok, true);
  assert.equal(result.errorCode, "already-running");
  assert.equal(result.status.state, "RUNNING");
});

test("runServiceAction repair re-registers the service with packaged paths", async () => {
  const { run, calls } = fakeRun(async (command) => {
    if (command === "powershell.exe") {
      return { code: 0, stdout: "RenameHubAgent installed", stderr: "" };
    }
    if (command.endsWith("rh-service.exe") && calls.length > 0) {
      return { code: 0, stdout: RH_RUNNING, stderr: "" };
    }
    return { code: 0, stdout: SC_QC_DELAYED, stderr: "" };
  });
  const result = await sc.runServiceAction({
    action: "repair",
    run,
    isAdmin: true,
    serviceName: "RenameHubAgent",
    rhServiceExe: "C:\\app\\rh-service.exe",
    hubExe: "C:\\app\\resources\\hub\\rh-hub.exe",
    webRoot: "C:\\app\\resources\\hub\\web",
  });
  assert.equal(result.ok, true);
  const actionCall = calls.find((call) => call.command === "powershell.exe");
  const script = decodeCommand(actionCall.args);
  assert.match(script, /'C:\\app\\rh-service\.exe' install --hub 'C:\\app\\resources\\hub\\rh-hub\.exe' --web-root 'C:\\app\\resources\\hub\\web'/);
});

test("runServiceAction rejects unknown actions without spawning", async () => {
  const { run, calls } = fakeRun(async () => {
    throw new Error("should not run");
  });
  const result = await sc.runServiceAction({ action: "boom", run, isAdmin: true });
  assert.equal(result.ok, false);
  assert.equal(result.errorCode, "unsupported-action");
  assert.equal(calls.length, 0);
});

test("detectElevated parses PowerShell output", async () => {
  const elevated = await sc.detectElevated({
    run: async () => ({ code: 0, stdout: "True\r\n", stderr: "" }),
  });
  assert.equal(elevated, true);
  const normal = await sc.detectElevated({
    run: async () => ({ code: 0, stdout: "False\r\n", stderr: "" }),
  });
  assert.equal(normal, false);
});

test("resolveServicePaths supports packaged, dev and env overrides", () => {
  const packaged = sc.resolveServicePaths({
    isPackaged: true,
    resourcesPath: "D:\\app\\resources",
    repoRoot: "I:\\repo",
    env: {},
  });
  assert.equal(packaged.rhServiceExe, "D:\\app\\rh-service.exe");
  assert.equal(packaged.hubExe, "D:\\app\\resources\\hub\\rh-hub.exe");
  assert.equal(packaged.webRoot, "D:\\app\\resources\\hub\\web");

  const dev = sc.resolveServicePaths({
    isPackaged: false,
    resourcesPath: "",
    repoRoot: "I:\\repo",
    launchInfo: { exe: "I:\\repo\\build\\bin\\Release\\rh-hub.exe", webRoot: "I:\\repo\\build\\web" },
    env: {},
  });
  assert.equal(dev.rhServiceExe, path.join("I:\\repo", "build", "bin", "Release", "rh-service.exe"));
  assert.equal(dev.hubExe, "I:\\repo\\build\\bin\\Release\\rh-hub.exe");
  assert.equal(dev.webRoot, "I:\\repo\\build\\web");

  const override = sc.resolveServicePaths({
    isPackaged: true,
    resourcesPath: "D:\\app\\resources",
    repoRoot: "I:\\repo",
    env: {
      RENAMEHUB_SERVICE_EXE: "X:\\svc.exe",
      RENAMEHUB_SERVICE_HUB_EXE: "X:\\hub.exe",
      RENAMEHUB_SERVICE_WEB_ROOT: "X:\\web",
    },
  });
  assert.equal(override.rhServiceExe, "X:\\svc.exe");
  assert.equal(override.hubExe, "X:\\hub.exe");
  assert.equal(override.webRoot, "X:\\web");
});
