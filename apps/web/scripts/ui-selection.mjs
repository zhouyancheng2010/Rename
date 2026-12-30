// Explorer selection handoff UI test.
// Usage: node apps/web/scripts/ui-selection.mjs [baseUrl] [outputDir] [demoDir] [demoRunDir]
// demoDir/demoRunDir default to the shared test fixtures under
// D:\ProgramData\RenameHub; pass copied directories to avoid touching them.
import { chromium } from "playwright-core";
import { access, mkdir, readdir, rename as fsRename } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import {
  PREVIEW_ROW_SELECTOR,
  assertNoLegacyPreviewModal,
  clickPrimary,
  formatPreviewRows,
  readLiveState,
  readMessageBox,
  waitForLiveRows,
  waitForResultBanner,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

// Optional arguments 4/5 (or RENAMEHUB_DEMO_DIR / RENAMEHUB_DEMO_RUN_DIR) allow
// running against copied fixtures instead of the shared demo directories.
const demo = process.argv[4] || process.env.RENAMEHUB_DEMO_DIR || "D:\\ProgramData\\RenameHub\\demo";
const demoRun = process.argv[5] || process.env.RENAMEHUB_DEMO_RUN_DIR || "D:\\ProgramData\\RenameHub\\demo-run";
const fileA = path.join(demo, "001-内科项目-受控图纸-A0.pdf");
const fileB = path.join(demo, "002-内科项目-受控图纸-A1.pdf");
const other = path.join(demoRun, "内科项目-受控图纸-A0.pdf");
const renamedInDemo = "选中-001-内科项目-受控图纸-A0.pdf";
const renamedInRun = "选中-内科项目-受控图纸-A0.pdf";

async function pathExists(target) {
  try {
    await access(target);
    return true;
  } catch {
    return false;
  }
}

// Safety net: if the run fails between execute and undo, put the shared demo
// fixtures back so the next run is not left with renamed files.
async function restoreFixtures() {
  const pairs = [
    [path.join(demo, renamedInDemo), fileA],
    [path.join(demoRun, renamedInRun), other],
  ];
  const restored = [];
  for (const [from, to] of pairs) {
    if (!(await pathExists(from))) continue;
    if (await pathExists(to)) {
      console.log(`SELECTION_CLEANUP_SKIPPED=${from} (target exists)`);
      continue;
    }
    await fsRename(from, to);
    restored.push(from);
  }
  if (restored.length > 0) {
    console.log(`SELECTION_CLEANUP_RESTORED=${restored.join(" | ")}`);
  }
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

async function namesIn(dir) {
  return (await readdir(dir)).sort();
}

try {
  // Same-directory selection
  console.log(`DEMO_DIR=${demo}`);
  console.log(`DEMO_RUN_DIR=${demoRun}`);
  await setSelection([fileA, fileB]);
  await page.goto(`${baseUrl}/#/files?selection=1&t=1`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".live-bar").waitFor({ state: "visible", timeout: 30000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ timeout: 30000 });
  const sameRows = await waitForLiveRows(page, (rows) => rows.length === 2, { label: "同目录选择" });
  console.log(`SAME_DIR_COUNT=${sameRows.length}`);
  console.log(`SAME_DIR_FILES=${formatPreviewRows(sameRows)}`);
  if (sameRows.length !== 2) throw new Error(`expected 2 selected files, got ${sameRows.length}`);
  await assertNoLegacyPreviewModal(page, "同目录选择");

  // Cross-directory selection
  await setSelection([fileA, other]);
  await page.goto(`${baseUrl}/#/files?selection=1&t=2`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".live-bar").waitFor({ state: "visible", timeout: 30000 });
  const crossRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 2 &&
      rows.some((row) => row.oldPath.toLowerCase() === other.toLowerCase()) &&
      rows.some((row) => row.oldPath.toLowerCase() === fileA.toLowerCase()),
    { label: "跨目录选择" },
  );
  const paths = crossRows.map((row) => row.oldPath);
  console.log(`CROSS_DIR_COUNT=${crossRows.length}`);
  console.log(`CROSS_DIR_PATHS=${paths.join(" | ")}`);
  await page.screenshot({ path: path.join(outputDir, "jz-selection.png"), fullPage: false });
  if (crossRows.length !== 2) throw new Error(`expected 2 cross-dir files, got ${crossRows.length}`);
  if (!paths.some((item) => item.toLowerCase() === other.toLowerCase())) {
    throw new Error("cross-folder selection was not added");
  }
  if (!paths.some((item) => item.toLowerCase() === fileA.toLowerCase())) {
    throw new Error("same-folder selection file missing from cross-dir batch");
  }

  // Live preview for a cross-directory rename: no modal, rows update inline.
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("选中-");
  const previewRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 2 &&
      rows.every((row) => row.newName.startsWith("选中-") && row.status === "可执行"),
    { label: "选中项实时预览" },
  );
  const previewState = await readLiveState(page);
  console.log(`CROSS_DIR_PREVIEW=${formatPreviewRows(previewRows)}`);
  console.log(`CROSS_DIR_SUMMARY=${previewState.summary}`);
  if (!previewState.summary.includes("2 可执行")) {
    throw new Error(`selection live summary unexpected: ${previewState.summary}`);
  }
  if (!previewState.rules.includes("加前缀") || !previewState.rules.includes("来源：手动设置")) {
    throw new Error(`selection live rules missing: ${previewState.rules}`);
  }
  await assertNoLegacyPreviewModal(page, "选中项实时预览");
  await page.screenshot({ path: path.join(outputDir, "jz-selection-preview.png"), fullPage: false });

  // Execute via primary button + confirm dialog.
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`CROSS_DIR_CONFIRM_TITLE=${dialog.title}`);
  console.log(`CROSS_DIR_CONFIRM_MESSAGE=${dialog.message}`);
  if (!dialog.title.includes("确认执行改名")) throw new Error(`unexpected confirm title: ${dialog.title}`);
  if (!dialog.message.includes("将执行 2 项改名")) {
    throw new Error(`unexpected confirm message: ${dialog.message}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 2 项改名"),
    label: "跨目录执行结果",
  });
  console.log(`CROSS_DIR_RESULT=${result}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ state: "detached", timeout: 10000 });

  const demoAfter = await namesIn(demo);
  const runAfter = await namesIn(path.dirname(other));
  console.log(`DEMO_AFTER=${demoAfter.join(",")}`);
  console.log(`DEMO_RUN_AFTER=${runAfter.join(",")}`);
  if (!demoAfter.includes(renamedInDemo)) {
    throw new Error(`demo file was not renamed in place: ${demoAfter.join(",")}`);
  }
  if (demoAfter.includes("001-内科项目-受控图纸-A0.pdf")) {
    throw new Error("original demo file still exists after rename");
  }
  if (!runAfter.includes(renamedInRun)) {
    throw new Error(`demo-run file was not renamed: ${runAfter.join(",")}`);
  }
  if (runAfter.includes("内科项目-受控图纸-A0.pdf")) {
    throw new Error("original demo-run file still exists after rename");
  }

  // Undo
  await page.getByRole("button", { name: "撤销本次" }).click();
  const undoDialog = await readMessageBox(page);
  console.log(`CROSS_DIR_UNDO_TITLE=${undoDialog.title}`);
  console.log(`CROSS_DIR_UNDO_MESSAGE=${undoDialog.message}`);
  if (!undoDialog.title.includes("确认撤销")) throw new Error(`unexpected undo title: ${undoDialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const undoResult = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已撤销任务"),
    label: "跨目录撤销结果",
  });
  console.log(`CROSS_DIR_UNDO=${undoResult}`);
  const demoRestored = await namesIn(demo);
  const runRestored = await namesIn(path.dirname(other));
  console.log(`DEMO_RESTORED=${demoRestored.join(",")}`);
  console.log(`DEMO_RUN_RESTORED=${runRestored.join(",")}`);
  if (!demoRestored.includes("001-内科项目-受控图纸-A0.pdf") || demoRestored.includes(renamedInDemo)) {
    throw new Error(`demo file was not restored by undo: ${demoRestored.join(",")}`);
  }
  if (!runRestored.includes("内科项目-受控图纸-A0.pdf") || runRestored.includes(renamedInRun)) {
    throw new Error(`demo-run file was not restored by undo: ${runRestored.join(",")}`);
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("SELECTION_UI_OK");
} finally {
  await restoreFixtures();
  await browser.close();
}
