// Starts an isolated RenameHub local Hub for UI tests so the shared service on
// 127.0.0.1:18420 (and build/web) are never touched.
//
// Usage from a UI script:
//   const hub = await startIsolatedHub({ webRoot: process.env.RENAMEHUB_WEB_ROOT });
//   ... run tests against hub.baseUrl ...
//   await hub.stop();
//
// Required: RENAMEHUB_WEB_ROOT pointing at a Vite build output directory
// (e.g. a temp `vite build --outDir <temp>` directory). The Hub binary defaults
// to build/bin/Release/rh-hub.exe and can be overridden with RENAMEHUB_HUB_EXE.
import { spawn, spawnSync } from "node:child_process";
import { access, mkdtemp, rm, stat } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import process from "node:process";

export const EDGE_PATH = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");

async function pathExists(target) {
  try {
    await access(target);
    return true;
  } catch {
    return false;
  }
}

function canListen(port) {
  return new Promise((resolve) => {
    const server = net.createServer();
    server.once("error", () => resolve(false));
    server.once("listening", () => server.close(() => resolve(true)));
    server.listen(port, "127.0.0.1");
  });
}

async function pickFreePort(start) {
  for (let port = start; port < start + 20; port += 1) {
    if (await canListen(port)) return port;
  }
  throw new Error(`没有可用端口（从 ${start} 起尝试 20 个）`);
}

// Prefer an explicit RENAMEHUB_HUB_EXE; otherwise use the newest available
// rh-hub.exe among the shared release output and the round-1 workstream build
// directories, so an isolated test never accidentally runs a stale binary that
// lacks the current job/automation APIs.
async function resolveDefaultHubExe() {
  if (process.env.RENAMEHUB_HUB_EXE) {
    return path.resolve(process.env.RENAMEHUB_HUB_EXE);
  }
  const candidates = [
    path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe"),
    path.join(repoRoot, "build", "agents", "engine-runtime", "bin", "Release", "rh-hub.exe"),
    path.join(repoRoot, "build", "agents", "engine-runtime", "bin-alt", "rh-hub.exe"),
  ];
  let best = "";
  let bestMtime = -1;
  for (const candidate of candidates) {
    try {
      const info = await stat(candidate);
      if (info.mtimeMs > bestMtime) {
        best = candidate;
        bestMtime = info.mtimeMs;
      }
    } catch {
      // Candidate does not exist.
    }
  }
  return best || candidates[0];
}

async function waitForHub(baseUrl, child, timeoutMs) {
  const started = Date.now();
  let lastError = "";
  while (Date.now() - started < timeoutMs) {
    if (child.exitCode !== null) {
      throw new Error(`隔离 Hub 提前退出（exit=${child.exitCode}），请检查端口/参数`);
    }
    try {
      const response = await fetch(`${baseUrl}/`, { signal: AbortSignal.timeout(1500) });
      if (response.ok) {
        const html = await response.text();
        const token = /name="rh-token" content="([0-9a-f]+)"/.exec(html)?.[1] ?? "";
        return token;
      }
      lastError = `HTTP ${response.status}`;
    } catch (error) {
      lastError = error instanceof Error ? error.message : String(error);
    }
    await new Promise((resolve) => setTimeout(resolve, 250));
  }
  throw new Error(`等待隔离 Hub 就绪超时(${timeoutMs}ms): ${lastError}`);
}

/**
 * Starts `rh-hub.exe` on a free loopback port with a temporary data directory
 * and the supplied web build. Returns `{ baseUrl, port, dataDir, token, stop }`.
 */
export async function startIsolatedHub({
  webRoot = process.env.RENAMEHUB_WEB_ROOT || "",
  hubExe = "",
  port = Number(process.env.RENAMEHUB_TEST_PORT || 18436),
  dataDir = "",
  timeoutMs = 30000,
  env = {},
} = {}) {
  if (!webRoot) {
    throw new Error(
      "缺少 RENAMEHUB_WEB_ROOT：请先用临时 outDir 构建 Web（npx vite build --outDir <临时目录>），再以 RENAMEHUB_WEB_ROOT=<临时目录> 运行测试；不要使用 build/web 或安装版。",
    );
  }
  const resolvedWebRoot = path.resolve(webRoot);
  if (!(await pathExists(path.join(resolvedWebRoot, "index.html")))) {
    throw new Error(`RENAMEHUB_WEB_ROOT 下没有 index.html：${resolvedWebRoot}`);
  }
  const resolvedHubExe = path.resolve(hubExe || (await resolveDefaultHubExe()));
  if (!(await pathExists(resolvedHubExe))) {
    throw new Error(`找不到 rh-hub.exe：${resolvedHubExe}（可用 RENAMEHUB_HUB_EXE 指定）`);
  }
  const chosenPort = await pickFreePort(Number.isFinite(port) ? port : 18436);
  const ownDataDir = !dataDir;
  const resolvedDataDir = dataDir
    ? path.resolve(dataDir)
    : await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-hub-"));
  const child = spawn(
    resolvedHubExe,
    ["--port", String(chosenPort), "--data-dir", resolvedDataDir, "--web-root", resolvedWebRoot],
    { stdio: "ignore", windowsHide: true, env: { ...process.env, ...env } },
  );
  const baseUrl = `http://127.0.0.1:${chosenPort}`;
  let token = "";
  try {
    token = await waitForHub(baseUrl, child, timeoutMs);
  } catch (error) {
    try {
      child.kill();
    } catch {
      // Ignore kill failures while cleaning up.
    }
    if (ownDataDir) {
      await rm(resolvedDataDir, { recursive: true, force: true }).catch(() => {});
    }
    throw error;
  }
  let stopped = false;
  async function stop() {
    if (stopped) return;
    stopped = true;
    if (child.exitCode === null) {
      try {
        child.kill();
      } catch {
        // Ignore.
      }
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, 2000);
        child.once("exit", () => {
          clearTimeout(timer);
          resolve();
        });
      });
    }
    if (child.exitCode === null) {
      try {
        spawnSync("taskkill", ["/pid", String(child.pid), "/T", "/F"], { stdio: "ignore" });
      } catch {
        // Ignore.
      }
    }
    if (ownDataDir) {
      await rm(resolvedDataDir, { recursive: true, force: true }).catch(() => {});
    }
  }
  return { baseUrl, port: chosenPort, dataDir: resolvedDataDir, token, stop, pid: child.pid };
}

/**
 * Convenience wrapper for new scripts: use argv[2] when supplied, otherwise
 * start an isolated Hub. Returns `{ baseUrl, hub, stop }`.
 */
export async function ensureHub(baseUrlArg, options = {}) {
  const provided = String(baseUrlArg || "").replace(/\/+$/, "");
  if (provided) {
    return { baseUrl: provided, hub: null, stop: async () => {} };
  }
  const hub = await startIsolatedHub(options);
  return { baseUrl: hub.baseUrl, hub, stop: hub.stop };
}
