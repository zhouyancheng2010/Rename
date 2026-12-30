// Shared helpers for the ToolWorkbench inline live preview.
// The preview no longer opens a modal: rows live in `.live-table` inside the
// main window next to a `.live-bar` summary, and changes refresh automatically.

export const PREVIEW_ROW_SELECTOR = ".live-table .preview-row:not(.is-head)";
export const PRIMARY_BUTTON_SELECTOR = ".center-actions .el-button--primary";
export const LIVE_TABLE_SELECTOR = ".live-table";
// Mirrors VIRTUAL_ROW_HEIGHT in ToolWorkbench.vue; the live table renders a
// fixed-height windowed list, so scrolling can target a logical row number.
export const VIRTUAL_ROW_HEIGHT = 64;

export function normalizeText(value) {
  return String(value ?? "").replace(/\s+/g, " ").trim();
}

export function formatPreviewRows(rows) {
  return rows
    .map((row) => {
      const reason = row.reason ? `:${row.reason}` : "";
      return `${row.oldName} -> ${row.newName} [${row.status}${reason}]`;
    })
    .join(" || ");
}

export function findRow(rows, oldName, label = "实时预览") {
  const row = rows.find((item) => item.oldName === oldName);
  if (!row) {
    throw new Error(`${label} 中找不到原名为 ${oldName} 的行: ${formatPreviewRows(rows)}`);
  }
  return row;
}

export function expectRow(rows, oldName, expected, label = "实时预览") {
  const row = findRow(rows, oldName, label);
  if (expected.newName !== undefined && row.newName !== expected.newName) {
    throw new Error(
      `${label} 中 ${oldName} 的新名称应为 ${expected.newName}，实际为 ${row.newName}`,
    );
  }
  if (expected.status !== undefined && row.status !== expected.status) {
    throw new Error(`${label} 中 ${oldName} 的状态应为 ${expected.status}，实际为 ${row.status}`);
  }
  if (expected.reasonIncludes !== undefined && !row.reason.includes(expected.reasonIncludes)) {
    throw new Error(
      `${label} 中 ${oldName} 的原因应包含 ${expected.reasonIncludes}，实际为 ${row.reason || "（空）"}`,
    );
  }
  if (expected.editable !== undefined && row.editable !== expected.editable) {
    throw new Error(`${label} 中 ${oldName} 的可编辑状态应为 ${expected.editable}`);
  }
  return row;
}

// Reads all live preview rows, including the inline editable new-name inputs.
export async function readPreviewRows(page) {
  return page.locator(PREVIEW_ROW_SELECTOR).evaluateAll((rows) =>
    rows.map((row, index) => {
      const oldName = row.querySelector(".col-old .name-text")?.textContent?.trim() ?? "";
      const oldPath = row.querySelector(".col-old .name-sub")?.textContent?.trim() ?? "";
      const input = row.querySelector(".preview-name-input input");
      const newName = input
        ? input.value
        : row.querySelector(".col-new .new-text")?.textContent?.trim() ?? "";
      const statusNode = row.querySelector(".col-status .status-tag");
      const status = statusNode?.textContent?.trim() ?? "";
      const statusClass = typeof statusNode?.className === "string" ? statusNode.className : "";
      const reason = row.querySelector(".col-status .status-reason")?.textContent?.trim() ?? "";
      const rowNumber = Number(row.getAttribute("data-row-number") || index + 1);
      return {
        index,
        rowNumber,
        oldName,
        oldPath,
        newName,
        status,
        statusClass,
        reason,
        editable: Boolean(input),
        hasInput: Boolean(input),
        rowClass: typeof row.className === "string" ? row.className : "",
      };
    }),
  );
}

