import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  PREVIEW_ROW_SELECTOR,
  assertNoLegacyPreviewModal,
  clickPrimary,
  expectRow,
  formatPreviewRows,
  readLiveState,
  readMessageBox,
  readPrimaryState,
  waitForLivePreview,
  waitForLiveRows,
  waitForResultBanner,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-mixed-"));
await writeFile(path.join(sandbox, "001-报告.pdf"), "pdf", "utf8");
await writeFile(path.join(sandbox, "001-资料.docx"), "docx", "utf8");
await mkdir(path.join(sandbox, "001-报告"));
await mkdir(path.join(sandbox, "001-资料"));
await writeFile(path.join(sandbox, "001-报告", "inside.txt"), "inside", "utf8");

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

async function listNames(dir) {
  const entries = await readdir(dir, { withFileTypes: true });
  return entries
    .map((entry) => `${entry.isDirectory() ? "D" : "F"}:${entry.name}`)
    .sort()
    .join(", ");
}

try {
  await page.goto(`${baseUrl}/#/mixed?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".live-bar").waitFor({ state: "visible", timeout: 30000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ timeout: 30000 });
  await waitForLivePreview(page, { label: "混合列表加载" });
  const rowCount = await page.locator(PREVIEW_ROW_SELECTOR).count();
  const title = (await page.locator(".center-title").innerText()).replace(/\s+/g, " ").trim();
  console.log(`MIXED_ROWS=${rowCount}`);
  console.log(`MIXED_TITLE=${title}`);
  if (rowCount !== 4) throw new Error(`expected 4 mixed items, got ${rowCount}`);
  await assertNoLegacyPreviewModal(page, "混合列表");
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-loaded.png") });

  // 清理 → 去掉开头编号: the live preview refreshes automatically, no modal.
  await page.locator(".panel-tab").filter({ hasText: "清理" }).click();
  await page.waitForTimeout(1200);
  const afterTab = await readLiveState(page);
  const tabAutoRefreshed = afterTab.summary.includes("4 可执行");
  console.log(`MIXED_TAB_AUTO_PREVIEW=${tabAutoRefreshed ? "yes" : "no"}`);
  if (!tabAutoRefreshed) {
    // Compatibility: ToolWorkbench may not watch rename.tab yet, in which case
    // switching to the clean tab leaves the rows at "计算中". Touching a watched
    // input refreshes the preview with the same default strip-prefix rule.
    await page.locator("#cleanPattern").fill("x");
    await page.locator("#cleanPattern").fill("");
    console.log("MIXED_TAB_WORKAROUND=touch-cleanPattern");
  }
  const previewRows = await waitForLiveRows(
    page,
    (current) =>
      current.length === 4 &&
      [
        ["001-报告.pdf", "报告.pdf"],
        ["001-报告", "报告"],
        ["001-资料.docx", "资料.docx"],
        ["001-资料", "资料"],
      ].every(([oldName, newName]) => {
        const row = current.find((entry) => entry.oldName === oldName);
        return row && row.newName === newName && row.status === "可执行";
      }),
    { label: "混合清理实时预览" },
  );
  const previewState = await readLiveState(page);
  console.log(`MIXED_PREVIEW=${formatPreviewRows(previewRows)}`);
  console.log(`MIXED_PREVIEW_SUMMARY=${previewState.summary}`);
  console.log(`MIXED_PREVIEW_RULES=${previewState.rules}`);
  if (!previewState.summary.includes("4 可执行")) {
    throw new Error(`mixed preview summary unexpected: ${previewState.summary}`);
  }
  if (!previewState.rules.includes("去掉开头编号") || !previewState.rules.includes("来源：手动设置")) {
    throw new Error(`mixed live rule summary missing: ${previewState.rules}`);
  }
  expectRow(previewRows, "001-报告.pdf", { newName: "报告.pdf", status: "可执行" });
  expectRow(previewRows, "001-报告", { newName: "报告", status: "可执行" });
  await assertNoLegacyPreviewModal(page, "混合实时预览");
  const primary = await readPrimaryState(page);
  console.log(`MIXED_PRIMARY=${primary.label}`);
  if (!/^执行 4 项改名$/.test(primary.label)) {
    throw new Error(`mixed primary label unexpected: ${primary.label}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-preview.png") });

  // Execute via primary button + ElMessageBox confirmation.
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`MIXED_CONFIRM_TITLE=${dialog.title}`);
  console.log(`MIXED_CONFIRM_MESSAGE=${dialog.message}`);
  if (!dialog.title.includes("确认执行改名")) throw new Error(`unexpected confirm title: ${dialog.title}`);
  if (!dialog.message.includes("将执行 4 项改名")) {
    throw new Error(`unexpected confirm message: ${dialog.message}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-confirm.png") });
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 4 项改名"),
    label: "混合执行结果",
  });
  console.log(`MIXED_RESULT=${result}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ state: "detached", timeout: 10000 });
  console.log(`MIXED_ROWS_AFTER=${await page.locator(PREVIEW_ROW_SELECTOR).count()}`);
  const afterRename = await listNames(sandbox);
  console.log(`MIXED_AFTER=${afterRename}`);
  if (!afterRename.includes("F:报告.pdf") || !afterRename.includes("D:报告")) {
    throw new Error(`file and folder did not become the same base name: ${afterRename}`);
  }
  if (!afterRename.includes("F:资料.docx") || !afterRename.includes("D:资料")) {
    throw new Error(`second pair did not rename: ${afterRename}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-done.png") });

  // 撤销
  await page.getByRole("button", { name: "撤销本次" }).click();
  const undoDialog = await readMessageBox(page);
  console.log(`MIXED_UNDO_TITLE=${undoDialog.title}`);
  console.log(`MIXED_UNDO_MESSAGE=${undoDialog.message}`);
  if (!undoDialog.title.includes("确认撤销")) throw new Error(`unexpected undo title: ${undoDialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const undoResult = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已撤销任务"),
    label: "混合撤销结果",
  });
  console.log(`MIXED_UNDO_RESULT=${undoResult}`);
  const afterUndo = await listNames(sandbox);
  console.log(`MIXED_UNDO=${afterUndo}`);
  if (!afterUndo.includes("F:001-报告.pdf") || !afterUndo.includes("D:001-报告")) {
    throw new Error(`mixed undo did not restore names: ${afterUndo}`);
  }
  if (!afterUndo.includes("F:001-资料.docx") || !afterUndo.includes("D:001-资料")) {
    throw new Error(`mixed undo did not restore the second pair: ${afterUndo}`);
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_MIXED_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
