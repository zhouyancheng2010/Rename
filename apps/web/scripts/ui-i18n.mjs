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
  readMessageBox,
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
  for (const label of ["All", "Succeeded", "Partial", "Failed", "Undone"]) {
    if (!jobsFilters.some((item) => item.startsWith(label))) throw new Error(`jobs filter missing ${label}: ${jobsFilters.join(" | ")}`);
  }
  if (jobsStatLabels.join("|") !== "Job records|Successful jobs|Partially successful|Failed jobs") {
    throw new Error(`jobs stats: ${jobsStatLabels.join(" | ")}`);
  }
  if (jobsListTitle !== "Job list") throw new Error(`jobs list title: ${jobsListTitle}`);
  if (jobsClear !== "Clear history") throw new Error(`jobs clear button: ${jobsClear}`);

  // Workbench with files + insert rule in English.
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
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
  for (const label of ["Job", "Status", "Files", "Created"]) {
    if (!headers.includes(label)) throw new Error(`jobs header missing ${label}: ${headers.join(" | ")}`);
  }
  if (!jobRowText.includes("Succeeded")) throw new Error(`job row status not English: ${jobRowText}`);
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

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_I18N_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
  await stop();
}