// Reads the virtualized live-table window: how many row nodes are mounted,
// which logical rows they represent and the scroll geometry. Works for both
// the small-list case (every row is mounted) and 10k-row lists (only a window).
export async function readVirtualStats(page) {
  return page.evaluate(() => {
    const table = document.querySelector(".live-table");
    if (!table) return null;
    const rows = Array.from(table.querySelectorAll(".preview-row:not(.is-head)"));
    const numbers = rows
      .map((row) => Number(row.getAttribute("data-row-number") || 0))
      .filter((value) => value > 0);
    const header = table.querySelector(".is-head.live-row");
    const spacer = table.querySelector(".virtual-spacer");
    return {
      rendered: rows.length,
      firstRowNumber: numbers[0] ?? null,
      lastRowNumber: numbers[numbers.length - 1] ?? null,
      scrollTop: table.scrollTop,
      scrollHeight: table.scrollHeight,
      clientHeight: table.clientHeight,
      headerHeight: header ? header.offsetHeight : null,
      spacerHeight: spacer ? Math.round(spacer.getBoundingClientRect().height) : 0,
      windowTransform: table.querySelector(".virtual-window")?.style.transform ?? "",
    };
  });
}

// Scrolls the windowed live table so a logical 1-based row number is in view
// and waits for its DOM node to be mounted/visible.
export async function scrollLiveTableToRow(page, rowNumber, { settle = 140 } = {}) {
  await page.evaluate(
    ({ rowNumber: target, rowHeight }) => {
      const table = document.querySelector(".live-table");
      if (!table) throw new Error("live table not found");
      table.scrollTop = Math.max(0, (target - 1) * rowHeight);
    },
    { rowNumber, rowHeight: VIRTUAL_ROW_HEIGHT },
  );
  await page.waitForTimeout(settle);
  await page
    .locator(`.live-table .preview-row[data-row-number="${rowNumber}"]`)
    .first()
    .waitFor({ state: "visible", timeout: 15000 });
}

// Fills the inline new-name input for a logical row number (virtual-list safe).
export async function fillInlineNameAtRow(page, rowNumber, value) {
  const input = page
    .locator(`.live-table .preview-row[data-row-number="${rowNumber}"] .preview-name-input input`)
    .first();
  await input.waitFor({ state: "visible", timeout: 15000 });
  await input.fill(value);
  await input.press("Tab");
}

// Polls the live summary until `predicate(state)` holds and the preview has
// settled. Useful for large lists where checking every row node is impractical.
export async function waitForLiveSummary(page, predicate, { timeout = 30000, label = "实时预览摘要" } = {}) {
  const started = Date.now();
  let last = "";
  while (Date.now() - started < timeout) {
    const state = await readLiveState(page);
    last = state.summary;
    if (state.visible && !state.loading && predicate(state)) {
      return state;
    }
    await page.waitForTimeout(120);
  }
  throw new Error(`等待${label}超时(${timeout}ms): summary=${JSON.stringify(last)}`);
}

export async function readLiveState(page) {
  return page.evaluate(() => {
    const bar = document.querySelector(".live-bar");
    const legacy = {
      previewModal: document.querySelectorAll(".preview-modal").length,
      previewTable: document.querySelectorAll(".preview-table").length,
      legacyModalClose: document.querySelectorAll(".preview-modal .modal-close").length,
    };
    if (!bar) {
      return {
        visible: false,
        loading: false,
        summary: "",
        rules: "",
        hint: "",
        error: "",
        pills: [],
        legacy,
      };
    }
    const text = (selector) =>
      (bar.querySelector(selector)?.textContent ?? "").replace(/\s+/g, " ").trim();
    const loading =
      bar.classList.contains("is-loading") || Boolean(bar.querySelector(".live-loading"));
    return {
      visible: true,
      loading,
      summary: text(".preview-summary"),
      rules: text(".preview-rules"),
      hint: text(".live-hint"),
      error: text(".live-error"),
      pills: Array.from(bar.querySelectorAll(".preview-summary .summary-pill")).map((node) => ({
        text: (node.textContent ?? "").replace(/\s+/g, " ").trim(),
        className: typeof node.className === "string" ? node.className : "",
      })),
      legacy,
    };
  });
}

export async function readPrimaryState(page) {
  const button = page.locator(PRIMARY_BUTTON_SELECTOR).first();
  if ((await button.count()) === 0) {
    return { found: false, label: "", disabled: true };
  }
  return {
    found: true,
    label: normalizeText(await button.innerText()),
    disabled: await button.isDisabled(),
  };
}

