import { chromium } from "playwright-core";
import path from "node:path";
import process from "node:process";
import { readPreviewRows } from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const root = process.argv[3] || "I:\\安装包\\软件程序\\1-临时程序\\Rename\\build\\advanced-test";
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
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(dir)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.reload({ waitUntil: "load", timeout: 60000 });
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

async function previewRows() {
  await openPreview();
  const rows = await readPreviewRows(page);
  await closePreview();
  return rows;
}

try {
  // 1. Recursive scan via native picker bridge + include-subfolders toggle
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.locator(".subfolder-toggle .el-checkbox").click();
  await page.getByRole("button", { name: "添加文件夹中的文件" }).click();
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 20000 });
  await page.waitForTimeout(900);
  const scanRows = await page.locator(".batch-row:not(.is-head)").count();
  const scanPaths = await page.locator(".batch-row:not(.is-head) .col-path").allInnerTexts();
  console.log(`RECURSIVE_ROWS=${scanRows}`);
  if (scanRows !== 5) throw new Error(`expected 5 recursive files, got ${scanRows}`);
  if (!scanPaths.some((item) => item.includes("deep"))) {
    throw new Error("recursive scan did not include nested files");
  }

  // 2. Multi-dim filter: extensions + min size
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  await page.locator(".panel-details summary").click();
  await page.waitForTimeout(300);
  await page.locator("#filterExtensions").fill("pdf");
  await openPreview();
  const filterSummary = (await page.locator(".preview-summary").innerText()).replace(/\s+/g, " ").trim();
  const filterRows = await readPreviewRows(page);
  console.log(`FILTER_SUMMARY=${filterSummary}`);
  console.log(`FILTER_ROWS=${filterRows.join(" || ")}`);
  if (!filterSummary.includes("2 可执行") || !filterSummary.includes("3 已过滤")) {
    throw new Error(`extension filter summary unexpected: ${filterSummary}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-filter-advanced.png") });
  await closePreview();

  // 3. Metadata variables (Office/PDF/images)
  await openFiles(path.join(root, "meta-test"));
  await page.locator(".panel-tab").filter({ hasText: "自定义" }).click();
  await page.waitForTimeout(300);
  await page.locator("#customName").fill("{meta:title|无标题}-{meta:author|佚名}{ext}");
  const metaRows = await previewRows();
  console.log(`META_ROWS=${metaRows.join(" || ")}`);
  if (!metaRows.some((row) => row.includes("设备清单标题-张三.xlsx"))) {
    throw new Error("metadata template did not read xlsx title/author");
  }
  if (!metaRows.some((row) => row.includes("采购合同标题-王五.pdf"))) {
    throw new Error("metadata template did not read pdf title/author");
  }

  // 4. Pinyin rule
  await page.locator("#customName").fill("");
  await page.locator(".panel-section .p-field").filter({ hasText: "中文转拼音" }).locator(".el-select").click();
  await page.waitForTimeout(300);
  await page.locator(".el-select-dropdown__item").filter({ hasText: "全拼" }).click();
  await page.waitForTimeout(300);
  const pinyinRows = await previewRows();
  console.log(`PINYIN_ROWS=${pinyinRows.join(" || ")}`);
  if (!pinyinRows.some((row) => row.includes("caigouhetong.pdf"))) {
    throw new Error("pinyin rule did not convert 采购合同.pdf");
  }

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
  const mapRows = await previewRows();
  console.log(`MAP_ROWS=${mapRows.slice(0, 3).join(" || ")}`);
  if (!mapRows.some((row) => row.includes("a.pdf") && row.includes("renamed-a.pdf"))) {
    throw new Error("name_map rule did not apply");
  }

  // 6. Conflict policy: suffix
  await openFiles(path.join(root, "conflict"));
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  await page.locator(".save-mode-row").filter({ hasText: "冲突处理" }).locator(".el-select").click();
  await page.waitForTimeout(300);
  await page.locator(".el-select-dropdown__item").filter({ hasText: "自动加序号" }).click();
  await page.waitForTimeout(300);
  const conflictRows = await previewRows();
  console.log(`CONFLICT_ROWS=${conflictRows.join(" || ")}`);
  if (!conflictRows.some((row) => row.includes("new-a (1).txt"))) {
    throw new Error("suffix conflict policy did not produce new-a (1).txt");
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_ADVANCED_PASS=yes");
} finally {
  await browser.close();
}
