// LAN access switch smoke test for the RenameHub desktop shell (DEP-015 / WEB-007).
//
// Verifies that:
//   * default state is loopback-only (127.0.0.1), no LAN listener;
//   * an unconfirmed LAN request is refused and stays on loopback;
//   * an explicitly confirmed LAN request (env or config file) binds a
//     non-loopback address successfully, removes the page token, rejects
//     unauthenticated API calls with 401, accepts login + session cookie,
//     rejects foreign Origin / missing CSRF origin, and disabling immediately
//     stops the non-loopback listener;
//   * RENAMEHUB_LAN_ACCESS=0 overrides enabled config files;
//   * the Hub's persisted opt-in (data-dir/lan-access.json) is followed when
//     the desktop has no explicit config;
//   * a bind failure falls back to loopback and records the fallback;
//   * the existing Hub on 18420 is never touched (when it is running).
//
// Usage: node scripts/lan-access-smoke.mjs
// Evidence: artifacts/release/lan-access-verification/<timestamp>/
// The script never writes passwords, tokens or cookies into evidence.

import { _electron as electron } from "playwright-core";
import { createRequire } from "node:module";
import { existsSync } from "node:fs";
import { mkdir, readFile, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const desktopRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const repoRoot = path.resolve(desktopRoot, "..", "..");
const electronPath = process.env.RENAMEHUB_ELECTRON_EXE || require("electron");
const hubExe =
  process.env.RENAMEHUB_SMOKE_HUB_EXE || path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe");
const webRoot = process.env.RENAMEHUB_SMOKE_WEB_ROOT || path.join(repoRoot, "build", "web");
const port = 18433;
const hubUrl = `http://127.0.0.1:${port}`;
const existingUrl = "http://127.0.0.1:18420";
const workRoot = path.join(repoRoot, "build", "lan-access-smoke");
const stamp = new Date()
  .toISOString()
  .replace(/[-:]/g, "")
  .replace(/\.\d+Z$/, "Z")
  .replace("T", "-");
const evidenceDir = path.join(repoRoot, "artifacts", "release", "lan-access-verification", stamp);

function delay(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

// `/api/v1/auth/status` is public in both modes and doubles as the readiness
// probe (LAN `/api/v1/health` requires a session).
async function hubStatus(url, timeoutMs = 1500) {
  try {
    const response = await fetch(`${url}/api/v1/auth/status`, { signal: AbortSignal.timeout(timeoutMs) });
    if (!response.ok) {
      return null;
    }
    const body = await response.json();
    return body.ok === true && body.data ? body.data : null;
  } catch {
    return null;
  }
}

async function waitForMode(url, mode, timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const status = await hubStatus(url, 1200);
    if (status && status.mode === mode) {
      return status;
    }
    await delay(250);
  }
  return null;
}

async function waitForStopped(url, timeoutMs = 12000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if ((await hubStatus(url, 800)) === null) {
      return true;
    }
    await delay(200);
  }
  return false;
}

function lanAddress() {
  const interfaces = os.networkInterfaces();
  const candidates = [];
  for (const entries of Object.values(interfaces)) {
    for (const entry of entries || []) {
      if (entry.family === "IPv4" && !entry.internal && !entry.address.startsWith("169.254.")) {
        candidates.push(entry.address);
      }
    }
  }
  const preferred =
    candidates.find((address) => address.startsWith("192.168.")) ||
    candidates.find((address) => address.startsWith("10.")) ||
    candidates.find((address) => /^172\.(1[6-9]|2[0-9]|3[01])\./.test(address)) ||
    candidates.find((address) => /^100\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\./.test(address));
  return preferred || candidates[0] || "";
}

const lanIp = lanAddress();
const lanBase = lanIp ? `http://${lanIp}:${port}` : "";

async function readOnceCredentials(hubDataDir) {
  try {
    const text = await readFile(path.join(hubDataDir, "lan-credentials-once.txt"), "utf8");
    const user = /^username:\s*(\S+)\s*$/m.exec(text)?.[1] || "";
    const password = /^password:\s*(\S+)\s*$/m.exec(text)?.[1] || "";
    if (!user || !password) {
      return null;
    }
    return { username: user, password };
  } catch {
    return null;
  }
}

