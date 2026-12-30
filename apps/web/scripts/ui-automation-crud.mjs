// Real Automation configuration flow on an isolated Hub: start runtime, create
// task (with validation), create a signed Webhook backed by a local HTTP
// receiver, run the task now, verify events + HMAC delivery, create a watch and
// trigger it with a real file, pause/resume/delete watch, verify webhook
// delivery stats, delete webhook/task, stop runtime, clear events, then check
// the English copy of the whole Automation page.
//
// Usage: node apps/web/scripts/ui-automation-crud.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { createHmac } from "node:crypto";
import { mkdir, mkdtemp, readdir, rm, writeFile } from "node:fs/promises";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import { normalizeText, readMessageBox } from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg, { port: 18443 });

const sandboxRoot = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-automation-"));
const taskDir = path.join(sandboxRoot, "auto-src");
const watchDir = path.join(sandboxRoot, "watch-src");
await mkdir(taskDir, { recursive: true });
await mkdir(watchDir, { recursive: true });
await writeFile(path.join(taskDir, "001-报告.pdf"), "auto pdf", "utf8");
await writeFile(path.join(taskDir, "002-说明.txt"), "auto note", "utf8");

// Local Webhook receiver -----------------------------------------------------
const received = [];
const hookServer = http.createServer((request, response) => {
  let body = "";
  request.on("data", (chunk) => {
    body += chunk;
  });
  request.on("end", () => {
    received.push({ url: request.url, headers: request.headers, body });
    response.writeHead(200, { "Content-Type": "application/json" });
    response.end('{"ok":true}');
  });
});
await new Promise((resolve) => hookServer.listen(0, "127.0.0.1", resolve));
const hookPort = hookServer.address().port;
const hookUrl = `http://127.0.0.1:${hookPort}/hook`;
const hookSecret = "ui-test-secret";
console.log(`WEBHOOK_RECEIVER=${hookUrl}`);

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

async function waitMessage(substrings, { timeout = 10000, label = "message" } = {}) {
  const list = Array.isArray(substrings) ? substrings : [substrings];
  return waitUntil(
    async () => {
      const texts = (await page.locator(".el-message").allInnerTexts()).map(normalizeText);
      return texts.find((text) => list.some((part) => text.includes(part))) || false;
    },
    { timeout, label: `${label} (${list.join(" | ")})` },
  );
}

async function waitGone(selector, label) {
  await page.locator(selector).first().waitFor({ state: "hidden", timeout: 12000 }).catch(() => {});
  await waitUntil(async () => (await page.locator(selector).count()) === 0, {
    timeout: 12000,
    label: `${label} 已关闭`,
  });
}

async function dialogVisible() {
  const dialog = page.locator(".automation-dialog:visible").last();
  await dialog.waitFor({ state: "visible", timeout: 10000 });
  return dialog;
}

function field(dialog, label) {
  return dialog.locator(".form-field").filter({ hasText: label }).first();
}

async function fillField(dialog, label, value) {
  const input = field(dialog, label).locator("input, textarea").first();
  await input.waitFor({ state: "visible", timeout: 8000 });
  await input.fill(value);
}

async function selectDialogOption(dialog, label, optionText) {
  await field(dialog, label).locator(".el-select").first().click();
  const option = page.locator(".el-select-dropdown__item:visible").filter({ hasText: optionText }).first();
  await option.waitFor({ state: "visible", timeout: 8000 });
  await option.click();
  await page.locator(".el-select-dropdown:visible").waitFor({ state: "hidden", timeout: 8000 }).catch(() => {});
}

async function clickDialogButton(dialog, text) {
  const button = dialog.locator(".el-dialog__footer button").filter({ hasText: text }).first();
  await button.waitFor({ state: "visible", timeout: 8000 });
  await button.click();
}

async function tab(text) {
  await page.locator(".filter-tab").filter({ hasText: text }).first().click();
  await page.waitForTimeout(150);
}

function rowFor(text) {
  return page.locator(".automation-table .el-table__row").filter({ hasText: text }).first();
}

async function waitRow(text, { timeout = 15000, label = "row" } = {}) {
  return waitUntil(
    async () => {
      const row = rowFor(text);
      if ((await row.count()) === 0) return false;
      return normalizeText(await row.innerText());
    },
    { timeout, label: `${label} ${text}` },
  );
}

