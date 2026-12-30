// SAFE-006 job queue control UI coverage on an isolated Hub:
// async jobs -> pause/resume -> cancel/retry -> priority filter -> state filter
// -> detail drawer -> undo, then the same control flow in English mode.
//
// The Hub is started with RH_TEST_ITEM_DELAY_MS so item boundaries are slow
// enough to observe deterministically; every wait is state-based (API/DOM),
// never a fixed sleep. All files live in temporary sandboxes and the Hub uses
// a temporary data directory, so installed data on 18420 is never touched.
//
// Usage: node apps/web/scripts/ui-jobs-control.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import { normalizeText, readMessageBox } from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const ITEM_DELAY_MS = "450";
const { baseUrl, hub, stop } = await ensureHub(baseUrlArg, {
  port: 18441,
  env: { RH_TEST_ITEM_DELAY_MS: ITEM_DELAY_MS },
});
const token = hub?.token || (await fetchToken());

async function fetchToken() {
  const html = await (await fetch(`${baseUrl}/`)).text();
  return /name="rh-token" content="([0-9a-f]+)"/.exec(html)?.[1] ?? "";
}

async function api(pathname, { method = "GET", body } = {}) {
  const headers = { "X-RH-Token": token };
  if (body !== undefined) headers["Content-Type"] = "application/json";
  const response = await fetch(`${baseUrl}/api/v1${pathname}`, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  const text = await response.text();
  let payload = null;
  try {
    payload = JSON.parse(text);
  } catch {
    payload = text;
  }
  if (!response.ok || !payload?.ok) {
    throw new Error(`API ${method} ${pathname} -> HTTP ${response.status}: ${text.slice(0, 400)}`);
  }
  return payload.data;
}

async function queueJob({ paths, priority = 0, origin = "", text = "done-" }) {
  const body = {
    paths,
    rules: [{ type: "add_prefix", text }],
    priority,
  };
  if (origin) body.origin = origin;
  return api("/jobs/queue", { method: "POST", body });
}

async function getJob(jobId) {
  return api(`/jobs/${encodeURIComponent(jobId)}`);
}

async function waitJob(jobId, predicate, { timeout = 30000, label = "job" } = {}) {
  const started = Date.now();
  let last = null;
  while (Date.now() - started < timeout) {
    last = await getJob(jobId);
    if (predicate(last)) return last;
    await new Promise((resolve) => setTimeout(resolve, 100));
  }
  throw new Error(
    `等待 ${label} 超时(${timeout}ms): state=${last?.state} done=${last?.summary?.done} cancelled=${last?.summary?.cancelled}`,
  );
}

async function waitUntil(fn, { timeout = 15000, interval = 120, label = "condition" } = {}) {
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

const sandboxRoot = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-jobs-"));
const pauseDir = path.join(sandboxRoot, "pause");
const cancelDir = path.join(sandboxRoot, "cancel");
const highDir = path.join(sandboxRoot, "priority-high");
const lowDir = path.join(sandboxRoot, "priority-low");
const normalDir = path.join(sandboxRoot, "priority-normal");
const enDir = path.join(sandboxRoot, "english");

async function makeFiles(dir, prefix, count) {
  await mkdir(dir, { recursive: true });
  const names = [];
  for (let index = 1; index <= count; index += 1) {
    const name = `${prefix}-${String(index).padStart(2, "0")}.txt`;
    await writeFile(path.join(dir, name), `content ${name}`, "utf8");
    names.push(name);
  }
  return names;
}

const pauseNames = await makeFiles(pauseDir, "p", 10);
const cancelNames = await makeFiles(cancelDir, "c", 10);
const highNames = await makeFiles(highDir, "h", 2);
const lowNames = await makeFiles(lowDir, "l", 2);
const normalNames = await makeFiles(normalDir, "n", 2);
// Enough items to observe the running state while English copy is asserted.
const enNames = await makeFiles(enDir, "e", 16);
const pathsOf = (dir, names) => names.map((name) => path.join(dir, name));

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

async function screenshot(name) {
  const target = path.resolve(outputDir, name);
  await page.screenshot({ path: target, fullPage: false });
  return target;
}

async function gotoJobs() {
  await page.goto(`${baseUrl}/#/jobs`, { waitUntil: "domcontentloaded", timeout: 120000 });
  await page.locator(".jobs-table").waitFor({ state: "visible", timeout: 60000 });
}

async function rowFor(dir) {
  return page.locator(".jobs-table .el-table__row").filter({ hasText: dir }).first();
}

async function waitRowState(dir, expected, { timeout = 20000, label = "row state" } = {}) {
  return waitUntil(
    async () => {
      const row = await rowFor(dir);
      if ((await row.count()) === 0) return false;
      const text = normalizeText(await row.innerText());
      return text.includes(expected) ? text : false;
    },
    { timeout, label: `${label} ${dir} -> ${expected}` },
  );
}

async function waitMessage(substrings, { timeout = 8000, label = "message" } = {}) {
  const list = Array.isArray(substrings) ? substrings : [substrings];
  return waitUntil(
    async () => {
      const texts = (await page.locator(".el-message").allInnerTexts()).map(normalizeText);
      const hit = texts.find((text) => list.some((part) => text.includes(part)));
      return hit || false;
    },
    { timeout, label: `${label} (${list.join(" | ")})` },
  );
}

async function clickRowButton(dir, title) {
  const row = await rowFor(dir);
  await row.waitFor({ state: "visible", timeout: 15000 });
  const button = row.locator(`button[title="${title}"]`).first();
  await button.waitFor({ state: "visible", timeout: 15000 });
  await button.click();
}

async function clickRefresh() {
  const button = page.locator(".jobs-tools .el-button").filter({ hasText: /刷新|Refresh/ }).first();
  await button.waitFor({ state: "visible", timeout: 10000 });
  await button.click();
}

async function selectPriority(label) {
  await page.locator(".priority-select").click();
  const option = page.locator(".el-select-dropdown__item:visible").filter({ hasText: label }).first();
  await option.waitFor({ state: "visible", timeout: 8000 });
  await option.click();
  await page.locator(".el-select-dropdown").filter({ hasText: label }).first().waitFor({ state: "hidden", timeout: 8000 }).catch(() => {});
}

async function closeDrawer() {
  await page.locator(".drawer-head .icon-button").click();
  await page.locator(".job-drawer").waitFor({ state: "hidden", timeout: 10000 });
}

async function openDetailAndUndo(dir, { confirmTitle, confirmButton, undoDone }) {
  const row = await rowFor(dir);
  await row.waitFor({ state: "visible", timeout: 15000 });
  await row.click();
  await page.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(".drawer-actions").waitFor({ state: "visible", timeout: 10000 });
  const drawerText = normalizeText(await page.locator(".job-drawer").innerText());
  const undoButton = page.locator(".drawer-actions button").filter({ hasText: confirmButton }).first();
  await undoButton.waitFor({ state: "visible", timeout: 10000 });
  await undoButton.click();
  const dialog = await readMessageBox(page);
  if (confirmTitle && !dialog.title.includes(confirmTitle)) {
    throw new Error(`撤销确认框标题异常: ${dialog.title}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  await waitMessage(undoDone, { timeout: 12000, label: "undo result" });
  await waitUntil(
    async () => {
      const text = normalizeText(await page.locator(".job-drawer").innerText());
      return text.includes(undoDone) || text.includes("已撤销");
    },
    { timeout: 12000, label: "drawer undone state" },
  );
  return drawerText;
}

let activeJobIds = [];
try {
  // ---------------------------------------------------------------------
  // 1. Pause -> paused state/filter -> resume -> succeeded -> detail -> undo
  // ---------------------------------------------------------------------
  // Load the page BEFORE queueing so page-load latency never races the job.
  await gotoJobs();
  const pauseJob = await queueJob({
    paths: pathsOf(pauseDir, pauseNames),
    origin: "test:pause",
  });
  activeJobIds.push(pauseJob.id);
  await clickRefresh();
  await waitRowState(pauseDir, "执行中", { timeout: 15000, label: "pause job running" });

  // Pause while the job is running; the request may complete synchronously
  // (paused) or after the current item boundary (control=pause).
  await clickRowButton(pauseDir, "暂停任务");
  const pauseMessage = await waitMessage(["任务已暂停", "已请求暂停"], { label: "pause message" });
  console.log(`PAUSE_MESSAGE=${pauseMessage}`);
  const paused = await waitJob(pauseJob.id, (job) => job.state === "paused", { label: "paused state" });
  console.log(`PAUSE_STATE=${paused.state} DONE=${paused.summary?.done} PENDING=${paused.summary?.pending}`);
  if ((paused.summary?.done ?? 0) >= pauseNames.length) {
    throw new Error("pause did not stop the job before all items completed");
  }
  await waitRowState(pauseDir, "已暂停", { timeout: 12000, label: "paused row" });
  await page.locator(".live-hint").filter({ hasText: "已暂停" }).first().waitFor({ state: "visible", timeout: 10000 }).catch(() => {});
  await page.locator(".filter-tab").filter({ hasText: "已暂停" }).click();
  await waitRowState(pauseDir, "已暂停", { timeout: 8000, label: "paused filter row" });
  await page.screenshot({ path: path.resolve(outputDir, "jz-jobs-control-paused.png") });
  console.log(`PAUSED_FILTER=${normalizeText(await page.locator(".filter-tab.is-active").innerText())}`);
  await page.locator(".filter-tab").filter({ hasText: "全部" }).click();

  // Resume and let the remaining items finish.
  await clickRowButton(pauseDir, "继续任务");
  const resumeMessage = await waitMessage("任务已继续执行", { label: "resume message" });
  console.log(`RESUME_MESSAGE=${resumeMessage}`);
  const resumed = await waitJob(pauseJob.id, (job) => job.state === "succeeded", {
    timeout: 30000,
    label: "resumed job succeeded",
  });
  console.log(`RESUMED_STATE=${resumed.state} DONE=${resumed.summary?.done}`);
  if ((resumed.summary?.done ?? 0) !== pauseNames.length) {
    throw new Error(`resumed job should finish all ${pauseNames.length} items, got ${resumed.summary?.done}`);
  }
  await waitRowState(pauseDir, "执行成功", { timeout: 15000, label: "resumed row" });
  const pausedDirAfter = (await readdir(pauseDir)).sort();
  console.log(`PAUSED_DIR_AFTER_RESUME=${pausedDirAfter.join(",")}`);
  if (pausedDirAfter.length !== pauseNames.length || !pausedDirAfter.every((name) => name.startsWith("done-"))) {
    throw new Error(`resumed job did not rename all files: ${pausedDirAfter.join(",")}`);
  }

  // Detail drawer: meta labels + undo.
  const pauseRow = await rowFor(pauseDir);
  await pauseRow.click();
  await page.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  const pauseDrawer = normalizeText(await page.locator(".job-drawer").innerText());
  console.log(`PAUSE_DRAWER=${pauseDrawer.slice(0, 260)}`);
  for (const label of ["优先级", "尝试次数", "更新时间", "逐项结果"]) {
    if (!pauseDrawer.includes(label)) throw new Error(`任务详情缺少中文标签: ${label}`);
  }
  if (!pauseDrawer.includes("普通")) throw new Error(`任务详情缺少默认优先级“普通”: ${pauseDrawer}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-jobs-control-detail.png") });
  await page.locator(".drawer-actions button").filter({ hasText: "撤销该任务" }).click();
  const undoDialog = await readMessageBox(page);
  console.log(`UNDO_DIALOG=${undoDialog.title} | ${undoDialog.buttons.join(" / ")}`);
  if (!undoDialog.title.includes("确认撤销")) throw new Error(`撤销确认标题异常: ${undoDialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  await waitMessage("该任务已完整撤销", { timeout: 12000, label: "undo done" });
  const pauseDirAfterUndo = (await readdir(pauseDir)).sort();
  console.log(`PAUSED_DIR_AFTER_UNDO=${pauseDirAfterUndo.join(",")}`);
  if (JSON.stringify(pauseDirAfterUndo) !== JSON.stringify([...pauseNames].sort())) {
    throw new Error(`undo did not restore pause files: ${pauseDirAfterUndo.join(",")}`);
  }
  await closeDrawer();
  activeJobIds = activeJobIds.filter((id) => id !== pauseJob.id);

  // ---------------------------------------------------------------------
  // 2. Cancel -> cancelled state/filter -> retry -> succeeded -> undo
  // ---------------------------------------------------------------------
  const cancelJob = await queueJob({
    paths: pathsOf(cancelDir, cancelNames),
    origin: "test:cancel",
  });
  activeJobIds.push(cancelJob.id);
  await clickRefresh();
  await waitRowState(cancelDir, "执行中", { timeout: 15000, label: "cancel job running" });

  await clickRowButton(cancelDir, "取消任务");
  const cancelDialog = await readMessageBox(page);
  console.log(`CANCEL_DIALOG=${cancelDialog.title} | ${cancelDialog.message} | ${cancelDialog.buttons.join(" / ")}`);
  if (!cancelDialog.title.includes("取消任务")) throw new Error(`取消确认标题异常: ${cancelDialog.title}`);
  if (!cancelDialog.message.includes("将取消该任务")) throw new Error(`取消确认内容异常: ${cancelDialog.message}`);
  if (!cancelDialog.buttons.includes("取消任务") || !cancelDialog.buttons.includes("继续执行")) {
    throw new Error(`取消确认按钮异常: ${cancelDialog.buttons.join(" / ")}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const cancelMessage = await waitMessage(["任务已取消", "正在取消"], { label: "cancel message" });
  console.log(`CANCEL_MESSAGE=${cancelMessage}`);
  const cancelled = await waitJob(cancelJob.id, (job) => job.state === "cancelled", {
    timeout: 20000,
    label: "cancelled state",
  });
  console.log(`CANCEL_STATE=${cancelled.state} DONE=${cancelled.summary?.done} CANCELLED=${cancelled.summary?.cancelled}`);
  if ((cancelled.summary?.cancelled ?? 0) === 0) {
    throw new Error("cancelled job should mark pending items as cancelled");
  }
  await waitRowState(cancelDir, "已取消", { timeout: 12000, label: "cancelled row" });
  await page.locator(".filter-tab").filter({ hasText: "已取消" }).click();
  await waitRowState(cancelDir, "已取消", { timeout: 8000, label: "cancelled filter row" });
  console.log(`CANCELLED_FILTER=${normalizeText(await page.locator(".filter-tab.is-active").innerText())}`);
  await page.locator(".filter-tab").filter({ hasText: "全部" }).click();

  // Retry from the row action.
  await clickRowButton(cancelDir, "重试失败/取消项");
  const retryMessage = await waitMessage("已重新排队执行失败/取消的项", { label: "retry message" });
  console.log(`RETRY_MESSAGE=${retryMessage}`);
  const retried = await waitJob(cancelJob.id, (job) => job.state === "succeeded", {
    timeout: 30000,
    label: "retried job succeeded",
  });
  console.log(`RETRY_STATE=${retried.state} DONE=${retried.summary?.done} ATTEMPT=${retried.attempt}`);
  if ((retried.summary?.done ?? 0) !== cancelNames.length) {
    throw new Error(`retried job should finish all ${cancelNames.length} items, got ${retried.summary?.done}`);
  }
  await waitRowState(cancelDir, "执行成功", { timeout: 15000, label: "retried row" });
  const cancelDirAfterRetry = (await readdir(cancelDir)).sort();
  console.log(`CANCEL_DIR_AFTER_RETRY=${cancelDirAfterRetry.join(",")}`);
  if (cancelDirAfterRetry.length !== cancelNames.length || !cancelDirAfterRetry.every((name) => name.startsWith("done-"))) {
    throw new Error(`retry did not rename remaining files: ${cancelDirAfterRetry.join(",")}`);
  }
  await openDetailAndUndo(cancelDir, {
    confirmTitle: "确认撤销",
    confirmButton: "撤销该任务",
    undoDone: "该任务已完整撤销",
  });
  const cancelDirAfterUndo = (await readdir(cancelDir)).sort();
  console.log(`CANCEL_DIR_AFTER_UNDO=${cancelDirAfterUndo.join(",")}`);
  if (JSON.stringify(cancelDirAfterUndo) !== JSON.stringify([...cancelNames].sort())) {
    throw new Error(`undo did not restore cancelled/retried files: ${cancelDirAfterUndo.join(",")}`);
  }
  await closeDrawer();
  activeJobIds = activeJobIds.filter((id) => id !== cancelJob.id);

  // ---------------------------------------------------------------------
  // 3. Priority labels, origin labels and priority filter
  // ---------------------------------------------------------------------
  const highJob = await queueJob({
    paths: pathsOf(highDir, highNames),
    priority: 5,
    origin: "task:demo-task",
  });
  const lowJob = await queueJob({
    paths: pathsOf(lowDir, lowNames),
    priority: -2,
    origin: "watch:demo-watch",
  });
  const normalJob = await queueJob({
    paths: pathsOf(normalDir, normalNames),
    priority: 0,
  });
  activeJobIds.push(highJob.id, lowJob.id, normalJob.id);
  for (const [job, label] of [
    [highJob, "high"],
    [lowJob, "low"],
    [normalJob, "normal"],
  ]) {
    const done = await waitJob(job.id, (item) => item.state === "succeeded", {
      timeout: 20000,
      label: `${label} job succeeded`,
    });
    console.log(`PRIORITY_JOB_${label.toUpperCase()}=${done.state} priority=${done.priority} origin=${done.origin}`);
  }
  await clickRefresh();
  const highRowText = await waitRowState(highDir, "执行成功", { label: "high row" });
  const lowRowText = await waitRowState(lowDir, "执行成功", { label: "low row" });
  const normalRowText = await waitRowState(normalDir, "执行成功", { label: "normal row" });
  console.log(`HIGH_ROW=${highRowText}`);
  console.log(`LOW_ROW=${lowRowText}`);
  console.log(`NORMAL_ROW=${normalRowText}`);
  if (!highRowText.includes("高 5") || !highRowText.includes("自动化任务 demo-task")) {
    throw new Error(`high priority/origin copy unexpected: ${highRowText}`);
  }
  if (!lowRowText.includes("低 -2") || !lowRowText.includes("目录监视 demo-watch")) {
    throw new Error(`low priority/origin copy unexpected: ${lowRowText}`);
  }
  if (!normalRowText.includes("普通")) throw new Error(`normal priority copy unexpected: ${normalRowText}`);

  // Open the priority select and verify all option labels, then filter.
  await page.locator(".priority-select").click();
  const priorityOptions = (await page.locator(".el-select-dropdown__item").allInnerTexts()).map(normalizeText);
  console.log(`PRIORITY_OPTIONS=${priorityOptions.join(" | ")}`);
  for (const option of ["全部优先级", "高优先（≥1）", "普通（0）", "低优先（<0）"]) {
    if (!priorityOptions.includes(option)) throw new Error(`优先级筛选项缺失: ${option}`);
  }
  await page.locator(".el-select-dropdown__item:visible").filter({ hasText: "高优先（≥1）" }).first().click();
  await waitUntil(
    async () => normalizeText(await page.locator(".priority-select").innerText()).includes("高优先（≥1）"),
    { timeout: 8000, label: "priority select high" },
  );
  await waitUntil(
    async () =>
      (await (await rowFor(highDir)).count()) > 0 && (await (await rowFor(lowDir)).count()) === 0,
    { label: "high priority filter" },
  );
  console.log("PRIORITY_FILTER_HIGH=ok");
  await selectPriority("低优先（<0）");
  await waitUntil(
    async () =>
      (await (await rowFor(lowDir)).count()) > 0 && (await (await rowFor(highDir)).count()) === 0,
    { label: "low priority filter" },
  );
  console.log("PRIORITY_FILTER_LOW=ok");
  await selectPriority("普通（0）");
  await waitUntil(
    async () =>
      (await (await rowFor(normalDir)).count()) > 0 &&
      (await (await rowFor(highDir)).count()) === 0 &&
      (await (await rowFor(lowDir)).count()) === 0,
    { label: "normal priority filter" },
  );
  console.log("PRIORITY_FILTER_NORMAL=ok");
  await selectPriority("全部优先级");
  await waitUntil(
    async () =>
      (await (await rowFor(highDir)).count()) > 0 &&
      (await (await rowFor(lowDir)).count()) > 0 &&
      (await (await rowFor(normalDir)).count()) > 0,
    { label: "all priority filter" },
  );
  console.log("PRIORITY_FILTER_ALL=ok");
  await page.screenshot({ path: path.resolve(outputDir, "jz-jobs-control-zh.png") });

  // ---------------------------------------------------------------------
  // 4. English mode: running row titles, cancel confirm, retry, detail, undo
  // ---------------------------------------------------------------------
  await page.evaluate(() => localStorage.setItem("renamehub.locale", "en"));
  await page.reload({ waitUntil: "domcontentloaded", timeout: 120000 });
  await page.locator(".jobs-table").waitFor({ state: "visible", timeout: 60000 });
  await page.getByText("Job list").waitFor({ state: "visible", timeout: 30000 });
  const enJob = await queueJob({
    paths: pathsOf(enDir, enNames),
    priority: 3,
    origin: "task:english-task",
  });
  activeJobIds.push(enJob.id);
  await clickRefresh();
  const enFilters = (await page.locator(".filter-tab").allInnerTexts()).map(normalizeText);
  console.log(`EN_FILTERS=${enFilters.join(" | ")}`);
  for (const label of ["All", "Active", "Paused", "Succeeded", "Partial", "Failed", "Cancelled", "Undone"]) {
    if (!enFilters.some((text) => text.startsWith(label))) {
      throw new Error(`英文状态筛选缺失 ${label}: ${enFilters.join(" | ")}`);
    }
  }
  const enHeaders = (await page.locator(".jobs-table th .cell").allInnerTexts()).map(normalizeText);
  console.log(`EN_HEADERS=${enHeaders.join(" | ")}`);
  for (const label of ["Job", "Status", "Files", "Priority", "Created", "Actions"]) {
    if (!enHeaders.includes(label)) throw new Error(`英文表头缺失 ${label}: ${enHeaders.join(" | ")}`);
  }
  const enPriorityText = normalizeText(await page.locator(".priority-select").innerText());
  console.log(`EN_PRIORITY_SELECT=${enPriorityText}`);
  if (!enPriorityText.includes("All priorities")) throw new Error(`英文优先级筛选文案异常: ${enPriorityText}`);
  await page.locator(".priority-select").click();
  const enPriorityOptions = (await page.locator(".el-select-dropdown__item").allInnerTexts()).map(normalizeText);
  console.log(`EN_PRIORITY_OPTIONS=${enPriorityOptions.join(" | ")}`);
  for (const option of ["All priorities", "High (≥1)", "Normal (0)", "Low (<0)"]) {
    if (!enPriorityOptions.includes(option)) throw new Error(`英文优先级筛选项缺失: ${option}`);
  }
  await page.locator(".el-select-dropdown__item:visible").filter({ hasText: "All priorities" }).first().click();

  const enRowText = await waitRowState(enDir, "Running", { timeout: 15000, label: "english running row" });
  console.log(`EN_RUNNING_ROW=${enRowText}`);
  if (!enRowText.includes("High 3") || !enRowText.includes("Automation task english-task")) {
    throw new Error(`英文优先级/来源文案异常: ${enRowText}`);
  }
  const enRow = await rowFor(enDir);
  for (const title of ["Pause job", "Cancel job"]) {
    const button = enRow.locator(`button[title="${title}"]`);
    if ((await button.count()) === 0) throw new Error(`英文操作按钮缺少 title="${title}"`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-jobs-control-en.png") });

  // Cancel in English mode: dialog copy + row state + retry title.
  await enRow.locator('button[title="Cancel job"]').first().click();
  const enCancelDialog = await readMessageBox(page);
  console.log(`EN_CANCEL_DIALOG=${enCancelDialog.title} | ${enCancelDialog.message} | ${enCancelDialog.buttons.join(" / ")}`);
  if (enCancelDialog.title !== "Cancel job") throw new Error(`英文取消确认标题异常: ${enCancelDialog.title}`);
  if (!enCancelDialog.message.includes("This cancels the job")) {
    throw new Error(`英文取消确认内容异常: ${enCancelDialog.message}`);
  }
  if (!enCancelDialog.buttons.includes("Cancel job") || !enCancelDialog.buttons.includes("Keep running")) {
    throw new Error(`英文取消确认按钮异常: ${enCancelDialog.buttons.join(" / ")}`);
  }
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const enCancelMessage = await waitMessage(["Job cancelled", "Cancelling"], { label: "english cancel message" });
  console.log(`EN_CANCEL_MESSAGE=${enCancelMessage}`);
  const enCancelled = await waitJob(enJob.id, (job) => job.state === "cancelled", {
    timeout: 20000,
    label: "english cancelled state",
  });
  console.log(`EN_CANCELLED_STATE=${enCancelled.state} CANCELLED=${enCancelled.summary?.cancelled}`);
  await waitRowState(enDir, "Cancelled", { timeout: 12000, label: "english cancelled row" });
  const enCancelledRow = await rowFor(enDir);
  const enRetryButton = enCancelledRow.locator('button[title="Retry failed/cancelled items"]');
  await enRetryButton.waitFor({ state: "visible", timeout: 10000 });
  if ((await enCancelledRow.locator('button[aria-label="Retry"]').count()) === 0) {
    throw new Error("英文重试按钮 aria-label 缺失");
  }
  await enCancelledRow.locator(".el-button").filter({ hasText: "View details" }).click();
  await page.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  // Wait until the per-item table has rendered before asserting drawer copy.
  await page.locator(".detail-table .el-table__row").first().waitFor({ state: "visible", timeout: 15000 }).catch(() => {});
  const enDrawer = normalizeText(await page.locator(".job-drawer").innerText());
  console.log(`EN_DRAWER_LEN=${enDrawer.length} HAS_ITEMS=${enDrawer.includes("Per-item results")}`);
  console.log(`EN_DRAWER=${enDrawer.slice(0, 500)}`);
  // Section headings are styled with text-transform: uppercase, so innerText
  // returns them in upper case; compare case-insensitively.
  const enDrawerLower = enDrawer.toLowerCase();
  for (const label of ["Priority", "Source", "Attempts", "Updated", "Per-item results", "Retry unfinished items"]) {
    if (!enDrawerLower.includes(label.toLowerCase())) throw new Error(`英文任务详情缺少标签: ${label}`);
  }
  if (!enDrawerLower.includes("automation task english-task")) {
    throw new Error(`英文任务详情缺少来源标签: ${enDrawer}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-jobs-control-en-detail.png") });
  // Retry from the drawer, then undo.
  await page.locator(".drawer-actions button").filter({ hasText: "Retry unfinished items" }).click();
  const enRetryMessage = await waitMessage("Failed/cancelled items were queued again", {
    label: "english retry message",
  });
  console.log(`EN_RETRY_MESSAGE=${enRetryMessage}`);
  const enRetried = await waitJob(enJob.id, (job) => job.state === "succeeded", {
    timeout: 30000,
    label: "english retried job succeeded",
  });
  console.log(`EN_RETRY_STATE=${enRetried.state} DONE=${enRetried.summary?.done}`);
  await waitUntil(
    async () => normalizeText(await page.locator(".job-drawer").innerText()).includes("Undo this job"),
    { timeout: 15000, label: "english undo button" },
  );
  await page.locator(".drawer-actions button").filter({ hasText: "Undo this job" }).click();
  const enUndoDialog = await readMessageBox(page);
  console.log(`EN_UNDO_DIALOG=${enUndoDialog.title} | ${enUndoDialog.buttons.join(" / ")}`);
  if (enUndoDialog.title !== "Confirm undo") throw new Error(`英文撤销确认标题异常: ${enUndoDialog.title}`);
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  await waitMessage("This job was fully undone", { timeout: 12000, label: "english undo done" });
  const enDirAfterUndo = (await readdir(enDir)).sort();
  console.log(`EN_DIR_AFTER_UNDO=${enDirAfterUndo.join(",")}`);
  if (JSON.stringify(enDirAfterUndo) !== JSON.stringify([...enNames].sort())) {
    throw new Error(`英文模式撤销未恢复文件: ${enDirAfterUndo.join(",")}`);
  }
  await closeDrawer();
  activeJobIds = activeJobIds.filter((id) => id !== enJob.id);

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_JOBS_CONTROL_PASS=yes");
} finally {
  for (const id of activeJobIds) {
    await api(`/jobs/${encodeURIComponent(id)}/cancel`, { method: "POST", body: {} }).catch(() => {});
  }
  await api("/jobs", { method: "DELETE" }).catch(() => {});
  await browser.close().catch(() => {});
  await rm(sandboxRoot, { recursive: true, force: true }).catch(() => {});
  await stop();
}