async function login(baseUrl, username, password, origin = "") {
  const headers = { "Content-Type": "application/json" };
  if (origin) {
    headers.Origin = origin;
  }
  const response = await fetch(`${baseUrl}/api/v1/auth/login`, {
    method: "POST",
    headers,
    body: JSON.stringify({ username, password }),
  });
  let body = null;
  try {
    body = await response.json();
  } catch {
    body = null;
  }
  const setCookie =
    typeof response.headers.getSetCookie === "function"
      ? response.headers.getSetCookie().join("; ")
      : response.headers.get("set-cookie") || "";
  const cookie = /rh_session=([0-9a-f]+)/.exec(setCookie)?.[1] || "";
  return { status: response.status, cookie, setCookie, body };
}

async function api(baseUrl, requestPath, { method = "GET", cookie = "", origin = "", body = null } = {}) {
  const headers = {};
  if (cookie) {
    headers.Cookie = `rh_session=${cookie}`;
  }
  if (origin) {
    headers.Origin = origin;
  }
  if (body !== null) {
    headers["Content-Type"] = "application/json";
  }
  try {
    const response = await fetch(`${baseUrl}${requestPath}`, {
      method,
      headers,
      body: body !== null ? JSON.stringify(body) : undefined,
      signal: AbortSignal.timeout(6000),
    });
    let payload = null;
    try {
      payload = await response.json();
    } catch {
      payload = null;
    }
    return { status: response.status, code: payload?.code || "", body: payload };
  } catch (error) {
    return { status: 0, code: "network_error", body: null, error: error.message };
  }
}

// Cases with expect.lan=true start the Hub in LAN mode and run the full
// login/session/Origin/disable verification. expect.disable=true disables LAN
// through the authenticated API and verifies the non-loopback listener is gone.
const cases = [
  {
    name: "default",
    env: {},
    desktopConfig: null,
    hubConfig: null,
    expect: {
      requested: false,
      confirmed: false,
      fallback: false,
      effectiveHost: "127.0.0.1",
      source: "default",
      mode: "loopback",
      authRequired: false,
      logIncludes: ["LAN access: disabled (loopback only)"],
      stderrIncludes: [],
      lanReachable: false,
    },
  },
  {
    name: "unconfirmed-env",
    env: { RENAMEHUB_LAN_ACCESS: "1" },
    desktopConfig: null,
    hubConfig: null,
    expect: {
      requested: true,
      confirmed: false,
      fallback: false,
      effectiveHost: "127.0.0.1",
      source: "env",
      mode: "loopback",
      authRequired: false,
      logIncludes: ["refused (unconfirmed)"],
      stderrIncludes: [],
      lanReachable: false,
    },
  },
  {
    name: "confirmed-env",
    env: {
      RENAMEHUB_LAN_ACCESS: "1",
      RENAMEHUB_LAN_CONFIRM: "1",
      RENAMEHUB_LAN_BIND: "0.0.0.0",
    },
    desktopConfig: null,
    hubConfig: null,
    expect: {
      requested: true,
      confirmed: true,
      fallback: false,
      effectiveHost: "0.0.0.0",
      source: "env",
      mode: "lan",
      authRequired: true,
      lanReachable: true,
      logIncludes: ["LAN access ENABLED via env", "Login is required"],
      stderrIncludes: ["WARNING: LAN access is ENABLED"],
      disable: true,
    },
  },
  {
    name: "confirmed-config",
    env: {},
    desktopConfig: {
      schema: 1,
      enabled: true,
      confirmed: true,
      bindAddress: "0.0.0.0",
      requireAuthentication: true,
      httpsRecommended: true,
    },
    hubConfig: null,
    expect: {
      requested: true,
      confirmed: true,
      fallback: false,
      effectiveHost: "0.0.0.0",
      source: "config",
      mode: "lan",
      authRequired: true,
      lanReachable: true,
      logIncludes: ["LAN access ENABLED via config", "Login is required"],
      stderrIncludes: ["WARNING: LAN access is ENABLED"],
      disable: true,
    },
  },
  {
    name: "persisted-hub-lan",
    env: {},
    desktopConfig: null,
    hubConfig: {
      schema: 1,
      enabled: true,
      confirmed: true,
      bindAddress: "0.0.0.0",
      requireAuthentication: true,
      httpsRecommended: true,
    },
    expect: {
      requested: true,
      confirmed: true,
      fallback: false,
      effectiveHost: "0.0.0.0",
      source: "hub-persisted",
      mode: "lan",
      authRequired: true,
      lanReachable: true,
      logIncludes: ["LAN access ENABLED via hub-persisted", "Login is required"],
      stderrIncludes: ["WARNING: LAN access is ENABLED"],
      disable: true,
    },
  },
  {
    name: "env-disable-overrides-config",
    env: { RENAMEHUB_LAN_ACCESS: "0" },
    desktopConfig: {
      schema: 1,
      enabled: true,
      confirmed: true,
      bindAddress: "0.0.0.0",
      requireAuthentication: true,
      httpsRecommended: true,
    },
    hubConfig: {
      schema: 1,
      enabled: true,
      confirmed: true,
      bindAddress: "0.0.0.0",
      requireAuthentication: true,
      httpsRecommended: true,
    },
    expect: {
      requested: false,
      confirmed: false,
      fallback: false,
      effectiveHost: "127.0.0.1",
      source: "env-disabled",
      mode: "loopback",
      authRequired: false,
      logIncludes: ["LAN access: disabled (loopback only)"],
      stderrIncludes: [],
      lanReachable: false,
    },
  },
  {
    name: "confirmed-env-bind-failure",
    env: {
      RENAMEHUB_LAN_ACCESS: "1",
      RENAMEHUB_LAN_CONFIRM: "1",
      RENAMEHUB_LAN_BIND: "192.0.2.10",
    },
    desktopConfig: null,
    hubConfig: null,
    expect: {
      requested: true,
      confirmed: true,
      fallback: true,
      effectiveHost: "127.0.0.1",
      source: "env",
      mode: "loopback",
      authRequired: false,
      lanReachable: false,
      logIncludes: ["LAN access ENABLED via env", "LAN bind on 192.0.2.10 failed", "falling back to 127.0.0.1"],
      stderrIncludes: ["failed to listen on 192.0.2.10"],
      fallbackReasonIncludes: "failed to listen",
    },
  },
];

