import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { readPreviewRows } from "./ui-preview.mjs";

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

async function openFiles(dir) {
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(dir)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(500);
}

async function openPreview() {
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
}

async function closePreview() {
  await page.locator(".preview-modal .modal-close").click();
  await page.locator(".preview-modal").waitFor({ state: "hidden", timeout: 10000 });
}

async function previewFirstRow() {
  await openPreview();
  const row = (await readPreviewRows(page))[0] ?? "";
  await closePreview();
  return row;
}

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

try {
  await openFiles(srcDir);

  // 自定义 + 编号（覆盖原文件）
  await page.locator("#customName").fill("报告");
  await page.locator(".p-check").filter({ hasText: "编号设置" }).locator(".el-checkbox").click();
  await page.waitForTimeout(400);
  await page.locator(".panel-section .el-input-number").nth(1).locator("input").fill("3");
  await page.waitForTimeout(300);
  const custom = await previewFirstRow();
  console.log(`CUSTOM_NUMBER=${custom}`);
  if (!custom.includes("001-报告.txt")) throw new Error("custom + numbering preview did not apply");

  // 插入
  await chooseTab("插入");
  await page.locator("#insertText").fill("前缀-");
  const insert = await previewFirstRow();
  console.log(`INSERT=${insert}`);
  if (!insert.includes("前缀-001-合同A.txt")) throw new Error("insert preview did not apply");

  // 替换
  await chooseTab("替换");
  await page.locator("#findText").fill("合同");
  await page.locator("#replaceText").fill("协议");
  const replace = await previewFirstRow();
  console.log(`REPLACE=${replace}`);
  if (!replace.includes("协议")) throw new Error("replace preview did not apply");

  // 替换 + 分隔符对调
  await page.locator("#findText").fill("");
  await page.locator("#replaceText").fill("");
  await page.locator(".p-check").filter({ hasText: "根据分隔符对调内容" }).locator(".el-checkbox").click();
  await page.waitForTimeout(300);
  const swap = await previewFirstRow();
  console.log(`SWAP=${swap}`);
  if (!swap.includes("合同A-001.txt")) throw new Error("delimiter swap preview did not apply");
  await page.locator(".p-check").filter({ hasText: "根据分隔符对调内容" }).locator(".el-checkbox").click();

  // 删除（指定内容）
  await chooseTab("删除");
  await page.locator("#deleteContent").fill("合同");
  const removeContent = await previewFirstRow();
  console.log(`DELETE_CONTENT=${removeContent}`);
  if (!removeContent.includes("001-A.txt")) throw new Error("delete content preview did not apply");

  // 删除（指定位置）
  await page.locator('input[type="radio"][value="position"]').click();
  await page.waitForTimeout(300);
  const removePosition = await previewFirstRow();
  console.log(`DELETE_POSITION=${removePosition}`);
  if (!removePosition.includes("01-合同A.txt")) throw new Error("delete position preview did not apply");

  // 导入名称表
  await chooseTab("导入");
  await page.locator("#importNames").fill("甲.pdf\n乙.pdf\n丙.pdf\n丁.pdf");
  const imported = await previewFirstRow();
  console.log(`IMPORT=${imported}`);
  if (!imported.includes("甲.pdf")) throw new Error("import names preview did not apply");

  // 另存至
  await chooseTab("插入");
  await page.locator("#insertText").fill("新-");
  await chooseSaveMode("另存至");
  await page.locator(".save-dir-row input").fill(copyDir);
  await openPreview();
  const copyTitle = await page.locator(".preview-modal h2").innerText();
  console.log(`COPY_TITLE=${copyTitle}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-preview-copy.png") });
  await page.locator(".preview-modal .modal-foot .el-button--primary").click();
  await page.waitForTimeout(2000);
  const copyResult = (await page.locator(".result-banner").innerText()).replace(/\s+/g, " ").trim();
  console.log(`COPY_RESULT=${copyResult}`);
  const copied = await readdir(copyDir);
  const sourceAfterCopy = await readdir(srcDir);
  console.log(`COPY_FILES=${copied.join(",")}`);
  if (copied.length !== 3 || sourceAfterCopy.length !== 3) {
    throw new Error("copy mode did not keep source and write copies");
  }
  await page.getByRole("button", { name: "撤销本次" }).click();
  await page.waitForTimeout(400);
  const copyUndoMsg = (await page.locator(".el-message-box__message").innerText()).replace(/\s+/g, " ").trim();
  console.log(`COPY_UNDO_MSG=${copyUndoMsg}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.waitForTimeout(1800);
  const afterCopyUndo = await readdir(copyDir);
  if (afterCopyUndo.length !== 0) throw new Error("copy undo did not remove copies");
  console.log("COPY_UNDO_OK=yes");

  // 移动至
  await page.reload({ waitUntil: "load" });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(500);
  await chooseTab("插入");
  await page.locator("#insertText").fill("移-");
  await chooseSaveMode("移动至");
  await page.locator(".save-dir-row input").fill(moveDir);
  await openPreview();
  const moveTitle = await page.locator(".preview-modal h2").innerText();
  console.log(`MOVE_TITLE=${moveTitle}`);
  await page.locator(".preview-modal .modal-foot .el-button--primary").click();
  await page.waitForTimeout(2000);
  const moved = await readdir(moveDir);
  const sourceAfterMove = await readdir(srcDir);
  console.log(`MOVE_FILES=${moved.join(",")}`);
  if (moved.length !== 3 || sourceAfterMove.length !== 0) {
    throw new Error("move mode did not move files");
  }
  // 撤销移动
  await page.getByRole("button", { name: "撤销本次" }).click();
  await page.waitForTimeout(400);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.waitForTimeout(2000);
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
