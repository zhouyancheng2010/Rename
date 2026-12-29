import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const demo = "D:\\ProgramData\\RenameHub\\demo";
const other = "D:\\ProgramData\\RenameHub\\demo-run\\内科项目-受控图纸-A0.pdf";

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

async function setSelection(paths) {
  const html = await (await fetch(`${baseUrl}/`)).text();
  const token = /name="rh-token" content="([0-9a-f]+)"/.exec(html)?.[1];
  const response = await fetch(`${baseUrl}/api/v1/selection`, {
    method: "POST",
    headers: { "X-RH-Token": token, "Content-Type": "application/json" },
    body: JSON.stringify({ paths }),
  });
  if (!response.ok) throw new Error(`selection API failed: ${response.status}`);
}

try {
  // Same-directory selection
  await setSelection([`${demo}\\001-内科项目-受控图纸-A0.pdf`, `${demo}\\002-内科项目-受控图纸-A1.pdf`]);
  await page.goto(`${baseUrl}/#/files?selection=1&t=1`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(900);
  const sameCount = await page.locator(".batch-row:not(.is-head)").count();
  console.log(`SAME_DIR_COUNT=${sameCount}`);
  if (sameCount !== 2) throw new Error(`expected 2 selected files, got ${sameCount}`);

  // Cross-directory selection
  await setSelection([`${demo}\\001-内科项目-受控图纸-A0.pdf`, other]);
  await page.goto(`${baseUrl}/#/files?selection=1&t=2`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(900);
  const crossCount = await page.locator(".batch-row:not(.is-head)").count();
  const paths = await page.locator(".batch-row:not(.is-head) .col-path").allInnerTexts();
  console.log(`CROSS_DIR_COUNT=${crossCount}`);
  console.log(`CROSS_DIR_PATHS=${paths.map((item) => item.trim()).join(" | ")}`);
  await page.screenshot({ path: path.join(outputDir, "jz-selection.png"), fullPage: false });
  if (crossCount !== 2) throw new Error(`expected 2 cross-dir files, got ${crossCount}`);
  if (!paths.some((item) => item.includes("demo-run"))) {
    throw new Error("cross-folder selection was not added");
  }

  // Preview and undo a cross-directory rename
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("选中-");
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  const previewCount = await page.locator(".preview-row:not(.is-head)").count();
  console.log(`CROSS_DIR_PREVIEW=${previewCount}`);
  await page.screenshot({ path: path.join(outputDir, "jz-selection-preview.png"), fullPage: false });
  await page.locator(".preview-modal .modal-foot .el-button--primary").click();
  await page.waitForTimeout(2000);
  const result = (await page.locator(".result-banner").innerText()).replace(/\s+/g, " ").trim();
  console.log(`CROSS_DIR_RESULT=${result}`);
  if (!result.includes("已完成 2 项")) throw new Error(`unexpected result: ${result}`);
  await page.getByRole("button", { name: "撤销本次" }).click();
  await page.waitForTimeout(400);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.waitForTimeout(1800);
  const undoResult = (await page.locator(".result-banner").innerText()).replace(/\s+/g, " ").trim();
  console.log(`CROSS_DIR_UNDO=${undoResult}`);

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("SELECTION_UI_OK");
} finally {
  await browser.close();
}
