// End-to-end verification of the main-window live preview in ToolWorkbench.
// Usage: node apps/web/scripts/ui-live-preview.mjs [baseUrl] [demoPath] [outputDir]
//
// Covers: adding files, no-rule hint/blocking, template auto preview (no modal),
// right-panel rule edits refreshing names, inline new-name editing + revalidation,
// conflict blocking + suffix resolution, confirm + execute, cleared list/result
// banner/job record, undo, blue theme accents, and 1600/1366/1120 overflow.
import { chromium } from "playwright-core";
import { copyFile, mkdir, mkdtemp, readFile, readdir, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import {
  PREVIEW_ROW_SELECTOR,
  assertNoLegacyPreviewModal,
  checkNoHorizontalOverflow,
  clickPrimary,
  expectRow,
  fillInlineName,
  formatPreviewRows,
  readLiveState,
  readMessageBox,
  readPrimaryState,
  waitForElMessage,
  waitForLiveRows,
  waitForResultBanner,
} from "./ui-preview.mjs";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const demoPath = process.argv[3] || "D:\\ProgramData\\RenameHub\\demo";
const outputDir = process.argv[4] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });

const stripNumberPrefix = (name) => name.replace(/^\d+[-_ ]+/, "");
const extOf = (name) => path.extname(name);
const stemOf = (name) => name.slice(0, name.length - extOf(name).length);
const suffixed = (name, attempt = 1) => `${stemOf(name)} (${attempt})${extOf(name)}`;

// Pick two numbered demo files and one plain demo file, then copy them into an
// isolated sandbox so the shared demo directory is never modified.
const demoEntries = await readdir(demoPath, { withFileTypes: true });
const demoFiles = demoEntries
  .filter((entry) => entry.isFile() && !entry.name.startsWith("."))
  .map((entry) => entry.name)
  .sort((a, b) => a.localeCompare(b, "zh-CN", { numeric: true }));
const numberedDemo = demoFiles.filter((name) => /^\d+[-_ ]+/.test(name));
const plainDemo = demoFiles.filter((name) => !/^\d+[-_ ]+/.test(name));
if (numberedDemo.length < 2 || plainDemo.length < 1) {
  throw new Error(
    `demo 目录至少需要 2 个带编号前缀的文件和 1 个不带编号的文件: ${demoPath} (found: ${demoFiles.join(", ")})`,
  );
}
const originals = [numberedDemo[0], numberedDemo[1], plainDemo[0]];
const [numA, numB, plainName] = originals;
const conflictTarget = `new-${numA}`;

const sandbox = await mkdtemp(path.join(os.tmpdir(), "renamehub-ui-live-"));
const sandboxOriginals = originals.map((name) => path.join(sandbox, name));
for (const name of originals) {
  await copyFile(path.join(demoPath, name), path.join(sandbox, name));
}
await writeFile(path.join(sandbox, conflictTarget), "conflict target", "utf8");
const originalBuffers = new Map();
for (const name of originals) {
  originalBuffers.set(name, await readFile(path.join(sandbox, name)));
}
console.log(`DEMO_DIR=${demoPath}`);
console.log(`SANDBOX=${sandbox}`);
console.log(`CHOSEN_FILES=${originals.join(" | ")}`);
console.log(`CONFLICT_TARGET=${conflictTarget}`);

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const attachErrors = (target, tag) => {
  target.on("pageerror", (error) => errors.push(`[${tag}] pageerror: ${error.message}`));
  target.on("console", (message) => {
    if (message.type() === "error") errors.push(`[${tag}] console: ${message.text()}`);
  });
};

const page = await browser.newPage({ viewport: { width: 1600, height: 1000 }, deviceScaleFactor: 1 });
attachErrors(page, "main");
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
  { files: sandboxOriginals, folders: [sandbox] },
);

async function screenshot(name) {
  const target = path.resolve(outputDir, name);
  await page.screenshot({ path: target, fullPage: false });
  return target;
}

async function readAccent() {
  return page.evaluate(() =>
    getComputedStyle(document.documentElement).getPropertyValue("--rh-accent").trim(),
  );
}

