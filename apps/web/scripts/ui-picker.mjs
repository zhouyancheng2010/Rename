import { chromium } from "playwright-core";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { formatPreviewRows, waitForLiveRows } from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-picker-"));
const filesDir = path.join(sandbox, "files");
const folder = path.join(sandbox, "folder");
await mkdir(filesDir, { recursive: true });
await mkdir(folder, { recursive: true });
const pickedFiles = [path.join(filesDir, "a.txt"), path.join(filesDir, "b.txt")];
for (const file of pickedFiles) await writeFile(file, "x", "utf8");
const pickedFolders = [folder];

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
// Simulate the Electron preload bridge: picking must call the native bridge
// instead of opening the in-app browser modal.
await page.addInitScript(
  ({ files, folders }) => {
    window.renamehubDesktop = {
      isDesktop: true,
      openPath: async () => "",
      openFolder: async () => "",
      getPathForFile: () => "",
      pickFiles: async () => files,
      pickFolders: async () => folders,
    };
  },
  { files: pickedFiles, folders: pickedFolders },
);
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

try {
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);

  // 添加文件 → native picker bridge → live table appears in the main window
  await page.locator('.center-actions button[aria-label="添加文件"]').click();
  const fileRows = await waitForLiveRows(page, (rows) => rows.length === 2, {
    label: "添加 2 个文件后的实时列表",
  });
  const modalCount = await page.locator(".browser-modal").count();
  console.log(`PICKER_FILES=${fileRows.length}`);
  console.log(`PICKER_FILES_DETAIL=${formatPreviewRows(fileRows)}`);
  console.log(`PICKER_MODAL=${modalCount}`);
  if (fileRows.length !== 2) throw new Error(`expected 2 picked files, got ${fileRows.length}`);
  if (!fileRows.some((row) => row.oldPath === pickedFiles[0])) {
    throw new Error("picked file path was not added to the live list");
  }
  if (modalCount !== 0) throw new Error("in-app browser modal should not open when native bridge exists");

  // 混合模式：添加文件 + 添加文件夹 → native picker bridge（加入文件夹本身）
  await page.goto(`${baseUrl}/#/mixed`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  await page.locator('.center-actions button[aria-label="添加文件"]').click();
  await waitForLiveRows(page, (rows) => rows.length === 2, { label: "混合模式添加文件" });
  await page.locator('.center-actions button[aria-label="添加文件夹"]').click();
  const mixedRows = await waitForLiveRows(page, (rows) => rows.length === 3, {
    label: "混合模式添加文件夹",
  });
  console.log(`PICKER_ROWS=${mixedRows.length}`);
  console.log(`PICKER_ROWS_DETAIL=${formatPreviewRows(mixedRows)}`);
  if (mixedRows.length !== 3) throw new Error(`expected 3 rows after adding folder, got ${mixedRows.length}`);
  if (!mixedRows.some((row) => row.oldPath === folder)) {
    throw new Error("picked folder was not added to the live list");
  }

  // 选择输出目录 → native picker bridge
  await page.goto(`${baseUrl}/#/extract/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-panel").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  await page.locator(".p-field").filter({ hasText: "输出目录" }).getByRole("button", { name: "选择" }).click();
  await page.waitForTimeout(500);
  const output = await page.locator("#extractOutput").inputValue();
  console.log(`PICKER_OUTPUT=${output}`);
  if (output !== folder) throw new Error(`output dir was not set from native picker: ${output}`);

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_PICKER_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
