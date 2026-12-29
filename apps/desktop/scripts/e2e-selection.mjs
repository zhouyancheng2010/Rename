import { _electron as electron } from "playwright-core";
import { mkdir, rm, writeFile } from "node:fs/promises";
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
const profileDir = path.join(repoRoot, "build", "e2e-selection", "profile");
const selectionDir = path.join(repoRoot, "build", "e2e-selection");
const artifactDir = path.join(repoRoot, "artifacts", "packaged");
await mkdir(profileDir, { recursive: true });
await mkdir(artifactDir, { recursive: true });
await rm(path.join(profileDir, "data"), { recursive: true, force: true });

const demo = "D:\\ProgramData\\RenameHub\\demo";
const otherDir = "D:\\ProgramData\\RenameHub\\demo-run";
const selectionFile = path.join(selectionDir, "selection.json");
await writeFile(
  selectionFile,
  JSON.stringify([
    path.join(demo, "001-内科项目-受控图纸-A0.pdf"),
    path.join(demo, "002-内科项目-受控图纸-A1.pdf"),
    path.join(otherDir, "内科项目-受控图纸-A0.pdf"),
  ]),
  "utf8",
);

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

const env = {
  ...process.env,
  RENAMEHUB_E2E: "1",
  RENAMEHUB_USER_DATA: profileDir,
  RENAMEHUB_HUB_PORT: String(port),
};
delete env.ELECTRON_RUN_AS_NODE;
delete env.RENAMEHUB_URL;
delete env.RENAMEHUB_HUB_EXE;
delete env.RENAMEHUB_WEB_ROOT;
delete env.RENAMEHUB_DATA_DIR;

const errors = [];
let app;
try {
  app = await electron.launch({
    executablePath: stageExe,
    args: [`--selection-file=${selectionFile}`],
    env,
    timeout: 60000,
  });
  const page = await app.firstWindow({ timeout: 30000 });
  page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
  page.on("console", (message) => {
    if (message.type() === "error") errors.push(`console: ${message.text()}`);
  });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 30000 });
  await page.locator(".rh-pill.is-accent").waitFor({ timeout: 15000 });
  await page.waitForTimeout(800);
  const pill = (await page.locator(".rh-pill.is-accent").innerText()).replace(/\s+/g, " ").trim();
  const external = await page.locator(".external-selection").count();
  const notice = external
    ? (await page.locator(".external-selection").innerText()).replace(/\s+/g, " ").trim()
    : "";
  await page.screenshot({ path: path.join(artifactDir, "packaged-selection.png"), fullPage: false });
  console.log(`SELECTION_PILL=${pill}`);
  console.log(`EXTERNAL_NOTICE=${notice}`);
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (!pill.includes("已选 3 个文件")) throw new Error(`unexpected selection pill: ${pill}`);
  if (external < 1) throw new Error("cross-folder selection notice missing");
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("SELECTION_E2E_OK");
} finally {
  if (app) await Promise.race([app.close().catch(() => {}), delay(15000)]);
}

const deadline = Date.now() + 10000;
let stopped = false;
while (Date.now() < deadline) {
  if (!(await health(hubUrl))) {
    stopped = true;
    break;
  }
  await delay(300);
}
if (!stopped) throw new Error("Bundled Local Hub was not stopped after app exit");
