// Control-plane console i18n test (English mode):
// login page, language toggle + persistence, every console page, modal copy and
// a visible-text scan that fails if any Chinese copy remains untranslated.
//
// Usage: node apps/web/scripts/control-plane-i18n.mjs [baseUrl] [outputDir]
// Defaults: http://127.0.0.1:18086 (isolated control plane) and artifacts/control-plane.
import { chromium } from "playwright-core";
import { mkdir, readFile } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");
const baseUrl = (process.argv[2] || "http://127.0.0.1:18086").replace(/\/+$/, "");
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

await page.addInitScript(() => {
  try {
    localStorage.setItem("renamehub.console.locale", "en");
  } catch (error) {
    // Storage unavailable; the test will fail on the English copy.
  }
});

async function text(selector) {
  return (await page.locator(selector).first().innerText()).replace(/\s+/g, " ").trim();
}

async function texts(selector) {
  return (await page.locator(selector).allInnerTexts()).map((value) => value.replace(/\s+/g, " ").trim());
}

// Visible labels only: the login card also contains hidden MFA/LDAP forms
// whose field labels are intentionally absent from the initial login view.
async function visibleTexts(selector) {
  return (await page.locator(selector).evaluateAll((nodes) =>
    nodes.filter((node) => node.offsetParent !== null).map((node) => (node.innerText || node.textContent || "").replace(/\s+/g, " ").trim())
  ));
}

// Returns visible Chinese text nodes under a root, ignoring the language toggle
// button (which intentionally shows 中文 in English mode) and hidden views.
async function visibleHan(rootSelector) {
  return page.evaluate((selector) => {
    const root = document.querySelector(selector);
    if (!root) return ["<missing root>"];
    const found = [];
    const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
    let node;
    while ((node = walker.nextNode())) {
      const value = node.nodeValue || "";
      if (!/[\u4e00-\u9fff]/.test(value)) continue;
      const el = node.parentElement;
      if (!el) continue;
      if (el.closest("[data-lang-toggle]")) continue;
      if (el.closest("[hidden]")) continue;
      if (el.closest("script, style, template")) continue;
      const trimmed = value.replace(/\s+/g, " ").trim();
      if (trimmed) found.push(trimmed);
    }
    return found;
  }, rootSelector);
}

async function expectNoHan(label, rootSelector) {
  const han = await visibleHan(rootSelector);
  if (han.length > 0) {
    throw new Error(`${label} still shows Chinese: ${han.join(" | ")}`);
  }
}

function expectIncludes(actual, expected, label) {
  if (!actual.includes(expected)) throw new Error(`${label}: expected to include ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`);
}

function expectEqual(actual, expected, label) {
  if (actual !== expected) throw new Error(`${label}: expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`);
}

const VIEW_TITLES = {
  sessions: "Session management",
  audit: "Audit log",
  users: "Users",
  agents: "Agent management",
  organizations: "Organizations & members",
  approvals: "Approvals",
  tasks: "Task queue",
  rules: "Rule & template library",
  license: "License",
  reports: "Reports",
  backups: "Backups & retention",
  system: "System information",
};

