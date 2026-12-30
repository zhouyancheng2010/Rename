// UI-002 virtualized workbench list coverage:
//  Phase A (10,000 rows): paginated directory load, bounded DOM window,
//    middle/end scrolling, fixed row height and spacer geometry.
//  Phase B (1,200 rows): full live-preview flow on the windowed list —
//    inline edit (invalid + fixed), row removal and sampled execution.
//
// Usage: node apps/web/scripts/ui-virtual-list.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import {
  clickPrimary,
  fillInlineNameAtRow,
  readMessageBox,
  readPreviewRows,
  readVirtualStats,
  scrollLiveTableToRow,
  waitForLiveSummary,
  waitForResultBanner,
} from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg);

const BIG_TOTAL = 10000;
const FLOW_TOTAL = 1200;
const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-virtual-"));
const bigDir = path.join(sandbox, "big");
const flowDir = path.join(sandbox, "flow");
await mkdir(bigDir, { recursive: true });
await mkdir(flowDir, { recursive: true });

async function createFiles(dir, total, prefix) {
  const started = Date.now();
  const batchSize = 500;
  for (let start = 0; start < total; start += batchSize) {
    const writes = [];
    for (let index = start; index < Math.min(start + batchSize, total); index += 1) {
      writes.push(
        writeFile(
          path.join(dir, `${prefix}-${String(index).padStart(5, "0")}.txt`),
          `content ${index}`,
          "utf8",
        ),
      );
    }
    await Promise.all(writes);
  }
  return Date.now() - started;
}

console.log(`VIRTUAL_CREATE_BIG_MS=${await createFiles(bigDir, BIG_TOTAL, "file")} TOTAL=${BIG_TOTAL}`);
console.log(`VIRTUAL_CREATE_FLOW_MS=${await createFiles(flowDir, FLOW_TOTAL, "item")} TOTAL=${FLOW_TOTAL}`);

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

async function waitForRenderedRow(rowNumber, predicate = () => true, label = `行 ${rowNumber}`) {
  const started = Date.now();
  let last = null;
  while (Date.now() - started < 30000) {
    const rows = await readPreviewRows(page);
    const row = rows.find((entry) => entry.rowNumber === rowNumber);
    if (row && predicate(row)) return row;
    last = rows;
    await page.waitForTimeout(120);
  }
  throw new Error(`等待${label}超时: 当前渲染 ${last?.length ?? 0} 行`);
}

async function waitForCount(expected) {
  await page.waitForFunction(
    (value) => document.querySelector(".center-title .count")?.textContent?.trim() === String(value),
    expected,
    { timeout: 60000 },
  );
}

async function loadDirectory(dir, total) {
  const started = Date.now();
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(dir)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  // Reload so a previous directory's items are not merged into this one.
  await page.reload({ waitUntil: "load", timeout: 60000 });
  await page.locator(".live-table .preview-row:not(.is-head)").first().waitFor({ timeout: 60000 });
  await waitForCount(total);
  return Date.now() - started;
}

