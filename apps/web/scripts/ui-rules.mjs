import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  PREVIEW_ROW_SELECTOR,
  clickPrimary,
  formatPreviewRows,
  openWorkbenchFiles,
  readLiveState,
  readMessageBox,
  readPrimaryState,
  waitForLiveRows,
  waitForResultBanner,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-rules-"));
const srcDir = path.join(sandbox, "src");
const copyDir = path.join(sandbox, "copy");
const moveDir = path.join(sandbox, "move");
await mkdir(srcDir, { recursive: true });
await mkdir(copyDir, { recursive: true });
await mkdir(moveDir, { recursive: true });
for (const name of ["001-合同A.txt", "002-合同B.txt", "003-合同C.txt"]) {
  await writeFile(path.join(srcDir, name), `content ${name}`, "utf8");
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

async function chooseTab(label) {
  await page.locator(".panel-tab").filter({ hasText: label }).click();
  await page.waitForTimeout(300);
}

async function chooseSaveMode(label) {
  await page.locator(".save-mode-row").filter({ hasText: "保存方式" }).locator(".el-select").click();
  await page.waitForTimeout(350);
  await page.locator(".el-select-dropdown__item").filter({ hasText: label }).click();
  await page.waitForTimeout(350);
}

async function toggleNumbering() {
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await page.waitForTimeout(400);
}

async function expectRenameRows(expected, label) {
  const rows = await waitForLiveRows(
    page,
    (current) =>
      current.length === expected.length &&
      expected.every((item) => {
        const row = current.find((entry) => entry.oldName === item.oldName);
        return row && row.newName === item.newName && row.status === "可执行";
      }),
    { label },
  );
  return rows;
}

async function expectRowsMatching(predicate, label) {
  return waitForLiveRows(page, predicate, { label });
}

async function confirmAndRead(expectTitle, expectMessage, screenshotName) {
  const dialog = await readMessageBox(page);
  console.log(`CONFIRM_TITLE=${dialog.title}`);
  console.log(`CONFIRM_MESSAGE=${dialog.message}`);
  if (!dialog.title.includes(expectTitle)) {
    throw new Error(`确认框标题应包含「${expectTitle}」，实际为「${dialog.title}」`);
  }
  if (!dialog.message.includes(expectMessage)) {
    throw new Error(`确认框内容应包含「${expectMessage}」，实际为「${dialog.message}」`);
  }
  if (screenshotName) {
    await page.screenshot({ path: path.resolve(outputDir, screenshotName) });
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  return dialog;
}

async function waitCleared(label) {
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ state: "detached", timeout: 10000 });
  console.log(`${label}_ROWS_AFTER=${await page.locator(PREVIEW_ROW_SELECTOR).count()}`);
}

