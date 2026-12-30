import { chromium } from "playwright-core";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  assertNoLegacyPreviewModal,
  formatPreviewRows,
  openWorkbenchFiles,
  readPrimaryState,
  waitForLiveRows,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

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

async function rowWithNewName(oldName, newName, label) {
  const rows = await waitForLiveRows(
    page,
    (current) => {
      const row = current.find((entry) => entry.oldName === oldName);
      return Boolean(row) && row.newName === newName && row.status === "可执行";
    },
    { label },
  );
  return { rows, row: rows.find((entry) => entry.oldName === oldName) };
}

try {
  await openWorkbenchFiles(page, baseUrl, sandbox);

  await page.locator("#customName").fill("报告");
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await page.waitForTimeout(400);
  const initialRows = await waitForLiveRows(
    page,
    (rows) => {
      const row = rows.find((entry) => entry.oldName === "合同A.txt");
      return Boolean(row) && row.status === "可执行";
    },
    { label: "初始规则实时预览" },
  );
  const initialRow = initialRows.find((entry) => entry.oldName === "合同A.txt");
  console.log("RULES_INITIAL=", (await page.locator(".current-rules-list").innerText()).replace(/\s+/g, " ").trim());
  console.log(`ORDER_BEFORE=${formatPreviewRows(initialRows)}`);
  const before = initialRow.newName;
  if (before !== "1-报告.txt") {
    throw new Error(`initial custom + numbering preview unexpected: ${before}`);
  }
  const chips = page.locator(".current-rules-list .rule-chip");
  const chipCount = await chips.count();
  console.log(`RULE_CHIPS=${chipCount}`);
  if (chipCount !== 2) throw new Error(`expected 2 rule chips (template + numbering), got ${chipCount}`);

  // Move numbering before the custom template rule; the live list must refresh
  // in place without opening any preview dialog. Wait for the new target name
  // (not just "ready") so the 240 ms input debounce is covered.
  await chips.nth(1).locator(".rule-order-button").first().click();
  const { row: reordered } = await rowWithNewName(
    "合同A.txt",
    "报告.txt",
    "规则重排后的实时预览",
  );
  console.log("RULES_REORDERED=", (await page.locator(".current-rules-list").innerText()).replace(/\s+/g, " ").trim());
  console.log(`ORDER_AFTER=${reordered.newName}`);
  if (reordered.newName === before) {
    throw new Error(`reordering rules did not change the live preview result (${before})`);
  }
  const reorderedChips = await chips.allInnerTexts();
  console.log(`CHIPS_AFTER_REORDER=${reorderedChips.map((text) => text.replace(/\s+/g, " ").trim()).join(" | ")}`);
  if (!reorderedChips[0].includes("批量编号") || !reorderedChips[1].includes("自定义模板")) {
    throw new Error(`rule order did not move numbering first: ${reorderedChips.join(" | ")}`);
  }
  await assertNoLegacyPreviewModal(page, "规则重排");

  // Disable the custom template rule; only numbering remains and the live list
  // and summary update immediately.
  await page
    .locator(".current-rules-list .rule-chip")
    .filter({ hasText: "自定义模板" })
    .locator(".el-checkbox")
    .click();
  const { rows: disabledRows, row: disabled } = await rowWithNewName(
    "合同A.txt",
    "1-合同A.txt",
    "停用自定义模板后的实时预览",
  );
  console.log(`ORDER_DISABLED=${formatPreviewRows(disabledRows)}`);
  console.log("RULES_DISABLED=", (await page.locator(".current-rules-list").innerText()).replace(/\s+/g, " ").trim());
  if (disabled.newName !== "1-合同A.txt") {
    throw new Error(`disabling the primary rule did not leave numbering only: ${disabled.newName}`);
  }
  const disabledTag = await page.locator(".rule-disabled-tag").count();
  console.log(`DISABLED_TAG=${disabledTag}`);
  if (disabledTag !== 1) throw new Error("disabled rule tag missing");
  const currentRules = (await page.locator(".current-rules").innerText()).replace(/\s+/g, " ").trim();
  console.log(`CURRENT_RULES=${currentRules}`);
  if (!currentRules.includes("1 条") || !currentRules.includes("已停用")) {
    throw new Error(`current rules strip did not reflect the disabled rule: ${currentRules}`);
  }
  const primary = await readPrimaryState(page);
  console.log(`PRIMARY_AFTER_DISABLE=${primary.label}`);
  if (primary.label !== "执行 1 项改名") {
    throw new Error(`unexpected primary label after disabling template rule: ${primary.label}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-rule-order-live.png") });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULE_ORDER_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
