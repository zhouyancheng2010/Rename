import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readFile, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  PREVIEW_ROW_SELECTOR,
  assertNoLegacyPreviewModal,
  clickPrimary,
  fillInlineName,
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
const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-edit-"));
await writeFile(path.join(sandbox, "a.txt"), "A", "utf8");
await writeFile(path.join(sandbox, "b.txt"), "B", "utf8");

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

try {
  await openWorkbenchFiles(page, baseUrl, sandbox);
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 2 &&
      rows.some((row) => row.oldName === "a.txt" && row.newName === "new-a.txt" && row.status === "可执行") &&
      rows.some((row) => row.oldName === "b.txt" && row.newName === "new-b.txt" && row.status === "可执行"),
    { label: "插入规则实时预览" },
  );
  await assertNoLegacyPreviewModal(page, "编辑前实时预览");

  const inputs = page.locator(".preview-name-input input");
  const inputCount = await inputs.count();
  console.log(`EDITABLE_INPUTS=${inputCount}`);
  if (inputCount !== 2) throw new Error("preview rows are not editable");

  // Direct inline editing in the live table: an invalid name must be
  // re-validated immediately and block execution.
  await fillInlineName(page, "a.txt", "手工/改名.txt");
  const invalidRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const row = rows.find((entry) => entry.oldName === "a.txt");
      return (
        Boolean(row) &&
        row.status === "错误" &&
        row.reason.includes("目标名称不合法") &&
        state.summary.includes("1 错误")
      );
    },
    { label: "内联改名非法值重新校验" },
  );
  const invalidState = await readLiveState(page);
  const invalidPrimary = await readPrimaryState(page);
  console.log(`EDITED_INVALID_ROWS=${formatPreviewRows(invalidRows)}`);
  console.log(`EDITED_INVALID_SUMMARY=${invalidState.summary}`);
  console.log(`EDITED_INVALID_PRIMARY=${invalidPrimary.label}`);
  if (!invalidPrimary.label.startsWith("开始命名")) {
    throw new Error(`invalid inline name should block ready label, got ${invalidPrimary.label}`);
  }

  // Fix the inline name; revalidation turns the row ready again.
  await fillInlineName(page, "a.txt", "手工改名.txt");
  const validRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const edited = rows.find((entry) => entry.oldName === "a.txt");
      const untouched = rows.find((entry) => entry.oldName === "b.txt");
      return (
        Boolean(edited) &&
        edited.newName === "手工改名.txt" &&
        edited.status === "可执行" &&
        Boolean(untouched) &&
        untouched.newName === "new-b.txt" &&
        state.summary.includes("2 可执行")
      );
    },
    { label: "内联改名合法值重新校验" },
  );
  const values = await page.locator(".preview-name-input input").evaluateAll((nodes) =>
    nodes.map((node) => node.value),
  );
  console.log(`EDITED_VALUES=${values.join(" | ")}`);
  console.log(`EDITED_ROWS=${formatPreviewRows(validRows)}`);
  if (!values.includes("手工改名.txt")) {
    throw new Error("per-item edited name did not stick after revalidation");
  }
  const validState = await readLiveState(page);
  const validPrimary = await readPrimaryState(page);
  console.log(`EDITED_SUMMARY=${validState.summary}`);
  console.log(`EDITED_PRIMARY=${validPrimary.label}`);
  if (!/^执行 2 项改名$/.test(validPrimary.label)) {
    throw new Error(`primary label should count 2 ready renames, got ${validPrimary.label}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-edit-live.png") });

  // Execute through the main button + ElMessageBox confirmation (no preview modal).
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`EDIT_CONFIRM_TITLE=${dialog.title}`);
  console.log(`EDIT_CONFIRM_MESSAGE=${dialog.message}`);
  if (!dialog.title.includes("确认执行改名")) throw new Error(`unexpected confirm title: ${dialog.title}`);
  if (!dialog.message.includes("将执行 2 项改名")) {
    throw new Error(`unexpected confirm message: ${dialog.message}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 2 项改名"),
    label: "内联编辑执行结果",
  });
  console.log(`EDIT_RESULT=${result}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ state: "detached", timeout: 10000 });

  const files = (await readdir(sandbox)).sort();
  console.log(`FILES_AFTER=${files.join(",")}`);
  if (!files.includes("手工改名.txt") || !files.includes("new-b.txt")) {
    throw new Error(`edited/derived names were not applied: ${files.join(",")}`);
  }
  if (files.includes("a.txt") || files.includes("b.txt")) {
    throw new Error(`source names still exist after rename: ${files.join(",")}`);
  }
  const editedContent = await readFile(path.join(sandbox, "手工改名.txt"), "utf8");
  const untouchedContent = await readFile(path.join(sandbox, "new-b.txt"), "utf8");
  console.log(`EDITED_CONTENT=${editedContent}`);
  if (editedContent !== "A" || untouchedContent !== "B") {
    throw new Error("renamed files do not keep their original content");
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_EDIT_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