async function listSandbox() {
  return (await readdir(sandbox)).sort();
}

async function checkViewports(label, { capture = false } = {}) {
  for (const [width, height] of [
    [1600, 1000],
    [1366, 768],
    [1120, 800],
  ]) {
    await page.setViewportSize({ width, height });
    await page.waitForTimeout(350);
    const metrics = await checkNoHorizontalOverflow(page, `${label}@${width}`);
    console.log(
      `VIEWPORT_${label}_${width}=` +
        JSON.stringify({
          scrollWidth: metrics.scrollWidth,
          innerWidth: metrics.innerWidth,
          liveBarRight: metrics.liveBar?.right ?? null,
          liveTableRight: metrics.liveTable?.right ?? null,
          panelRight: metrics.panel?.right ?? null,
          internal: metrics.internal,
        }),
    );
    if (capture) {
      await page.screenshot({ path: path.resolve(outputDir, `jz-live-${width}.png`) });
    }
  }
  await page.setViewportSize({ width: 1600, height: 1000 });
  await page.waitForTimeout(300);
}

let jobsPage;
try {
  // 0. Empty workbench, light blue accent, no legacy preview modal.
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.getByText("点击添加 / 拖拽文件到此区域").waitFor({ timeout: 20000 });
  if (await page.locator("html.dark").count()) throw new Error("default theme should be light");
  const lightAccent = await readAccent();
  console.log(`LIGHT_ACCENT=${lightAccent}`);
  if (lightAccent.toLowerCase() !== "#2563eb") {
    throw new Error(`light theme accent should be blue #2563eb, got ${lightAccent}`);
  }
  await assertNoLegacyPreviewModal(page, "空文件列表");

  // 1. Add files through the native picker bridge -> live list appears.
  await page.locator('.center-actions button[aria-label="添加文件"]').click();
  const initialRows = await waitForLiveRows(
    page,
    (rows) =>
      rows.length === originals.length &&
      rows.every((row) => row.status === "待处理" && row.newName === "—" && !row.editable),
    { label: "添加文件后的初始实时列表" },
  );
  const initialState = await readLiveState(page);
  console.log(`INITIAL_ROWS=${formatPreviewRows(initialRows)}`);
  console.log(`INITIAL_SUMMARY=${initialState.summary}`);
  console.log(`INITIAL_HINT=${initialState.hint}`);
  if (!initialState.summary.includes("0 可执行")) {
    throw new Error(`no-rule summary should show 0 ready, got: ${initialState.summary}`);
  }
  if (!initialState.hint.includes("在右侧选择模板或设置改名规则")) {
    throw new Error(`no-rule hint missing: ${initialState.hint}`);
  }
  expectRow(initialRows, numA, { status: "待处理", newName: "—", editable: false }, "初始列表");
  await assertNoLegacyPreviewModal(page, "添加文件后的初始列表");
  const initialPrimary = await readPrimaryState(page);
  console.log(`INITIAL_PRIMARY=${initialPrimary.label}`);
  if (initialPrimary.label !== "开始命名") {
    throw new Error(`primary label without rules should be 开始命名, got ${initialPrimary.label}`);
  }

  // 1b. Clicking the primary button without rules must warn and NOT open a
  // confirm dialog or rename anything.
  await clickPrimary(page);
  const noRuleWarning = await waitForElMessage(page, "当前没有启用的规则");
  console.log(`NO_RULE_WARNING=${(await noRuleWarning.innerText().catch(() => "当前没有启用的规则")).replace(/\s+/g, " ").trim()}`);
  await page.waitForTimeout(500);
  if ((await page.locator(".el-message-box").count()) !== 0) {
    throw new Error("no-rule primary click should not open the confirm dialog");
  }
  await assertNoLegacyPreviewModal(page, "无规则点击主按钮后");
  const afterNoRuleClick = await listSandbox();
  console.log(`FILES_AFTER_NO_RULE_CLICK=${afterNoRuleClick.join(",")}`);
  if (!originals.every((name) => afterNoRuleClick.includes(name))) {
    throw new Error("no-rule primary click must not change files");
  }

  // 2. Apply a template: the live preview fills in automatically (no modal).
  await page.locator(".panel-tab").filter({ hasText: "模板" }).click();
  await page.locator(".template-item").first().waitFor({ timeout: 10000 });
  await page.locator(".template-item").filter({ hasText: "受控图纸编号清理" }).first().click();
  const strippedA = stripNumberPrefix(numA);
  const strippedB = stripNumberPrefix(numB);
  const templateRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const rowA = rows.find((row) => row.oldName === numA);
      const rowB = rows.find((row) => row.oldName === numB);
      const rowPlain = rows.find((row) => row.oldName === plainName);
      return (
        rows.length === 3 &&
        rowA &&
        rowA.newName === strippedA &&
        rowA.status === "可执行" &&
        rowB &&
        rowB.newName === strippedB &&
        rowB.status === "可执行" &&
        rowPlain &&
        rowPlain.newName === plainName &&
        rowPlain.status === "未变化" &&
        state.summary.includes("2 可执行") &&
        state.summary.includes("1 未变化") &&
        state.rules.includes("执行规则") &&
        state.rules.includes("模板") &&
        state.rules.includes("受控图纸编号清理")
      );
    },
    { label: "模板套用后的自动实时预览" },
  );
  const templateState = await readLiveState(page);
  console.log(`TEMPLATE_ROWS=${formatPreviewRows(templateRows)}`);
  console.log(`TEMPLATE_SUMMARY=${templateState.summary}`);
  console.log(`TEMPLATE_RULES=${templateState.rules}`);
  await assertNoLegacyPreviewModal(page, "模板实时预览");
  const templateActive = (await page.locator(".template-active").innerText()).replace(/\s+/g, " ").trim();
  console.log(`TEMPLATE_ACTIVE=${templateActive.slice(0, 160)}`);
  if (!templateActive.includes("已套用") || !templateActive.includes("受控图纸编号清理")) {
    throw new Error("template active banner did not mention the applied template");
  }
  const templatePrimary = await readPrimaryState(page);
  console.log(`TEMPLATE_PRIMARY=${templatePrimary.label}`);
  if (!/^执行 2 项改名$/.test(templatePrimary.label)) {
    throw new Error(`primary label should show 2 ready renames, got ${templatePrimary.label}`);
  }
  console.log(`TEMPLATE_SCREENSHOT=${await screenshot("jz-live-template.png")}`);

  // 3. 1600/1366/1120 viewports: no horizontal overflow while live preview is
  // showing rows, summary, rule chips and the side panel.
  await checkViewports("template", { capture: true });

  // 4. Dark blue accent on the live workbench, then back to light.
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  await page.waitForTimeout(400);
  const darkAccent = await readAccent();
  console.log(`DARK_ACCENT=${darkAccent}`);
  if (darkAccent.toLowerCase() !== "#60a5fa") {
    throw new Error(`dark theme accent should be blue #60a5fa, got ${darkAccent}`);
  }
  console.log(`DARK_SCREENSHOT=${await screenshot("jz-live-dark.png")}`);
  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ state: "detached", timeout: 5000 });
  await page.waitForTimeout(300);
  const lightAgain = await readAccent();
  if (lightAgain.toLowerCase() !== "#2563eb") {
    throw new Error(`light accent did not restore to #2563eb, got ${lightAgain}`);
  }

  // 5. Modify the right-hand rule input -> new names refresh immediately and
  // the pre-created conflict target turns the first row into a conflict.
  await page.locator(".panel-tab").filter({ hasText: "插入" }).click();
  await page.locator("#insertText").fill("new-");
  const conflictRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const rowA = rows.find((row) => row.oldName === numA);
      const rowB = rows.find((row) => row.oldName === numB);
      const rowPlain = rows.find((row) => row.oldName === plainName);
      return (
        rows.length === 3 &&
        rowA &&
        rowA.newName === conflictTarget &&
        rowA.status === "冲突" &&
        rowB &&
        rowB.newName === `new-${numB}` &&
        rowB.status === "可执行" &&
        rowPlain &&
        rowPlain.newName === `new-${plainName}` &&
        rowPlain.status === "可执行" &&
        state.summary.includes("2 可执行") &&
        state.summary.includes("1 冲突") &&
        state.rules.includes("加前缀") &&
        state.rules.includes("来源：手动设置")
      );
    },
    { label: "右侧输入修改后的实时预览（冲突）" },
  );
  const conflictState = await readLiveState(page);
  console.log(`CONFLICT_ROWS=${formatPreviewRows(conflictRows)}`);
  console.log(`CONFLICT_SUMMARY=${conflictState.summary}`);
  console.log(`CONFLICT_RULES=${conflictState.rules}`);
  expectRow(conflictRows, numA, {
    newName: conflictTarget,
    status: "冲突",
    reasonIncludes: "目标名称已存在",
  });
  expectRow(conflictRows, numB, { newName: `new-${numB}`, status: "可执行" });
  expectRow(conflictRows, plainName, { newName: `new-${plainName}`, status: "可执行" });
  if (await page.locator(".template-active").count()) {
    throw new Error("editing the right panel should switch from template to manual rules");
  }
  await assertNoLegacyPreviewModal(page, "冲突实时预览");
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-conflict.png") });

  // 5b. Conflict blocks execution: primary is either disabled or the click is
  // rejected with a warning and no confirmation dialog.
  const conflictPrimary = await readPrimaryState(page);
  console.log(`CONFLICT_PRIMARY=${conflictPrimary.label} disabled=${conflictPrimary.disabled}`);
  if (conflictPrimary.label !== "开始命名") {
    throw new Error(`conflict primary label should be 开始命名, got ${conflictPrimary.label}`);
  }
  if (conflictPrimary.disabled) {
    console.log("CONFLICT_BLOCKED=disabled-button");
  } else {
    await clickPrimary(page);
    const warning = await waitForElMessage(page, "存在 1 项冲突或错误");
    console.log(
      `CONFLICT_BLOCKED_WARNING=${(await warning.innerText().catch(() => "存在 1 项冲突或错误")).replace(/\s+/g, " ").trim()}`,
    );
    await page.waitForTimeout(500);
    if ((await page.locator(".el-message-box").count()) !== 0) {
      throw new Error("conflict primary click must not open the confirm dialog");
    }
    console.log("CONFLICT_BLOCKED=warning");
  }
  await assertNoLegacyPreviewModal(page, "冲突拦截后");
  const conflictFiles = await listSandbox();
  console.log(`FILES_AFTER_CONFLICT_BLOCK=${conflictFiles.join(",")}`);
  if (!originals.every((name) => conflictFiles.includes(name)) || !conflictFiles.includes(conflictTarget)) {
    throw new Error("conflict-blocked execution must not change files");
  }

  // 6. Resolve the conflict with the suffix policy -> row turns ready in place.
  await page.locator(".save-mode-row").filter({ hasText: "冲突处理" }).locator(".el-select").click();
  await page.waitForTimeout(350);
  await page.locator(".el-select-dropdown__item").filter({ hasText: "自动加序号" }).click();
  const suffixTarget = suffixed(conflictTarget);
  const resolvedRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const rowA = rows.find((row) => row.oldName === numA);
      const rowB = rows.find((row) => row.oldName === numB);
      const rowPlain = rows.find((row) => row.oldName === plainName);
      return (
        rowA &&
        rowA.newName === suffixTarget &&
        rowA.status === "可执行" &&
        rowB &&
        rowB.newName === `new-${numB}` &&
        rowB.status === "可执行" &&
        rowPlain &&
        rowPlain.newName === `new-${plainName}` &&
        rowPlain.status === "可执行" &&
        state.summary.includes("3 可执行") &&
        !state.summary.includes("冲突")
      );
    },
    { label: "自动加序号后的实时预览" },
  );
  console.log(`RESOLVED_ROWS=${formatPreviewRows(resolvedRows)}`);
  const resolvedState = await readLiveState(page);
  console.log(`RESOLVED_SUMMARY=${resolvedState.summary}`);
  expectRow(resolvedRows, numA, {
    newName: suffixTarget,
    status: "可执行",
    reasonIncludes: "已自动加序号",
  });
  const resolvedPrimary = await readPrimaryState(page);
  console.log(`RESOLVED_PRIMARY=${resolvedPrimary.label}`);
  if (!/^执行 3 项改名$/.test(resolvedPrimary.label)) {
    throw new Error(`resolved conflict primary label unexpected: ${resolvedPrimary.label}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-resolved.png") });

  // 6b. Extra viewport sweep with the conflict/suffix state and rule chips.
  await checkViewports("resolved");

  // 7. Inline edit the new name in the live table. Invalid input is
  // re-validated inline; fixing it restores the ready state.
  await fillInlineName(page, numB, "手工/改名.txt");
  const invalidRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const row = rows.find((entry) => entry.oldName === numB);
      return (
        Boolean(row) &&
        row.status === "错误" &&
        row.reason.includes("目标名称不合法") &&
        state.summary.includes("1 错误")
      );
    },
    { label: "内联改名非法值重新校验" },
  );
  const invalidState = await readLiveState(page);
  const invalidPrimary = await readPrimaryState(page);
  console.log(`INLINE_INVALID_ROWS=${formatPreviewRows(invalidRows)}`);
  console.log(`INLINE_INVALID_SUMMARY=${invalidState.summary}`);
  console.log(`INLINE_INVALID_PRIMARY=${invalidPrimary.label}`);
  if (!/^开始命名$/.test(invalidPrimary.label)) {
    throw new Error(`invalid inline name should block execution label, got ${invalidPrimary.label}`);
  }
  expectRow(invalidRows, numB, {
    status: "错误",
    reasonIncludes: "目标名称不合法",
  });

  await fillInlineName(page, numB, "手工改名.txt");
  const finalRows = await waitForLiveRows(
    page,
    (rows, state) => {
      const rowA = rows.find((entry) => entry.oldName === numA);
      const rowB = rows.find((entry) => entry.oldName === numB);
      const rowPlain = rows.find((entry) => entry.oldName === plainName);
      return (
        rowA &&
        rowA.newName === suffixTarget &&
        rowA.status === "可执行" &&
        rowB &&
        rowB.newName === "手工改名.txt" &&
        rowB.status === "可执行" &&
        rowPlain &&
        rowPlain.newName === `new-${plainName}` &&
        rowPlain.status === "可执行" &&
        state.summary.includes("3 可执行") &&
        !state.summary.includes("错误")
      );
    },
    { label: "内联改名合法值重新校验" },
  );
  const finalState = await readLiveState(page);
  console.log(`INLINE_EDIT_ROWS=${formatPreviewRows(finalRows)}`);
  console.log(`INLINE_EDIT_SUMMARY=${finalState.summary}`);
  const inlineValues = await page
    .locator(`${PREVIEW_ROW_SELECTOR} .preview-name-input input`)
    .evaluateAll((nodes) => nodes.map((node) => node.value));
  console.log(`INLINE_EDIT_VALUES=${inlineValues.join(" | ")}`);
  if (!inlineValues.includes("手工改名.txt")) {
    throw new Error("inline edited name was not reflected in the live table");
  }
  const finalPrimary = await readPrimaryState(page);
  console.log(`FINAL_PRIMARY=${finalPrimary.label}`);
  if (!/^执行 3 项改名$/.test(finalPrimary.label)) {
    throw new Error(`primary label should show 3 ready renames, got ${finalPrimary.label}`);
  }
  await assertNoLegacyPreviewModal(page, "内联编辑后");

  // 8. Execute via primary button + ElMessageBox confirmation.
  await clickPrimary(page);
  const confirmDialog = await readMessageBox(page);
  console.log(`EXECUTE_CONFIRM_TITLE=${confirmDialog.title}`);
  console.log(`EXECUTE_CONFIRM_MESSAGE=${confirmDialog.message}`);
  console.log(`EXECUTE_CONFIRM_BUTTONS=${confirmDialog.buttons.join(" | ")}`);
  if (!confirmDialog.title.includes("确认执行改名")) {
    throw new Error(`unexpected confirm title: ${confirmDialog.title}`);
  }
  if (!confirmDialog.message.includes("将执行 3 项改名") || !confirmDialog.message.includes("执行后可撤销")) {
    throw new Error(`unexpected confirm message: ${confirmDialog.message}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-confirm.png") });
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const resultText = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已完成 3 项改名"),
    label: "执行完成后的结果横幅",
  });
  console.log(`RESULT_BANNER=${resultText}`);
  await page.locator(".empty-zone").waitFor({ state: "visible", timeout: 15000 });
  await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ state: "detached", timeout: 10000 });
  const rowsAfterExecute = await page.locator(PREVIEW_ROW_SELECTOR).count();
  console.log(`ROWS_AFTER_EXECUTE=${rowsAfterExecute}`);
  if (rowsAfterExecute !== 0) throw new Error("live list was not cleared after execution");
  await assertNoLegacyPreviewModal(page, "执行完成后");
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-done.png") });

  const expectedAfterExecute = [
    conflictTarget,
    suffixTarget,
    "手工改名.txt",
    `new-${plainName}`,
  ].sort();
  const filesAfterExecute = await listSandbox();
  console.log(`FILES_AFTER_EXECUTE=${filesAfterExecute.join(",")}`);
  if (JSON.stringify(filesAfterExecute) !== JSON.stringify(expectedAfterExecute)) {
    throw new Error(
      `files after execute unexpected:\n  actual:   ${filesAfterExecute.join(",")}\n  expected: ${expectedAfterExecute.join(",")}`,
    );
  }
  const editedBuffer = await readFile(path.join(sandbox, "手工改名.txt"));
  if (!editedBuffer.equals(originalBuffers.get(numB))) {
    throw new Error("inline-edited file content changed");
  }
  const suffixedBuffer = await readFile(path.join(sandbox, suffixTarget));
  if (!suffixedBuffer.equals(originalBuffers.get(numA))) {
    throw new Error("suffixed file content changed");
  }
  const plainBuffer = await readFile(path.join(sandbox, `new-${plainName}`));
  if (!plainBuffer.equals(originalBuffers.get(plainName))) {
    throw new Error("plain file content changed");
  }
  const conflictBuffer = await readFile(path.join(sandbox, conflictTarget), "utf8");
  if (conflictBuffer !== "conflict target") {
    throw new Error("pre-existing conflict target was unexpectedly modified");
  }

  // 9. Job record: the executed job is visible in the jobs page.
  jobsPage = await browser.newPage({ viewport: { width: 1600, height: 1000 }, deviceScaleFactor: 1 });
  attachErrors(jobsPage, "jobs");
  await jobsPage.goto(`${baseUrl}/#/jobs`, { waitUntil: "load", timeout: 60000 });
  await jobsPage.getByText("任务列表").waitFor({ timeout: 20000 });
  const jobRow = jobsPage.locator(".jobs-table .el-table__row").filter({ hasText: sandbox }).first();
  await jobRow.waitFor({ state: "visible", timeout: 20000 });
  const jobRowText = (await jobRow.innerText()).replace(/\s+/g, " ").trim();
  console.log(`JOB_ROW_TEXT=${jobRowText}`);
  if (!jobRowText.includes(sandbox)) throw new Error("job row does not reference the sandbox directory");
  await jobRow.click();
  await jobsPage.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  await jobsPage.getByText("逐项结果", { exact: true }).waitFor({ timeout: 15000 });
  await jobsPage.locator(".detail-table .el-table__row").first().waitFor({ timeout: 15000 });
  const detailRowCount = await jobsPage.locator(".detail-table .el-table__row").count();
  const drawerText = (await jobsPage.locator(".job-drawer").innerText()).replace(/\s+/g, " ").trim();
  console.log(`JOB_DETAIL_ROWS=${detailRowCount}`);
  console.log(`JOB_DETAIL_HAS_EDITED=${drawerText.includes("手工改名.txt")}`);
  console.log(`JOB_DETAIL_HAS_DIR=${drawerText.includes(sandbox)}`);
  if (detailRowCount !== 3) throw new Error(`job detail should list 3 items, got ${detailRowCount}`);
  if (!drawerText.includes("手工改名.txt")) throw new Error("job detail does not show the inline-edited name");
  if (!drawerText.includes(sandbox)) throw new Error("job detail does not show the source directory");
  if (!drawerText.includes("已执行") && !drawerText.includes("执行成功")) {
    throw new Error("job detail does not show the executed state");
  }
  await jobsPage.screenshot({ path: path.resolve(outputDir, "jz-live-jobs.png") });
  await jobsPage.locator(".drawer-head .icon-button").click();
  await jobsPage.locator(".job-drawer").waitFor({ state: "hidden", timeout: 10000 });

  // 10. Undo from the result banner; files return to their original names.
  await page.getByRole("button", { name: "撤销本次" }).click();
  const undoDialog = await readMessageBox(page);
  console.log(`UNDO_TITLE=${undoDialog.title}`);
  console.log(`UNDO_MESSAGE=${undoDialog.message}`);
  if (!undoDialog.title.includes("确认撤销")) throw new Error(`unexpected undo title: ${undoDialog.title}`);
  if (!undoDialog.message.includes("撤销会把本次已改名的项目恢复为原名")) {
    throw new Error(`unexpected undo message: ${undoDialog.message}`);
  }
  await page.screenshot({ path: path.resolve(outputDir, "jz-live-undo-confirm.png") });
  await page.locator(".el-message-box__btns .el-button--primary").click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  const undoBanner = await waitForResultBanner(page, {
    predicate: (text) => text.includes("已撤销任务"),
    label: "撤销完成后的结果横幅",
  });
  console.log(`UNDO_BANNER=${undoBanner}`);
  const restoredFiles = await listSandbox();
  console.log(`FILES_AFTER_UNDO=${restoredFiles.join(",")}`);
  const expectedRestored = [...originals, conflictTarget].sort();
  if (JSON.stringify(restoredFiles) !== JSON.stringify(expectedRestored)) {
    throw new Error(
      `files after undo unexpected:\n  actual:   ${restoredFiles.join(",")}\n  expected: ${expectedRestored.join(",")}`,
    );
  }
  for (const name of originals) {
    const restored = await readFile(path.join(sandbox, name));
    if (!restored.equals(originalBuffers.get(name))) {
      throw new Error(`restored file content mismatch: ${name}`);
    }
  }

  // 11. The job record now shows the undone state.
  await jobsPage.reload({ waitUntil: "load", timeout: 60000 });
  await jobsPage.getByText("任务列表").waitFor({ timeout: 20000 });
  const undoneRow = jobsPage.locator(".jobs-table .el-table__row").filter({ hasText: sandbox }).first();
  await undoneRow.waitFor({ state: "visible", timeout: 20000 });
  const undoneRowText = (await undoneRow.innerText()).replace(/\s+/g, " ").trim();
  console.log(`UNDONE_JOB_ROW=${undoneRowText}`);
  if (!undoneRowText.includes("已撤销")) {
    throw new Error(`job row should show 已撤销 after undo: ${undoneRowText}`);
  }
  await undoneRow.click();
  await jobsPage.locator(".job-drawer").waitFor({ state: "visible", timeout: 15000 });
  await jobsPage.getByText("逐项结果", { exact: true }).waitFor({ timeout: 15000 });
  await jobsPage.locator(".detail-table .el-table__row").first().waitFor({ timeout: 15000 });
  const undoneDrawerText = (await jobsPage.locator(".job-drawer").innerText()).replace(/\s+/g, " ").trim();
  if (!undoneDrawerText.includes("已撤销")) {
    throw new Error("undone job detail should show 已撤销");
  }
  await jobsPage.screenshot({ path: path.resolve(outputDir, "jz-live-undone.png") });
  await jobsPage.locator(".drawer-head .icon-button").click();
  await jobsPage.locator(".job-drawer").waitFor({ state: "hidden", timeout: 10000 });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_LIVE_PREVIEW_PASS=yes");
} finally {
  if (jobsPage) await jobsPage.close().catch(() => {});
  await browser.close();
  await rm(sandbox, { recursive: true, force: true });
}
