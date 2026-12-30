// First-batch tools UI coverage on an isolated Hub: Collect latest / Flatten /
// Batch move-copy. Each page: add paths -> live preview -> conflict policy
// switch -> execute -> undo. All data lives in temporary directories; a
// pre-existing target is planted in each output folder to prove that conflicts
// are blocked by default and that undo never deletes unrelated user files.
//
// Usage: node apps/web/scripts/ui-new-tools.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, readFile, rm, utimes, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import { normalizeText, readMessageBox } from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg, { port: 18442 });

const sandboxRoot = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-newtools-"));
const collectSrc = path.join(sandboxRoot, "collect-src");
const collectOut = path.join(sandboxRoot, "collect-out");
const flattenSrc = path.join(sandboxRoot, "flatten-src");
const flattenOut = path.join(sandboxRoot, "flatten-out");
const moveSrc = path.join(sandboxRoot, "move-src");
const moveOut = path.join(sandboxRoot, "move-out");

async function writeFileAt(target, content, secondsAgo = 0) {
  await mkdir(path.dirname(target), { recursive: true });
  await writeFile(target, content, "utf8");
  if (secondsAgo > 0) {
    const when = new Date(Date.now() - secondsAgo * 1000);
    await utimes(target, when, when);
  }
}

async function sortedDir(dir) {
  return (await readdir(dir)).sort();
}

// Fixtures -------------------------------------------------------------------
await writeFileAt(path.join(collectSrc, "报告-v1.pdf"), "collect v1", 180);
await writeFileAt(path.join(collectSrc, "报告-v2.pdf"), "collect v2", 60);
await writeFileAt(path.join(collectSrc, "其他-v1.txt"), "collect other", 30);
await writeFileAt(path.join(collectOut, "报告-v2.pdf"), "pre-existing target");

await writeFileAt(path.join(flattenSrc, "a", "报告.pdf"), "flatten a");
await writeFileAt(path.join(flattenSrc, "b", "报告.pdf"), "flatten b");
await writeFileAt(path.join(flattenSrc, "b", "说明.txt"), "flatten note");
await mkdir(flattenOut, { recursive: true });

await writeFileAt(path.join(moveSrc, "单据.txt"), "move doc");
await writeFileAt(path.join(moveSrc, "资料", "inside.txt"), "move inside");
await writeFileAt(path.join(moveOut, "单据.txt"), "pre-existing move target");

const browser = await chromium.launch({
  executablePath: EDGE_PATH,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1600, height: 1000 }, deviceScaleFactor: 1 });
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

async function waitUntil(fn, { timeout = 20000, interval = 120, label = "condition" } = {}) {
  const started = Date.now();
  let lastError = "";
  while (Date.now() - started < timeout) {
    try {
      const value = await fn();
      if (value) return value;
      lastError = "condition returned false";
    } catch (error) {
      lastError = error instanceof Error ? error.message : String(error);
    }
    await new Promise((resolve) => setTimeout(resolve, interval));
  }
  throw new Error(`等待 ${label} 超时(${timeout}ms): ${lastError}`);
}

async function gotoPage(hash, selector) {
  await page.goto(`${baseUrl}/#/${hash}`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ state: "visible", timeout: 20000 });
  await page.locator(selector).waitFor({ state: "visible", timeout: 20000 });
}

async function addPaths(paths) {
  await page.locator(".path-bar textarea").fill(paths.join("\n"));
  await page.locator(".path-bar button").filter({ hasText: "添加路径" }).click();
}

async function waitRows(rowSelector, count, label) {
  return waitUntil(
    async () => {
      const rows = page.locator(`${rowSelector}:not(.is-head)`);
      return (await rows.count()) === count;
    },
    { timeout: 20000, label: `${label} 行数=${count}` },
  );
}

async function liveText() {
  if ((await page.locator(".live-bar").count()) === 0) return "";
  return normalizeText(await page.locator(".live-bar").innerText());
}

async function waitLive(predicate, label) {
  return waitUntil(
    async () => {
      const text = await liveText();
      return predicate(text) ? text : false;
    },
    { timeout: 25000, label: `实时预览(${label})` },
  );
}

