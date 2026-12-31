// UI-008 / i18n coverage for the workbench and job-history pages in English:
// main title, empty state, panel tabs, primary button, status/summary, confirm
// dialog, result banner, jobs empty/list/table/clear-confirm copy.
//
// Usage: node apps/web/scripts/ui-i18n.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import {
  clickPrimary,
  normalizeText,
  readPreviewRows,
  readMessageBox,
  waitForLiveRows,
  waitForLiveSummary,
  waitForResultBanner,
} from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg);

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-i18n-"));
for (const name of ["alpha.txt", "beta.txt"]) {
  await writeFile(path.join(sandbox, name), `content ${name}`, "utf8");
}
const conflictSandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-i18n-conflict-"));
for (const name of ["alpha.txt", "en-alpha.txt"]) {
  await writeFile(path.join(conflictSandbox, name), `content ${name}`, "utf8");
}

const browser = await chromium.launch({
  executablePath: EDGE_PATH,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});
await page.addInitScript(() => {
  localStorage.setItem("renamehub.locale", "en");
});

async function text(selector) {
  return normalizeText(await page.locator(selector).first().innerText());
}

try {
  // Empty workbench in English.
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.getByText("Click to add or drop Files here").waitFor({ timeout: 20000 });
  const emptyTitle = await text(".empty-zone strong");
  const emptyBody = await text(".empty-zone p");
  const emptyButtons = (await page.locator(".empty-actions button").allInnerTexts()).map(normalizeText);
  const tabs = (await page.locator(".panel-tab").allInnerTexts()).map(normalizeText);
  const saveLabels = (await page.locator(".save-mode-row .p-label").allInnerTexts()).map(normalizeText);
  const rulesLabel = await text(".current-rules-label");
  const primaryEmpty = await text(".center-actions .el-button--primary");
  console.log(`I18N_EMPTY_TITLE=${emptyTitle}`);
  console.log(`I18N_EMPTY_BODY=${emptyBody}`);
  console.log(`I18N_EMPTY_BUTTONS=${emptyButtons.join(" | ")}`);
  console.log(`I18N_TABS=${tabs.join(" | ")}`);
  console.log(`I18N_SAVE_LABELS=${saveLabels.join(" | ")}`);
  console.log(`I18N_RULES_LABEL=${rulesLabel} PRIMARY=${primaryEmpty}`);
  if (emptyTitle !== "Click to add or drop Files here") throw new Error(`empty title: ${emptyTitle}`);
  if (!emptyBody.includes("Select files to process in batch")) throw new Error(`empty body: ${emptyBody}`);
  if (!emptyButtons.includes("Add files") || !emptyButtons.includes("Add files from folder")) {
    throw new Error(`empty buttons: ${emptyButtons.join(" | ")}`);
  }
  if (tabs.join("|") !== "Templates|Custom|Insert|Replace|Delete|Clean|Import") {
    throw new Error(`panel tabs: ${tabs.join(" | ")}`);
  }
  if (saveLabels.join("|") !== "Save mode|Conflict policy") throw new Error(`save labels: ${saveLabels.join(" | ")}`);
  if (rulesLabel !== "Current rules") throw new Error(`rules label: ${rulesLabel}`);
  if (primaryEmpty !== "Start renaming") throw new Error(`primary empty: ${primaryEmpty}`);
  const navLabels = (await page.locator(".rail-item .rail-label").allInnerTexts()).map(normalizeText);
  if (!navLabels.includes("Automation") || !navLabels.includes("Job History")) {
    throw new Error(`English nav missing automation/jobs: ${navLabels.join(" | ")}`);
  }

  // Jobs page empty state in English (before any job exists).
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  // Other UI suites may have created jobs before us; clear them so the empty
  // state assertions below are deterministic.
  await page.waitForTimeout(800);
  const clearButton = page.getByRole("button", { name: /Clear history|清空记录/ }).first();
  if ((await clearButton.count()) > 0) {
    const clearDisabled = await clearButton.isDisabled().catch(() => true);
    if (!clearDisabled) {
      await clearButton.click();
      await page.locator(".el-message-box__btns .el-button--primary").click();
      await page.waitForTimeout(1200);
    }
  }
  await page.getByText("No job records yet").waitFor({ timeout: 20000 });
  const jobsHeading = await text(".subpage-head h1");
  const jobsEmpty = await text(".jobs-empty");
  const jobsFilters = (await page.locator(".filter-tab").allInnerTexts()).map(normalizeText);
  const jobsStatLabels = (await page.locator(".stat-label").allInnerTexts()).map(normalizeText);
  const jobsListTitle = await text(".jobs-card .rh-card-title");
  const jobsClear = normalizeText(await page.getByRole("button", { name: "Clear history" }).innerText());
  console.log(`I18N_JOBS_HEADING=${jobsHeading}`);
  console.log(`I18N_JOBS_EMPTY=${jobsEmpty}`);
  console.log(`I18N_JOBS_FILTERS=${jobsFilters.join(" | ")}`);
  console.log(`I18N_JOBS_STATS=${jobsStatLabels.join(" | ")}`);
  console.log(`I18N_JOBS_LIST_TITLE=${jobsListTitle} CLEAR=${jobsClear}`);
  if (jobsHeading !== "Job History") throw new Error(`jobs heading: ${jobsHeading}`);
  if (!jobsEmpty.includes("No job records yet") || !jobsEmpty.includes("Go to the rename workbench")) {
    throw new Error(`jobs empty: ${jobsEmpty}`);
  }
  for (const label of ["All", "Active", "Paused", "Succeeded", "Partial", "Failed", "Cancelled", "Undone"]) {
    if (!jobsFilters.some((item) => item.startsWith(label))) throw new Error(`jobs filter missing ${label}: ${jobsFilters.join(" | ")}`);
  }
  if (jobsStatLabels.join("|") !== "Job records|Successful jobs|Partially successful|Failed jobs") {
    throw new Error(`jobs stats: ${jobsStatLabels.join(" | ")}`);
  }
  if (jobsListTitle !== "Job list") throw new Error(`jobs list title: ${jobsListTitle}`);
  if (jobsClear !== "Clear history") throw new Error(`jobs clear button: ${jobsClear}`);
  const jobsEmptyButtons = (await page.locator(".jobs-empty .empty-actions button").allInnerTexts()).map(normalizeText);
  console.log(`I18N_JOBS_EMPTY_BUTTONS=${jobsEmptyButtons.join(" | ")}`);
  if (!jobsEmptyButtons.includes("Go to automation")) {
    throw new Error(`jobs empty automation action: ${jobsEmptyButtons.join(" | ")}`);
  }
  const priorityText = normalizeText(await page.locator(".priority-select").innerText());
  console.log(`I18N_JOBS_PRIORITY_SELECT=${priorityText}`);
  if (!priorityText.includes("All priorities")) throw new Error(`priority filter copy: ${priorityText}`);
  await page.locator(".priority-select").click();
  const priorityOptions = (await page.locator(".el-select-dropdown__item").allInnerTexts()).map(normalizeText);
  console.log(`I18N_JOBS_PRIORITY_OPTIONS=${priorityOptions.join(" | ")}`);
  for (const label of ["All priorities", "High (≥1)", "Normal (0)", "Low (<0)"]) {
    if (!priorityOptions.includes(label)) throw new Error(`priority option missing ${label}: ${priorityOptions.join(" | ")}`);
  }
  await page.locator(".el-select-dropdown__item").filter({ hasText: "All priorities" }).first().click();
  await page.locator(".el-select-dropdown").filter({ hasText: "All priorities" }).first().waitFor({ state: "hidden", timeout: 8000 }).catch(() => {});

  // Error-code and rule-summary i18n (utils.ts + rules.ts): a conflicting
  // rename renders the translated target_exists reason and English rule chip.
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(conflictSandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".live-table .preview-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.locator(".panel-tab").filter({ hasText: "Insert" }).click();
  await page.locator("#insertText").fill("en-");
  const conflictRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const row = rows.find((item) => item.oldName === "alpha.txt");
      return (
        Boolean(row) &&
        row.status === "Conflict" &&
        state.summary.includes("1 Conflict") &&
        state.summary.includes("1 Ready")
      );
    },
    { label: "English conflict preview" },
  );
  const conflictRow = conflictRows.find((item) => item.oldName === "alpha.txt");
  console.log(`I18N_CONFLICT_STATUS=${conflictRow.status} REASON=${conflictRow.reason}`);
  if (!conflictRow.reason.includes("Target name already exists; overwrite is off by default")) {
    throw new Error(`English conflict reason (utils.ts code i18n): ${conflictRow.reason}`);
  }
  const ruleChipText = normalizeText(await page.locator(".preview-rules").innerText());
  console.log(`I18N_RULE_CHIP=${ruleChipText}`);
  if (!ruleChipText.includes("Add prefix") || !ruleChipText.includes("Text")) {
    throw new Error(`English rule summary (rules.ts i18n): ${ruleChipText}`);
  }

  // Workbench with files + insert rule in English.
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  // The conflict check above used the same /files route, so reload to reset
  // the workbench state before loading the main sandbox.
  await page.reload({ waitUntil: "load", timeout: 120000 });
  await page.locator(".live-table .preview-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.locator(".panel-tab").filter({ hasText: "Insert" }).click();
  await page.locator("#insertText").fill("en-");
  const liveState = await waitForLiveSummary(
    page,
    (state) => state.summary.includes("2 Ready") && state.rules.includes("Rules") && state.rules.includes("Manual"),
    { label: "English live preview" },
  );
  const rowStatus = (await page.locator(".preview-row .status-tag").allInnerTexts()).map(normalizeText);
  const primaryReady = await text(".center-actions .el-button--primary");
  console.log(`I18N_LIVE_SUMMARY=${liveState.summary}`);
  console.log(`I18N_LIVE_RULES=${liveState.rules}`);
  console.log(`I18N_ROW_STATUS=${rowStatus.join(" | ")} PRIMARY=${primaryReady}`);
  if (!rowStatus.every((label) => label === "Ready")) throw new Error(`row status: ${rowStatus.join(" | ")}`);
  if (primaryReady !== "Rename 2 items") throw new Error(`primary ready: ${primaryReady}`);
  if (!liveState.rules.includes("Source: Manual")) throw new Error(`rules source: ${liveState.rules}`);

  // Confirm dialog + result banner + job row in English.
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`I18N_CONFIRM_TITLE=${dialog.title}`);
  console.log(`I18N_CONFIRM_MESSAGE=${dialog.message}`);
  console.log(`I18N_CONFIRM_BUTTONS=${dialog.buttons.join(" | ")}`);
  if (dialog.title !== "Confirm rename") throw new Error(`confirm title: ${dialog.title}`);
  if (!dialog.message.includes("Will apply rename to 2 items") || !dialog.message.includes("You can undo afterward")) {
    throw new Error(`confirm message: ${dialog.message}`);
  }
  if (!dialog.buttons.includes("Rename") || !dialog.buttons.includes("Review again")) {
    throw new Error(`confirm buttons: ${dialog.buttons.join(" | ")}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (banner) => banner.includes("Completed 2 item(s): rename"),
    label: "English result banner",
  });
  console.log(`I18N_RESULT_BANNER=${result}`);
  if (!result.includes("Undo") || !result.includes("Job details")) {
    throw new Error(`result banner actions: ${result}`);
  }
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });

  // Jobs list with one job, then clear-confirm copy in English.
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("Job list").waitFor({ timeout: 20000 });
  const jobRow = page.locator(".jobs-table .el-table__row").first();
  await jobRow.waitFor({ state: "visible", timeout: 20000 });
  const headers = (await page.locator(".jobs-table th .cell").allInnerTexts()).map(normalizeText);
  const jobRowText = normalizeText(await jobRow.innerText());
  console.log(`I18N_JOBS_HEADERS=${headers.join(" | ")}`);
  console.log(`I18N_JOB_ROW=${jobRowText}`);
  for (const label of ["Job", "Status", "Files", "Priority", "Created", "Actions"]) {
    if (!headers.includes(label)) throw new Error(`jobs header missing ${label}: ${headers.join(" | ")}`);
  }
  if (!jobRowText.includes("Succeeded")) throw new Error(`job row status not English: ${jobRowText}`);
  // Detail drawer: queue meta labels + English rule summary + undo copy.
  await jobRow.click();
  await page.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(".detail-table .el-table__row").first().waitFor({ timeout: 15000 });
  const drawerText = normalizeText(await page.locator(".job-drawer").innerText());
  const metaLabels = (await page.locator(".drawer-meta .meta-label").allInnerTexts()).map(normalizeText);
  console.log(`I18N_JOB_META=${metaLabels.join(" | ")}`);
  for (const label of ["Priority", "Attempts", "Updated"]) {
    if (!metaLabels.includes(label)) throw new Error(`job meta missing ${label}: ${metaLabels.join(" | ")}`);
  }
  const drawerRule = normalizeText(await page.locator(".detail-rules").innerText());
  console.log(`I18N_JOB_RULE=${drawerRule}`);
  if (!drawerRule.includes("Add prefix") || !drawerRule.includes("Text")) {
    throw new Error(`job detail rule summary not English: ${drawerRule}`);
  }
  const drawerActions = (await page.locator(".drawer-actions button").allInnerTexts()).map(normalizeText);
  console.log(`I18N_JOB_DRAWER_ACTIONS=${drawerActions.join(" | ")}`);
  if (!drawerActions.includes("Undo this job")) {
    throw new Error(`job drawer undo action: ${drawerActions.join(" | ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-job-detail.png") });
  await page.locator(".drawer-head .icon-button").click();
  await page.locator(".job-drawer").waitFor({ state: "hidden", timeout: 10000 });
  await page.getByRole("button", { name: "Clear history" }).click();
  const clearDialog = await readMessageBox(page);
  console.log(`I18N_CLEAR_TITLE=${clearDialog.title}`);
  console.log(`I18N_CLEAR_MESSAGE=${clearDialog.message}`);
  console.log(`I18N_CLEAR_BUTTONS=${clearDialog.buttons.join(" | ")}`);
  if (clearDialog.title !== "Clear job history") throw new Error(`clear title: ${clearDialog.title}`);
  if (!clearDialog.message.includes("This clears all 1 job records")) {
    throw new Error(`clear message: ${clearDialog.message}`);
  }
  if (!clearDialog.buttons.includes("Clear history") || !clearDialog.buttons.includes("Cancel")) {
    throw new Error(`clear buttons: ${clearDialog.buttons.join(" | ")}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  await page.getByText("No job records yet").waitFor({ timeout: 15000 });
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-jobs.png") });

  // Automation page in English: tabs, stats, empty states and task dialog.
  await page.goto(`${baseUrl}/#/automation`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".automation-page").waitFor({ state: "visible", timeout: 20000 });
  await page.getByText("No scheduled tasks yet").waitFor({ timeout: 20000 });
  const autoTabs = (await page.locator(".filter-tab").allInnerTexts()).map(normalizeText);
  console.log(`I18N_AUTO_TABS=${autoTabs.join(" | ")}`);
  for (const label of ["Scheduled tasks", "Directory watch", "Webhook", "Event log"]) {
    if (!autoTabs.some((item) => item.startsWith(label))) {
      throw new Error(`automation tab missing ${label}: ${autoTabs.join(" | ")}`);
    }
  }
  const autoStats = (await page.locator(".stat-label").allInnerTexts()).map(normalizeText);
  console.log(`I18N_AUTO_STATS=${autoStats.join(" | ")}`);
  if (autoStats.join("|") !== "Runtime status|Scheduled tasks|Directory watch|Webhook") {
    throw new Error(`automation stat labels: ${autoStats.join(" | ")}`);
  }
  await page.getByRole("button", { name: "New scheduled task" }).first().click();
  const taskDialog = page.locator(".automation-dialog:visible").last();
  await taskDialog.waitFor({ state: "visible", timeout: 10000 });
  const taskDialogTitle = normalizeText(await taskDialog.locator(".el-dialog__title").innerText());
  const taskDialogText = normalizeText(await taskDialog.innerText());
  console.log(`I18N_AUTO_TASK_DIALOG=${taskDialogTitle}`);
  if (taskDialogTitle !== "New scheduled task") throw new Error(`task dialog title: ${taskDialogTitle}`);
  for (const label of [
    "Task ID",
    "Name",
    "Rules JSON (same structure as the workbench “Applied rules”)",
    "Schedule type",
    "Fixed interval",
    "Interval (seconds)",
    "Missed policy",
    "Skip (no catch-up)",
    "Input type",
    "Files only",
    "Queue priority (higher runs first)",
    "Automatic retries on failure (1-10)",
    "Enable this task",
    "Expand folders recursively",
    "Save task",
  ]) {
    if (!taskDialogText.includes(label)) throw new Error(`task dialog missing English copy: ${label}`);
  }
  await taskDialog.locator(".el-dialog__footer button").filter({ hasText: "Cancel" }).click();
  await page.locator(".automation-dialog:visible").first().waitFor({ state: "hidden", timeout: 10000 });
  await page.locator(".filter-tab").filter({ hasText: "Directory watch" }).click();
  await page.getByText("No directory watches yet").waitFor({ timeout: 15000 });
  await page.locator(".filter-tab").filter({ hasText: "Webhook" }).click();
  await page.getByText("No Webhooks yet").waitFor({ timeout: 15000 });
  await page.locator(".filter-tab").filter({ hasText: "Event log" }).click();
  await page.getByText("No automation events yet").waitFor({ timeout: 15000 });
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-automation.png") });

  // First-batch tool pages in English: Collect / Flatten / Move-Copy.
  await page.goto(`${baseUrl}/#/collect`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".collect-page").waitFor({ state: "visible", timeout: 20000 });
  const collectTitle = await text(".collect-page .center-title h1");
  const collectSub = await text(".collect-page .center-sub");
  const collectEmpty = normalizeText(await page.locator(".collect-page .empty-zone").innerText());
  const collectButtons = (await page.locator(".collect-page .empty-actions button").allInnerTexts()).map(normalizeText);
  const collectSettings = await text(".collect-page .panel-title");
  const collectLabels = (await page.locator(".collect-page .p-label").allInnerTexts()).map(normalizeText);
  console.log(`I18N_COLLECT_TITLE=${collectTitle}`);
  console.log(`I18N_COLLECT_SUB=${collectSub}`);
  console.log(`I18N_COLLECT_EMPTY=${collectEmpty}`);
  console.log(`I18N_COLLECT_BUTTONS=${collectButtons.join(" | ")}`);
  console.log(`I18N_COLLECT_SETTINGS=${collectSettings}`);
  console.log(`I18N_COLLECT_LABELS=${collectLabels.join(" | ")}`);
  if (!collectTitle.startsWith("Collect Latest")) throw new Error(`collect title: ${collectTitle}`);
  if (!collectSub.includes("Keep the latest file per group")) throw new Error(`collect subtitle: ${collectSub}`);
  if (!collectEmpty.includes("Click to add files, or enter full paths above")) {
    throw new Error(`collect empty: ${collectEmpty}`);
  }
  if (!collectButtons.includes("Add files") || !collectButtons.includes("Add folders")) {
    throw new Error(`collect buttons: ${collectButtons.join(" | ")}`);
  }
  if (collectSettings !== "Collect settings") throw new Error(`collect settings title: ${collectSettings}`);
  for (const label of [
    "Group regex",
    "Group source",
    "Group fallback",
    "Time basis",
    "Save mode",
    "Output folder",
    "Conflict policy",
  ]) {
    if (!collectLabels.includes(label)) throw new Error(`collect label missing ${label}: ${collectLabels.join(" | ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-collect.png") });

  await page.goto(`${baseUrl}/#/flatten`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".flatten-page").waitFor({ state: "visible", timeout: 20000 });
  const flattenTitle = await text(".flatten-page .center-title h1");
  const flattenSub = await text(".flatten-page .center-sub");
  const flattenEmpty = normalizeText(await page.locator(".flatten-page .empty-zone").innerText());
  const flattenButtons = (await page.locator(".flatten-page .empty-actions button").allInnerTexts()).map(normalizeText);
  const flattenSettings = await text(".flatten-page .panel-title");
  const flattenLabels = (await page.locator(".flatten-page .p-label").allInnerTexts()).map(normalizeText);
  console.log(`I18N_FLATTEN_TITLE=${flattenTitle}`);
  console.log(`I18N_FLATTEN_SETTINGS=${flattenSettings}`);
  console.log(`I18N_FLATTEN_LABELS=${flattenLabels.join(" | ")}`);
  if (!flattenTitle.startsWith("Flatten")) throw new Error(`flatten title: ${flattenTitle}`);
  if (!flattenSub.includes("Scan folders recursively")) throw new Error(`flatten subtitle: ${flattenSub}`);
  if (!flattenEmpty.includes("Click to add folders or files")) throw new Error(`flatten empty: ${flattenEmpty}`);
  if (!flattenButtons.includes("Add folders") || !flattenButtons.includes("Add files")) {
    throw new Error(`flatten buttons: ${flattenButtons.join(" | ")}`);
  }
  if (flattenSettings !== "Flatten settings") throw new Error(`flatten settings title: ${flattenSettings}`);
  for (const label of ["Output folder", "Save mode", "Conflict policy"]) {
    if (!flattenLabels.includes(label)) throw new Error(`flatten label missing ${label}: ${flattenLabels.join(" | ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-flatten.png") });

  await page.goto(`${baseUrl}/#/move-copy`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".move-page").waitFor({ state: "visible", timeout: 20000 });
  const moveTitle = await text(".move-page .center-title h1");
  const moveSub = await text(".move-page .center-sub");
  const moveEmpty = normalizeText(await page.locator(".move-page .empty-zone").innerText());
  const moveButtons = (await page.locator(".move-page .empty-actions button").allInnerTexts()).map(normalizeText);
  const moveSettings = await text(".move-page .panel-title");
  const moveLabels = (await page.locator(".move-page .p-label").allInnerTexts()).map(normalizeText);
  console.log(`I18N_MOVE_TITLE=${moveTitle}`);
  console.log(`I18N_MOVE_SETTINGS=${moveSettings}`);
  console.log(`I18N_MOVE_LABELS=${moveLabels.join(" | ")}`);
  if (!moveTitle.startsWith("Bulk Move / Copy")) throw new Error(`move-copy title: ${moveTitle}`);
  if (!moveSub.includes("Move or copy files and folders")) throw new Error(`move-copy subtitle: ${moveSub}`);
  if (!moveEmpty.includes("Click to add files or folders")) throw new Error(`move-copy empty: ${moveEmpty}`);
  if (!moveButtons.includes("Add files") || !moveButtons.includes("Add folders")) {
    throw new Error(`move-copy buttons: ${moveButtons.join(" | ")}`);
  }
  if (moveSettings !== "Move / copy settings") throw new Error(`move-copy settings title: ${moveSettings}`);
  for (const label of ["Output folder", "Save mode", "Conflict policy"]) {
    if (!moveLabels.includes(label)) throw new Error(`move-copy label missing ${label}: ${moveLabels.join(" | ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-move-copy.png") });

  // Scenario templates (presets.ts) in English.
  await page.goto(`${baseUrl}/#/files?templates=1`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".template-list").waitFor({ state: "visible", timeout: 20000 });
  const templateNames = (await page.locator(".template-item-name").allInnerTexts()).map(normalizeText);
  const templateScenarios = (await page.locator(".template-item-scenario").allInnerTexts()).map(normalizeText);
  const templateTaglines = (await page.locator(".template-item-tagline").allInnerTexts()).map(normalizeText);
  console.log(`I18N_TEMPLATES=${templateNames.join(" | ")}`);
  console.log(`I18N_TEMPLATE_SCENARIOS=${templateScenarios.join(" | ")}`);
  for (const label of [
    "Controlled Drawing Number Cleanup",
    "Name by Parent Folder",
    "Batch Numbering for Scans",
    "Template Combined Naming",
  ]) {
    if (!templateNames.includes(label)) throw new Error(`template name missing ${label}: ${templateNames.join(" | ")}`);
  }
  if (!templateScenarios.includes("Controlled drawings / Quality-system documents")) {
    throw new Error(`template scenario not English: ${templateScenarios.join(" | ")}`);
  }
  if (!templateTaglines.some((line) => line.includes("Remove the leading serial prefix"))) {
    throw new Error(`template tagline not English: ${templateTaglines.join(" | ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-i18n-en-templates.png") });

  // Remaining ToolWorkbench internal defaults in English.
  await page.goto(`${baseUrl}/#/extract/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator("#extractName").waitFor({ state: "visible", timeout: 20000 });
  const extractDefault = await page.locator("#extractName").inputValue();
  console.log(`I18N_EXTRACT_DEFAULT=${extractDefault}`);
  if (extractDefault !== "File name extraction") throw new Error(`extract default file name: ${extractDefault}`);
  await page.goto(`${baseUrl}/#/mkdir`, { waitUntil: "load", timeout: 60000 });
  await page.locator("#mkdirName").waitFor({ state: "visible", timeout: 20000 });
  const mkdirDefault = await page.locator("#mkdirName").inputValue();
  console.log(`I18N_MKDIR_DEFAULT=${mkdirDefault}`);
  if (mkdirDefault !== "New folder") throw new Error(`mkdir default name: ${mkdirDefault}`);

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_I18N_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
  await rm(conflictSandbox, { recursive: true, force: true });
  await stop();
}
