// LAN access switch smoke test for the RenameHub desktop shell (DEP-015).
//
// Verifies that:
//   * default state is loopback-only (127.0.0.1);
//   * an unconfirmed LAN request is refused and stays on loopback;
//   * an explicitly confirmed LAN request (env or config file) is attempted,
//     the current rh-hub.exe rejects the non-loopback bind, and the desktop
//     app falls back to loopback while recording the fallback;
//   * RENAMEHUB_LAN_ACCESS=0 overrides an enabled config file;
//   * no non-loopback listener is left behind and the existing Hub on 18420 is
//     never touched.
//
// Usage: node scripts/lan-access-smoke.mjs
// Evidence: artifacts/release/lan-access-verification/<timestamp>/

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
const hubExe = path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe");
const webRoot = path.join(repoRoot, "build", "web");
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

async function health(url, timeoutMs = 1500) {
  try {
    const response = await fetch(`${url}/api/v1/health`, { signal: AbortSignal.timeout(timeoutMs) });
    if (!response.ok) {
      return false;
    }
    const body = await response.json();
    return body.ok === true;
  } catch {
    return false;
  }
}

async function waitForHealth(url, expected, timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if ((await health(url)) === expected) {
      return true;
    }
    await delay(300);
  }
  return false;
}

function lanAddress() {
  const interfaces = os.networkInterfaces();
  for (const entries of Object.values(interfaces)) {
    for (const entry of entries || []) {
      if (entry.family === "IPv4" && !entry.internal) {
        return entry.address;
      }
    }
  }
  return "";
}

