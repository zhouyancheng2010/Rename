import { chromium } from "playwright-core";
import path from "node:path";
import process from "node:process";
import {
  assertNoLegacyPreviewModal,
  expectRow,
  formatPreviewRows,
  openWorkbenchFiles,
  readLiveState,
  readPrimaryState,
  waitForLiveRows,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const root = process.argv[3] || path.resolve("build", "advanced-test");
const outputDir = process.argv[4] || "artifacts/ui";

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
await page.addInitScript(
  ({ folders }) => {
    window.renamehubDesktop = {
      isDesktop: true,
      openPath: async () => "",
      openFolder: async () => "",
      pickFiles: async () => [],
      pickFolders: async () => folders,
      getPathForFile: () => "",
    };
  },
  { folders: [path.join(root, "scan")] },
);
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

async function openFiles(dir) {
  await openWorkbenchFiles(page, baseUrl, dir, { reload: true });
}

async function chooseConflictPolicy(label) {
  await page.locator(".save-mode-row").filter({ hasText: "冲突处理" }).locator(".el-select").click();
  await page.waitForTimeout(350);
  await page.locator(".el-select-dropdown__item").filter({ hasText: label }).click();
  await page.waitForTimeout(350);
}

try {
  // 1. Recursive scan via native picker bridge + include-subfolders toggle
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.locator(".subfolder-toggle .el-checkbox").click();
  await page.getByRole("button", { name: "添加文件夹中的文件" }).click();
  const scanRows = await waitForLiveRows(
    page,
    (rows) => rows.length === 5 && rows.some((row) => row.oldPath.includes("deep")),
    { label: "递归扫描实时列表" },
  );
  const scanPaths = scanRows.map((row) => row.oldPath);
  console.log(`RECURSIVE_ROWS=${scanRows.length}`);
  console.log(`RECURSIVE_PATHS=${scanPaths.join(" | ")}`);
  if (scanRows.length !== 5) throw new Error(`expected 5 recursive files, got ${scanRows.length}`);
  if (!scanPaths.some((item) => item.includes("deep"))) {
    throw new Error("recursive scan did not include nested files");
  }
  await assertNoLegacyPreviewModal(page, "递归扫描");

  // 2. Multi-dim filter: extensions + min size. The live summary reflects
  // ready/skipped counts while skipped rows keep their "已过滤" status.
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  await page.locator(".panel-details summary").click();
  await page.waitForTimeout(300);
  await page.locator("#filterExtensions").fill("pdf");
  const filterRows = await waitForLiveRows(
    page,
    (rows, state) =>
      rows.length === 5 &&
      state.summary.includes("2 可执行") &&
      state.summary.includes("3 已过滤") &&
      rows.filter((row) => row.status === "已过滤").length === 3 &&
      rows.some((row) => row.oldName === "a.pdf" && row.newName === "new-a.pdf" && row.status === "可执行") &&
      rows.some((row) => row.oldName === "c.pdf" && row.newName === "new-c.pdf" && row.status === "可执行"),
    { label: "扩展名筛选实时预览" },
  );
  const filterState = await readLiveState(page);
  console.log(`FILTER_SUMMARY=${filterState.summary}`);
  console.log(`FILTER_ROWS=${formatPreviewRows(filterRows)}`);
  if (!filterState.summary.includes("2 可执行") || !filterState.summary.includes("3 已过滤")) {
    throw new Error(`extension filter summary unexpected: ${filterState.summary}`);
  }
  await assertNoLegacyPreviewModal(page, "筛选实时预览");
  await page.screenshot({ path: path.resolve(outputDir, "jz-filter-advanced.png") });

  // 3. Metadata variables (Office/PDF/images)
  await openFiles(path.join(root, "meta-test"));
  await page.locator(".panel-tab").filter({ hasText: "自定义" }).click();
  await page.waitForTimeout(300);
  await page.locator("#customName").fill("{meta:title|无标题}-{meta:author|佚名}{ext}");
  const metaRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.some((row) => row.oldName === "设备清单.xlsx" && row.newName === "设备清单标题-张三.xlsx") &&
      rows.some((row) => row.oldName === "采购合同.pdf" && row.newName === "采购合同标题-王五.pdf"),
    { label: "元数据变量实时预览" },
  );
  console.log(`META_ROWS=${formatPreviewRows(metaRows)}`);
  expectRow(metaRows, "设备清单.xlsx", { newName: "设备清单标题-张三.xlsx" });
  expectRow(metaRows, "采购合同.pdf", { newName: "采购合同标题-王五.pdf" });

  // 4. Pinyin rule
  await page.locator("#customName").fill("");
  await page.locator(".panel-section .p-field").filter({ hasText: "中文转拼音" }).locator(".el-select").click();
  await page.waitForTimeout(300);
  await page.locator(".el-select-dropdown__item").filter({ hasText: "全拼" }).click();
  const pinyinRows = await waitForLiveRows(
    page,
    (rows) => rows.some((row) => row.oldName === "采购合同.pdf" && row.newName === "caigouhetong.pdf"),
    { label: "拼音规则实时预览" },
  );
  console.log(`PINYIN_ROWS=${formatPreviewRows(pinyinRows)}`);
  expectRow(pinyinRows, "采购合同.pdf", { newName: "caigouhetong.pdf" });

  // 5. XLSX mapping import
  await openFiles(path.join(root, "scan"));
  await page.locator(".panel-tab").filter({ hasText: "导入" }).click();
  await page.waitForTimeout(300);
  await page.locator('input[type="file"]').setInputFiles(path.join(root, "mapping.xlsx"));
  await page.waitForTimeout(900);
  const imported = await page.locator("#importNames").inputValue();
  const importMode = await page.locator("#importMode").inputValue().catch(() => "");
  console.log(`XLSX_IMPORT=${imported.replace(/\n/g, " | ")}`);
  console.log(`XLSX_IMPORT_MODE=${importMode}`);
  if (!imported.includes("a.pdf=>renamed-a.pdf")) {
    throw new Error("xlsx mapping import failed");
  }
  const mapRows = await waitForLiveRows(
    page,
    (rows) => rows.some((row) => row.oldName === "a.pdf" && row.newName === "renamed-a.pdf"),
    { label: "名称映射实时预览" },
  );
  console.log(`MAP_ROWS=${formatPreviewRows(mapRows)}`);
  expectRow(mapRows, "a.pdf", { newName: "renamed-a.pdf" });

  // 6. Conflict policy: default fail shows an inline conflict row; switching
  // to suffix resolves the row and updates the summary back to all-ready.
  await openFiles(path.join(root, "conflict"));
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  const conflictRows = await waitForLiveRows(
    page,
    (rows, state) =>
      state.summary.includes("1 冲突") &&
      rows.some(
        (row) =>
          row.oldName === "a.txt" &&
          row.newName === "new-a.txt" &&
          row.status === "冲突" &&
          row.reason.includes("目标名称已存在"),
      ) &&
      rows.some(
        (row) =>
          row.oldName === "new-a.txt" && row.newName === "new-new-a.txt" && row.status === "可执行",
      ),
    { label: "冲突行实时预览" },
  );
  const conflictState = await readLiveState(page);
  const conflictPrimary = await readPrimaryState(page);
  console.log(`CONFLICT_SUMMARY=${conflictState.summary}`);
  console.log(`CONFLICT_ROWS=${formatPreviewRows(conflictRows)}`);
  console.log(`CONFLICT_PRIMARY=${conflictPrimary.label}`);
  if (!conflictPrimary.label.startsWith("开始命名")) {
    throw new Error(`conflict primary label should fall back to 开始命名, got ${conflictPrimary.label}`);
  }
  await assertNoLegacyPreviewModal(page, "冲突实时预览");
  await page.screenshot({ path: path.resolve(outputDir, "jz-conflict-advanced.png") });

  await chooseConflictPolicy("自动加序号");
  const resolvedRows = await waitForLiveRows(
    page,
    (rows, state) =>
      !state.summary.includes("冲突") &&
      state.summary.includes("2 可执行") &&
      rows.some(
        (row) =>
          row.oldName === "a.txt" &&
          row.newName === "new-a (1).txt" &&
          row.status === "可执行" &&
          row.reason.includes("已自动加序号"),
      ) &&
      rows.some(
        (row) => row.oldName === "new-a.txt" && row.newName === "new-new-a.txt",
      ),
    { label: "冲突自动加序号实时预览" },
  );
  const resolvedState = await readLiveState(page);
  const resolvedPrimary = await readPrimaryState(page);
  console.log(`CONFLICT_RESOLVED_SUMMARY=${resolvedState.summary}`);
  console.log(`CONFLICT_RESOLVED_ROWS=${formatPreviewRows(resolvedRows)}`);
  console.log(`CONFLICT_RESOLVED_PRIMARY=${resolvedPrimary.label}`);
  if (!resolvedPrimary.label.includes("执行 2 项改名")) {
    throw new Error(`resolved conflict primary label unexpected: ${resolvedPrimary.label}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-conflict-resolved-advanced.png") });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_ADVANCED_PASS=yes");
} finally {
  await browser.close();
}