export async function clickPrimary(page) {
  const button = page.locator(PRIMARY_BUTTON_SELECTOR).first();
  await button.waitFor({ state: "visible", timeout: 10000 });
  const state = await readPrimaryState(page);
  await button.click();
  return state;
}

// Polls the live preview until `predicate(rows, state)` holds and the preview
// is no longer loading. Handles the 240 ms input debounce plus async planning.
export async function waitForLiveRows(
  page,
  predicate,
  { timeout = 20000, label = "实时预览", settle = 180 } = {},
) {
  const started = Date.now();
  let last = { rows: [], state: null, loading: true };
  while (Date.now() - started < timeout) {
    const state = await readLiveState(page);
    if (state.visible && !state.loading) {
      const rows = await readPreviewRows(page);
      last = { rows, state, loading: false };
      if (predicate(rows, state)) {
        if (settle <= 0) return rows;
        await page.waitForTimeout(settle);
        const recheckState = await readLiveState(page);
        const recheckRows = await readPreviewRows(page);
        if (!recheckState.loading && predicate(recheckRows, recheckState)) {
          return recheckRows;
        }
      }
    } else {
      last = { rows: [], state, loading: state.loading };
    }
    await page.waitForTimeout(120);
  }
  throw new Error(
    `等待${label}超时(${timeout}ms): loading=${last.loading} ` +
      `summary=${JSON.stringify(last.state?.summary ?? "")} ` +
      `rows=${formatPreviewRows(last.rows)}`,
  );
}

// Waits for the live bar to appear and finish computing, then returns rows.
export async function waitForLivePreview(
  page,
  { timeout = 20000, label = "实时预览", settle = 420, predicate = null } = {},
) {
  await page.locator(".live-bar").waitFor({ state: "visible", timeout });
  if (predicate) {
    return waitForLiveRows(page, predicate, { timeout, label, settle: 180 });
  }
  // Let the debounce fire once before accepting the settled state.
  await page.waitForTimeout(settle);
  return waitForLiveRows(page, () => true, { timeout, label, settle: 180 });
}

export async function assertNoLegacyPreviewModal(page, label = "当前页面") {
  const state = await readLiveState(page);
  const counts = state.legacy;
  if (counts.previewModal || counts.previewTable || counts.legacyModalClose) {
    throw new Error(
      `${label} 仍存在旧预览弹窗节点: modal=${counts.previewModal} table=${counts.previewTable} close=${counts.legacyModalClose}`,
    );
  }
  return counts;
}

export async function openWorkbenchFiles(page, baseUrl, dir, { reload = false } = {}) {
  const url = `${baseUrl}/#/files?path=${encodeURIComponent(dir)}`;
  const waitLoaded = async () => {
    await page.locator(".live-bar").waitFor({ state: "visible", timeout: 30000 });
    await page.locator(PREVIEW_ROW_SELECTOR).first().waitFor({ timeout: 30000 });
  };
  await page.goto(url, { waitUntil: "load", timeout: 60000 });
  if (reload) {
    await page.reload({ waitUntil: "load", timeout: 60000 });
  }
  try {
    await waitLoaded();
  } catch (error) {
    // A stale/partially cached SPA shell can occasionally blank the first load
    // (e.g. old asset hashes 404 after a rebuild); one reload recovers it.
    console.log(`OPEN_WORKBENCH_RETRY=${dir}`);
    await page.reload({ waitUntil: "load", timeout: 60000 });
    await waitLoaded();
  }
  await waitForLivePreview(page, { label: "加载文件后的实时预览" });
}

export async function readMessageBox(page) {
  const box = page.locator(".el-message-box");
  await box.waitFor({ state: "visible", timeout: 10000 });
  return {
    title: normalizeText(await box.locator(".el-message-box__title").innerText()),
    message: normalizeText(await box.locator(".el-message-box__message").innerText()),
    buttons: (await box.locator(".el-message-box__btns button").allInnerTexts()).map(normalizeText),
  };
}