async function readText(filePath) {
  try {
    return await readFile(filePath, "utf8");
  } catch {
    return "";
  }
}

async function readState(profileDir) {
  try {
    return JSON.parse(await readText(path.join(profileDir, "lan-access-state.json")));
  } catch {
    return null;
  }
}

async function waitForState(profileDir, predicate, timeoutMs = 8000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const state = await readState(profileDir);
    if (state && predicate(state)) {
      return state;
    }
    await delay(250);
  }
  return null;
}

// Full LAN-mode verification: no embedded token, 401 without session, login,
// cookie access, Origin/CSRF rejection, and immediate disable.
async function verifyLanMode({ errors, hubDataDir, expectDisable }) {
  const page = await fetch(`${lanBase}/`, { signal: AbortSignal.timeout(5000) });
  const html = await page.text();
  if (html.includes("rh-token") || html.includes("__RH_TOKEN__")) {
    errors.push("LAN page still embeds rh-token or the __RH_TOKEN__ marker");
  }
  const unauth = await api(lanBase, "/api/v1/drives");
  if (unauth.status !== 401) {
    errors.push(`unauthenticated LAN /api/v1/drives expected 401, got ${unauth.status}`);
  }
  const health = await api(lanBase, "/api/v1/health");
  if (health.status !== 401) {
    errors.push(`unauthenticated LAN /api/v1/health expected 401, got ${health.status}`);
  }
  const creds = await readOnceCredentials(hubDataDir);
  if (!creds) {
    errors.push("one-time credentials file was not created on the first LAN start");
    return;
  }
  const loginResult = await login(lanBase, creds.username, creds.password);
  if (loginResult.status !== 200 || !loginResult.cookie) {
    errors.push(`LAN login expected 200 + session cookie, got ${loginResult.status}`);
    return;
  }
  if (!/HttpOnly/i.test(loginResult.setCookie) || !/SameSite=Strict/i.test(loginResult.setCookie)) {
    errors.push("session cookie is not HttpOnly + SameSite=Strict");
  }
  const authed = await api(lanBase, "/api/v1/drives", { cookie: loginResult.cookie });
  if (authed.status !== 200) {
    errors.push(`authenticated LAN /api/v1/drives expected 200, got ${authed.status}`);
  }
  const badOrigin = await api(lanBase, "/api/v1/selection", {
    method: "POST",
    cookie: loginResult.cookie,
    origin: "http://evil.example",
    body: { paths: [] },
  });
  if (badOrigin.status !== 403 || badOrigin.code !== "origin_not_allowed") {
    errors.push(`foreign Origin POST expected 403 origin_not_allowed, got ${badOrigin.status} ${badOrigin.code}`);
  }
  const noOrigin = await api(lanBase, "/api/v1/selection", {
    method: "POST",
    cookie: loginResult.cookie,
    body: { paths: [] },
  });
  if (noOrigin.status !== 403 || noOrigin.code !== "csrf_origin_required") {
    errors.push(`POST without Origin/Referer expected 403 csrf_origin_required, got ${noOrigin.status} ${noOrigin.code}`);
  }
  const goodOrigin = await api(lanBase, "/api/v1/selection", {
    method: "POST",
    cookie: loginResult.cookie,
    origin: lanBase,
    body: { paths: [] },
  });
  if (goodOrigin.status !== 200) {
    errors.push(`same-origin POST expected 200, got ${goodOrigin.status}`);
  }
  if (!expectDisable) {
    return;
  }
  const disabled = await api(lanBase, "/api/v1/lan/disable", {
    method: "POST",
    cookie: loginResult.cookie,
    origin: lanBase,
    body: {},
  });
  if (disabled.status !== 200) {
    errors.push(`LAN disable expected 200, got ${disabled.status} ${disabled.code}`);
    return;
  }
  const back = await waitForMode(hubUrl, "loopback", 10000);
  if (!back) {
    errors.push("Hub did not return to loopback after disable");
  }
  const lanProbe = await api(lanBase, "/api/v1/auth/status");
  if (lanProbe.status !== 0) {
    errors.push(`LAN address still reachable after disable (status ${lanProbe.status})`);
  }
  const pageAfter = await fetch(`${hubUrl}/`, { signal: AbortSignal.timeout(5000) });
  const htmlAfter = await pageAfter.text();
  if (!/name="rh-token" content="[0-9a-f]+"/.test(htmlAfter)) {
    errors.push("loopback page after disable does not carry a fresh rh-token");
  }
  const oldSession = await api(hubUrl, "/api/v1/drives", { cookie: loginResult.cookie });
  if (oldSession.status !== 401) {
    errors.push(`old LAN session expected 401 after disable, got ${oldSession.status}`);
  }
}

