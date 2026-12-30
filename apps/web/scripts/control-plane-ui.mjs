import { chromium } from "playwright-core";
import { mkdir, readFile } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");
const baseUrl = (process.argv[2] || "http://127.0.0.1:18081").replace(/\/+$/, "");
const outputDir = process.argv[3] || path.join(repoRoot, "artifacts", "control-plane");
await mkdir(outputDir, { recursive: true });

const envText = await readFile(path.join(repoRoot, ".env"), "utf8");
const passwordMatch = /^RH_BOOTSTRAP_ADMIN_PASSWORD=(.+)$/m.exec(envText);
const nameMatch = /^RH_BOOTSTRAP_ADMIN_NAME=(.+)$/m.exec(envText);
const adminName = process.env.RH_ADMIN_NAME || (nameMatch ? nameMatch[1].trim() : "admin");
const adminPassword = process.env.RH_ADMIN_PASSWORD || (passwordMatch ? passwordMatch[1].trim() : "");
if (!adminPassword) throw new Error("Admin password was not found");

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1440, height: 900 }, deviceScaleFactor: 1 });
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});
page.on("dialog", (dialog) => dialog.accept());

async function overflow(label) {
  const metrics = await page.evaluate(() => ({
    scrollWidth: document.documentElement.scrollWidth,
    innerWidth: window.innerWidth,
  }));
  if (metrics.scrollWidth > metrics.innerWidth + 1) {
    throw new Error(`${label} overflow: ${metrics.scrollWidth} > ${metrics.innerWidth}`);
  }
}

async function apiLogin() {
  const response = await fetch(`${baseUrl}/api/v1/auth/login`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ name: adminName, pass: adminPassword }),
  });
  if (!response.ok) throw new Error(`secondary login failed: ${response.status}`);
  const payload = await response.json();
  return payload.data.token;
}

let secondaryToken = "";
try {
  await page.goto(`${baseUrl}/?noauto=1`, { waitUntil: "domcontentloaded", timeout: 90000 });
  await page.locator("#loginView").waitFor({ timeout: 20000 });
  await page.getByRole("heading", { name: "登录控制台" }).waitFor({ timeout: 20000 });
  await page.locator("#loginHealth[data-state='online']").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  await overflow("login-desktop");
  await page.screenshot({ path: path.join(outputDir, "login-light.png"), fullPage: false });

  await page.locator("#togglePassword").click();
  const revealed = await page.locator("#password").getAttribute("type");
  const toggleState = await page.locator("#togglePassword").getAttribute("data-visible");
  console.log(`PASSWORD_REVEAL_TYPE=${revealed}`);
  console.log(`PASSWORD_TOGGLE_STATE=${toggleState}`);
  if (revealed !== "text" || toggleState !== "true") {
    throw new Error("Password icon toggle did not reveal the password");
  }
  await page.locator("#togglePassword").click();

  secondaryToken = await apiLogin();

  await page.locator("#name").fill(adminName);
  await page.locator("#password").fill(adminPassword);
  await page.locator("#loginButton").click();
  await page.locator("#consoleView").waitFor({ timeout: 20000 });
  await page.locator("#kpiHealth").filter({ hasText: "在线" }).waitFor({ timeout: 20000 });
  await page.locator("#overviewAuditBody tr").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(600);
  await overflow("console-desktop");
  const userDisplay = await page.locator("#userDisplay").innerText();
  const kpiUsers = await page.locator("#kpiUsers").innerText();
  const kpiSessions = await page.locator("#kpiSessions").innerText();
  const workbenchHref = await page.locator("#openWorkbench").getAttribute("href");
  console.log(`USER_DISPLAY=${userDisplay}`);
  console.log(`KPI_USERS=${kpiUsers}`);
  console.log(`KPI_SESSIONS=${kpiSessions}`);
  console.log(`WORKBENCH_HREF=${workbenchHref}`);
  if (Number(kpiUsers) < 1) throw new Error(`unexpected user count: ${kpiUsers}`);
  if (Number(kpiSessions) < 2) throw new Error(`expected at least 2 sessions, got ${kpiSessions}`);
  await page.screenshot({ path: path.join(outputDir, "console-light.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="sessions"]').click();
  await page.locator("#view-sessions:not([hidden])").waitFor({ timeout: 10000 });
  await page.locator("#sessionsBody tr").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  const sessionRowsBefore = await page.locator("#sessionsBody tr").count();
  const currentBadges = await page.locator("#sessionsBody .badge-success").count();
  await page.screenshot({ path: path.join(outputDir, "console-sessions.png"), fullPage: false });
  const revokeButton = page.locator("#sessionsBody [data-revoke]").first();
  await revokeButton.waitFor({ timeout: 10000 });
  await revokeButton.click();
  await page.locator("#sessionsBody [data-revoke-confirm]").first().click();
  await page.waitForTimeout(1200);
  const sessionRowsAfter = await page.locator("#sessionsBody tr").count();
  console.log(`SESSION_ROWS_BEFORE=${sessionRowsBefore}`);
  console.log(`SESSION_ROWS_AFTER=${sessionRowsAfter}`);
  console.log(`CURRENT_SESSION_BADGES=${currentBadges}`);
  if (sessionRowsAfter !== sessionRowsBefore - 1) {
    throw new Error(`session revoke did not remove a row: ${sessionRowsBefore} -> ${sessionRowsAfter}`);
  }
  if (currentBadges !== 1) throw new Error("current session badge missing");

  await page.locator('.cp-nav-item[data-view="audit"]').click();
  await page.locator("#view-audit:not([hidden])").waitFor({ timeout: 10000 });
  await page.locator("#auditBody tr").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  const auditText = await page.locator("#auditBody").innerText();
  if (!auditText.includes("登录成功")) throw new Error("audit log missing login event");
  if (!auditText.includes("终止会话")) throw new Error("audit log missing revoke event");
  await page.screenshot({ path: path.join(outputDir, "console-audit.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="users"]').click();
  await page.locator("#view-users:not([hidden])").waitFor({ timeout: 10000 });
  await page.locator("#usersBody tr").first().waitFor({ timeout: 20000 });
  const usersText = await page.locator("#usersBody").innerText();
  if (!usersText.includes(adminName)) throw new Error("users table missing admin account");
  await page.screenshot({ path: path.join(outputDir, "console-users.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="system"]').click();
  await page.locator("#view-system:not([hidden])").waitFor({ timeout: 10000 });
  const build = await page.locator("#sysBuild").innerText();
  console.log(`SYSTEM_BUILD=${build}`);
  if (!build || build === "—") throw new Error("system build id missing");
  await page.screenshot({ path: path.join(outputDir, "console-system.png"), fullPage: false });

  await page.locator("#logout").click();
  await page.locator("#loginView").waitFor({ timeout: 20000 });

  await page.setViewportSize({ width: 390, height: 844 });
  await page.waitForTimeout(400);
  await overflow("login-mobile");
  await page.screenshot({ path: path.join(outputDir, "login-mobile.png"), fullPage: false });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("CONTROL_PLANE_UI_OK");
} finally {
  if (secondaryToken) {
    await fetch(`${baseUrl}/api/v1/auth/logout`, {
      method: "POST",
      headers: { Authorization: `Bearer ${secondaryToken}` },
    }).catch(() => {});
  }
  await browser.close();
}
