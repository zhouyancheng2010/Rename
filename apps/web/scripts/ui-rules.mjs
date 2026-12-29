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

async function backToMethods() {
  await page.getByRole("button", { name: /上一步：修改改名方式/ }).click();
  await page.waitForTimeout(400);
}

async function chooseMethod(label) {
  if ((await page.locator(".method-option").count()) === 0) {
    await page.getByRole("button", { name: "更换方式" }).click();
    await page.waitForTimeout(300);
  }
  const option = page.locator(".method-option").filter({ hasText: label }).first();
  if (!(await option.isVisible().catch(() => false))) {
    await page.locator(".method-more").click();
    await page.waitForTimeout(300);
  }
  await option.waitFor({ state: "visible", timeout: 10000 });
  await option.click();
  await page.waitForTimeout(400);
}

async function nextToPreview() {
  await page.getByRole("button", { name: /下一步：预览结果/ }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 30000 });
  await page.waitForTimeout(300);
}

async function previewFirst() {
  return (await page.locator(".preview-table .el-table__row").first().innerText()).replace(/\s+/g, " ");
}

try {
  await page.goto(`${baseUrl}/#/workbench?path=${encodeURIComponent(demoPath)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 30000 });
  await page.getByRole("button", { name: "全选文件" }).click();
  await page.getByRole("button", { name: /下一步：选择改名方式/ }).click();
  await page.waitForTimeout(400);

  await chooseMethod("去掉开头编号");
  await nextToPreview();
  const defaultFirst = await previewFirst();
  console.log(`DEFAULT_PREVIEW_FIRST=${defaultFirst}`);
  if (!defaultFirst.includes("内科项目-受控图纸-A0.pdf")) {
    throw new Error("strip prefix preview did not apply");
  }

  await backToMethods();
  await chooseMethod("查找替换");
  const fieldInputs = page.locator(".rule-card .field-row .el-input__inner");
  await fieldInputs.nth(0).fill("项目");
  await fieldInputs.nth(1).fill("工程");
  await nextToPreview();
  const replaceFirst = await previewFirst();
  console.log(`REPLACE_PREVIEW_FIRST=${replaceFirst}`);
  if (!replaceFirst.includes("工程")) {
    throw new Error("find_replace preview did not apply");
  }
  await page.screenshot({
    path: path.resolve(outputDir, "workbench-find-replace.png"),
    fullPage: false,
  });

  await backToMethods();
  await chooseMethod("批量编号");
  await page.locator(".number-grid").first().waitFor({ timeout: 10000 });
  await nextToPreview();
  const numberFirst = await previewFirst();
  console.log(`NUMBER_PREVIEW_FIRST=${numberFirst}`);
  if (!numberFirst.includes("001-")) {
    throw new Error("numbering preview did not apply");
  }
  await page.screenshot({
    path: path.resolve(outputDir, "workbench-numbering.png"),
    fullPage: false,
  });

  await backToMethods();
  await chooseMethod("自定义模板");
  const templateInput = page.locator(".rule-card textarea");
  await templateInput.waitFor({ timeout: 10000 });
  await templateInput.fill("{name}-{index:2}{ext}");
  await nextToPreview();
  const templateFirst = await previewFirst();
  console.log(`TEMPLATE_PREVIEW_FIRST=${templateFirst}`);
  if (!templateFirst.includes("-01.pdf")) {
    throw new Error("template preview did not apply");
  }

  await backToMethods();
  await chooseMethod("加日期");
  await page.locator(".date-grid").first().waitFor({ timeout: 10000 });
  await nextToPreview();
  const dateFirst = await previewFirst();
  console.log(`DATE_PREVIEW_FIRST=${dateFirst}`);
  if (!/\d{8}-/.test(dateFirst)) {
    throw new Error("date preview did not apply");
  }

  await backToMethods();
  await chooseMethod("去掉开头编号");
  await page.locator(".advanced-box summary").click();
  await page.waitForTimeout(300);
  const filterInputs = page.locator(".advanced-box .filter-row .el-input__inner");
  await filterInputs.nth(0).fill("*.pdf");
  await filterInputs.nth(1).fill("~$*");
  await nextToPreview();
  const skippedCount = (
    await page.locator(".preview-tile.is-skipped .tile-value").innerText()
  ).trim();
  console.log(`FILTER_SKIPPED=${skippedCount}`);
  if (skippedCount !== "3") {
    throw new Error(`filter skipped count expected 3, got ${skippedCount}`);
  }
  await page.screenshot({
    path: path.resolve(outputDir, "workbench-date-filter.png"),
    fullPage: false,
  });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULES_PASS=yes");
} finally {
  await browser.close();
}