// Reads the confirm dialog (optionally asserting its copy) and clicks either
// the primary button or a button with an explicit label. Returns dialog info.
export async function confirmMessageBox(page, { buttonText = "", expectTitle = "", expectMessage = "" } = {}) {
  const info = await readMessageBox(page);
  if (expectTitle && !info.title.includes(expectTitle)) {
    throw new Error(`确认框标题应包含「${expectTitle}」，实际为「${info.title}」`);
  }
  if (expectMessage && !info.message.includes(expectMessage)) {
    throw new Error(`确认框内容应包含「${expectMessage}」，实际为「${info.message}」`);
  }
  const box = page.locator(".el-message-box");
  const button = buttonText
    ? box.locator(".el-message-box__btns button").filter({ hasText: buttonText }).first()
    : box.locator(".el-message-box__btns .el-button--primary").first();
  await button.click();
  await page.locator(".el-message-box").waitFor({ state: "hidden", timeout: 10000 });
  return info;
}

export async function waitForResultBanner(
  page,
  { predicate = null, timeout = 20000, label = "执行结果横幅" } = {},
) {
  const banner = page.locator(".result-banner").first();
  await banner.waitFor({ state: "visible", timeout });
  const started = Date.now();
  let lastText = "";
  while (Date.now() - started < timeout) {
    lastText = normalizeText(await banner.innerText());
    if (!predicate || predicate(lastText)) {
      return lastText;
    }
    await page.waitForTimeout(150);
  }
  throw new Error(`等待${label}超时(${timeout}ms): 实际为「${lastText}」`);
}

export async function waitForElMessage(page, text, { timeout = 8000, hide = true } = {}) {
  const message = page.locator(".el-message").filter({ hasText: text }).first();
  await message.waitFor({ state: "visible", timeout });
  if (hide) {
    await message.waitFor({ state: "hidden", timeout: Math.max(timeout, 8000) });
  }
  return message;
}

// Fills the inline new-name input of the row whose old name matches.
export async function fillInlineName(page, oldName, value) {
  const rows = await readPreviewRows(page);
  const index = rows.findIndex((row) => row.oldName === oldName);
  if (index < 0) {
    throw new Error(`内联改名找不到原名为 ${oldName} 的行: ${formatPreviewRows(rows)}`);
  }
  const input = page.locator(`${PREVIEW_ROW_SELECTOR} .preview-name-input input`).nth(index);
  await input.fill(value);
  await input.press("Tab");
}

export async function checkNoHorizontalOverflow(page, label) {
  const metrics = await page.evaluate(() => {
    const rect = (selector) => {
      const node = document.querySelector(selector);
      if (!node) return null;
      const box = node.getBoundingClientRect();
      return { left: Math.round(box.left), right: Math.round(box.right), width: Math.round(box.width) };
    };
    const internal = {};
    for (const selector of [".live-table", ".live-bar", ".preview-rules", ".tool-center", ".tool-panel"]) {
      const node = document.querySelector(selector);
      if (node) {
        internal[selector] = {
          scrollWidth: node.scrollWidth,
          clientWidth: node.clientWidth,
        };
      }
    }
    return {
      scrollWidth: document.documentElement.scrollWidth,
      innerWidth: window.innerWidth,
      liveBar: rect(".live-bar"),
      liveTable: rect(".live-table"),
      panel: rect(".tool-panel"),
      internal,
    };
  });
  if (metrics.scrollWidth > metrics.innerWidth + 1) {
    throw new Error(`${label} 存在横向溢出: ${metrics.scrollWidth} > ${metrics.innerWidth}`);
  }
  for (const key of ["liveBar", "liveTable", "panel"]) {
    const box = metrics[key];
    if (box && (box.left < -1 || box.right > metrics.innerWidth + 1)) {
      throw new Error(
        `${label} 的 ${key} 超出视口: left=${box.left} right=${box.right} viewport=${metrics.innerWidth}`,
      );
    }
  }
  for (const [selector, info] of Object.entries(metrics.internal)) {
    if (info.clientWidth > 0 && info.scrollWidth > info.clientWidth + 1) {
      throw new Error(
        `${label} 的 ${selector} 内部存在横向溢出: ${info.scrollWidth} > ${info.clientWidth}`,
      );
    }
  }
  return metrics;
}
