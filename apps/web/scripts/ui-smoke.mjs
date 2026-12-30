import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import {
  assertNoLegacyPreviewModal,
  checkNoHorizontalOverflow,
  expectRow,
  formatPreviewRows,
  readLiveState,
  readPrimaryState,
  readPreviewRows,
  waitForLivePreview,
  waitForLiveRows,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const demoPath = process.argv[3] || "D:\\ProgramData\\RenameHub\\demo";
const outputDir = process.argv[4] || "artifacts/ui";

await mkdir(outputDir, { recursive: true });

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});

const errors = [];
const page = await browser.newPage({
  viewport: { width: 1600, height: 1000 },
  deviceScaleFactor: 1,
});

page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") {
    errors.push(`console: ${message.text()}`);
  }
});

async function screenshot(name) {
  const target = path.resolve(outputDir, name);
  await page.screenshot({ path: target, fullPage: false });
  return target;
}

async function readAccent() {
  return page.evaluate(() =>
    getComputedStyle(document.documentElement).getPropertyValue("--rh-accent").trim(),
  );
}

async function checkOverflow(label) {
  await checkNoHorizontalOverflow(page, label);
}

try {
  // 1. File rename workbench (empty state + tabs + blue light theme)
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.getByText("点击添加 / 拖拽文件到此区域").waitFor({ timeout: 20000 });
  const automationNav = page.locator(".rail-item").filter({ hasText: "自动化" });
  if ((await automationNav.count()) === 0) {
    throw new Error("自动化导航入口缺失");
  }
  if (await page.locator("html.dark").count()) {
    throw new Error("default theme must be light");
  }
  const lightAccent = await readAccent();
  console.log(`LIGHT_ACCENT=${lightAccent}`);
  if (lightAccent.toLowerCase() !== "#2563eb") {
    throw new Error(`light accent should be blue #2563eb, got ${lightAccent}`);
  }
  await checkOverflow("files-empty");
  console.log(`FILES_EMPTY_SCREENSHOT=${await screenshot("jz-files-empty.png")}`);

  // 2. Load demo directory files -> inline live table in the main window
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(demoPath)}`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("001-内科项目-受控图纸-A0.pdf").first().waitFor({ timeout: 20000 });
  await waitForLivePreview(page, { label: "加载 demo 文件后的实时预览" });
  const rows = await page.locator(".batch-row:not(.is-head)").count();
  if (rows === 0) throw new Error("demo files were not added to the list");
  const initialRows = await readPreviewRows(page);
  const rg = initialRows[0]?.oldName ?? "";
  console.log(`FILES_ROWS=${rows}`);
  console.log(`FILES_ROW_FIRST=${rg}`);
  await assertNoLegacyPreviewModal(page, "文件列表");
  const initialState = await readLiveState(page);
  if (!initialState.hint.includes("在右侧选择模板或设置改名规则")) {
    throw new Error(`no-rule live hint missing: ${initialState.hint}`);
  }
  console.log(`LIVE_HINT=${initialState.hint}`);
  await checkOverflow("files-loaded");
  console.log(`FILES_SCREENSHOT=${await screenshot("jz-files-loaded.png")}`);

  // 3. Live preview: applying an insert rule refreshes automatically. There is
  // no modal to open or close; the primary button now shows the ready count.
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("前缀-");
  const previewRows = await waitForLiveRows(
    page,
    (current) =>
      current.length > 0 &&
      current.every((row) => row.newName.startsWith("前缀-") && row.status === "可执行"),
    { label: "插入前缀的实时预览" },
  );
  const previewState = await readLiveState(page);
  console.log(`PREVIEW_ROWS=${previewRows.length}`);
  console.log(`PREVIEW_SUMMARY=${previewState.summary}`);
  console.log(`PREVIEW_RULES=${previewState.rules}`);
  console.log(`PREVIEW_ROWS_DETAIL=${formatPreviewRows(previewRows)}`);
  if (!previewState.rules.includes("加前缀") || !previewState.rules.includes("来源：手动设置")) {
    throw new Error(`live rule summary did not show the executed rules and source: ${previewState.rules}`);
  }
  expectRow(previewRows, "001-内科项目-受控图纸-A0.pdf", {
    newName: "前缀-001-内科项目-受控图纸-A0.pdf",
    status: "可执行",
  });
  await assertNoLegacyPreviewModal(page, "插入前缀实时预览");
  const previewPrimary = await readPrimaryState(page);
  console.log(`PREVIEW_PRIMARY=${previewPrimary.label}`);
  if (!/^执行 \d+ 项改名$/.test(previewPrimary.label)) {
    throw new Error(`primary button should show the ready count, got "${previewPrimary.label}"`);
  }
  await checkOverflow("live-preview");
  console.log(`PREVIEW_SCREENSHOT=${await screenshot("jz-smoke-live-preview.png")}`);

  // 4. Dark theme on the workbench (blue dark accent)
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  await page.waitForTimeout(400);
  const darkAccent = await readAccent();
  console.log(`DARK_ACCENT=${darkAccent}`);
  if (darkAccent.toLowerCase() !== "#60a5fa") {
    throw new Error(`dark accent should be blue #60a5fa, got ${darkAccent}`);
  }
  await checkOverflow("live-preview-dark");
  console.log(`DARK_SCREENSHOT=${await screenshot("jz-files-dark.png")}`);
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ state: "detached", timeout: 5000 });

  // 5. Other tools
  for (const [route, shot, waitText] of [
    ["/folders", "jz-folders.png", "点击添加 / 拖拽文件夹到此区域"],
    ["/time/files", "jz-time-files.png", "点击添加 / 拖拽文件到此区域"],
    ["/extract/files", "jz-extract-files.png", "点击添加 / 拖拽文件到此区域"],
    ["/mkdir", "jz-mkdir.png", "还没有预览"],
  ]) {
    await page.goto(`${baseUrl}/#${route}`, { waitUntil: "load", timeout: 60000 });
    await page.getByText(waitText).first().waitFor({ timeout: 20000 });
    await page.waitForTimeout(500);
    await checkOverflow(route);
    console.log(`${route} SCREENSHOT=${await screenshot(shot)}`);
  }

  // 6. Jobs
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("任务列表").waitFor({ timeout: 20000 });
  await page.waitForTimeout(600);
  await checkOverflow("jobs");
  console.log(`JOBS_SCREENSHOT=${await screenshot("jobs-light.png")}`);
  const firstJob = page.locator(".jobs-table .el-table__row").first();
  if ((await firstJob.count()) > 0) {
    await firstJob.click();
    await page.locator(".job-drawer").waitFor({ timeout: 15000 });
    await page.getByText("逐项结果", { exact: true }).waitFor({ timeout: 15000 });
    await page.waitForTimeout(500);
    await checkOverflow("jobs-detail");
    console.log(`JOB_DETAIL_SCREENSHOT=${await screenshot("job-detail-light.png")}`);
    await page.locator(".drawer-head .icon-button").click();
    await page.locator(".job-drawer").waitFor({ state: "hidden", timeout: 10000 });
  }

  // 7. Templates now live inside the workbench panel and apply to the live
  // preview immediately (no modal, no separate preview button).
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(demoPath)}&templates=1`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".template-item").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  await checkOverflow("templates-tab");
  console.log(`TEMPLATES_SCREENSHOT=${await screenshot("jz-templates-tab.png")}`);
  await page.locator(".template-item").filter({ hasText: "受控图纸编号清理" }).first().click();
  const templateRows = await waitForLiveRows(
    page,
    (current) =>
      current.some(
        (row) =>
          row.oldName === "001-内科项目-受控图纸-A0.pdf" &&
          row.newName === "内科项目-受控图纸-A0.pdf" &&
          row.status === "可执行",
      ),
    { label: "套用模板后的实时预览" },
  );
  const templateState = await readLiveState(page);
  console.log(`TEMPLATE_PREVIEW_ROWS=${formatPreviewRows(templateRows)}`);
  console.log(`TEMPLATE_PREVIEW_RULES=${templateState.rules}`);
  console.log(`TEMPLATE_PREVIEW_SUMMARY=${templateState.summary}`);
  if (
    !templateState.rules.includes("执行规则") ||
    !templateState.rules.includes("模板") ||
    !templateState.rules.includes("受控图纸编号清理")
  ) {
    throw new Error(`template live preview did not show the executing rules and source: ${templateState.rules}`);
  }
  if (!templateState.summary.includes("6 可执行") || !templateState.summary.includes("1 未变化")) {
    throw new Error(`template live summary unexpected: ${templateState.summary}`);
  }
  await assertNoLegacyPreviewModal(page, "模板实时预览");
  const templateActive = (await page.locator(".template-active").innerText()).replace(/\s+/g, " ").trim();
  console.log(`TEMPLATE_ACTIVE=${templateActive.slice(0, 160)}`);
  if (!templateActive.includes("已套用") || !templateActive.includes("受控图纸编号清理")) {
    throw new Error("template active banner did not mention the applied template");
  }
  const currentRules = (await page.locator(".current-rules").innerText()).replace(/\s+/g, " ").trim();
  console.log(`CURRENT_RULES=${currentRules}`);
  if (!currentRules.includes("模板") || !currentRules.includes("1 条")) {
    throw new Error("current rules strip did not reflect the applied template");
  }
  await checkOverflow("template-live-preview");
  console.log(`TEMPLATE_PREVIEW_SCREENSHOT=${await screenshot("jz-smoke-template-live.png")}`);

  // 8. Clear job history
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("任务列表").waitFor({ timeout: 20000 });
  await page.waitForTimeout(600);
  const jobsBeforeClear = await page.locator(".jobs-table .el-table__row").count();
  console.log(`JOBS_BEFORE_CLEAR=${jobsBeforeClear}`);
  if (jobsBeforeClear > 0) {
    await page.getByRole("button", { name: "清空记录" }).click();
    await page.locator(".el-message-box").waitFor({ state: "visible", timeout: 10000 });
    await page.locator(".el-message-box__btns .el-button--primary").click();
    await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
    await page.getByText("还没有任务记录").waitFor({ timeout: 15000 });
    const jobsAfterClear = await page.locator(".jobs-table .el-table__row").count();
    const emptyVisible = await page.getByText("还没有任务记录").count();
    console.log(`JOBS_AFTER_CLEAR=${jobsAfterClear}`);
    console.log(`JOBS_EMPTY_VISIBLE=${emptyVisible}`);
    if (jobsAfterClear !== 0 || emptyVisible === 0) {
      throw new Error("clearing job history did not empty the list");
    }
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) {
    console.log(error);
  }
  if (errors.length > 0) {
    throw new Error("Renderer reported errors.");
  }
  console.log("UI_SMOKE_OK");
} finally {
  await browser.close();
}