try {
  // ---------------- Login page in English ----------------
  await page.goto(`${baseUrl}/?noauto=1`, { waitUntil: "domcontentloaded", timeout: 90000 });
  await page.locator("#loginView").waitFor({ timeout: 20000 });
  await page.locator("#loginHealth[data-state='online']").waitFor({ timeout: 20000 });
  await page.getByRole("heading", { name: "Sign in to the console" }).waitFor({ timeout: 20000 });

  const loginHeading = await text(".login-card h1");
  const loginSub = await text(".login-sub");
  const loginLabels = await visibleTexts(".login-card .field-label");
  const loginButton = await text("#loginButtonText");
  const loginHealth = await text("#loginHealthText");
  const loginRemember = await text(".login-card .remember span");
  const loginRecover = await text("#openRecover");
  const loginNote = await text(".login-note");
  const loginFoot = await text(".login-foot");
  const loginToggle = await text(".login-top-right [data-lang-toggle]");
  const loginToggleTitle = await page.locator(".login-top-right [data-lang-toggle]").getAttribute("title");
  const docTitle = await page.title();
  console.log(`I18N_LOGIN_HEADING=${loginHeading}`);
  console.log(`I18N_LOGIN_LABELS=${loginLabels.join(" | ")}`);
  console.log(`I18N_LOGIN_BUTTON=${loginButton} HEALTH=${loginHealth} TOGGLE=${loginToggle}`);
  console.log(`I18N_LOGIN_DOC_TITLE=${docTitle}`);
  expectEqual(loginHeading, "Sign in to the console", "login heading");
  expectEqual(loginSub, "File Naming Governance Platform", "login subtitle");
  expectEqual(loginLabels.join("|"), "Account|Password", "login field labels");
  expectEqual(loginButton, "Sign in", "login button");
  expectEqual(loginHealth, "Console online", "login health pill");
  expectEqual(loginRemember, "Remember account", "remember account label");
  expectEqual(loginRecover, "Forgot password?", "forgot password link");
  expectIncludes(loginNote, "For authorized RenameHub users only", "login note");
  expectIncludes(loginFoot, "File Naming Governance Platform", "login footer");
  expectEqual(loginToggle, "中文", "login language toggle label");
  expectEqual(loginToggleTitle, "Switch to Chinese", "login language toggle title");
  expectEqual(docTitle, "RenameHub Console", "login document title");
  expectEqual(await page.locator("#name").getAttribute("placeholder"), "Enter account", "account placeholder");
  expectEqual(await page.locator("#password").getAttribute("placeholder"), "Enter password", "password placeholder");
  await expectNoHan("login page", "#loginView");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-login-en.png"), fullPage: false });

  // Toggle to Chinese and back; localStorage persists the choice.
  await page.locator(".login-top-right [data-lang-toggle]").click();
  await page.getByRole("heading", { name: "登录控制台" }).waitFor({ timeout: 10000 });
  expectEqual(await page.evaluate(() => localStorage.getItem("renamehub.console.locale")), "zh", "locale after zh toggle");
  expectEqual(await text(".login-top-right [data-lang-toggle]"), "English", "toggle label in zh");
  await page.locator(".login-top-right [data-lang-toggle]").click();
  await page.getByRole("heading", { name: "Sign in to the console" }).waitFor({ timeout: 10000 });
  expectEqual(await page.evaluate(() => localStorage.getItem("renamehub.console.locale")), "en", "locale after en toggle");

  // ---------------- Login and overview ----------------
  await page.locator("#name").fill(adminName);
  await page.locator("#password").fill(adminPassword);
  await page.locator("#loginButton").click();
  await page.locator("#consoleView").waitFor({ timeout: 20000 });
  await page.locator("#kpiHealth").filter({ hasText: "Online" }).waitFor({ timeout: 20000 });
  await page.waitForTimeout(700);

  expectEqual(await text("#pageTitle"), "Overview", "overview title");
  expectEqual(await text("#pageSubtitle"), "Console status and recent activity", "overview subtitle");
  const navLabels = await page.evaluate(() =>
    [...document.querySelectorAll(".cp-nav-item")]
      .filter((item) => !item.hidden)
      .map((item) => {
        const label = item.querySelector("span:not(.nav-count)");
        return label ? label.textContent.replace(/\s+/g, " ").trim() : "";
      }),
  );
  console.log(`I18N_NAV=${navLabels.join(" | ")}`);
  for (const label of [
    "Overview",
    "Sessions",
    "Audit",
    "Users",
    "Agent",
    "Organizations",
    "Approvals",
    "Tasks",
    "Rules & templates",
    "License",
    "Reports",
    "Backups",
    "System",
  ]) {
    if (!navLabels.includes(label)) throw new Error(`nav missing ${label}: ${navLabels.join(" | ")}`);
  }
  const kpiLabels = await texts("#view-overview .kpi-label");
  expectEqual(kpiLabels.join("|"), "Service status|Database|Active sessions|Users", "overview KPI labels");
  const overviewCards = await texts("#view-overview .card-head h2");
  expectEqual(overviewCards.join("|"), "Recent activity|System information", "overview card headings");
  const overviewHeaders = await texts("#view-overview .table thead th");
  expectEqual(overviewHeaders.join("|"), "Time|Account|Event|Source", "overview audit headers");
  const overviewInfo = await texts("#view-overview .kv dt");
  expectEqual(
    overviewInfo.join("|"),
    "Product version|Uptime|Current session expires|Session lifetime",
    "overview system info labels",
  );
  expectEqual(await text("#openSecurity"), "Security settings", "security button");
  expectEqual(await text("#openWorkbench"), "Local workbench", "workbench button");
  expectEqual(await page.locator("#logout").getAttribute("title"), "Sign out", "logout title");
  // The hint has two legitimate English variants: one when the local Hub is
  // detected and one when it is not running.
  const workbenchHint = await text("#workbenchHint");
  const workbenchHintOk =
    workbenchHint.includes("Local workbench detected") ||
    workbenchHint.includes("The local workbench runs on a Windows computer");
  if (!workbenchHintOk) throw new Error(`workbench hint: unexpected text ${JSON.stringify(workbenchHint)}`);
  expectEqual(await text(".cp-header-right [data-lang-toggle]"), "中文", "console toggle label");
  await expectNoHan("overview page", "#consoleView");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-overview-en.png"), fullPage: false });

  // ---------------- Every console page ----------------
  for (const [view, title] of Object.entries(VIEW_TITLES)) {
    await page.locator(`.cp-nav-item[data-view="${view}"]`).click();
    await page.locator(`#view-${view}:not([hidden])`).waitFor({ timeout: 10000 });
    await page.waitForTimeout(800);
    expectEqual(await text("#pageTitle"), title, `${view} title`);
    await expectNoHan(`${view} page`, "#consoleView");
  }
  console.log("I18N_VIEWS_OK=yes");

  // Per-view copy checks (visit again so the active view is deterministic).
  await page.locator('.cp-nav-item[data-view="sessions"]').click();
  await page.locator("#view-sessions:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(600);
  expectEqual(
    (await texts("#view-sessions .table thead th")).join("|"),
    "Users|Role|Signed in at|Last activity|Expires|Source|Status|Actions",
    "sessions headers",
  );
  expectIncludes(await text("#sessionsSummary"), "active session", "sessions summary");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-sessions-en.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="audit"]').click();
  await page.locator("#view-audit:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(800);
  expectEqual(await page.locator("#auditSearch").getAttribute("placeholder"), "Search account, event or IP", "audit search placeholder");
  const auditOptions = await texts("#auditEventFilter option");
  for (const label of ["All events", "Signed in", "Sign-in failed", "Account locked", "Sign out", "Terminate session"]) {
    if (!auditOptions.includes(label)) throw new Error(`audit event option missing ${label}: ${auditOptions.join(" | ")}`);
  }
  expectEqual(
    (await texts("#view-audit .table thead th")).join("|"),
    "Time|Account|Event|Source IP",
    "audit headers",
  );
  expectIncludes(await text("#auditVerify"), "Verify hash chain", "audit verify button");
  expectIncludes(await text("#auditExport"), "Export CSV", "audit export button");
  expectIncludes(await text("#auditSummary"), "record", "audit summary");
  const auditText = await text("#auditBody");
  expectIncludes(auditText, "Signed in", "audit login event translated");
  expectIncludes(auditText, "Terminate session", "audit revoke event translated");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-audit-en.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="users"]').click();
  await page.locator("#view-users:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(700);
  expectEqual(
    (await texts("#view-users .table thead th")).join("|"),
    "Account|Display name|Role|Created|Active sessions|Actions",
    "users headers",
  );
  expectEqual(await text("#createUser"), "New account", "create user button");
  expectIncludes(await text("#usersSummary"), "account", "users summary");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-users-en.png"), fullPage: false });

  // Modal + modal validation error in English.
  await page.locator("#createUser").click();
  await page.locator("#modal:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(300);
  expectEqual(await text("#modalTitle"), "New account", "modal title");
  expectEqual(await text("#modalConfirm"), "Create account", "modal confirm");
  expectEqual(await text("#modalCancel"), "Cancel", "modal cancel");
  const modalLabels = await texts("#modalBody .mfield label");
  expectEqual(modalLabels.join("|"), "Account|Display name|Role|Initial password", "modal labels");
  const modalOptions = await texts("#newUserRole option");
  expectEqual(
    modalOptions.join("|"),
    "Operator (read-only sessions)|Auditor (read-only audit)|Administrator",
    "modal role options",
  );
  expectEqual(await page.locator("#newUserName").getAttribute("placeholder"), "2-32 letters, digits, dots, underscores or hyphens", "modal account placeholder");
  await expectNoHan("new account modal", "#modal");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-modal-en.png"), fullPage: false });
  await page.locator("#modalConfirm").click();
  await page.locator("#modalError:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(300);
  expectEqual(await text("#modalErrorText"), "Enter an account.", "modal validation error");
  await page.locator("#modalCancel").click();
  await page.locator("#modal").waitFor({ state: "hidden", timeout: 10000 });

  await page.locator('.cp-nav-item[data-view="agents"]').click();
  await page.locator("#view-agents:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(700);
  expectEqual(
    // The agents view also contains the task-dispatch card table; only the
    // first seven headers belong to the agents table.
    (await texts("#view-agents .table thead th")).slice(0, 7).join("|"),
    "Name|Status|Registration code prefix|Token prefix|Created|Last heartbeat|Actions",
    "agents headers",
  );
  expectEqual(await text("#createAgent"), "New Agent", "create agent button");
  expectEqual(await text("#agentDispatchCard .card-head h2"), "Task dispatch", "agent dispatch heading");

  await page.locator('.cp-nav-item[data-view="organizations"]').click();
  await page.locator("#view-organizations:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(800);
  expectEqual(
    // The organizations view also renders a members table below the list.
    (await texts("#view-organizations .table thead th")).slice(0, 5).join("|"),
    "Organizations|Description|Members|Created|Actions",
    "organizations headers",
  );
  expectEqual(await text("#createOrg"), "New organization", "create org button");
  expectIncludes(await text("#orgsBody"), "No organizations yet", "organizations empty state");

  await page.locator('.cp-nav-item[data-view="approvals"]').click();
  await page.locator("#view-approvals:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(800);
  expectEqual(await text("#createApproval"), "New approval", "create approval button");
  expectEqual(
    (await texts("#view-approvals .table thead th")).join("|"),
    "Approval item|Status|Requester|Created|Approver|Actions",
    "approvals headers",
  );
  expectIncludes(await text("#view-approvals .hint-bar"), "Four-eyes principle", "approvals hint");
  expectIncludes(await text("#approvalsBody"), "No approvals yet", "approvals empty state");

  await page.locator('.cp-nav-item[data-view="tasks"]').click();
  await page.locator("#view-tasks:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(800);
  expectEqual(await text("#createTask"), "New task", "create task button");
  expectEqual(
    (await texts("#view-tasks .table thead th")).join("|"),
    "Tasks|Status|Priority|Agent|Attempts|Created|Actions",
    "tasks headers",
  );
  expectIncludes(await text("#view-tasks .hint-bar"), "The control plane queues tasks", "tasks hint");
  expectIncludes(await text("#tasksBody"), "No tasks yet", "tasks empty state");

  await page.locator('.cp-nav-item[data-view="rules"]').click();
  await page.locator("#view-rules:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(900);
  expectEqual(await text("#rulesTabRules"), "Rule library", "rules tab");
  expectEqual(await text("#rulesTabTemplates"), "Template library", "templates tab");
  expectEqual(
    (await texts("#view-rules .table thead th")).join("|"),
    "Name|Version|Status|Organizations|Role scope|Updated|Actions",
    "rules headers",
  );
  expectIncludes(await text("#rulesBody"), "No rule yet", "rules empty state");
  await page.locator("#rulesTabTemplates").click();
  await page.waitForTimeout(700);
  expectIncludes(await text("#rulesBody"), "No template yet", "templates empty state");
  expectEqual(await text("#createRuleText"), "New template", "create template button");

  await page.locator('.cp-nav-item[data-view="license"]').click();
  await page.locator("#view-license:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(800);
  expectEqual(await text("#activateLicense"), "Activate license", "activate license button");
  expectIncludes(await text("#licenseUnactivatedText"), "No license is activated yet", "license empty state");

  await page.locator('.cp-nav-item[data-view="reports"]').click();
  await page.locator("#view-reports:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(1200);
  expectEqual(await text("#exportReportsCsv"), "Export CSV", "export csv button");
  expectEqual(await text("#exportReportsJson"), "Export JSON", "export json button");
  expectEqual((await texts("#view-reports .table thead th")).join("|"), "Metric|Value", "reports headers");
  const reportsSummary = await text("#reportsSummary");
  expectIncludes(reportsSummary, "Summary loaded", "reports summary");
  const reportText = await text("#view-reports");
  expectIncludes(reportText, "Export notes", "reports notes heading");
  expectIncludes(reportText, "The summary aggregates currently visible records", "reports notes copy");
  expectIncludes(reportText, "Task total", "reports task total row");
  expectIncludes(reportText, "Approval total", "reports approval total row");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-reports-en.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="backups"]').click();
  await page.locator("#view-backups:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(900);
  expectEqual(await text("#createBackup"), "Back up now", "create backup button");
  expectEqual(
    (await texts("#view-backups .table thead th")).join("|"),
    "Backups|Status|Size|Created|Actions",
    "backups headers",
  );
  expectEqual(await text("#saveRetention"), "Save retention policy", "save retention button");
  const retentionLabels = await texts("#view-backups .mfield label");
  for (const label of [
    "Audit retention days",
    "Session retention days",
    "Task retention days",
    "Approval retention days",
    "Backup retention days",
    "Backup copies to keep",
  ]) {
    if (!retentionLabels.includes(label)) throw new Error(`retention label missing ${label}: ${retentionLabels.join(" | ")}`);
  }
  expectIncludes(await text("#view-backups .hint-bar"), "Restore requires admin re-confirmation", "backups hint");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-backups-en.png"), fullPage: false });

  await page.locator('.cp-nav-item[data-view="system"]').click();
  await page.locator("#view-system:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(900);
  const systemHeadings = await texts("#view-system .card-head h2");
  expectEqual(systemHeadings.join("|"), "Runtime information|Notes|Identity & sign-in security", "system headings");
  const systemInfo = await texts("#view-system .kv dt");
  for (const label of ["Product", "Version", "Build ID", "Uptime", "Database", "Session lifetime"]) {
    if (!systemInfo.includes(label)) throw new Error(`system label missing ${label}: ${systemInfo.join(" | ")}`);
  }
  expectIncludes(await text("#view-system"), "Two-factor authentication supports TOTP codes", "system notes copy");
  expectIncludes(await text("#sysMfaPolicy"), "Off by default", "system MFA policy");
  await page.screenshot({ path: path.join(outputDir, "i18n-console-system-en.png"), fullPage: false });

  // ---------------- Toggle in console header + persistence across reload ----------------
  await page.locator('.cp-nav-item[data-view="overview"]').click();
  await page.locator("#view-overview:not([hidden])").waitFor({ timeout: 10000 });
  await page.waitForTimeout(600);
  await page.locator(".cp-header-right [data-lang-toggle]").click();
  await page.getByRole("heading", { name: "概览" }).waitFor({ timeout: 10000 });
  expectEqual(await text("#pageTitle"), "概览", "overview title after zh toggle");
  expectEqual(await page.locator(".cp-header-right [data-lang-toggle]").innerText(), "English", "console toggle in zh");
  await page.locator(".cp-header-right [data-lang-toggle]").click();
  await page.getByRole("heading", { name: "Overview" }).waitFor({ timeout: 10000 });
  expectEqual(await page.evaluate(() => localStorage.getItem("renamehub.console.locale")), "en", "locale persisted after console toggle");

  await page.reload({ waitUntil: "domcontentloaded", timeout: 90000 });
  await page.locator("#consoleView").waitFor({ timeout: 20000 });
  await page.locator("#kpiHealth").filter({ hasText: "Online" }).waitFor({ timeout: 20000 });
  expectEqual(await text("#pageTitle"), "Overview", "overview title after reload");
  expectEqual(await text(".cp-header-right [data-lang-toggle]"), "中文", "toggle after reload");
  await expectNoHan("overview after reload", "#consoleView");

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("CONTROL_PLANE_I18N_OK");
} finally {
  await browser.close();
}