async function selectOption(selectSelector, optionText) {
  // Element Plus renders the id on the inner input; click the select wrapper
  // so the selected-item span cannot intercept the pointer event.
  await page.locator(`.el-select:has(${selectSelector})`).first().click();
  const option = page.locator(".el-select-dropdown__item:visible").filter({ hasText: optionText }).first();
  await option.waitFor({ state: "visible", timeout: 8000 });
  await option.click();
  await page.locator(".el-select-dropdown:visible").waitFor({ state: "hidden", timeout: 8000 }).catch(() => {});
}

async function clickPrimary() {
  const button = page.locator(".center-actions .el-button--primary").first();
  await button.waitFor({ state: "visible", timeout: 10000 });
  await button.click();
}

async function waitMessage(text, label = "提示") {
  return waitUntil(
    async () => {
      const texts = (await page.locator(".el-message").allInnerTexts()).map(normalizeText);
      return texts.find((item) => item.includes(text)) || false;
    },
    { timeout: 8000, label },
  );
}

async function assertBlocked(expectedWarning, label) {
  await clickPrimary();
  const warning = await waitMessage(expectedWarning, `${label}冲突提示`);
  console.log(`${label}_BLOCKED_WARNING=${warning}`);
  await page.waitForTimeout(250);
  if ((await page.locator(".el-message-box").count()) !== 0) {
    throw new Error(`${label}: 冲突状态下不应弹出确认框`);
  }
}

