import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-mixed-"));
await writeFile(path.join(sandbox, "001-报告.pdf"), "pdf", "utf8");
await writeFile(path.join(sandbox, "001-资料.docx"), "docx", "utf8");
await mkdir(path.join(sandbox, "001-报告"));
await mkdir(path.join(sandbox, "001-资料"));
await writeFile(path.join(sandbox, "001-报告", "inside.txt"), "inside", "utf8");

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

async function listNames(dir) {
  const entries = await readdir(dir, { withFileTypes: true });
  return entries
    .map((entry) => `${entry.isDirectory() ? "D" : "F"}:${entry.name}`)
    .sort()
    .join(", ");
}

try {
  await page.goto(`${baseUrl}/#/mixed?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(700);
  const rowCount = await page.locator(".batch-row:not(.is-head)").count();
  const title = (await page.locator(".center-title").innerText()).replace(/\s+/g, " ").trim();
  console.log(`MIXED_ROWS=${rowCount}`);
  console.log(`MIXED_TITLE=${title}`);
  if (rowCount !== 4) throw new Error(`expected 4 mixed items, got ${rowCount}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-loaded.png") });

  // 清理 → 去掉开头编号
  await page.locator(".panel-tab").filter({ hasText: "清理" }).click();
  await page.waitForTimeout(400);
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);
  const previewRows = (await page.locator(".preview-row:not(.is-head)").allInnerTexts()).map((row) =>
    row.replace(/\s+/g, " ").trim(),
  );
  console.log(`MIXED_PREVIEW=${previewRows.join(" || ")}`);
  const previewText = previewRows.join(" | ");
  if (!previewText.includes("001-报告.pdf 报告.pdf")) {
    throw new Error("mixed file strip prefix preview missing");
  }
  if (!previewText.includes("001-报告 报告")) {
    throw new Error("mixed folder strip prefix preview missing");
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-preview.png") });

  await page.locator(".preview-modal .modal-foot .el-button--primary").click();
  await page.waitForTimeout(2200);
  const result = (await page.locator(".result-banner").innerText()).replace(/\s+/g, " ").trim();
  console.log(`MIXED_RESULT=${result}`);
  const afterRename = await listNames(sandbox);
  console.log(`MIXED_AFTER=${afterRename}`);
  if (!afterRename.includes("F:报告.pdf") || !afterRename.includes("D:报告")) {
    throw new Error(`file and folder did not become the same base name: ${afterRename}`);
  }
  if (!afterRename.includes("F:资料.docx") || !afterRename.includes("D:资料")) {
    throw new Error(`second pair did not rename: ${afterRename}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-mixed-done.png") });

  // 撤销
  await page.getByRole("button", { name: "撤销本次" }).click();
  await page.waitForTimeout(500);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.waitForTimeout(2200);
  const afterUndo = await listNames(sandbox);
  console.log(`MIXED_UNDO=${afterUndo}`);
  if (!afterUndo.includes("F:001-报告.pdf") || !afterUndo.includes("D:001-报告")) {
    throw new Error(`mixed undo did not restore names: ${afterUndo}`);
  }

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_MIXED_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
