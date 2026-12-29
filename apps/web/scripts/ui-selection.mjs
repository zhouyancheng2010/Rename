import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

async function token() {
  const html = await (await fetch(`${baseUrl}/`)).text();
  const match = /name="rh-token" content="([0-9a-f]+)"/.exec(html);
  if (!match) throw new Error("token not found");
  return match[1];
}

async function setSelection(paths) {
  const headers = { "X-RH-Token": await token(), "Content-Type": "application/json" };
  const response = await fetch(`${baseUrl}/api/v1/selection`, {
    method: "POST",
    headers,
    body: JSON.stringify({ paths }),
  });
  if (!response.ok) throw new Error(`selection failed: ${response.status}`);
}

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

const demo = "D:\\ProgramData\\RenameHub\\demo";
const other = "D:\\ProgramData\\RenameHub\\demo-run\\内科项目-受控图纸-A0.pdf";

async function previewWithStripPrefix() {
  await page.getByRole("button", { name: /下一步：选择改名方式/ }).click();
  await page.waitForTimeout(500);
  if ((await page.locator(".method-option").count()) === 0) {
    await page.getByRole("button", { name: "更换方式" }).click();
    await page.waitForTimeout(300);
  }
  await page.locator(".method-option").filter({ hasText: "去掉开头编号" }).first().click();
  await page.waitForTimeout(300);
  await page.getByRole("button", { name: /下一步：预览结果/ }).click();
  await page.getByRole("button", { name: /执行 \d+ 项改名/ }).waitFor({ timeout: 30000 });
}

try {
  await setSelection([`${demo}\\001-内科项目-受控图纸-A0.pdf`, `${demo}\\002-内科项目-受控图纸-A1.pdf`]);
  await page.goto(`${baseUrl}/#/workbench?selection=1&t=1`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 30000 });
  await page.locator(".rh-pill.is-accent").waitFor({ timeout: 15000 });
  const pillSame = (await page.locator(".rh-pill.is-accent").innerText()).replace(/\s+/g, " ").trim();
  await previewWithStripPrefix();
  console.log(`SAME_DIR_PILL=${pillSame}`);
  console.log(`SAME_DIR_EXTERNAL=${await page.locator(".external-selection").count()}`);

  await setSelection([`${demo}\\001-内科项目-受控图纸-A0.pdf`, other]);
  await page.goto(`${baseUrl}/#/workbench?selection=1&t=2`, { waitUntil: "load", timeout: 60000 });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 30000 });
  await page.locator(".external-selection").waitFor({ timeout: 15000 });
  const pillCross = (await page.locator(".rh-pill.is-accent").innerText()).replace(/\s+/g, " ").trim();
  const notice = (await page.locator(".external-selection").innerText()).replace(/\s+/g, " ").trim();
  await previewWithStripPrefix();
  await page.screenshot({ path: path.join(outputDir, "workbench-selection.png"), fullPage: false });
  console.log(`CROSS_DIR_PILL=${pillCross}`);
  console.log(`CROSS_DIR_NOTICE=${notice}`);
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("SELECTION_UI_OK");
} finally {
  await browser.close();
}
