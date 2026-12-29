import { chromium } from "playwright-core";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { readPreviewRows } from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-order-"));
await writeFile(path.join(sandbox, "合同A.txt"), "a", "utf8");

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

async function previewFirst() {
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  const row = (await readPreviewRows(page))[0] ?? "";
  await page.locator(".preview-modal .modal-close").click();
  await page.locator(".preview-modal").waitFor({ state: "hidden", timeout: 10000 });
  return row;
}

try {
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(600);

  await page.locator("#customName").fill("报告");
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await page.waitForTimeout(500);
  console.log("RULES_INITIAL=", (await page.locator(".current-rules-list").innerText()).replace(/\s+/g, " ").trim());
  const before = await previewFirst();
  console.log(`ORDER_BEFORE=${before}`);

  // Move numbering before the custom template rule.
  const chips = page.locator(".current-rules-list .rule-chip");
  await chips.nth(1).locator(".rule-order-button").first().click();
  await page.waitForTimeout(500);
  console.log("RULES_REORDERED=", (await page.locator(".current-rules-list").innerText()).replace(/\s+/g, " ").trim());
  const after = await previewFirst();
  console.log(`ORDER_AFTER=${after}`);
  if (before === after) throw new Error("reordering rules did not change the preview result");

  // Disable the custom template rule; only numbering remains.
  await page
    .locator(".current-rules-list .rule-chip")
    .filter({ hasText: "自定义模板" })
    .locator(".el-checkbox")
    .click();
  await page.waitForTimeout(500);
  const disabled = await previewFirst();
  console.log(`ORDER_DISABLED=${disabled}`);
  if (!disabled.includes("1-合同A.txt")) {
    throw new Error(`disabling the primary rule did not leave numbering only: ${disabled}`);
  }
  const disabledTag = await page.locator(".rule-disabled-tag").count();
  console.log(`DISABLED_TAG=${disabledTag}`);
  if (disabledTag !== 1) throw new Error("disabled rule tag missing");

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULE_ORDER_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
