import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";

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

async function checkOverflow(label) {
  const metrics = await page.evaluate(() => ({
    scrollWidth: document.documentElement.scrollWidth,
    innerWidth: window.innerWidth,
  }));
  if (metrics.scrollWidth > metrics.innerWidth + 1) {
    throw new Error(`${label} has horizontal overflow: ${metrics.scrollWidth} > ${metrics.innerWidth}`);
  }
}

try {
  // 1. File rename workbench (empty state + tabs)
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.getByText("点击添加 / 拖拽文件到此区域").waitFor({ timeout: 20000 });
  if (await page.locator("html.dark").count()) {
    throw new Error("default theme must be light");
  }
  await checkOverflow("files-empty");
  console.log(`FILES_EMPTY_SCREENSHOT=${await screenshot("jz-files-empty.png")}`);

  // 2. Load demo directory files
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(demoPath)}`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("001-内科项目-受控图纸-A0.pdf").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  const rows = await page.locator(".batch-row:not(.is-head)").count();
  if (rows === 0) throw new Error("demo files were not added to the list");
  await checkOverflow("files-loaded");
  console.log(`FILES_ROWS=${rows}`);
  console.log(`FILES_SCREENSHOT=${await screenshot("jz-files-loaded.png")}`);

  // 3. Preview modal
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("前缀-");
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.getByText("预览文件改名").waitFor({ timeout: 10000 });
  await page.waitForTimeout(400);
  await checkOverflow("preview-modal");
  console.log(`PREVIEW_SCREENSHOT=${await screenshot("jz-preview.png")}`);
  await page.locator(".preview-modal .modal-close").click();
  await page.locator(".preview-modal").waitFor({ state: "hidden", timeout: 10000 });

  // 4. Dark theme on the workbench
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  await page.waitForTimeout(400);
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

  // 7. Templates now live inside the workbench panel
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(demoPath)}&templates=1`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".template-item").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  await checkOverflow("templates-tab");
  console.log(`TEMPLATES_SCREENSHOT=${await screenshot("jz-templates-tab.png")}`);
  await page.locator(".template-item").first().click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  const templateSubtitle = (await page.locator(".preview-modal .modal-sub").innerText())
    .replace(/\s+/g, " ")
    .trim();
  console.log(`TEMPLATE_PREVIEW_SUBTITLE=${templateSubtitle}`);
  if (!templateSubtitle.includes("已套用模板")) {
    throw new Error("template preview did not mention the applied template");
  }
  const previewRules = (await page.locator(".preview-rules").innerText()).replace(/\s+/g, " ").trim();
  console.log(`TEMPLATE_PREVIEW_RULES=${previewRules}`);
  if (!previewRules.includes("执行规则") || !previewRules.includes("模板")) {
    throw new Error("template preview did not show the executing rules and source");
  }
  console.log(`TEMPLATE_PREVIEW_SCREENSHOT=${await screenshot("jz-template-preview.png")}`);
  await page.locator(".preview-modal .modal-close").click();
  await page.locator(".preview-modal").waitFor({ state: "hidden", timeout: 10000 });
  await page.locator(".template-active").waitFor({ timeout: 10000 });
  console.log(`TEMPLATE_ACTIVE=${(await page.locator(".template-active").innerText()).replace(/\s+/g, " ").trim().slice(0, 120)}`);
  const currentRules = (await page.locator(".current-rules").innerText()).replace(/\s+/g, " ").trim();
  console.log(`CURRENT_RULES=${currentRules}`);
  if (!currentRules.includes("模板") || !currentRules.includes("1 条")) {
    throw new Error("current rules strip did not reflect the applied template");
  }

  // 8. Clear job history
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("任务列表").waitFor({ timeout: 20000 });
  await page.waitForTimeout(600);
  const jobsBeforeClear = await page.locator(".jobs-table .el-table__row").count();
  console.log(`JOBS_BEFORE_CLEAR=${jobsBeforeClear}`);
  if (jobsBeforeClear > 0) {
    await page.getByRole("button", { name: "清空记录" }).click();
    await page.locator(".el-message-box__btns .el-button--primary").click();
    await page.waitForTimeout(1500);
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