const results = [];
let failed = 0;

if (!existsSync(hubExe)) {
  throw new Error(`Local Hub binary was not found: ${hubExe}. Run Build All first.`);
}
if (!existsSync(path.join(webRoot, "index.html"))) {
  throw new Error(`Web build was not found: ${webRoot}. Run Build All first.`);
}
const existingRunning = (await hubStatus(existingUrl, 1500)) !== null;
if (!existingRunning) {
  console.log("NOTE: existing Local Hub on 18420 is not running; skipping the unaffected-check.");
}
if (!lanIp) {
  console.log("WARNING: no non-loopback IPv4 address detected; LAN cases cannot be verified.");
}
await rm(workRoot, { recursive: true, force: true });
await mkdir(workRoot, { recursive: true });
await mkdir(evidenceDir, { recursive: true });

for (const testCase of cases) {
  const profileDir = path.join(workRoot, `profile-${testCase.name}`);
  const hubDataDir = path.join(workRoot, `hub-data-${testCase.name}`);
  await rm(profileDir, { recursive: true, force: true });
  await rm(hubDataDir, { recursive: true, force: true });
  await mkdir(profileDir, { recursive: true });
  await mkdir(hubDataDir, { recursive: true });
  if (testCase.desktopConfig) {
    await writeFile(
      path.join(profileDir, "lan-access.json"),
      `${JSON.stringify(testCase.desktopConfig, null, 2)}\n`,
      "utf8",
    );
  }
  if (testCase.hubConfig) {
    await writeFile(
      path.join(hubDataDir, "lan-access.json"),
      `${JSON.stringify(testCase.hubConfig, null, 2)}\n`,
      "utf8",
    );
  }

  const env = {
    ...process.env,
    RENAMEHUB_E2E: "1",
    RENAMEHUB_USER_DATA: profileDir,
    RENAMEHUB_HUB_PORT: String(port),
    RENAMEHUB_HUB_EXE: hubExe,
    RENAMEHUB_WEB_ROOT: webRoot,
    RENAMEHUB_DATA_DIR: hubDataDir,
  };
  delete env.ELECTRON_RUN_AS_NODE;
  delete env.RENAMEHUB_URL;
  delete env.RENAMEHUB_LAN_ACCESS;
  delete env.RENAMEHUB_LAN_CONFIRM;
  delete env.RENAMEHUB_LAN_BIND;
  for (const [key, value] of Object.entries(testCase.env)) {
    env[key] = value;
  }

  const errors = [];
  let app;
  const startedAt = Date.now();
  const expect = testCase.expect;
  try {
    if (await hubStatus(hubUrl, 800)) {
      throw new Error(`Port ${port} already has a healthy service before case ${testCase.name}.`);
    }
    app = await electron.launch({
      executablePath: electronPath,
      args: [desktopRoot],
      cwd: desktopRoot,
      env,
      timeout: 60000,
    });
    const page = await app.firstWindow({ timeout: 30000 });
    page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
    const expectedMode = expect.mode;
    const ready = await waitForMode(hubUrl, expectedMode, 25000);
    if (!ready) {
      errors.push(`Local Hub on ${port} did not reach ${expectedMode} mode`);
    }
    // Give the desktop shell a moment to finish writing state/log lines and to
    // reconcile its state with the Hub's auth/status endpoint.
    let state = await waitForState(
      profileDir,
      (candidate) =>
        candidate.mode === expect.mode &&
        candidate.source === expect.source &&
        candidate.fallback === expect.fallback,
      8000,
    );
    await delay(500);
    if (!state) {
      state = await readState(profileDir);
      if (!state) {
        errors.push("lan-access-state.json was missing or invalid JSON");
      }
    }
    const desktopLog = await readText(path.join(profileDir, "logs", "desktop.log"));
    const stderrLog = await readText(path.join(profileDir, "logs", "local-hub.stderr.log"));
    if (state) {
      for (const field of [
        "requested",
        "confirmed",
        "fallback",
        "effectiveHost",
        "source",
        "mode",
        "authRequired",
      ]) {
        if (state[field] !== expect[field]) {
          errors.push(
            `state.${field} expected ${JSON.stringify(expect[field])} but was ${JSON.stringify(state[field])}`,
          );
        }
      }
      if (expect.fallbackReasonIncludes) {
        if (!String(state.fallbackReason || "").includes(expect.fallbackReasonIncludes)) {
          errors.push(
            `state.fallbackReason expected to include ${JSON.stringify(expect.fallbackReasonIncludes)} but was ${JSON.stringify(state.fallbackReason || "")}`,
          );
        }
      }
    }
    for (const needle of expect.logIncludes) {
      if (!desktopLog.includes(needle)) {
        errors.push(`desktop.log did not include ${JSON.stringify(needle)}`);
      }
    }
    for (const needle of expect.stderrIncludes) {
      if (!stderrLog.includes(needle)) {
        errors.push(`local-hub.stderr.log did not include ${JSON.stringify(needle)}`);
      }
    }
    if (expect.stderrIncludes.length === 0 && stderrLog.includes("WARNING: LAN access is ENABLED")) {
      errors.push("local-hub.stderr.log contains a LAN-enabled warning but none was expected");
    }
    if (expect.lanReachable) {
      if (!lanIp) {
        errors.push("no LAN address available for LAN reachability check");
      } else {
        await verifyLanMode({
          errors,
          hubDataDir,
          expectDisable: expect.disable === true,
        });
        if (expect.disable) {
          const synced = await waitForState(profileDir, (candidate) => candidate.mode === "loopback", 10000);
          if (!synced) {
            errors.push("desktop state did not sync to loopback after LAN was disabled");
          }
        }
      }
    } else {
      // Loopback/fallback cases must not expose a non-loopback listener.
      if (lanIp) {
        const exposed = await api(lanBase, "/api/v1/auth/status");
        if (exposed.status !== 0) {
          errors.push(`Local Hub was reachable on the LAN address ${lanIp}:${port} even though loopback was expected`);
        }
      }
    }
    if (errors.length > 0) {
      failed += 1;
    }
    const caseResult = {
      name: testCase.name,
      passed: errors.length === 0,
      durationMs: Date.now() - startedAt,
      errors,
      state,
      expected: expect,
      lanAddress: lanIp,
    };
    results.push(caseResult);
    await writeFile(
      path.join(evidenceDir, `state-${testCase.name}.json`),
      `${JSON.stringify(state, null, 2)}\n`,
      "utf8",
    );
    await writeFile(path.join(evidenceDir, `desktop-${testCase.name}.log`), desktopLog, "utf8");
    await writeFile(path.join(evidenceDir, `stderr-${testCase.name}.log`), stderrLog, "utf8");
    console.log(
      `CASE ${testCase.name}: ${errors.length === 0 ? "PASS" : "FAIL"} state=${JSON.stringify({
        requested: state?.requested,
        confirmed: state?.confirmed,
        fallback: state?.fallback,
        effectiveHost: state?.effectiveHost,
        source: state?.source,
        mode: state?.mode,
        authRequired: state?.authRequired,
      })}`,
    );
    for (const error of errors) {
      console.log(`  ERROR: ${error}`);
    }
  } catch (error) {
    failed += 1;
    results.push({
      name: testCase.name,
      passed: false,
      durationMs: Date.now() - startedAt,
      errors: [error.message],
      state: null,
      expected: testCase.expect,
    });
    console.log(`CASE ${testCase.name}: FAIL ${error.message}`);
  } finally {
    if (app) {
      await Promise.race([app.close().catch(() => {}), delay(15000)]);
    }
    const stopped = await waitForStopped(hubUrl, 12000);
    if (!stopped) {
      failed += 1;
      console.log(`CASE ${testCase.name}: FAIL Local Hub on ${port} was not stopped after app exit`);
    }
    // The temporary data directory can hold bootstrap credentials; never keep
    // it alongside evidence.
    await rm(hubDataDir, { recursive: true, force: true }).catch(() => {});
    await rm(profileDir, { recursive: true, force: true }).catch(() => {});
  }
  if (existingRunning && (await hubStatus(existingUrl, 1500)) === null) {
    failed += 1;
    console.log(`CASE ${testCase.name}: FAIL existing Local Hub on 18420 was affected`);
  }
}