async function confirmDialog({ title, messagePart, buttons }) {
  const dialog = await readMessageBox(page);
  console.log(`CONFIRM=${dialog.title} | ${dialog.message} | ${dialog.buttons.join(" / ")}`);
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

function verifySignatures(requests, label) {
  for (const request of requests) {
    const timestamp = request.headers["x-rh-timestamp"];
    const signature = request.headers["x-rh-signature"];
    if (!timestamp || !signature) {
      throw new Error(`${label}: Webhook 缺少 X-RH-Timestamp / X-RH-Signature 头`);
    }
    const expected = `sha256=${createHmac("sha256", hookSecret).update(`${timestamp}.${request.body}`).digest("hex")}`;
    if (signature !== expected) {
      throw new Error(`${label}: Webhook HMAC 校验失败 (${signature} != ${expected})`);
    }
  }
  return requests.length;
}

async function screenshot(name) {
  const target = path.resolve(outputDir, name);
  await page.screenshot({ path: target, fullPage: false });
  return target;
}

try {
  await page.goto(`${baseUrl}/#/automation`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".automation-page").waitFor({ state: "visible", timeout: 20000 });
  await page.locator(".automation-card").waitFor({ state: "visible", timeout: 20000 });
  await page.getByText("还没有定时任务").waitFor({ timeout: 20000 });

  // 1. Start the runtime.
  await page.locator(".automation-tools button").filter({ hasText: "启动" }).click();
  const startMessage = await waitMessage("自动化运行时已启动", { label: "runtime start" });
  console.log(`RUNTIME_START=${startMessage}`);
  await page.locator(".stat-card").filter({ hasText: "运行状态" }).getByText("运行中").waitFor({ timeout: 10000 });
  await page.locator(".automation-tools button").filter({ hasText: "停止" }).waitFor({ state: "visible", timeout: 8000 });

  // 2. Create a scheduled task with validation first.
  await page.getByRole("button", { name: "新建定时任务" }).first().click();
  let dialog = await dialogVisible();
  const taskDialogTitle = normalizeText(await dialog.locator(".el-dialog__title").innerText());
  console.log(`TASK_DIALOG_TITLE=${taskDialogTitle}`);
  if (taskDialogTitle !== "新建定时任务") throw new Error(`新建任务对话框标题异常: ${taskDialogTitle}`);
  await fillField(dialog, "任务 ID", "");
  await clickDialogButton(dialog, "保存任务");
  const emptyIdMessage = await waitMessage("请填写任务 ID", { label: "task id required" });
  console.log(`TASK_ID_REQUIRED=${emptyIdMessage}`);
  await fillField(dialog, "任务 ID", "bad id!");
  await clickDialogButton(dialog, "保存任务");
  const badIdMessage = await waitMessage("任务 ID 只能包含字母、数字、下划线、点和短横线", {
    label: "task id invalid",
  });
  console.log(`TASK_ID_INVALID=${badIdMessage}`);
  await fillField(dialog, "任务 ID", "ui-auto-task");
  await fillField(dialog, "名称", "UI 自动化任务");
  await fillField(dialog, "输入路径", `${taskDir}\n${watchDir}`);
  const taskRules = normalizeText(await field(dialog, "规则 JSON").locator("textarea").inputValue());
  console.log(`TASK_RULES_DEFAULT=${taskRules}`);
  if (!taskRules.includes("strip_prefix")) throw new Error("默认规则 JSON 不含 strip_prefix");
  await clickDialogButton(dialog, "保存任务");
  const taskCreated = await waitMessage("已创建任务「UI 自动化任务」", { label: "task created" });
  console.log(`TASK_CREATED=${taskCreated}`);
  await waitGone(".automation-dialog:visible", "任务对话框");
  await tab("定时任务");
  const taskRow = await waitRow("ui-auto-task", { label: "任务行" });
  console.log(`TASK_ROW=${taskRow}`);
  for (const expected of ["UI 自动化任务", "规则 1 条", "错过策略：跳过"]) {
    if (!taskRow.includes(expected)) throw new Error(`任务行缺少 ${expected}: ${taskRow}`);
  }

  // 3. Create a signed Webhook pointing at the local receiver.
  await tab("Webhook");
  await page.getByRole("button", { name: "新建 Webhook" }).first().click();
  dialog = await dialogVisible();
  await fillField(dialog, "Webhook ID", "");
  await clickDialogButton(dialog, "保存 Webhook");
  const hookIdRequired = await waitMessage("请填写 Webhook ID", { label: "webhook id required" });
  console.log(`WEBHOOK_ID_REQUIRED=${hookIdRequired}`);
  await fillField(dialog, "Webhook ID", "bad id!");
  await clickDialogButton(dialog, "保存 Webhook");
  const hookIdInvalid = await waitMessage("Webhook ID 只能包含字母、数字、下划线、点和短横线", {
    label: "webhook id invalid",
  });
  console.log(`WEBHOOK_ID_INVALID=${hookIdInvalid}`);
  await fillField(dialog, "Webhook ID", "ui-auto-hook");
  await fillField(dialog, "订阅事件", "*");
  await fillField(dialog, "目标地址", "ftp://127.0.0.1/nope");
  await clickDialogButton(dialog, "保存 Webhook");
  const hookUrlInvalid = await waitMessage("Webhook 地址必须以 http:// 或 https:// 开头", {
    label: "webhook url invalid",
  });
  console.log(`WEBHOOK_URL_INVALID=${hookUrlInvalid}`);
  await fillField(dialog, "目标地址", hookUrl);
  await fillField(dialog, "签名密钥", hookSecret);
  await clickDialogButton(dialog, "保存 Webhook");
  const hookCreated = await waitMessage("已创建 Webhook「ui-auto-hook」", { label: "webhook created" });
  console.log(`WEBHOOK_CREATED=${hookCreated}`);
  await waitGone(".automation-dialog:visible", "Webhook 对话框");
  await tab("Webhook");
  const hookRow = await waitRow("ui-auto-hook", { label: "Webhook 行" });
  console.log(`WEBHOOK_ROW=${hookRow}`);
  // A config/updated event may already have been delivered by the time the
  // row is read, so do not require the initial "尚未投递" placeholder here.
  for (const expected of ["已配置 HMAC 签名", "超时 3000 ms · 重试 1 次", "成功"]) {
    if (!hookRow.includes(expected)) throw new Error(`Webhook 行缺少 ${expected}: ${hookRow}`);
  }

  // 4. Run the task now -> files renamed, events + webhook delivered.
  await tab("定时任务");
  await waitRow("ui-auto-task", { label: "任务行(运行前)" });
  await rowFor("ui-auto-task").locator("button").filter({ hasText: "立即运行" }).click();
  const runMessage = await waitMessage("执行成功：成功 2 项", { timeout: 20000, label: "run now" });
  console.log(`RUN_NOW=${runMessage}`);
  const taskDirAfter = (await readdir(taskDir)).sort();
  console.log(`TASK_DIR_AFTER=${taskDirAfter.join(",")}`);
  if (JSON.stringify(taskDirAfter) !== JSON.stringify(["报告.pdf", "说明.txt"].sort())) {
    throw new Error(`立即运行后文件异常: ${taskDirAfter.join(",")}`);
  }
  await waitUntil(async () => received.length >= 1, { timeout: 15000, label: "webhook delivery" });
  const signedAfterRun = verifySignatures(received, "run-now");
  const eventTypes = received.map((item) => item.headers["x-rh-event"]).filter(Boolean);
  console.log(`WEBHOOK_RECEIVED=${signedAfterRun} EVENTS=${eventTypes.join(",")}`);
  if (!eventTypes.some((type) => String(type).startsWith("task."))) {
    throw new Error(`Webhook 未收到任务事件: ${eventTypes.join(",")}`);
  }

  // Events tab shows the triggered/succeeded task events.
  await tab("事件记录");
  await page.locator(".automation-table.events-table .el-table__row").first().waitFor({ state: "visible", timeout: 15000 });
  const eventTexts = (await page.locator(".automation-table.events-table .el-table__row").allInnerTexts()).map(normalizeText);
  console.log(`EVENTS_AFTER_RUN=${eventTexts.slice(0, 6).join(" || ")}`);
  if (!eventTexts.some((text) => text.includes("任务触发") && text.includes("UI 自动化任务"))) {
    throw new Error(`事件记录缺少任务触发: ${eventTexts.slice(0, 6).join(" || ")}`);
  }
  if (!eventTexts.some((text) => text.includes("任务成功"))) {
    throw new Error(`事件记录缺少任务成功: ${eventTexts.slice(0, 6).join(" || ")}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-crud-events.png") });

  // 5. Create a directory watch linked to the task.
  await tab("目录监视");
  await page.getByRole("button", { name: "新建目录监视" }).first().click();
  dialog = await dialogVisible();
  await fillField(dialog, "监视 ID", "");
  await clickDialogButton(dialog, "保存监视");
  const watchIdRequired = await waitMessage("请填写监视 ID", { label: "watch id required" });
  console.log(`WATCH_ID_REQUIRED=${watchIdRequired}`);
  await fillField(dialog, "监视 ID", "ui-auto-watch");
  await fillField(dialog, "名称", "UI 自动监视");
  await clickDialogButton(dialog, "保存监视");
  const watchPathRequired = await waitMessage("请填写要监视的目录（绝对路径）", {
    label: "watch path required",
  });
  console.log(`WATCH_PATH_REQUIRED=${watchPathRequired}`);
  await fillField(dialog, "监视目录", "relative\\dir");
  await clickDialogButton(dialog, "保存监视");
  const watchPathInvalid = await waitMessage("监视目录必须是绝对路径", { label: "watch path absolute" });
  console.log(`WATCH_PATH_INVALID=${watchPathInvalid}`);
  await fillField(dialog, "监视目录", watchDir);
  await selectDialogOption(dialog, "触发任务", "UI 自动化任务（ui-auto-task）");
  await clickDialogButton(dialog, "保存监视");
  const watchCreated = await waitMessage("已创建监视「UI 自动监视」", { label: "watch created" });
  console.log(`WATCH_CREATED=${watchCreated}`);
  await waitGone(".automation-dialog:visible", "监视对话框");
  await tab("目录监视");
  const watchRow = await waitRow("ui-auto-watch", { label: "监视行" });
  console.log(`WATCH_ROW=${watchRow}`);
  for (const expected of ["UI 自动监视", "仅当前目录", "事件路径", "监视中"]) {
    if (!watchRow.includes(expected)) throw new Error(`监视行缺少 ${expected}: ${watchRow}`);
  }

  // Trigger the watch by adding a numbered file; the linked task strips 003-.
  await writeFile(path.join(watchDir, "003-新文件.txt"), "watch trigger", "utf8");
  const renamedWatchFile = path.join(watchDir, "新文件.txt");
  await waitUntil(
    async () => {
      const entries = await readdir(watchDir);
      return entries.includes("新文件.txt") && !entries.includes("003-新文件.txt");
    },
    { timeout: 20000, label: "watch triggered rename" },
  );
  console.log(`WATCH_DIR_AFTER=${(await readdir(watchDir)).sort().join(",")}`);
  // The status poll runs every 2s; wait until the trigger counter updates.
  const watchRowAfter = await waitUntil(
    async () => {
      const text = normalizeText(await rowFor("ui-auto-watch").innerText());
      const match = /累计 (\d+) 次/.exec(text);
      return match && Number(match[1]) >= 1 ? text : false;
    },
    { timeout: 20000, label: "监视行(触发后)" },
  );
  console.log(`WATCH_ROW_AFTER=${watchRowAfter}`);
  await waitUntil(async () => received.length > signedAfterRun, { timeout: 15000, label: "webhook after watch" });
  const signedAfterWatch = verifySignatures(received, "watch-trigger");
  console.log(`WEBHOOK_RECEIVED_AFTER_WATCH=${signedAfterWatch}`);

  // 6. Pause -> resume -> delete the watch.
  await rowFor("ui-auto-watch").locator("button").filter({ hasText: "暂停" }).click();
  const watchPaused = await waitMessage("已暂停监视「UI 自动监视」", { label: "watch paused" });
  console.log(`WATCH_PAUSED=${watchPaused}`);
  await waitUntil(
    async () => normalizeText(await rowFor("ui-auto-watch").innerText()).includes("已暂停"),
    { timeout: 10000, label: "watch paused row" },
  );
  await rowFor("ui-auto-watch").locator("button").filter({ hasText: "恢复" }).click();
  const watchResumed = await waitMessage("已恢复监视「UI 自动监视」", { label: "watch resumed" });
  console.log(`WATCH_RESUMED=${watchResumed}`);
  await waitUntil(
    async () => normalizeText(await rowFor("ui-auto-watch").innerText()).includes("监视中"),
    { timeout: 10000, label: "watch resumed row" },
  );
  await rowFor("ui-auto-watch").locator("button").filter({ hasText: "删除" }).click();
  await confirmDialog({
    title: "删除目录监视",
    messagePart: `将删除目录监视「UI 自动监视」（${watchDir}）`,
    buttons: ["删除", "取消"],
  });
  const watchDeleted = await waitMessage("已删除目录监视「UI 自动监视」", { label: "watch deleted" });
  console.log(`WATCH_DELETED=${watchDeleted}`);
  await waitUntil(async () => (await rowFor("ui-auto-watch").count()) === 0, { timeout: 10000, label: "watch row gone" });
  await page.getByText("还没有目录监视").waitFor({ timeout: 10000 });

  // 7. Webhook row reflects delivery stats; then delete it.
  await tab("Webhook");
  const hookRowAfter = await waitUntil(
    async () => {
      const text = normalizeText(await rowFor("ui-auto-hook").innerText());
      return text.includes("成功") && !text.includes("尚未投递") ? text : false;
    },
    { timeout: 15000, label: "webhook delivery stats" },
  );
  console.log(`WEBHOOK_ROW_AFTER=${hookRowAfter}`);
  if (!hookRowAfter.includes("已配置 HMAC 签名") || !hookRowAfter.includes("最近 HTTP 200")) {
    throw new Error(`Webhook 投递状态异常: ${hookRowAfter}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-crud-webhook.png") });
  await rowFor("ui-auto-hook").locator("button").filter({ hasText: "删除" }).click();
  await confirmDialog({
    title: "删除 Webhook",
    messagePart: `将删除 Webhook「ui-auto-hook」（${hookUrl}）`,
    buttons: ["删除", "取消"],
  });
  const hookDeleted = await waitMessage("已删除 Webhook「ui-auto-hook」", { label: "webhook deleted" });
  console.log(`WEBHOOK_DELETED=${hookDeleted}`);
  await waitUntil(async () => (await rowFor("ui-auto-hook").count()) === 0, { timeout: 10000, label: "webhook row gone" });
  await page.getByText("还没有 Webhook").waitFor({ timeout: 10000 });

  // 8. Delete the task, stop the runtime, clear events.
  await tab("定时任务");
  const taskRowBeforeDelete = await waitRow("ui-auto-task", { label: "任务行(删除前)" });
  console.log(`TASK_ROW_BEFORE_DELETE=${taskRowBeforeDelete}`);
  await rowFor("ui-auto-task").locator("button").filter({ hasText: "删除" }).click();
  await confirmDialog({
    title: "删除定时任务",
    messagePart: "将删除定时任务「UI 自动化任务」",
    buttons: ["删除", "取消"],
  });
  const taskDeleted = await waitMessage("已删除定时任务「UI 自动化任务」", { label: "task deleted" });
  console.log(`TASK_DELETED=${taskDeleted}`);
  await waitUntil(async () => (await rowFor("ui-auto-task").count()) === 0, { timeout: 10000, label: "task row gone" });
  await page.getByText("还没有定时任务").waitFor({ timeout: 10000 });

  await page.locator(".automation-tools button").filter({ hasText: "停止" }).click();
  const stopMessage = await waitMessage("自动化运行时已停止", { label: "runtime stop" });
  console.log(`RUNTIME_STOP=${stopMessage}`);
  await page.locator(".stat-card").filter({ hasText: "运行状态" }).getByText("已停止").waitFor({ timeout: 10000 });

  await tab("事件记录");
  const clearButton = page.getByRole("button", { name: "清空事件" });
  await clearButton.waitFor({ state: "visible", timeout: 10000 });
  await clearButton.click();
  await confirmDialog({
    title: "清空事件记录",
    messagePart: "将清空全部自动化事件记录",
    buttons: ["清空记录", "取消"],
  });
  const eventsCleared = await waitMessage("已清空事件记录", { label: "events cleared" });
  console.log(`EVENTS_CLEARED=${eventsCleared}`);
  await page.getByText("还没有自动化事件").waitFor({ timeout: 10000 });
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-crud-empty.png") });

  // 9. English mode: full page copy + dialog + validation.
  await page.evaluate(() => localStorage.setItem("renamehub.locale", "en"));
  await page.reload({ waitUntil: "load", timeout: 60000 });
  await page.locator(".automation-page").waitFor({ state: "visible", timeout: 20000 });
  await page.locator(".automation-card").waitFor({ state: "visible", timeout: 20000 });
  const enHeading = normalizeText(await page.locator(".subpage-head h1").innerText());
  const enSubtitle = normalizeText(await page.locator(".subpage-head p").innerText());
  console.log(`EN_HEADING=${enHeading} | ${enSubtitle}`);
  if (enHeading !== "Automation") throw new Error(`英文标题异常: ${enHeading}`);
  const enTabTexts = (await page.locator(".filter-tab").allInnerTexts()).map(normalizeText);
  console.log(`EN_TABS=${enTabTexts.join(" | ")}`);
  for (const expected of ["Scheduled tasks", "Directory watch", "Webhook", "Event log"]) {
    if (!enTabTexts.some((text) => text.startsWith(expected))) {
      throw new Error(`英文标签页缺少 ${expected}: ${enTabTexts.join(" | ")}`);
    }
  }
  const enStatLabels = (await page.locator(".stat-label").allInnerTexts()).map(normalizeText);
  console.log(`EN_STATS=${enStatLabels.join(" | ")}`);
  if (enStatLabels.join("|") !== "Runtime status|Scheduled tasks|Directory watch|Webhook") {
    throw new Error(`英文统计标签异常: ${enStatLabels.join(" | ")}`);
  }
  await page.getByText("No scheduled tasks yet").waitFor({ timeout: 10000 });
  const enTaskEmpty = normalizeText(await page.locator(".automation-empty").first().innerText());
  console.log(`EN_TASK_EMPTY=${enTaskEmpty}`);
  if (!enTaskEmpty.includes("Create a scheduled task to run saved rename rules")) {
    throw new Error(`英文任务空状态异常: ${enTaskEmpty}`);
  }
  await tab("Directory watch");
  await page.getByText("No directory watches yet").waitFor({ timeout: 10000 });
  await tab("Webhook");
  await page.getByText("No Webhooks yet").waitFor({ timeout: 10000 });
  await tab("Event log");
  await page.getByText("No automation events yet").waitFor({ timeout: 10000 });
  const enEventsEmpty = normalizeText(await page.locator(".automation-empty").first().innerText());
  console.log(`EN_EVENTS_EMPTY=${enEventsEmpty}`);
  if (!enEventsEmpty.includes("Start runtime")) throw new Error(`英文事件空状态缺少 Start runtime: ${enEventsEmpty}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-crud-en.png") });

  // English task dialog + validation.
  await tab("Scheduled tasks");
  await page.getByRole("button", { name: "New scheduled task" }).first().click();
  dialog = await dialogVisible();
  const enDialogTitle = normalizeText(await dialog.locator(".el-dialog__title").innerText());
  console.log(`EN_DIALOG_TITLE=${enDialogTitle}`);
  if (enDialogTitle !== "New scheduled task") throw new Error(`英文任务对话框标题异常: ${enDialogTitle}`);
  const enDialogText = normalizeText(await dialog.innerText());
  for (const expected of [
    "Task ID",
    "Name",
    "Input paths (one absolute path per line; folders expand to files according to the recursive switch)",
    "Rules JSON (same structure as the workbench “Applied rules”)",
    "Schedule type",
    "Fixed interval",
    "Interval (seconds)",
    "Timezone",
    "Missed policy",
    "Skip (no catch-up)",
    "Grace seconds",
    "Input type",
    "Files only",
    "Queue priority (higher runs first)",
    "Automatic retries on failure (1-10)",
    "Enable this task",
    "Expand folders recursively",
    "Cancel",
    "Save task",
  ]) {
    if (!enDialogText.includes(expected)) throw new Error(`英文任务对话框缺少文案: ${expected}`);
  }
  await fillField(dialog, "Task ID", "");
  await clickDialogButton(dialog, "Save task");
  const enIdRequired = await waitMessage("Enter a task ID", { label: "english task id required" });
  console.log(`EN_TASK_ID_REQUIRED=${enIdRequired}`);
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-crud-en-dialog.png") });
  await clickDialogButton(dialog, "Cancel");
  await waitGone(".automation-dialog:visible", "英文任务对话框");

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_AUTOMATION_CRUD_PASS=yes");
} finally {
  await browser.close().catch(() => {});
  await new Promise((resolve) => hookServer.close(resolve));
  await rm(sandboxRoot, { recursive: true, force: true }).catch(() => {});
  await stop();
}