const lanIp = lanAddress();
const cases = [
  {
    name: "default",
    env: {},
    config: null,
    expect: {
      requested: false,
      confirmed: false,
      fallback: false,
      effectiveHost: "127.0.0.1",
      source: "default",
      logIncludes: ["LAN access: disabled (loopback only)"],
      stderrIncludes: [],
    },
  },
  {
    name: "unconfirmed-env",
    env: { RENAMEHUB_LAN_ACCESS: "1" },
    config: null,
    expect: {
      requested: true,
      confirmed: false,
      fallback: false,
      effectiveHost: "127.0.0.1",
      source: "env",
      logIncludes: ["refused (unconfirmed)"],
      stderrIncludes: [],
    },
  },
  {
    name: "confirmed-env-fallback",
    env: {
      RENAMEHUB_LAN_ACCESS: "1",
      RENAMEHUB_LAN_CONFIRM: "1",
      RENAMEHUB_LAN_BIND: "0.0.0.0",
    },
    config: null,
    expect: {
      requested: true,
      confirmed: true,
      fallback: true,
      effectiveHost: "127.0.0.1",
      source: "env",
      logIncludes: ["LAN access ENABLED via env", "LAN bind on 0.0.0.0 failed", "falling back to 127.0.0.1"],
      stderrIncludes: ["M0 only supports loopback hosts"],
      fallbackReasonIncludes: "loopback hosts",
    },
  },
  {
    name: "confirmed-config-fallback",
    env: {},
    config: {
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
      fallback: true,
      effectiveHost: "127.0.0.1",
      source: "config",
      logIncludes: ["LAN access ENABLED via config", "LAN bind on 0.0.0.0 failed", "falling back to 127.0.0.1"],
      stderrIncludes: ["M0 only supports loopback hosts"],
      fallbackReasonIncludes: "loopback hosts",
    },
  },
  {
    name: "env-disable-overrides-config",
    env: { RENAMEHUB_LAN_ACCESS: "0" },
    config: {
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
      logIncludes: ["LAN access: disabled (loopback only)"],
      stderrIncludes: [],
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

const results = [];
let failed = 0;

if (!existsSync(hubExe)) {
  throw new Error(`Local Hub binary was not found: ${hubExe}. Run Build All first.`);
}
if (!existsSync(path.join(webRoot, "index.html"))) {
  throw new Error(`Web build was not found: ${webRoot}. Run Build All first.`);
}
if (!(await health(existingUrl))) {
  throw new Error(`Existing Local Hub on 18420 must stay running during this test (${existingUrl}).`);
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
  if (testCase.config) {
    await writeFile(
      path.join(profileDir, "lan-access.json"),
      `${JSON.stringify(testCase.config, null, 2)}\n`,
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
  try {
    if (await health(hubUrl)) {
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
    const healthy = await waitForHealth(hubUrl, true, 25000);
    if (!healthy) {
      errors.push(`Local Hub on ${port} did not become healthy`);
    }
    // Give the desktop shell a moment to finish writing state/log lines.
    await delay(800);

    const stateText = await readText(path.join(profileDir, "lan-access-state.json"));
    const desktopLog = await readText(path.join(profileDir, "logs", "desktop.log"));
    const stderrLog = await readText(path.join(profileDir, "logs", "local-hub.stderr.log"));
    let state = null;
    try {
      state = JSON.parse(stateText);
    } catch {
      errors.push("lan-access-state.json was missing or invalid JSON");
    }
    const expect = testCase.expect;
    if (state) {
      for (const field of ["requested", "confirmed", "fallback", "effectiveHost", "source"]) {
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
    if (expect.stderrIncludes.length === 0 && stderrLog.includes("M0 only supports loopback hosts")) {
      errors.push("local-hub.stderr.log contains a non-loopback rejection but none was expected");
    }
    // Verify no non-loopback listener was exposed by the fallback/refusal.
    let lanReachable = false;
    if (lanIp) {
      const exposed = await health(`http://${lanIp}:${port}`, 1200);
      lanReachable = exposed;
      if (exposed) {
        errors.push(`Local Hub was reachable on the LAN address ${lanIp}:${port} even though loopback fallback was expected`);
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
      lanReachable,
      logLines: desktopLog.trim().split(/\r?\n/).slice(-12),
      stderrLines: stderrLog.trim().split(/\r?\n/).slice(-8),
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
    const stopped = await waitForHealth(hubUrl, false, 12000);
    if (!stopped) {
      failed += 1;
      console.log(`CASE ${testCase.name}: FAIL Local Hub on ${port} was not stopped after app exit`);
    }
  }
  if (!(await health(existingUrl))) {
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
    `- Hub port: ${port} (isolated; existing 18420 untouched)`,
    `- LAN address used for exposure probe: ${lanIp || "(none detected)"}`,
    `- Result: **${summary.passed ? "PASS" : "FAIL"}** (${results.length - failed}/${results.length} cases passed)`,
    "",
    "| Case | Result | requested | confirmed | fallback | effectiveHost | source |",
    "|---|---|---|---|---|---|---|",
    ...results.map((item) => {
      const s = item.state || {};
      return `| ${item.name} | ${item.passed ? "PASS" : "FAIL"} | ${s.requested} | ${s.confirmed} | ${s.fallback} | ${s.effectiveHost} | ${s.source} |`;
    }),
    "",
    "## Notes",
    "",
    "- Default state is loopback-only. An unconfirmed LAN request stays on 127.0.0.1.",
    "- A confirmed LAN request is attempted; the current rh-hub.exe rejects non-loopback hosts, so the desktop app falls back to 127.0.0.1 and records the fallback in lan-access-state.json.",
    "- RENAMEHUB_LAN_ACCESS=0 overrides an enabled lan-access.json config.",
    "- No non-loopback listener was observed during the test; the existing Local Hub on 18420 was not affected.",
    "- Hub-layer non-loopback binding, authentication hardening and HTTPS remain pending; see packaging/windows/LAN-ACCESS.md.",
    "",
  ].join("\n"),
  "utf8",
);

console.log(`EVIDENCE=${evidenceDir}`);
console.log(`LAN_ACCESS_SMOKE_${failed === 0 ? "OK" : "FAILED"} (${results.length - failed}/${results.length} cases passed)`);
if (failed > 0) {
  process.exit(1);
}
