// UI-003 drag-import fallback coverage:
//  - browser drop without a desktop path resolves files by name against known
//    folders (current list / browser / targets / home) and warns about any
//    unresolved names with guidance to use “添加文件”;
//  - unresolved drops alone show the explicit browser limitation message and
//    add nothing;
//  - the desktop preload bridge still wins via getDesktopPath().
//
// Usage: node apps/web/scripts/ui-drag-fallback.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import { openWorkbenchFiles, readPreviewRows, waitForLiveRows } from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg);

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-drop-"));
const fallbackDir = path.join(sandbox, "fallback");
const desktopDir = path.join(sandbox, "desktop");
await mkdir(fallbackDir, { recursive: true });
await mkdir(desktopDir, { recursive: true });
await writeFile(path.join(fallbackDir, "base.txt"), "base", "utf8");
await writeFile(path.join(desktopDir, "desktop-base.txt"), "base", "utf8");
const latePath = path.join(fallbackDir, "late.txt");
const desktopAddedPath = path.join(desktopDir, "desktop-added.txt");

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

async function dropFiles(targetPage, selector, names, { desktopPaths = {} } = {}) {
  await targetPage.evaluate(
    ({ selector: targetSelector, names: fileNames, desktopPaths: paths }) => {
      const target = document.querySelector(targetSelector);
      if (!target) throw new Error(`drop target not found: ${targetSelector}`);
      const transfer = new DataTransfer();
      for (const name of fileNames) {
        const file = new File(["dropped"], name, { type: "text/plain" });
        if (paths[name]) {
          Object.defineProperty(file, "rhPath", { value: paths[name], configurable: true });
        }
        transfer.items.add(file);
      }
      target.dispatchEvent(
        new DragEvent("dragover", { bubbles: true, cancelable: true, dataTransfer: transfer }),
      );
      target.dispatchEvent(
        new DragEvent("drop", { bubbles: true, cancelable: true, dataTransfer: transfer }),
      );
    },
    { selector, names, desktopPaths },
  );
}

try {
  // 1. Browser drop: one resolvable name (exists in the current list folder)
  // and one missing name -> resolvable added, missing reported.
  await openWorkbenchFiles(page, baseUrl, fallbackDir);
  await writeFile(latePath, "late", "utf8");
  await dropFiles(page, ".live-table", ["late.txt", "missing.txt"]);
  const rows = await waitForLiveRows(
    page,
    (current) =>
      current.length === 2 &&
      current.some((row) => row.oldName === "base.txt") &&
      current.some((row) => row.oldName === "late.txt"),
    { label: "浏览器拖拽按文件名回退添加" },
  );
  const warning = page.locator(".el-message").filter({ hasText: "以下拖入项无法读取完整路径" }).first();
  await warning.waitFor({ state: "visible", timeout: 10000 });
  const warningText = (await warning.innerText()).replace(/\s+/g, " ").trim();
  console.log(`DRAG_FALLBACK_ROWS=${rows.map((row) => row.oldName).join(" | ")}`);
  console.log(`DRAG_FALLBACK_WARNING=${warningText}`);
  if (!warningText.includes("missing.txt") || !warningText.includes("添加文件")) {
    throw new Error(`fallback warning should mention missing.txt and 添加文件: ${warningText}`);
  }

  // 2. Browser drop with no resolvable path: explicit limitation message and
  // nothing added.
  await dropFiles(page, ".live-table", ["nowhere.txt"]);
  const limitation = page
    .locator(".el-message")
    .filter({ hasText: "浏览器无法读取拖入文件的完整路径" })
    .first();
  await limitation.waitFor({ state: "visible", timeout: 10000 });
  const limitationText = (await limitation.innerText()).replace(/\s+/g, " ").trim();
  console.log(`DRAG_LIMITATION=${limitationText}`);
  if (!limitationText.includes("nowhere.txt") || !limitationText.includes("添加文件")) {
    throw new Error(`limitation message should mention nowhere.txt and 添加文件: ${limitationText}`);
  }
  await page.waitForTimeout(500);
  const rowsAfterUnresolved = await readPreviewRows(page);
  console.log(`DRAG_ROWS_AFTER_UNRESOLVED=${rowsAfterUnresolved.length}`);
  if (rowsAfterUnresolved.length !== 2) {
    throw new Error(`unresolved drop changed the list: ${rowsAfterUnresolved.length}`);
  }

  // 3. Desktop bridge: getDesktopPath() returns the real path and the file is
  // added directly even though its name is not matched against the list folder.
  const desktopPage = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
  desktopPage.on("pageerror", (error) => errors.push(`desktop pageerror: ${error.message}`));
  desktopPage.on("console", (message) => {
    if (message.type() === "error") errors.push(`desktop console: ${message.text()}`);
  });
  await desktopPage.addInitScript(() => {
    window.renamehubDesktop = {
      isDesktop: true,
      openPath: async () => "",
      openFolder: async () => "",
      pickFiles: async () => [],
      pickFolders: async () => [],
      getPathForFile: (file) => file?.rhPath ?? "",
    };
  });
  await openWorkbenchFiles(desktopPage, baseUrl, desktopDir);
  await writeFile(desktopAddedPath, "desktop", "utf8");
  await dropFiles(desktopPage, ".live-table", ["desktop-added.txt"], {
    desktopPaths: { "desktop-added.txt": desktopAddedPath },
  });
  const desktopRows = await waitForLiveRows(
    desktopPage,
    (current) =>
      current.length === 2 &&
      current.some((row) => row.oldName === "desktop-added.txt" && row.oldPath === desktopAddedPath),
    { label: "桌面端 getDesktopPath 拖拽添加" },
  );
  console.log(`DRAG_DESKTOP_ROWS=${desktopRows.map((row) => row.oldName).join(" | ")}`);
  await desktopPage.close();

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_DRAG_FALLBACK_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
  await stop();
}
