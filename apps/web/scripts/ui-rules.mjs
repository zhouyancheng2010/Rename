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
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

async function chooseRuleType(label) {
  await page.locator(".rule-card .rule-type").first().click();
  const option = page.locator(".el-select-dropdown__item").filter({ hasText: label }).first();
  await option.waitFor({ state: "visible", timeout: 10000 });
  await option.click();
  await page.waitForTimeout(300);
}

try {
  await page.goto(`${baseUrl}/#/workbench?path=${encodeURIComponent(demoPath)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 30000 });
  await page.getByRole("button", { name: "全选文件" }).click();
  await page.getByRole("button", { name: "预览改名" }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 30000 });
  const defaultFirst = await page.locator(".preview-table .el-table__row").first().innerText();
  console.log(`DEFAULT_PREVIEW_FIRST=${defaultFirst.replace(/\s+/g, " ")}`);

  await chooseRuleType("查找替换");
  const fieldInputs = page.locator(".rule-card .field-row .el-input__inner");
  await fieldInputs.nth(0).fill("项目");
  await fieldInputs.nth(1).fill("工程");
  await page.getByRole("button", { name: "预览改名" }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 30000 });
  const replaceFirst = await page.locator(".preview-table .el-table__row").first().innerText();
  console.log(`REPLACE_PREVIEW_FIRST=${replaceFirst.replace(/\s+/g, " ")}`);
  if (!replaceFirst.includes("工程")) {
    throw new Error("find_replace preview did not apply");
  }
  await page.screenshot({
    path: path.resolve(outputDir, "workbench-find-replace.png"),
    fullPage: false,
  });

  await chooseRuleType("序号编号");
  await page.locator(".number-grid").waitFor({ timeout: 10000 });
  await page.getByRole("button", { name: "预览改名" }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 30000 });
  const numberFirst = await page.locator(".preview-table .el-table__row").first().innerText();
  console.log(`NUMBER_PREVIEW_FIRST=${numberFirst.replace(/\s+/g, " ")}`);
  if (!numberFirst.includes("001-")) {
    throw new Error("numbering preview did not apply");
  }
  await page.screenshot({
    path: path.resolve(outputDir, "workbench-numbering.png"),
    fullPage: false,
  });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULES_PASS=yes");
} finally {
  await browser.close();
}