async function confirmExecute({ title, messagePart, buttons }) {
  const dialog = await readMessageBox(page);
  console.log(`CONFIRM_${title}=${dialog.title} | ${dialog.message} | ${dialog.buttons.join(" / ")}`);
  if (!dialog.title.includes(title)) throw new Error(`确认框标题异常: ${dialog.title}`);
  if (messagePart && !dialog.message.includes(messagePart)) {
    throw new Error(`确认框内容异常: ${dialog.message}`);
  }
  for (const button of buttons) {
    if (!dialog.buttons.some((item) => item.includes(button))) {
      throw new Error(`确认框缺少按钮 ${button}: ${dialog.buttons.join(" / ")}`);
    }
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
}

async function waitBanner(predicate, label) {
  return waitUntil(
    async () => {
      const banner = page.locator(".result-banner").first();
      if ((await banner.count()) === 0) return false;
      const text = normalizeText(await banner.innerText());
      return predicate(text) ? text : false;
    },
    { timeout: 20000, label },
  );
}

async function undoLast({ expectBanner, label }) {
  const undoButton = page.locator(".result-banner button").filter({ hasText: "撤销本次" }).first();
  await undoButton.waitFor({ state: "visible", timeout: 10000 });
  await undoButton.click();
  const dialog = await readMessageBox(page);
  console.log(`UNDO_DIALOG_${label}=${dialog.title} | ${dialog.message} | ${dialog.buttons.join(" / ")}`);
  if (!dialog.title.includes("确认撤销")) throw new Error(`撤销确认标题异常: ${dialog.title}`);
  if (!dialog.buttons.some((item) => item.includes("撤销本次"))) {
    throw new Error(`撤销确认缺少“撤销本次”按钮: ${dialog.buttons.join(" / ")}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  return waitBanner((text) => text.includes(expectBanner), `${label} 撤销结果`);
}

async function screenshot(name) {
  const target = path.resolve(outputDir, name);
  await page.screenshot({ path: target, fullPage: false });
  return target;
}

try {
  // =======================================================================
  // A. Collect latest versions
  // =======================================================================
  await gotoPage("collect", ".collect-page");
  await addPaths([
    path.join(collectSrc, "报告-v1.pdf"),
    path.join(collectSrc, "报告-v2.pdf"),
    path.join(collectSrc, "其他-v1.txt"),
  ]);
  await waitRows(".batch-row.collect-row", 3, "收集");
  await page.locator("#collectRegex").fill("^(.*?)[-_ ]?v\\d+");
  await page.locator("#collectOutputDir").fill(collectOut);
  const collectConflictLive = await waitLive(
    (text) => text.includes("2 组") && text.includes("1 可收集") && text.includes("1 冲突"),
    "收集冲突预览",
  );
  console.log(`COLLECT_CONFLICT_LIVE=${collectConflictLive}`);
  await assertBlocked("存在 1 项冲突", "COLLECT");
  const collectOutBlocked = await sortedDir(collectOut);
  console.log(`COLLECT_OUT_BLOCKED=${collectOutBlocked.join(",")}`);
  if (JSON.stringify(collectOutBlocked) !== JSON.stringify(["报告-v2.pdf"])) {
    throw new Error(`冲突拦截后输出目录被改动: ${collectOutBlocked.join(",")}`);
  }

  // Switch conflict policy to suffix -> conflict resolves, target gets (1).
  await selectOption("#collectConflict", "自动加序号");
  const collectResolvedLive = await waitLive(
    (text) => text.includes("2 可收集") && !text.includes("1 冲突"),
    "收集自动加序号",
  );
  console.log(`COLLECT_RESOLVED_LIVE=${collectResolvedLive}`);
  const collectRows = (await page.locator(".batch-row.collect-row:not(.is-head)").allInnerTexts()).map(normalizeText);
  console.log(`COLLECT_ROWS=${collectRows.join(" || ")}`);
  if (!collectRows.some((row) => row.includes("报告-v2 (1).pdf"))) {
    throw new Error(`收集自动加序号后的目标名异常: ${collectRows.join(" || ")}`);
  }
  const collectPrimary = normalizeText(await page.locator(".center-actions .el-button--primary").innerText());
  console.log(`COLLECT_PRIMARY=${collectPrimary}`);
  if (collectPrimary !== "收集 2 个最新文件") {
    throw new Error(`收集主按钮文案异常: ${collectPrimary}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-collect-resolved.png") });
  await clickPrimary();
  await confirmExecute({
    title: "确认收集最新版本",
    messagePart: "将从 2 个分组中选出 2 个最新文件",
    buttons: ["确认复制", "再检查一下"],
  });
  const collectBanner = await waitBanner((text) => text.includes("已复制 2 个最新文件"), "收集执行结果");
  console.log(`COLLECT_BANNER=${collectBanner}`);
  const collectOutAfter = await sortedDir(collectOut);
  console.log(`COLLECT_OUT_AFTER=${collectOutAfter.join(",")}`);
  if (JSON.stringify(collectOutAfter) !== JSON.stringify(["报告-v2 (1).pdf", "报告-v2.pdf", "其他-v1.txt"].sort())) {
    throw new Error(`收集输出目录内容异常: ${collectOutAfter.join(",")}`);
  }
  if ((await readFile(path.join(collectOut, "报告-v2.pdf"), "utf8")) !== "pre-existing target") {
    throw new Error("收集冲突策略误改了预先存在的目标文件");
  }
  const collectSrcAfter = await sortedDir(collectSrc);
  if (JSON.stringify(collectSrcAfter) !== JSON.stringify(["报告-v1.pdf", "报告-v2.pdf", "其他-v1.txt"].sort())) {
    throw new Error(`复制模式不应改动源目录: ${collectSrcAfter.join(",")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-collect-done.png") });
  const collectUndoBanner = await undoLast({ expectBanner: "已删除本次收集到目标目录的文件", label: "COLLECT" });
  console.log(`COLLECT_UNDO_BANNER=${collectUndoBanner}`);
  const collectOutUndo = await sortedDir(collectOut);
  console.log(`COLLECT_OUT_UNDO=${collectOutUndo.join(",")}`);
  if (JSON.stringify(collectOutUndo) !== JSON.stringify(["报告-v2.pdf"])) {
    throw new Error(`收集撤销后输出目录异常（不应删除原有文件）: ${collectOutUndo.join(",")}`);
  }
  if ((await readFile(path.join(collectOut, "报告-v2.pdf"), "utf8")) !== "pre-existing target") {
    throw new Error("收集撤销误删/误改了预先存在的目标文件");
  }
  const collectSrcUndo = await sortedDir(collectSrc);
  if (JSON.stringify(collectSrcUndo) !== JSON.stringify(["报告-v1.pdf", "报告-v2.pdf", "其他-v1.txt"].sort())) {
    throw new Error(`收集撤销不应改动源目录: ${collectSrcUndo.join(",")}`);
  }

  // =======================================================================
  // B. Flatten
  // =======================================================================
  await gotoPage("flatten", ".flatten-page");
  await addPaths([flattenSrc]);
  await waitRows(".batch-row.flatten-row", 3, "展平");
  await page.locator("#flattenOutputDir").fill(flattenOut);
  const flattenConflictLive = await waitLive(
    (text) => text.includes("1 可展平") && text.includes("2 冲突"),
    "展平冲突预览",
  );
  console.log(`FLATTEN_CONFLICT_LIVE=${flattenConflictLive}`);
  await assertBlocked("存在 2 项冲突", "FLATTEN");
  const flattenOutBlocked = await sortedDir(flattenOut);
  console.log(`FLATTEN_OUT_BLOCKED=${flattenOutBlocked.join(",")}`);
  if (flattenOutBlocked.length !== 0) {
    throw new Error(`展平冲突拦截后输出目录被写入: ${flattenOutBlocked.join(",")}`);
  }

  await selectOption("#flattenConflict", "自动加序号");
  const flattenResolvedLive = await waitLive(
    (text) => text.includes("3 可展平") && !text.includes("2 冲突"),
    "展平自动加序号",
  );
  console.log(`FLATTEN_RESOLVED_LIVE=${flattenResolvedLive}`);
  const flattenRows = (await page.locator(".batch-row.flatten-row:not(.is-head)").allInnerTexts()).map(normalizeText);
  console.log(`FLATTEN_ROWS=${flattenRows.join(" || ")}`);
  if (!flattenRows.some((row) => row.includes("报告 (1).pdf"))) {
    throw new Error(`展平自动加序号后的目标名异常: ${flattenRows.join(" || ")}`);
  }
  const flattenPrimary = normalizeText(await page.locator(".center-actions .el-button--primary").innerText());
  console.log(`FLATTEN_PRIMARY=${flattenPrimary}`);
  if (flattenPrimary !== "展平 3 个文件") throw new Error(`展平主按钮文案异常: ${flattenPrimary}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-flatten-resolved.png") });
  await clickPrimary();
  await confirmExecute({
    title: "确认展平整理",
    messagePart: "将把 3 个文件复制并展平到",
    buttons: ["确认复制", "再检查一下"],
  });
  const flattenBanner = await waitBanner((text) => text.includes("已展平 3 个文件"), "展平执行结果");
  console.log(`FLATTEN_BANNER=${flattenBanner}`);
  const flattenOutAfter = await sortedDir(flattenOut);
  console.log(`FLATTEN_OUT_AFTER=${flattenOutAfter.join(",")}`);
  if (JSON.stringify(flattenOutAfter) !== JSON.stringify(["报告 (1).pdf", "报告.pdf", "说明.txt"].sort())) {
    throw new Error(`展平输出目录内容异常: ${flattenOutAfter.join(",")}`);
  }
  if ((await readFile(path.join(flattenOut, "报告.pdf"), "utf8")) !== "flatten a") {
    throw new Error("展平目标 报告.pdf 内容异常");
  }
  if ((await readFile(path.join(flattenOut, "报告 (1).pdf"), "utf8")) !== "flatten b") {
    throw new Error("展平目标 报告 (1).pdf 内容异常");
  }
  const flattenSrcAfter = (await readdir(flattenSrc, { recursive: true })).map((item) => String(item).replace(/\\/g, "/")).sort();
  console.log(`FLATTEN_SRC_AFTER=${flattenSrcAfter.join(",")}`);
  for (const expected of ["a/报告.pdf", "b/报告.pdf", "b/说明.txt"]) {
    if (!flattenSrcAfter.includes(expected)) throw new Error(`展平复制模式改动了源文件: ${flattenSrcAfter.join(",")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-flatten-done.png") });
  const flattenUndoBanner = await undoLast({ expectBanner: "已删除本次展平到目标目录的文件", label: "FLATTEN" });
  console.log(`FLATTEN_UNDO_BANNER=${flattenUndoBanner}`);
  const flattenOutUndo = await sortedDir(flattenOut);
  console.log(`FLATTEN_OUT_UNDO=${flattenOutUndo.join(",")}`);
  if (flattenOutUndo.length !== 0) {
    throw new Error(`展平撤销后输出目录未清空: ${flattenOutUndo.join(",")}`);
  }
  const flattenSrcUndo = (await readdir(flattenSrc, { recursive: true })).map((item) => String(item).replace(/\\/g, "/")).sort();
  if (JSON.stringify(flattenSrcUndo) !== JSON.stringify(flattenSrcAfter)) {
    throw new Error(`展平撤销不应改动源目录: ${flattenSrcUndo.join(",")}`);
  }

  // =======================================================================
  // C. Batch move/copy
  // =======================================================================
  await gotoPage("move-copy", ".move-page");
  await addPaths([path.join(moveSrc, "单据.txt"), path.join(moveSrc, "资料")]);
  await waitRows(".batch-row.move-row", 2, "移动/复制");
  await page.locator("#moveOutputDir").fill(moveOut);
  const moveConflictLive = await waitLive(
    (text) => text.includes("1 可复制") && text.includes("1 冲突"),
    "移动/复制冲突预览",
  );
  console.log(`MOVE_CONFLICT_LIVE=${moveConflictLive}`);
  await assertBlocked("存在 1 项冲突", "MOVE");
  const moveOutBlocked = await sortedDir(moveOut);
  console.log(`MOVE_OUT_BLOCKED=${moveOutBlocked.join(",")}`);
  if (JSON.stringify(moveOutBlocked) !== JSON.stringify(["单据.txt"])) {
    throw new Error(`移动/复制冲突拦截后输出目录被改动: ${moveOutBlocked.join(",")}`);
  }

  await selectOption("#moveConflict", "自动加序号");
  const moveResolvedLive = await waitLive(
    (text) => text.includes("2 可复制") && !text.includes("1 冲突"),
    "移动/复制自动加序号",
  );
  console.log(`MOVE_RESOLVED_LIVE=${moveResolvedLive}`);
  const moveRows = (await page.locator(".batch-row.move-row:not(.is-head)").allInnerTexts()).map(normalizeText);
  console.log(`MOVE_ROWS=${moveRows.join(" || ")}`);
  if (!moveRows.some((row) => row.includes("单据 (1).txt"))) {
    throw new Error(`移动/复制自动加序号后的目标名异常: ${moveRows.join(" || ")}`);
  }
  const movePrimary = normalizeText(await page.locator(".center-actions .el-button--primary").innerText());
  console.log(`MOVE_PRIMARY=${movePrimary}`);
  if (movePrimary !== "复制 2 项") throw new Error(`移动/复制主按钮文案异常: ${movePrimary}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-movecopy-resolved.png") });
  await clickPrimary();
  await confirmExecute({
    title: "确认批量复制",
    messagePart: "将把 2 项（文件与文件夹）复制到",
    buttons: ["确认复制", "再检查一下"],
  });
  const moveBanner = await waitBanner((text) => text.includes("已复制 2 项"), "移动/复制执行结果");
  console.log(`MOVE_BANNER=${moveBanner}`);
  const moveOutAfter = await sortedDir(moveOut);
  console.log(`MOVE_OUT_AFTER=${moveOutAfter.join(",")}`);
  if (JSON.stringify(moveOutAfter) !== JSON.stringify(["单据 (1).txt", "单据.txt", "资料"].sort())) {
    throw new Error(`移动/复制输出目录内容异常: ${moveOutAfter.join(",")}`);
  }
  if ((await readFile(path.join(moveOut, "单据.txt"), "utf8")) !== "pre-existing move target") {
    throw new Error("移动/复制误改了预先存在的同名目标文件");
  }
  if ((await readFile(path.join(moveOut, "单据 (1).txt"), "utf8")) !== "move doc") {
    throw new Error("移动/复制副本内容异常");
  }
  if ((await readFile(path.join(moveOut, "资料", "inside.txt"), "utf8")) !== "move inside") {
    throw new Error("移动/复制文件夹副本内容异常");
  }
  if ((await readFile(path.join(moveSrc, "单据.txt"), "utf8")) !== "move doc") {
    throw new Error("复制模式改动了源文件");
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-movecopy-done.png") });
  const moveUndoBanner = await undoLast({ expectBanner: "已删除本次复制到目标目录的副本", label: "MOVE" });
  console.log(`MOVE_UNDO_BANNER=${moveUndoBanner}`);
  const moveOutUndo = await sortedDir(moveOut);
  console.log(`MOVE_OUT_UNDO=${moveOutUndo.join(",")}`);
  if (JSON.stringify(moveOutUndo) !== JSON.stringify(["单据.txt"])) {
    throw new Error(`移动/复制撤销后输出目录异常（不应删除原有文件）: ${moveOutUndo.join(",")}`);
  }
  if ((await readFile(path.join(moveOut, "单据.txt"), "utf8")) !== "pre-existing move target") {
    throw new Error("移动/复制撤销误删/误改了预先存在的目标文件");
  }
  const moveSrcUndo = await sortedDir(moveSrc);
  if (JSON.stringify(moveSrcUndo) !== JSON.stringify(["单据.txt", "资料"].sort())) {
    throw new Error(`移动/复制撤销不应改动源目录: ${moveSrcUndo.join(",")}`);
  }

  // Move mode: source item disappears, undo restores it.
  await writeFileAt(path.join(moveSrc, "待移动.txt"), "move me");
  await gotoPage("move-copy", ".move-page");
  await addPaths([path.join(moveSrc, "待移动.txt")]);
  await waitRows(".batch-row.move-row", 1, "移动模式");
  await page.locator("#moveOutputDir").fill(moveOut);
  await selectOption("#moveSaveMode", "移动到输出目录（原位置移除）");
  const moveModeLive = await waitLive((text) => text.includes("1 可移动"), "移动模式预览");
  console.log(`MOVE_MODE_LIVE=${moveModeLive}`);
  const moveModePrimary = normalizeText(await page.locator(".center-actions .el-button--primary").innerText());
  console.log(`MOVE_MODE_PRIMARY=${moveModePrimary}`);
  if (moveModePrimary !== "移动 1 项") throw new Error(`移动模式主按钮文案异常: ${moveModePrimary}`);
  await clickPrimary();
  await confirmExecute({
    title: "确认批量移动",
    messagePart: "将把 1 项（文件与文件夹）移动到",
    buttons: ["确认移动", "再检查一下"],
  });
  const moveModeBanner = await waitBanner((text) => text.includes("已移动 1 项"), "移动模式执行结果");
  console.log(`MOVE_MODE_BANNER=${moveModeBanner}`);
  if ((await sortedDir(moveSrc)).includes("待移动.txt")) {
    throw new Error("移动模式后源文件仍然存在");
  }
  if ((await readFile(path.join(moveOut, "待移动.txt"), "utf8")) !== "move me") {
    throw new Error("移动模式目标文件内容异常");
  }
  const moveModeUndo = await undoLast({ expectBanner: "已撤销本次移动", label: "MOVE_MODE" });
  console.log(`MOVE_MODE_UNDO_BANNER=${moveModeUndo}`);
  if (!(await sortedDir(moveSrc)).includes("待移动.txt")) {
    throw new Error("移动模式撤销后源文件未恢复");
  }
  if ((await readFile(path.join(moveSrc, "待移动.txt"), "utf8")) !== "move me") {
    throw new Error("移动模式撤销后源文件内容异常");
  }
  if ((await sortedDir(moveOut)).includes("待移动.txt")) {
    throw new Error("移动模式撤销后输出目录仍残留文件");
  }

  // =======================================================================
  // D. English-mode smoke: the three pages load and render utils copy.
  // =======================================================================
  await page.evaluate(() => localStorage.setItem("renamehub.locale", "en"));
  for (const [hash, selector, title] of [
    ["collect", ".collect-page", "收集最新版本"],
    ["flatten", ".flatten-page", "展平整理"],
    ["move-copy", ".move-page", "批量移动/复制"],
  ]) {
    await gotoPage(hash, selector);
    const heading = normalizeText(await page.locator(".center-title h1").innerText());
    console.log(`EN_TOOL_${hash}=${heading}`);
    if (!heading.includes(title)) throw new Error(`英文模式下 ${hash} 页面标题异常: ${heading}`);
  }
  await page.evaluate(() => localStorage.setItem("renamehub.locale", "zh"));

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_NEW_TOOLS_PASS=yes");
} finally {
  await browser.close().catch(() => {});
  await rm(sandboxRoot, { recursive: true, force: true }).catch(() => {});
  await stop();
}