async function undoFromBanner(expectMessage, bannerPredicate, label) {
  await page.getByRole("button", { name: "撤销本次" }).click();
  const dialog = await readMessageBox(page);
  console.log(`${label}_UNDO_TITLE=${dialog.title}`);
  console.log(`${label}_UNDO_MESSAGE=${dialog.message}`);
  if (!dialog.title.includes("确认撤销")) throw new Error(`undo dialog title unexpected: ${dialog.title}`);
  if (!dialog.message.includes(expectMessage)) {
    throw new Error(`undo dialog message should mention ${expectMessage}: ${dialog.message}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  return waitForResultBanner(page, { predicate: bannerPredicate, label: `${label} 撤销结果` });
}

try {
  await openWorkbenchFiles(page, baseUrl, srcDir);

  // 自定义 + 编号（覆盖原文件）: live preview refreshes as soon as inputs change.
  await page.locator("#customName").fill("报告");
  await toggleNumbering();
  await page.locator("#numPadding").fill("3");
  await page.locator("#numPadding").press("Tab");
  const customRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "001-报告.txt" },
      { oldName: "002-合同B.txt", newName: "002-报告.txt" },
      { oldName: "003-合同C.txt", newName: "003-报告.txt" },
    ],
    "自定义+编号实时预览",
  );
  console.log(`CUSTOM_NUMBER=${formatPreviewRows(customRows)}`);
  const customState = await readLiveState(page);
  console.log(`CUSTOM_NUMBER_RULES=${customState.rules}`);
  if (!customState.rules.includes("自定义模板") || !customState.rules.includes("批量编号")) {
    throw new Error(`custom + numbering rule summary missing: ${customState.rules}`);
  }
  await toggleNumbering();

  // 插入
  await chooseTab("插入");
  await page.locator("#insertText").fill("前缀-");
  const insertRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "前缀-001-合同A.txt" },
      { oldName: "002-合同B.txt", newName: "前缀-002-合同B.txt" },
      { oldName: "003-合同C.txt", newName: "前缀-003-合同C.txt" },
    ],
    "插入前缀实时预览",
  );
  console.log(`INSERT=${formatPreviewRows(insertRows)}`);

  // 替换
  await chooseTab("替换");
  await page.locator("#findText").fill("合同");
  await page.locator("#replaceText").fill("协议");
  const replaceRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "001-协议A.txt" },
      { oldName: "002-合同B.txt", newName: "002-协议B.txt" },
      { oldName: "003-合同C.txt", newName: "003-协议C.txt" },
    ],
    "替换实时预览",
  );
  console.log(`REPLACE=${formatPreviewRows(replaceRows)}`);

  // 替换 + 分隔符对调
  await page.locator("#findText").fill("");
  await page.locator("#replaceText").fill("");
  await page.locator(".p-check").filter({ hasText: "根据分隔符对调内容" }).locator(".el-checkbox").click();
  const swapRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "合同A-001.txt" },
      { oldName: "002-合同B.txt", newName: "合同B-002.txt" },
      { oldName: "003-合同C.txt", newName: "合同C-003.txt" },
    ],
    "分隔符对调实时预览",
  );
  console.log(`SWAP=${formatPreviewRows(swapRows)}`);
  await page.locator(".p-check").filter({ hasText: "根据分隔符对调内容" }).locator(".el-checkbox").click();

  // 删除（指定内容）
  await chooseTab("删除");
  await page.locator("#deleteContent").fill("合同");
  const removeContentRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "001-A.txt" },
      { oldName: "002-合同B.txt", newName: "002-B.txt" },
      { oldName: "003-合同C.txt", newName: "003-C.txt" },
    ],
    "删除内容实时预览",
  );
  console.log(`DELETE_CONTENT=${formatPreviewRows(removeContentRows)}`);

  // 删除（指定位置）
  await page.locator('input[type="radio"][value="position"]').click();
  await page.waitForTimeout(300);
  const removePositionRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "01-合同A.txt" },
      { oldName: "002-合同B.txt", newName: "02-合同B.txt" },
      { oldName: "003-合同C.txt", newName: "03-合同C.txt" },
    ],
    "按位置删除实时预览",
  );
  console.log(`DELETE_POSITION=${formatPreviewRows(removePositionRows)}`);

  // 导入名称表
  await chooseTab("导入");
  await page.locator("#importNames").fill("甲.pdf\n乙.pdf\n丙.pdf\n丁.pdf");
  const importRows = await expectRowsMatching(
    (current) => {
      if (current.length !== 3 || !current.every((row) => row.status === "可执行")) return false;
      const names = current.map((row) => row.newName).sort();
      return JSON.stringify(names) === JSON.stringify(["丙.pdf", "乙.pdf", "甲.pdf"].sort());
    },
    "导入名称表实时预览",
  );
  console.log(`IMPORT=${formatPreviewRows(importRows)}`);

  // 另存至：live preview + confirm dialog + execute + undo
  await chooseTab("插入");
  await page.locator("#insertText").fill("新-");
  await chooseSaveMode("另存至");
  await page.locator(".save-dir-row input").fill(copyDir);
  const copyRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "新-001-合同A.txt" },
      { oldName: "002-合同B.txt", newName: "新-002-合同B.txt" },
      { oldName: "003-合同C.txt", newName: "新-003-合同C.txt" },
    ],
    "另存至实时预览",
  );
  const copyState = await readLiveState(page);
  console.log(`COPY_PREVIEW=${formatPreviewRows(copyRows)}`);
  console.log(`COPY_SUMMARY=${copyState.summary}`);
  if (!copyState.summary.includes("3 可执行")) throw new Error(`copy summary unexpected: ${copyState.summary}`);
  const copyPrimary = await readPrimaryState(page);
  console.log(`COPY_PRIMARY=${copyPrimary.label}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-copy-preview.png") });
  await clickPrimary(page);
  await confirmAndRead("确认执行改名", "改名并另存", "jz-live-copy-confirm.png");
  const copyResult = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 3 项改名并另存"),
    label: "另存执行结果",
  });
  console.log(`COPY_RESULT=${copyResult}`);
  await waitCleared("copy");
  const copied = await readdir(copyDir);
  const sourceAfterCopy = await readdir(srcDir);
  console.log(`COPY_FILES=${copied.join(",")}`);
  if (copied.length !== 3 || sourceAfterCopy.length !== 3) {
    throw new Error("copy mode did not keep source and write copies");
  }
  const copyUndoResult = await undoFromBanner(
    "删除",
    (text) => text.includes("已删除另存文件"),
    "COPY",
  );
  console.log(`COPY_UNDO_RESULT=${copyUndoResult}`);
  const afterCopyUndo = await readdir(copyDir);
  if (afterCopyUndo.length !== 0) throw new Error("copy undo did not remove copies");
  console.log("COPY_UNDO_OK=yes");

  // 移动至：reload to get a clean list, then live preview + confirm + execute + undo
  await openWorkbenchFiles(page, baseUrl, srcDir, { reload: true });
  await chooseTab("插入");
  await page.locator("#insertText").fill("移-");
  await chooseSaveMode("移动至");
  await page.locator(".save-dir-row input").fill(moveDir);
  const moveRows = await expectRenameRows(
    [
      { oldName: "001-合同A.txt", newName: "移-001-合同A.txt" },
      { oldName: "002-合同B.txt", newName: "移-002-合同B.txt" },
      { oldName: "003-合同C.txt", newName: "移-003-合同C.txt" },
    ],
    "移动至实时预览",
  );
  console.log(`MOVE_PREVIEW=${formatPreviewRows(moveRows)}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-move-preview.png") });
  await clickPrimary(page);
  await confirmAndRead("确认执行改名", "改名并移动", "jz-live-move-confirm.png");
  const moveResult = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 3 项改名并移动"),
    label: "移动执行结果",
  });
  console.log(`MOVE_RESULT=${moveResult}`);
  await waitCleared("move");
  const moved = await readdir(moveDir);
  const sourceAfterMove = await readdir(srcDir);
  console.log(`MOVE_FILES=${moved.join(",")}`);
  if (moved.length !== 3 || sourceAfterMove.length !== 0) {
    throw new Error("move mode did not move files");
  }
  // 撤销移动
  const moveUndoResult = await undoFromBanner(
    "移回原位置",
    (text) => text.includes("已撤销任务"),
    "MOVE",
  );
  console.log(`MOVE_UNDO_RESULT=${moveUndoResult}`);
  const sourceAfterUndo = await readdir(srcDir);
  const movedAfterUndo = await readdir(moveDir);
  console.log(`MOVE_UNDO_FILES=${sourceAfterUndo.join(",")}`);
  if (sourceAfterUndo.length !== 3 || movedAfterUndo.length !== 0) {
    throw new Error("move undo did not restore files");
  }
  console.log("MOVE_UNDO_OK=yes");

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULES_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
