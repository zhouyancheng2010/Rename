// Round-3 rules/selection UI coverage for the workbench:
//   RULE-001 insert_at (position/target), RULE-003 named groups,
//   RULE-010 date source/timezone controls, RULE-016 import diagnostics,
//   SEL-003 max_depth/exclude_dirs in scan + live preview,
//   SEL-007 protected-path warning banner.
//
// Usage: node apps/web/scripts/ui-run-isolated.mjs ui-rules-v3.mjs <outputDir>
// (or: node apps/web/scripts/ui-rules-v3.mjs <baseUrl> <outputDir>)
import { chromium } from "playwright-core";
import { existsSync } from "node:fs";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  assertNoLegacyPreviewModal,
  formatPreviewRows,
  openWorkbenchFiles,
  readPreviewRows,
  readLiveState,
  waitForLiveRows,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-rules-v3-"));
const flat = path.join(sandbox, "flat");
const nested = path.join(sandbox, "root");
await mkdir(flat, { recursive: true });
await mkdir(path.join(nested, "sub", "deep"), { recursive: true });
await mkdir(path.join(nested, "node_modules"), { recursive: true });
await mkdir(path.join(nested, "Build"), { recursive: true });
for (const name of ["报告A.txt", "report.pdf", "2026-abc.txt"]) {
  await writeFile(path.join(flat, name), `content ${name}`, "utf8");
}
await writeFile(path.join(nested, "a.txt"), "a", "utf8");
await writeFile(path.join(nested, "sub", "b.txt"), "b", "utf8");
await writeFile(path.join(nested, "sub", "deep", "c.txt"), "c", "utf8");
await writeFile(path.join(nested, "node_modules", "x.txt"), "x", "utf8");
await writeFile(path.join(nested, "Build", "z.txt"), "z", "utf8");

const importDir = path.join(sandbox, "imports");
await mkdir(importDir, { recursive: true });
const dupCsv = path.join(importDir, "dup.csv");
await writeFile(dupCsv, "a.txt,x.txt\na.txt,y.txt\n", "utf8");
const mismatchCsv = path.join(importDir, "mismatch.csv");
await writeFile(mismatchCsv, "a.txt\nb.txt,c.txt\n", "utf8");
const badUtf8Csv = path.join(importDir, "bad-utf8.csv");
await writeFile(badUtf8Csv, Buffer.concat([Buffer.from("a.txt,x.txt\n", "utf8"), Buffer.from([0xff, 0xfe, 0x41])]));
const validMapCsv = path.join(importDir, "valid-map.csv");
await writeFile(validMapCsv, "a.txt,x.txt\nb.txt,y.txt\n", "utf8");
const validListCsv = path.join(importDir, "valid-list.csv");
await writeFile(validListCsv, "甲.txt\n乙.txt\n", "utf8");

const protectedFile = ["C:\\Windows\\win.ini", "C:\\Windows\\System32\\drivers\\etc\\hosts"].find((candidate) =>
  existsSync(candidate),
);

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
await page.addInitScript(
  ({ folders, files }) => {
    window.renamehubDesktop = {
      isDesktop: true,
      openPath: async () => "",
      openFolder: async () => "",
      pickFiles: async () => files,
      pickFolders: async () => folders,
      getPathForFile: () => "",
    };
  },
  { folders: [nested], files: protectedFile ? [protectedFile] : [] },
);
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

async function chooseTab(label) {
  await page.locator(".panel-tab").filter({ hasText: label }).click();
  await page.waitForTimeout(300);
}

async function chooseSelect(selector, label) {
  await page.locator(selector).first().click({ force: true });
  await page.waitForTimeout(350);
  await page.locator(".el-select-dropdown__item:visible").filter({ hasText: label }).first().click();
  await page.waitForTimeout(400);
}

async function expectRenameRows(expected, label) {
  return waitForLiveRows(
    page,
    (rows) =>
      expected.every((item) => {
        const row = rows.find((entry) => entry.oldName === item.oldName);
        return row && row.newName === item.newName && row.status === "可执行";
      }),
    { label },
  );
}

