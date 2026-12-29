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
  // 1. Dashboard
  await page.goto(`${baseUrl}/#/`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("磁盘空间").waitFor({ timeout: 20000 });
  await page.waitForTimeout(600);
  await checkOverflow("dashboard");
  console.log(`DASHBOARD_SCREENSHOT=${await screenshot("dashboard-light.png")}`);

  // 2. Workbench
  const workbenchUrl = `${baseUrl}/#/workbench?path=${encodeURIComponent(demoPath)}`;
  await page.goto(workbenchUrl, { waitUntil: "load", timeout: 60000 });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 20000 });
  if (await page.locator("html.dark").count()) {
    throw new Error("default theme must be light");
  }
  const lightSidebar = await page
    .locator(".sidebar")
    .evaluate((element) => getComputedStyle(element).backgroundImage);
  await page.getByRole("button", { name: "全选文件" }).click();
  await page.getByRole("button", { name: /下一步：选择改名方式/ }).click();
  await page.locator(".method-option").filter({ hasText: "去掉开头编号" }).first().click();
  await page.getByRole("button", { name: /下一步：预览结果/ }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 20000 });
  await page.waitForTimeout(300);
  await checkOverflow("workbench");
  console.log(`WORKBENCH_SCREENSHOT=${await screenshot("workbench-preview-light.png")}`);

  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  const darkSidebar = await page
    .locator(".sidebar")
    .evaluate((element) => getComputedStyle(element).backgroundImage);
  await page.waitForTimeout(300);
  console.log(`WORKBENCH_DARK_SCREENSHOT=${await screenshot("workbench-preview-dark.png")}`);
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ state: "detached", timeout: 5000 });
  console.log(`LIGHT_SIDEBAR=${lightSidebar}`);
  console.log(`DARK_SIDEBAR=${darkSidebar}`);

  // 3. Jobs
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

  // 4. Templates
  await page.goto(`${baseUrl}/#/templates`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("规则模板").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  await checkOverflow("templates");
  console.log(`TEMPLATES_SCREENSHOT=${await screenshot("templates-light.png")}`);

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) {
    console.log(error);
  }
  if (errors.length > 0) {
    throw new Error("Renderer reported errors.");
  }
} finally {
  await browser.close();
}
