// RULE-014 drag reorder coverage: rule chips can be dragged (HTML5 DnD), the
// order survives further setting changes, live preview refreshes in the new
// order, up/down buttons and disable still work, and manual list rows can be
// reordered with the row drag handle.
//
// Usage: node apps/web/scripts/ui-rule-drag.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import {
  assertNoLegacyPreviewModal,
  clickPrimary,
  formatPreviewRows,
  openWorkbenchFiles,
  readLiveState,
  readMessageBox,
  waitForLiveRows,
  waitForResultBanner,
} from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg);

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-rule-drag-"));
const rowSandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-row-drag-"));
for (const name of ["001-合同A.txt", "002-合同B.txt", "003-合同C.txt"]) {
  await writeFile(path.join(sandbox, name), `content ${name}`, "utf8");
  await writeFile(path.join(rowSandbox, name), `content ${name}`, "utf8");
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

async function chipTexts() {
  return (await page.locator(".current-rules-list .rule-chip").allInnerTexts()).map((text) =>
    text.replace(/\s+/g, " ").trim(),
  );
}

async function waitForRowNewName(oldName, newName, label) {
  return waitForLiveRows(
    page,
    (rows) => {
      const row = rows.find((entry) => entry.oldName === oldName);
      return Boolean(row) && row.newName === newName && row.status === "可执行";
    },
    { label },
  );
}

try {
  await openWorkbenchFiles(page, baseUrl, sandbox);
  await page.locator("#customName").fill("报告{index}{ext}");
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await waitForRowNewName("001-合同A.txt", "1-报告1.txt", "规则拖拽前实时预览");

  const chips = page.locator(".current-rules-list .rule-chip");
  if ((await chips.count()) !== 2) throw new Error("expected 2 rule chips before drag");
  const before = await chipTexts();
  console.log(`DRAG_CHIPS_BEFORE=${before.join(" | ")}`);
  if (!before[0].includes("自定义模板") || !before[1].includes("批量编号")) {
    throw new Error(`unexpected initial chip order: ${before.join(" | ")}`);
  }

  // Drag the numbering chip onto the custom-template chip. Moving up inserts
  // the dragged rule before the target, so numbering becomes rule 1.
  await chips.nth(1).dragTo(chips.nth(0));
  const afterDrag = await waitForRowNewName("001-合同A.txt", "报告1.txt", "规则拖拽后的实时预览");
  const after = await chipTexts();
  console.log(`DRAG_CHIPS_AFTER=${after.join(" | ")}`);
  console.log(`DRAG_PREVIEW_AFTER=${formatPreviewRows(afterDrag)}`);
  if (!after[0].includes("批量编号") || !after[1].includes("自定义模板")) {
    throw new Error(`drag did not move numbering first: ${after.join(" | ")}`);
  }
  await assertNoLegacyPreviewModal(page, "规则拖拽后");

  // Order persistence: stored order reflects the drag and survives further
  // rule edits (editing the template text must not reset the order).
  const stored = await page.evaluate(() => {
    const raw = localStorage.getItem("renamehub.ruleState.v1");
    return raw ? JSON.parse(raw) : null;
  });
  console.log(`DRAG_STORED_STATE=${JSON.stringify(stored)}`);
  const modeState = stored?.files;
  if (!Array.isArray(modeState?.order) || modeState.order[0] !== "numbering" || modeState.order[1] !== "primary") {
    throw new Error(`stored rule order was not persisted: ${JSON.stringify(stored)}`);
  }
  await page.locator("#customName").fill("文档{index}{ext}");
  await waitForRowNewName("001-合同A.txt", "文档1.txt", "修改模板后顺序保持");
  const afterEdit = await chipTexts();
  if (!afterEdit[0].includes("批量编号") || !afterEdit[1].includes("自定义模板")) {
    throw new Error(`rule order was lost after editing the template: ${afterEdit.join(" | ")}`);
  }
  console.log(`DRAG_ORDER_PERSISTED_AFTER_EDIT=${afterEdit.join(" | ")}`);

  // Up/down buttons still work alongside drag.
  await chips.nth(0).locator(".rule-order-button").last().click();
  await waitForRowNewName("001-合同A.txt", "1-文档1.txt", "下移按钮后的实时预览");
  const afterDown = await chipTexts();
  console.log(`DRAG_CHIPS_AFTER_DOWN=${afterDown.join(" | ")}`);
  if (!afterDown[0].includes("自定义模板") || !afterDown[1].includes("批量编号")) {
    throw new Error(`down button did not restore numbering last: ${afterDown.join(" | ")}`);
  }
  await chips.nth(1).locator(".rule-order-button").first().click();
  await waitForRowNewName("001-合同A.txt", "文档1.txt", "上移按钮后的实时预览");

  // Disable the template rule: only numbering remains.
  await page
    .locator(".current-rules-list .rule-chip")
    .filter({ hasText: "自定义模板" })
    .locator(".el-checkbox")
    .click();
  await waitForRowNewName("001-合同A.txt", "1-001-合同A.txt", "停用模板后的实时预览");
  if ((await page.locator(".rule-disabled-tag").count()) !== 1) {
    throw new Error("disabled tag missing after toggling the template rule");
  }
  console.log("DRAG_DISABLE_OK=yes");

  // Execute with the dragged order (numbering first, template disabled):
  // numbering prefixes the original names.
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`DRAG_CONFIRM_TITLE=${dialog.title}`);
  if (!dialog.title.includes("确认执行改名")) throw new Error(`unexpected confirm title: ${dialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 3 项改名"),
    label: "拖拽顺序执行结果",
  });
  console.log(`DRAG_EXECUTE_RESULT=${result}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  const afterExecute = (await readdir(sandbox)).sort();
  console.log(`DRAG_FILES_AFTER_EXECUTE=${afterExecute.join(",")}`);
  for (const expected of ["1-001-合同A.txt", "2-002-合同B.txt", "3-003-合同C.txt"]) {
    if (!afterExecute.includes(expected)) {
      throw new Error(`expected renamed file ${expected} after executing dragged order: ${afterExecute.join(",")}`);
    }
  }

  // Manual row sorting: reload a clean list, drag row 1 onto row 3 and verify
  // the new order, then apply numbering so the preview reflects the new order.
  await page.evaluate(() => localStorage.removeItem("renamehub.ruleState.v1"));
  await openWorkbenchFiles(page, baseUrl, rowSandbox, { reload: true });
  const rows = page.locator(".live-table .preview-row:not(.is-head)");
  await rows.nth(0).locator(".row-drag").waitFor({ state: "visible", timeout: 10000 });
  await rows.nth(0).locator(".row-drag").dragTo(rows.nth(2));
  await page.waitForFunction(
    () => {
      const first = document.querySelector(".live-table .preview-row .name-text");
      return first?.textContent?.trim() === "002-合同B.txt";
    },
    null,
    { timeout: 10000 },
  );
  const orderedNames = await page
    .locator(".live-table .preview-row .name-text")
    .evaluateAll((nodes) => nodes.map((node) => node.textContent.trim()));
  console.log(`ROW_DRAG_ORDER=${orderedNames.join(" | ")}`);
  if (orderedNames.join("|") !== "002-合同B.txt|003-合同C.txt|001-合同A.txt") {
    throw new Error(`row drag order unexpected: ${orderedNames.join(" | ")}`);
  }
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await waitForRowNewName("002-合同B.txt", "1-002-合同B.txt", "行拖拽后的编号预览");
  const numbered = await waitForLiveRows(
    page,
    (current) =>
      current.some((row) => row.oldName === "003-合同C.txt" && row.newName === "2-003-合同C.txt") &&
      current.some((row) => row.oldName === "001-合同A.txt" && row.newName === "3-001-合同A.txt"),
    { label: "行拖拽后的序号顺序" },
  );
  console.log(`ROW_DRAG_NUMBERED=${formatPreviewRows(numbered)}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-rule-drag.png") });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULE_DRAG_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
  await rm(rowSandbox, { recursive: true, force: true });
  await stop();
}