try {
  /* ------------------------- Phase A: 10,000 rows ------------------------ */
  const bigLoadMs = await loadDirectory(bigDir, BIG_TOTAL);
  const bigInitial = await readVirtualStats(page);
  console.log(`VIRTUAL_BIG_LOAD_MS=${bigLoadMs}`);
  console.log(`VIRTUAL_BIG_INITIAL=${JSON.stringify(bigInitial)}`);
  if (!bigInitial) throw new Error("live table not found");
  if (bigInitial.rendered > 40) throw new Error(`10k window too large: ${bigInitial.rendered}`);
  if (bigInitial.rendered >= BIG_TOTAL) throw new Error("10k list was not virtualized");
  if (bigInitial.spacerHeight !== BIG_TOTAL * 64) {
    throw new Error(`10k spacer height unexpected: ${bigInitial.spacerHeight}`);
  }
  if (bigInitial.firstRowNumber !== 1) throw new Error("10k first row should be 1");
  if (bigInitial.headerHeight !== 34) throw new Error(`header height unexpected: ${bigInitial.headerHeight}`);

  const middleStarted = Date.now();
  await scrollLiveTableToRow(page, 5000);
  const middleMs = Date.now() - middleStarted;
  const middleRow = await waitForRenderedRow(5000);
  const middleStats = await readVirtualStats(page);
  console.log(`VIRTUAL_BIG_SCROLL_MIDDLE_MS=${middleMs} ROW=${middleRow.oldName} INDEX=${middleRow.rowNumber}`);
  console.log(`VIRTUAL_BIG_MIDDLE=${JSON.stringify(middleStats)}`);
  if (middleRow.rowNumber !== 5000) throw new Error(`middle row number unexpected: ${middleRow.rowNumber}`);
  if (!/^file-\d{5}\.txt$/.test(middleRow.oldName)) throw new Error(`middle row name unexpected: ${middleRow.oldName}`);
  if (middleStats.rendered > 40) throw new Error(`middle window too large: ${middleStats.rendered}`);

  const bottomStarted = Date.now();
  await scrollLiveTableToRow(page, BIG_TOTAL);
  const bottomMs = Date.now() - bottomStarted;
  const bottomRow = await waitForRenderedRow(BIG_TOTAL);
  const bottomStats = await readVirtualStats(page);
  console.log(`VIRTUAL_BIG_SCROLL_BOTTOM_MS=${bottomMs} ROW=${bottomRow.oldName} INDEX=${bottomRow.rowNumber}`);
  console.log(`VIRTUAL_BIG_BOTTOM=${JSON.stringify(bottomStats)}`);
  if (bottomRow.rowNumber !== BIG_TOTAL) throw new Error(`last row number unexpected: ${bottomRow.rowNumber}`);
  if (bottomStats.rendered > 40) throw new Error(`bottom window too large: ${bottomStats.rendered}`);
  if (!bottomStats.windowTransform.includes("translate3d")) {
    throw new Error(`virtual window transform missing: ${bottomStats.windowTransform}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-virtual-list-10k.png") });

  // Free the 10k fixture before the full-flow phase.
  await rm(bigDir, { recursive: true, force: true });

  /* ------------------- Phase B: 1,200-row full flow --------------------- */
  const flowLoadMs = await loadDirectory(flowDir, FLOW_TOTAL);
  const flowInitial = await readVirtualStats(page);
  console.log(`VIRTUAL_FLOW_LOAD_MS=${flowLoadMs}`);
  console.log(`VIRTUAL_FLOW_INITIAL=${JSON.stringify(flowInitial)}`);
  if (!flowInitial || flowInitial.rendered > 40) {
    throw new Error(`flow window too large: ${flowInitial?.rendered}`);
  }

  const previewStarted = Date.now();
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  const previewState = await waitForLiveSummary(
    page,
    (state) => state.summary.includes(`${FLOW_TOTAL} 可执行`) && !state.loading,
    { timeout: 60000, label: "1200 行实时预览" },
  );
  const previewMs = Date.now() - previewStarted;
  const afterPreviewStats = await readVirtualStats(page);
  console.log(`VIRTUAL_FLOW_PREVIEW_MS=${previewMs} SUMMARY=${previewState.summary}`);
  console.log(`VIRTUAL_FLOW_AFTER_PREVIEW=${JSON.stringify(afterPreviewStats)}`);
  if (afterPreviewStats.rendered > 40) throw new Error(`preview window too large: ${afterPreviewStats.rendered}`);

  // Inline edit at row 600: invalid name blocks execution, fixed name restores.
  await scrollLiveTableToRow(page, 600);
  const editableRow = await waitForRenderedRow(
    600,
    (row) => row.editable && row.newName === `new-${row.oldName}`,
    "第 600 行内联输入",
  );
  console.log(`VIRTUAL_INLINE_BEFORE=${editableRow.oldName} -> ${editableRow.newName}`);
  await fillInlineNameAtRow(page, 600, "手工/改名.txt");
  await waitForLiveSummary(page, (state) => state.summary.includes("1 错误"), {
    timeout: 30000,
    label: "1200 行内联非法值",
  });
  const invalidRow = await waitForRenderedRow(600, (row) => row.status === "错误", "第 600 行错误状态");
  console.log(`VIRTUAL_INLINE_INVALID=${invalidRow.oldName} -> ${invalidRow.newName} [${invalidRow.status}]`);
  await fillInlineNameAtRow(page, 600, "manual-600.txt");
  await waitForLiveSummary(
    page,
    (state) => state.summary.includes(`${FLOW_TOTAL} 可执行`) && !state.summary.includes("错误"),
    { timeout: 30000, label: "1200 行内联合法值" },
  );
  const fixedRow = await waitForRenderedRow(
    600,
    (row) => row.newName === "manual-600.txt" && row.status === "可执行",
    "第 600 行修复状态",
  );
  console.log(`VIRTUAL_INLINE_FIXED=${fixedRow.oldName} -> ${fixedRow.newName} [${fixedRow.status}]`);

  // Remove row 800: total shrinks, window stays bounded and preview refreshes.
  await scrollLiveTableToRow(page, 800);
  const removeRow = await waitForRenderedRow(800);
  const removedName = removeRow.oldName;
  await page
    .locator('.live-table .preview-row[data-row-number="800"] .row-remove')
    .first()
    .click();
  await waitForCount(FLOW_TOTAL - 1);
  await waitForLiveSummary(
    page,
    (state) => state.summary.includes(`${FLOW_TOTAL - 1} 可执行`),
    { timeout: 30000, label: "删除一行后的预览" },
  );
  const afterRemoveRow = await waitForRenderedRow(800);
  console.log(`VIRTUAL_REMOVE=${removedName} -> row800=${afterRemoveRow.oldName}`);
  if (afterRemoveRow.oldName === removedName) throw new Error("removed row still appears at index 800");
  const afterRemoveStats = await readVirtualStats(page);
  if (afterRemoveStats.rendered > 40) throw new Error(`window too large after removal: ${afterRemoveStats.rendered}`);

  // Sampled execution: only the first 3 rows are renamed.
  await scrollLiveTableToRow(page, 1);
  const firstRows = (await readPreviewRows(page)).slice(0, 3);
  const expectedNew = firstRows.map((row) => `new-${row.oldName}`);
  console.log(`VIRTUAL_SAMPLE_ROWS=${firstRows.map((row) => `${row.oldName}->${row.newName}`).join(" | ")}`);
  await page.locator("#sampleCount").fill("3");
  await waitForLiveSummary(page, (state) => state.summary.includes("3 可执行"), {
    timeout: 30000,
    label: "抽样 3 项预览",
  });
  const sampleRows = await readPreviewRows(page);
  console.log(`VIRTUAL_SAMPLE_RENDERED=${sampleRows.length}`);
  if (sampleRows.length !== 3) throw new Error(`sample=3 should render 3 rows, got ${sampleRows.length}`);
  await clickPrimary(page);
  const dialog = await readMessageBox(page);
  console.log(`VIRTUAL_CONFIRM=${dialog.title} | ${dialog.message}`);
  if (!dialog.title.includes("确认执行改名")) throw new Error(`unexpected confirm title: ${dialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const result = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 3 项改名"),
    label: "虚拟列表抽样执行结果",
  });
  console.log(`VIRTUAL_EXECUTE_RESULT=${result}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  const renderedAfterExecute = await page.locator(".live-table .preview-row").count();
  console.log(`VIRTUAL_ROWS_AFTER_EXECUTE=${renderedAfterExecute}`);
  if (renderedAfterExecute !== 0) throw new Error("live rows not cleared after execution");

  const filesAfter = new Set(await readdir(flowDir));
  for (const name of expectedNew) {
    if (!filesAfter.has(name)) throw new Error(`sampled rename missing: ${name}`);
  }
  const untouched = firstRows.map((row) => row.oldName).filter((name) => filesAfter.has(name));
  console.log(`VIRTUAL_EXECUTED=${expectedNew.join(",")}`);
  console.log(`VIRTUAL_UNTOUCHED_ORIGINALS=${untouched.length}`);
  if (untouched.length !== 0) {
    throw new Error(`sampled execution renamed originals that should stay: ${untouched.join(",")}`);
  }
  console.log(`VIRTUAL_FILES_COUNT=${filesAfter.size} (expected ${FLOW_TOTAL})`);
  if (filesAfter.size !== FLOW_TOTAL) {
    throw new Error(`directory file count changed unexpectedly: ${filesAfter.size}`);
  }

  await page.screenshot({ path: path.resolve(outputDir, "jz-virtual-list-flow.png") });
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_VIRTUAL_LIST_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
  await stop();
}