async function openEmptyWorkbench() {
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  // Navigating to the same hash route keeps the previous in-memory list; a
  // reload guarantees an empty workbench so the empty-state actions exist.
  await page.reload({ waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
}

try {
  // ---------------------------------------------------------------------
  // A. insert_at, named groups, date rule, import diagnostics on flat files
  // ---------------------------------------------------------------------
  await openWorkbenchFiles(page, baseUrl, flat);

  // RULE-001: insert at position (stem) + Chinese code points.
  await chooseTab("插入");
  await page.locator('input[type="radio"][value="position"]').click();
  await page.waitForTimeout(300);
  await page.locator("#insertAt").fill("2");
  await page.locator("#insertText").fill("-新");
  const atRows = await expectRenameRows(
    [
      { oldName: "报告A.txt", newName: "报告-新A.txt" },
      { oldName: "report.pdf", newName: "re-新port.pdf" },
      { oldName: "2026-abc.txt", newName: "20-新26-abc.txt" },
    ],
    "指定位置插入（主体）",
  );
  console.log(`INSERT_AT_STEM=${formatPreviewRows(atRows)}`);
  await page.screenshot({ path: path.resolve(outputDir, "r3-insert-at.png") });

  // RULE-001: target full + end appends after the extension.
  await chooseSelect("#insertTarget", "完整名称（含扩展名）");
  await page.locator("#insertAt").fill("end");
  const fullRows = await expectRenameRows(
    [
      { oldName: "报告A.txt", newName: "报告A.txt-新" },
      { oldName: "report.pdf", newName: "report.pdf-新" },
      { oldName: "2026-abc.txt", newName: "2026-abc.txt-新" },
    ],
    "指定位置插入（完整名称末尾）",
  );
  console.log(`INSERT_AT_FULL_END=${formatPreviewRows(fullRows)}`);

  // Switching back to prefix keeps the original add_prefix behaviour.
  await page.locator('input[type="radio"][value="prefix"]').click();
  await page.waitForTimeout(300);
  await expectRenameRows(
    [
      { oldName: "报告A.txt", newName: "-新报告A.txt" },
      { oldName: "report.pdf", newName: "-新report.pdf" },
    ],
    "前缀插入回归",
  );
  console.log("INSERT_PREFIX_REGRESSION=ok");

  // RULE-003: named capture groups through the regex clean tab.
  await chooseTab("清理");
  await chooseSelect("#cleanMode", "正则替换（高级）");
  await page.locator("#cleanRegex").fill("(?<year>\\d{4})-(?<rest>.+)");
  await page.locator("#cleanReplacement").fill("${rest}-${year}");
  // The default 250 ms regex budget is interactive-first; on a loaded build
  // machine the first regex call can pay worker-thread startup and report a
  // timeout. Nudge the input to retry instead of failing on scheduler latency.
  let namedRows = [];
  for (let attempt = 0; attempt < 5; attempt += 1) {
    try {
      namedRows = await waitForLiveRows(
        page,
        (rows) =>
          rows.some((row) => row.oldName === "2026-abc.txt" && row.newName === "abc-2026.txt" && row.status === "可执行"),
        { label: "命名捕获组实时预览", timeout: 12000 },
      );
      break;
    } catch (error) {
      const rows = await readPreviewRows(page).catch(() => []);
      const timedOut = rows.some((row) => /超时|timeout/i.test(row.reason || ""));
      if (!timedOut || attempt === 4) throw error;
      console.log(`NAMED_GROUPS_RETRY=${attempt + 1}`);
      await page.locator("#cleanReplacement").fill("${rest}-${year} ");
      await page.waitForTimeout(500);
      await page.locator("#cleanReplacement").fill("${rest}-${year}");
    }
  }
  console.log(`NAMED_GROUPS=${formatPreviewRows(namedRows)}`);
  const namedState = await readLiveState(page);
  console.log(`NAMED_RULE_SUMMARY=${namedState.rules}`);
  if (!namedState.rules.includes("正则替换")) {
    throw new Error(`named-group rule summary missing: ${namedState.rules}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "r3-named-groups.png") });

  // RULE-010: date rule with created source + UTC timezone in the UI.
  await chooseSelect("#cleanMode", "加日期");
  const dateRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 3 &&
      rows.every((row) => /^\d{8}-/.test(row.newName) && row.status === "可执行"),
    { label: "日期规则（修改时间）实时预览" },
  );
  console.log(`DATE_DEFAULT=${formatPreviewRows(dateRows)}`);
  await chooseSelect("#cleanDateSource", "创建时间");
  await chooseSelect("#cleanDateTimezone", "UTC 时间");
  const dateCreatedRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 3 &&
      rows.every((row) => /^\d{8}-/.test(row.newName) && row.status === "可执行"),
    { label: "日期规则（创建时间/UTC）实时预览" },
  );
  console.log(`DATE_CREATED_UTC=${formatPreviewRows(dateCreatedRows)}`);
  const dateState = await readLiveState(page);
  console.log(`DATE_RULE_SUMMARY=${dateState.rules}`);
  if (!dateState.rules.includes("创建时间") || !dateState.rules.includes("UTC")) {
    throw new Error(`date rule summary missing source/timezone: ${dateState.rules}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "r3-date-source.png") });

  // RULE-016: import diagnostics.
  await chooseTab("导入");
  await page.locator('input[type="file"]').setInputFiles(dupCsv);
  await page.locator(".import-error").waitFor({ state: "visible", timeout: 10000 });
  const dupError = (await page.locator(".import-error").innerText()).replace(/\s+/g, " ").trim();
  console.log(`IMPORT_DUP_ERROR=${dupError}`);
  if (!dupError.includes("重复") || !dupError.includes("主键")) {
    throw new Error(`duplicate import error unexpected: ${dupError}`);
  }
  if ((await page.locator("#importNames").inputValue()) !== "") {
    throw new Error("failed import should not fill the textarea");
  }

  await page.locator('input[type="file"]').setInputFiles(badUtf8Csv);
  await page.waitForFunction(
    () => (document.querySelector(".import-error")?.textContent ?? "").includes("UTF-8"),
    null,
    { timeout: 10000 },
  );
  const utf8Error = (await page.locator(".import-error").innerText()).replace(/\s+/g, " ").trim();
  console.log(`IMPORT_UTF8_ERROR=${utf8Error}`);

  await page.locator('input[type="file"]').setInputFiles(mismatchCsv);
  await page.waitForFunction(
    () => (document.querySelector(".import-error")?.textContent ?? "").includes("缺少"),
    null,
    { timeout: 10000 },
  );
  const mismatchError = (await page.locator(".import-error").innerText()).replace(/\s+/g, " ").trim();
  console.log(`IMPORT_MISMATCH_ERROR=${mismatchError}`);

  await page.locator('input[type="file"]').setInputFiles(validMapCsv);
  await page.waitForFunction(
    () => (document.querySelector("#importNames")?.value ?? "").includes("a.txt=>x.txt"),
    null,
    { timeout: 10000 },
  );
  const mapValue = await page.locator("#importNames").inputValue();
  const mapStatus = (await page.locator(".import-status").innerText()).replace(/\s+/g, " ").trim();
  console.log(`IMPORT_MAP_VALUE=${mapValue.replace(/\n/g, " | ")}`);
  console.log(`IMPORT_MAP_STATUS=${mapStatus}`);
  if (!mapValue.includes("b.txt=>y.txt") || !mapStatus.includes("2")) {
    throw new Error(`valid map import unexpected: ${mapValue} / ${mapStatus}`);
  }
  if ((await page.locator(".import-error").count()) > 0) {
    throw new Error("import error should clear after a successful import");
  }

  await page.locator('input[type="file"]').setInputFiles(validListCsv);
  await page.waitForFunction(
    () => (document.querySelector("#importNames")?.value ?? "").includes("甲.txt"),
    null,
    { timeout: 10000 },
  );
  const listStatus = (await page.locator(".import-status").innerText()).replace(/\s+/g, " ").trim();
  console.log(`IMPORT_LIST_STATUS=${listStatus}`);
  const shortHint = await page.locator(".panel-section .p-hint.is-warning").first().innerText().catch(() => "");
  console.log(`IMPORT_SHORT_HINT=${shortHint.replace(/\s+/g, " ").trim()}`);
  if (!shortHint.includes("2") || !shortHint.includes("3")) {
    throw new Error(`short list hint unexpected: ${shortHint}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "r3-import-ok.png") });

  // ---------------------------------------------------------------------
  // B. SEL-003: filters prune during scan and in the live preview
  // ---------------------------------------------------------------------
  await openEmptyWorkbench();
  await chooseTab("插入");
  await page.locator("#insertText").fill("n-");
  await page.locator(".panel-details summary").click();
  await page.waitForTimeout(300);
  await page.locator("#filterMaxDepth").fill("1");
  await page.locator("#filterExcludeDirs").fill("node_modules;build*");
  await page.locator(".subfolder-toggle .el-checkbox").click();
  await page.getByRole("button", { name: "添加文件夹中的文件" }).click();
  const scanRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === 2 &&
      rows.some((row) => row.oldName === "a.txt" && row.newName === "n-a.txt" && row.status === "可执行") &&
      rows.some((row) => row.oldName === "b.txt" && row.newName === "n-b.txt" && row.status === "可执行"),
    { label: "深度/排除目录扫描与实时预览" },
  );
  console.log(`FILTER_SCAN_ROWS=${formatPreviewRows(scanRows)}`);
  if (scanRows.some((row) => row.oldPath.includes("deep") || row.oldPath.includes("node_modules") || row.oldPath.includes("Build"))) {
    throw new Error("recursive scan should not enter excluded dirs or exceed max_depth");
  }
  await assertNoLegacyPreviewModal(page, "过滤扫描");
  await page.screenshot({ path: path.resolve(outputDir, "r3-filters-scan.png") });

  // Full list, then filters applied in preview: boundary depth + exclusions.
  await openEmptyWorkbench();
  await page.locator(".subfolder-toggle .el-checkbox").click();
  await page.getByRole("button", { name: "添加文件夹中的文件" }).click();
  await waitForLiveRows(page, (rows) => rows.length === 5, { label: "未过滤递归扫描" });
  console.log("FILTER_FULL_SCAN_ROWS=5");
  await chooseTab("插入");
  await page.locator("#insertText").fill("n-");
  await page.locator(".panel-details summary").click();
  await page.waitForTimeout(300);
  await page.locator("#filterMaxDepth").fill("1");
  await page.locator("#filterExcludeDirs").fill("node_modules;build*");
  const filteredRows = await waitForLiveRows(
    page,
    (rows, state) =>
      rows.length === 5 &&
      state.summary.includes("2 可执行") &&
      state.summary.includes("3 已过滤") &&
      rows.some((row) => row.oldName === "c.txt" && row.status === "已过滤" && row.reason.includes("最大深度")) &&
      rows.some((row) => row.oldName === "x.txt" && row.status === "已过滤" && row.reason.includes("排除")) &&
      rows.some((row) => row.oldName === "z.txt" && row.status === "已过滤" && row.reason.includes("排除")),
    { label: "预览深度/排除目录过滤" },
  );
  console.log(`FILTER_PREVIEW_ROWS=${formatPreviewRows(filteredRows)}`);
  await page.locator("#filterMaxDepth").fill("0");
  await page.locator("#filterMaxDepth").press("Tab");
  const depth0Rows = await waitForLiveRows(
    page,
    (rows, state) =>
      rows.length === 5 &&
      state.summary.includes("1 可执行") &&
      state.summary.includes("4 已过滤") &&
      rows.some((row) => row.oldName === "a.txt" && row.status === "可执行") &&
      rows.some((row) => row.oldName === "b.txt" && row.status === "已过滤" && row.reason.includes("最大深度")),
    { label: "max_depth=0 边界" },
  );
  console.log(`FILTER_DEPTH0_ROWS=${formatPreviewRows(depth0Rows)}`);
  await page.screenshot({ path: path.resolve(outputDir, "r3-filters-preview.png") });

  // ---------------------------------------------------------------------
  // C. SEL-007: protected path warning (preview only, never executes)
  // ---------------------------------------------------------------------
  if (protectedFile) {
    await openEmptyWorkbench();
    await page.locator(".empty-actions button").filter({ hasText: "添加文件" }).first().click();
    await waitForLiveRows(page, (rows) => rows.length === 1 && rows[0].oldPath === protectedFile, {
      label: "添加受保护路径",
    });
    const warning = page.locator('[data-testid="protected-warning"]');
    await warning.waitFor({ state: "visible", timeout: 10000 });
    const warningText = (await warning.innerText()).replace(/\s+/g, " ").trim();
    console.log(`PROTECTED_WARNING=${warningText}`);
    if (!warningText.includes("受保护的系统位置") || !warningText.includes(path.basename(protectedFile))) {
      throw new Error(`protected warning text unexpected: ${warningText}`);
    }
    await chooseTab("插入");
    await page.locator("#insertText").fill("n-");
    await waitForLiveRows(
      page,
      (rows) =>
        rows.length === 1 &&
        rows[0].oldName === path.basename(protectedFile) &&
        rows[0].newName === `n-${path.basename(protectedFile)}` &&
        rows[0].status === "可执行",
      { label: "受保护路径仍可预览" },
    );
    await warning.waitFor({ state: "visible", timeout: 10000 });
    console.log("PROTECTED_NON_BLOCKING=yes");
    await page.screenshot({ path: path.resolve(outputDir, "r3-protected-warning.png") });
  } else {
    console.log("SKIP_PROTECTED_WARNING=no-system-file");
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_RULES_V3_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
