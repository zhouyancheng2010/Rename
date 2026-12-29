import { _electron as electron } from "playwright-core";
import { createRequire } from "node:module";
import { mkdir, rm } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const desktopRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const repoRoot = path.resolve(desktopRoot, "..", "..");
const mode = process.argv[2] || "attach";
const attachUrl = "http://127.0.0.1:18420";
const spawnPort = 18431;
const spawnUrl = `http://127.0.0.1:${spawnPort}`;
const demoPath = process.env.RENAMEHUB_E2E_DEMO || "D:\\ProgramData\\RenameHub\\demo";
const artifactDir = path.join(repoRoot, "artifacts", "desktop");
const e2eRoot = path.join(repoRoot, "build", "e2e-desktop");
const profileDir = path.join(e2eRoot, `profile-${mode}`);
const hubDataDir = path.join(e2eRoot, "hub-data");

function delay(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

async function health(url) {
  try {
    const response = await fetch(`${url}/api/v1/health`, { signal: AbortSignal.timeout(1500) });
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

if (mode !== "attach" && mode !== "spawn") {
  throw new Error("Usage: node scripts/e2e.mjs [attach|spawn]");
}

if (mode === "attach" && !(await health(attachUrl))) {
  throw new Error(`Attach mode requires a running Local Hub at ${attachUrl}.`);
}
if (mode === "spawn" && (await health(spawnUrl))) {
  throw new Error(`Port ${spawnPort} already has a healthy service; cannot test self-start.`);
}

await rm(profileDir, { recursive: true, force: true });
await mkdir(profileDir, { recursive: true });
await mkdir(artifactDir, { recursive: true });

const env = {
  ...process.env,
  RENAMEHUB_E2E: "1",
  RENAMEHUB_USER_DATA: profileDir,
};
delete env.ELECTRON_RUN_AS_NODE;

let targetUrl;
if (mode === "attach") {
  targetUrl = attachUrl;
  env.RENAMEHUB_URL = attachUrl;
  delete env.RENAMEHUB_HUB_PORT;
  delete env.RENAMEHUB_DATA_DIR;
} else {
  targetUrl = spawnUrl;
  delete env.RENAMEHUB_URL;
  env.RENAMEHUB_HUB_PORT = String(spawnPort);
  env.RENAMEHUB_HUB_EXE = path.join(repoRoot, "build", "bin", "Release", "rh-hub.exe");
  env.RENAMEHUB_WEB_ROOT = path.join(repoRoot, "build", "web");
  env.RENAMEHUB_DATA_DIR = hubDataDir;
  await rm(hubDataDir, { recursive: true, force: true });
}

const electronPath = process.env.RENAMEHUB_ELECTRON_EXE || require("electron");
const errors = [];
let app;
try {
  app = await electron.launch({
    executablePath: electronPath,
    args: [desktopRoot],
    cwd: desktopRoot,
    env,
    timeout: 60000,
  });
  const page = await app.firstWindow({ timeout: 30000 });
  page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
  page.on("console", (message) => {
    if (message.type() === "error") {
      errors.push(`console: ${message.text()}`);
    }
  });

  await page.locator(".tool-rail").waitFor({ timeout: 30000 });
  await page.getByText("文件重命名").first().waitFor({ timeout: 30000 });
  const dashboardScreenshot = path.join(artifactDir, `electron-dashboard-${mode}.png`);
  await page.screenshot({ path: dashboardScreenshot, fullPage: false });
  await page.goto(`${targetUrl}/#/files?path=${encodeURIComponent(demoPath)}`, {
    waitUntil: "networkidle",
  });
  await page.getByText("001-内科项目-受控图纸-A0.pdf").first().waitFor({ timeout: 30000 });
  const title = await page.title();
  const pageUrl = page.url();
  const isDesktop = await page.evaluate(
    () => window.renamehubDesktop && window.renamehubDesktop.isDesktop === true,
  );
  const defaultDark = (await page.locator("html.dark").count()) > 0;
  const lightSidebar = await page
    .locator(".tool-rail")
    .evaluate((element) => getComputedStyle(element).backgroundColor);

  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  const darkSidebar = await page
    .locator(".tool-rail")
    .evaluate((element) => getComputedStyle(element).backgroundColor);
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ state: "detached", timeout: 5000 });

  const screenshotPath = path.join(artifactDir, `electron-workbench-${mode}.png`);
  await page.screenshot({ path: screenshotPath, fullPage: false });

  console.log(`MODE=${mode}`);
  console.log(`TARGET_URL=${targetUrl}`);
  console.log(`PAGE_URL=${pageUrl}`);
  console.log(`TITLE=${title}`);
  console.log(`DESKTOP_BRIDGE=${isDesktop}`);
  console.log(`DEFAULT_DARK=${defaultDark}`);
  console.log(`LIGHT_SIDEBAR=${lightSidebar}`);
  console.log(`DARK_SIDEBAR=${darkSidebar}`);
  console.log(`SCREENSHOT=${screenshotPath}`);
  console.log(`DASHBOARD_SCREENSHOT=${dashboardScreenshot}`);
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) {
    console.log(error);
  }

  if (!pageUrl.startsWith(targetUrl)) {
    throw new Error(`Unexpected page URL: ${pageUrl}`);
  }
  if (!isDesktop) {
    throw new Error("Preload bridge was not exposed.");
  }
  if (defaultDark) {
    throw new Error("Desktop default theme must be light.");
  }
  if (errors.length > 0) {
    throw new Error("Renderer reported errors.");
  }
} finally {
  if (app) {
    await Promise.race([
      app.close().catch(() => {}),
      delay(15000),
    ]);
  }
}

if (mode === "attach") {
  if (!(await waitForHealth(attachUrl, true, 5000))) {
    throw new Error("Attach mode must not stop the existing Local Hub.");
  }
  console.log("ATTACH_MODE_OK");
} else {
  if (!(await waitForHealth(spawnUrl, false, 10000))) {
    throw new Error("Self-started Local Hub was not stopped when the desktop app exited.");
  }
  if (!(await health(attachUrl))) {
    throw new Error("Spawn mode must not affect the existing Local Hub on 18420.");
  }
  console.log("SELF_START_MODE_OK");
}
