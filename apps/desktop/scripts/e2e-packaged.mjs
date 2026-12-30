import { _electron as electron } from "playwright-core";
import { existsSync } from "node:fs";
import { mkdir, rm } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const desktopRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const repoRoot = path.resolve(desktopRoot, "..", "..");
const stageExe =
  process.env.RENAMEHUB_PACKAGED_EXE ||
  path.join(repoRoot, "build", "stage", "win", "RenameHub", "RenameHub.exe");
const port = 18432;
const hubUrl = `http://127.0.0.1:${port}`;
const existingUrl = "http://127.0.0.1:18420";
const profileDir = path.join(repoRoot, "build", "e2e-packaged", "profile");
const artifactDir = path.join(repoRoot, "artifacts", "packaged");
await mkdir(profileDir, { recursive: true });
await mkdir(artifactDir, { recursive: true });
await rm(path.join(profileDir, "data"), { recursive: true, force: true });

// Packaged layouts (stage, NSIS/MSI install, portable extraction, ZIP) must
// ship the Local Hub, the RenameHubAgent service and the Explorer shell
// extension. Only check files here; registration is verified by the installer
// tests, never by this packaged-app smoke test.
const appRoot = path.dirname(stageExe);
const requiredPackagedFiles = [
  "RenameHub.exe",
  "rh-service.exe",
  "RenameHubShellExt.dll",
  "README.txt",
  "scripts/renamehub-service.ps1",
  "resources/app/package.json",
  "resources/app/src/main.js",
  "resources/app/src/preload.js",
  "resources/app/assets/icon.ico",
  "resources/hub/rh-hub.exe",
  "resources/hub/web/index.html",
];
const missingPackagedFiles = requiredPackagedFiles.filter(
  (relative) => !existsSync(path.join(appRoot, relative)),
);
console.log(`PACKAGED_ROOT=${appRoot}`);
console.log(`MISSING_PACKAGED_FILES=${missingPackagedFiles.length}`);
for (const relative of missingPackagedFiles) console.log(`MISSING=${relative}`);
if (missingPackagedFiles.length > 0) {
  throw new Error(
    `Packaged layout is missing required files: ${missingPackagedFiles.join(", ")}`,
  );
}

function delay(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

async function health(url) {
  try {
    const response = await fetch(`${url}/api/v1/health`, { signal: AbortSignal.timeout(1500) });
    if (!response.ok) return false;
    const body = await response.json();
    return body.ok === true;
  } catch {
    return false;
  }
}

async function waitHealth(url, expected, timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if ((await health(url)) === expected) return true;
    await delay(300);
  }
  return false;
}

const env = { ...process.env, RENAMEHUB_E2E: "1", RENAMEHUB_USER_DATA: profileDir, RENAMEHUB_HUB_PORT: String(port) };
delete env.ELECTRON_RUN_AS_NODE;
delete env.RENAMEHUB_URL;
delete env.RENAMEHUB_HUB_EXE;
delete env.RENAMEHUB_WEB_ROOT;
delete env.RENAMEHUB_DATA_DIR;

const errors = [];
let app;
try {
  app = await electron.launch({ executablePath: stageExe, env, timeout: 60000 });
  const page = await app.firstWindow({ timeout: 30000 });
  page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
  page.on("console", (message) => {
    if (message.type() === "error") errors.push(`console: ${message.text()}`);
  });
  await page.locator(".tool-rail").waitFor({ timeout: 30000 });
  await page.getByText("文件重命名").first().waitFor({ timeout: 30000 });
  const packaged = await app.evaluate(({ app: electronApp }) => ({
    isPackaged: electronApp.isPackaged,
    appPath: electronApp.getAppPath(),
    userData: electronApp.getPath("userData"),
  }));
  const isDesktop = await page.evaluate(() => window.renamehubDesktop?.isDesktop === true);
  const pickerBridge = await page.evaluate(
    () =>
      typeof window.renamehubDesktop?.pickFiles === "function" &&
      typeof window.renamehubDesktop?.pickFolders === "function",
  );
  const screenshot = path.join(artifactDir, "packaged-dashboard.png");
  await page.screenshot({ path: screenshot, fullPage: false });
  console.log(`EXE=${stageExe}`);
  console.log(`IS_PACKAGED=${packaged.isPackaged}`);
  console.log(`APP_PATH=${packaged.appPath}`);
  console.log(`USER_DATA=${packaged.userData}`);
  console.log(`DESKTOP_BRIDGE=${isDesktop}`);
  console.log(`NATIVE_PICKER_BRIDGE=${pickerBridge}`);
  console.log(`HUB_${port}=${await health(hubUrl)}`);
  console.log(`SCREENSHOT=${screenshot}`);
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (!packaged.isPackaged) throw new Error("Packaged app did not report app.isPackaged=true");
  if (!isDesktop) throw new Error("Preload bridge was not exposed");
  if (!pickerBridge) throw new Error("Native file/folder picker bridge was not exposed");
  if (!(await health(hubUrl))) throw new Error("Bundled Local Hub did not start");
  if (errors.length > 0) throw new Error("Renderer reported errors");
} finally {
  if (app) await Promise.race([app.close().catch(() => {}), delay(15000)]);
}

if (!(await waitHealth(hubUrl, false, 10000))) {
  throw new Error("Bundled Local Hub was not stopped after app exit");
}
if (!(await waitHealth(existingUrl, true, 5000))) {
  throw new Error("Packaged app test affected the existing Local Hub on 18420");
}
console.log("PACKAGED_E2E_OK");
