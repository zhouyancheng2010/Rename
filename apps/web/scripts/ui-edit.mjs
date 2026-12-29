import { chromium } from "playwright-core";
import { mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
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
  await page.goto(`${baseUrl}/#/files?path=${encodeURIComponent(sandbox)}`, {
    waitUntil: "load",
    timeout: 60000,
  });
  await page.locator(".batch-row:not(.is-head)").first().waitFor({ timeout: 30000 });
  await page.waitForTimeout(500);
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  await page.getByRole("button", { name: /开始命名/ }).click();
  await page.locator(".preview-modal").waitFor({ timeout: 20000 });
  await page.waitForTimeout(500);

  const inputs = page.locator(".preview-name-input input");
  console.log(`EDITABLE_INPUTS=${await inputs.count()}`);
  if ((await inputs.count()) !== 2) throw new Error("preview rows are not editable");
  await inputs.first().fill("手工改名.txt");
  await inputs.first().press("Tab");
  await page.waitForTimeout(1200);
  const values = await page.locator(".preview-name-input input").evaluateAll((nodes) =>
    nodes.map((node) => node.value),
  );
  console.log(`EDITED_VALUES=${values.join(" | ")}`);
  if (!values.includes("手工改名.txt")) {
    throw new Error("per-item edited name did not stick after revalidation");
  }
  await page.screenshot({ path: path.resolve("artifacts/ui", "jz-preview-edit.png") });
  await page.locator(".preview-modal .modal-foot .el-button--primary").click();
  await page.waitForTimeout(1800);
  const files = (await readdir(sandbox)).sort();
  console.log(`FILES_AFTER=${files.join(",")}`);
  if (!files.includes("手工改名.txt")) throw new Error("edited name was not applied");
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_EDIT_PASS=yes");
} finally {
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