const summary = {
  timestamp: new Date().toISOString(),
  repoRoot,
  hubExe,
  port,
  lanAddress: lanIp,
  existingHubRunning: existingRunning,
  cases: results,
  passed: failed === 0,
  failedCases: failed,
};
await writeFile(path.join(evidenceDir, "result.json"), `${JSON.stringify(summary, null, 2)}\n`, "utf8");
await writeFile(
  path.join(evidenceDir, "summary.md"),
  [
    "# RenameHub LAN access switch smoke test",
    "",
    `- Timestamp: ${summary.timestamp}`,
    `- Hub port: ${port} (isolated; existing 18420 ${existingRunning ? "verified untouched" : "was not running"})`,
    `- LAN address used for exposure/login checks: ${lanIp || "(none detected)"}`,
    `- Result: **${summary.passed ? "PASS" : "FAIL"}** (${results.length - failed}/${results.length} cases passed)`,
    "",
    "| Case | Result | mode | requested | confirmed | fallback | effectiveHost | source |",
    "|---|---|---|---|---|---|---|---|",
    ...results.map((item) => {
      const s = item.state || {};
      return `| ${item.name} | ${item.passed ? "PASS" : "FAIL"} | ${s.mode} | ${s.requested} | ${s.confirmed} | ${s.fallback} | ${s.effectiveHost} | ${s.source} |`;
    }),
    "",
    "## Notes",
    "",
    "- Default state is loopback-only. An unconfirmed LAN request stays on 127.0.0.1.",
    "- A confirmed LAN request binds 0.0.0.0, removes the page token, requires login, rejects unauthenticated API calls with 401, rejects foreign Origin / missing CSRF origin, and disabling immediately stops the non-loopback listener.",
    "- The Hub persists its opt-in in data-dir/lan-access.json; the desktop follows it when it has no explicit config.",
    "- A non-local bind address fails at the Hub and the desktop falls back to 127.0.0.1 while recording the fallback.",
    "- TLS is not built into this Hub build; LAN access is HTTP only. Use a trusted network, firewall rules, or a TLS reverse proxy.",
    "- No passwords, tokens or cookies are written to evidence.",
    "",
  ].join("\n"),
  "utf8",
);

console.log(`EVIDENCE=${evidenceDir}`);
console.log(`LAN_ACCESS_SMOKE_${failed === 0 ? "OK" : "FAILED"} (${results.length - failed}/${results.length} cases passed)`);
if (failed > 0) {
  process.exit(1);
}
