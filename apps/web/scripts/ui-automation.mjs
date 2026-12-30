// /automation route, left-nav entry, empty states, i18n and compact rail
// coverage at 1600x1000 / 1366x768 / 1120x800.
//
// Usage: node apps/web/scripts/ui-automation.mjs [baseUrl] [outputDir]
// Without baseUrl an isolated Hub is started (requires RENAMEHUB_WEB_ROOT).
import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { ensureHub, EDGE_PATH } from "./ui-hub.mjs";
import { normalizeText } from "./ui-preview.mjs";

const baseUrlArg = process.argv[2] || "";
const outputDir = process.argv[3] || "artifacts/ui";
await mkdir(outputDir, { recursive: true });
const { baseUrl, stop } = await ensureHub(baseUrlArg);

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

async function readLayout(label) {
  const metrics = await page.evaluate(() => {
    const rail = document.querySelector(".tool-rail");
    const railItems = rail ? Array.from(rail.querySelectorAll(".rail-item")) : [];
    const last = railItems[railItems.length - 1] ?? null;
    const railRect = rail?.getBoundingClientRect() ?? null;
    const lastRect = last?.getBoundingClientRect() ?? null;
    const box = (selector) => {
      const node = document.querySelector(selector);
      if (!node) return null;
      const rect = node.getBoundingClientRect();
      return { left: Math.round(rect.left), right: Math.round(rect.right), width: Math.round(rect.width) };
    };
    const before = {
      scrollTop: rail?.scrollTop ?? 0,
      scrollHeight: rail?.scrollHeight ?? 0,
      clientHeight: rail?.clientHeight ?? 0,
      overflowY: rail ? getComputedStyle(rail).overflowY : "",
      lastBottom: lastRect ? Math.round(lastRect.bottom) : null,
      railBottom: railRect ? Math.round(railRect.bottom) : null,
    };
    if (rail) rail.scrollTop = rail.scrollHeight;
    const after = {
      scrollTop: rail?.scrollTop ?? 0,
      lastBottom: lastRect ? Math.round(lastRect.bottom) : null,
      railBottom: railRect ? Math.round(railRect.bottom) : null,
    };
    if (rail) rail.scrollTop = 0;
    return {
      innerWidth: window.innerWidth,
      innerHeight: window.innerHeight,
      scrollWidth: document.documentElement.scrollWidth,
      scrollHeight: document.documentElement.scrollHeight,
      rail: { ...before, afterScroll: after, itemCount: railItems.length },
      page: box(".automation-page"),
      card: box(".automation-card"),
      statGrid: box(".stat-grid"),
      subpageHead: box(".subpage-head"),
      activeNav: Array.from(document.querySelectorAll(".rail-item.router-link-exact-active")).map(
        (node) => (node.textContent ?? "").replace(/\s+/g, " ").trim(),
      ),
    };
  });
  console.log(`AUTOMATION_LAYOUT_${label}=${JSON.stringify(metrics)}`);
  if (metrics.scrollWidth > metrics.innerWidth + 1) {
    throw new Error(`${label}: horizontal overflow ${metrics.scrollWidth} > ${metrics.innerWidth}`);
  }
  for (const key of ["page", "card", "statGrid", "subpageHead"]) {
    const box = metrics[key];
    if (box && (box.left < -1 || box.right > metrics.innerWidth + 1)) {
      throw new Error(`${label}: ${key} exceeds viewport: ${JSON.stringify(box)}`);
    }
  }
  if (metrics.rail.itemCount < 14) {
    throw new Error(`${label}: expected at least 14 rail items, got ${metrics.rail.itemCount}`);
  }
  if (metrics.rail.scrollHeight > metrics.rail.clientHeight + 1) {
    if (!["auto", "scroll"].includes(metrics.rail.overflowY)) {
      throw new Error(`${label}: rail overflows but is not scrollable (${metrics.rail.overflowY})`);
    }
    if (metrics.rail.afterScroll.lastBottom > metrics.rail.railBottom + 1) {
      throw new Error(`${label}: last rail item is not reachable by scrolling`);
    }
  } else if (metrics.rail.lastBottom > metrics.rail.railBottom + 1) {
    throw new Error(`${label}: last rail item is clipped`);
  }
  return metrics;
}

async function waitForAutomationReady() {
  await page.locator(".automation-page").waitFor({ state: "visible", timeout: 30000 });
  await page.locator(".automation-card").waitFor({ state: "visible", timeout: 30000 });
  // Wait for the initial status/config load to settle.
  await page.waitForTimeout(700);
}

try {
  await page.goto(`${baseUrl}/#/automation`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await waitForAutomationReady();

  const hash = await page.evaluate(() => window.location.hash);
  console.log(`AUTOMATION_HASH=${hash}`);
  if (!hash.startsWith("#/automation")) {
    throw new Error(`/automation was redirected to ${hash}`);
  }

  const heading = normalizeText(await page.locator(".subpage-head h1").innerText());
  const subtitle = normalizeText(await page.locator(".subpage-head p").innerText());
  console.log(`AUTOMATION_HEADING=${heading} | ${subtitle}`);
  if (heading !== "自动化") throw new Error(`unexpected automation heading: ${heading}`);
  if (!subtitle.includes("定时任务") || !subtitle.includes("Webhook")) {
    throw new Error(`unexpected automation subtitle: ${subtitle}`);
  }

  const navLabels = await page
    .locator(".rail-item .rail-label")
    .evaluateAll((nodes) => nodes.map((node) => node.textContent.trim()));
  console.log(`AUTOMATION_NAV=${navLabels.join(" | ")}`);
  for (const label of ["文件重命名", "文件夹重命名", "文件+文件夹", "收集最新版本", "展平整理", "批量移动/复制", "自动化", "任务记录", "设置"]) {
    if (!navLabels.includes(label)) throw new Error(`left nav missing existing/new label: ${label}`);
  }
  const active = await page.locator(".rail-item.router-link-exact-active").allInnerTexts();
  const activeText = active.map(normalizeText).join(" | ");
  console.log(`AUTOMATION_ACTIVE_NAV=${activeText}`);
  if (!activeText.includes("自动化")) throw new Error(`automation nav is not active: ${activeText}`);

  // Empty states on a fresh data directory.
  await page.getByText("还没有定时任务").waitFor({ timeout: 20000 });
  await page.getByText("新建定时任务").first().waitFor({ timeout: 10000 });
  const tabTexts = await page.locator(".filter-tab").allInnerTexts();
  console.log(`AUTOMATION_TABS=${tabTexts.map(normalizeText).join(" | ")}`);
  for (const tab of ["定时任务", "目录监视", "Webhook", "事件记录"]) {
    if (!tabTexts.some((text) => text.includes(tab))) throw new Error(`automation tab missing: ${tab}`);
  }
  const emptyStates = {};
  emptyStates.tasks = normalizeText(await page.locator(".automation-empty").first().innerText());
  await page.locator(".filter-tab").filter({ hasText: "目录监视" }).click();
  await page.getByText("还没有目录监视").waitFor({ timeout: 15000 });
  emptyStates.watches = normalizeText(await page.locator(".automation-empty").first().innerText());
  await page.locator(".filter-tab").filter({ hasText: "Webhook" }).click();
  await page.getByText("还没有 Webhook").waitFor({ timeout: 15000 });
  emptyStates.webhooks = normalizeText(await page.locator(".automation-empty").first().innerText());
  await page.locator(".filter-tab").filter({ hasText: "事件记录" }).click();
  await page.getByText("还没有自动化事件").waitFor({ timeout: 15000 });
  emptyStates.events = normalizeText(await page.locator(".automation-empty").first().innerText());
  console.log(`AUTOMATION_EMPTY=${JSON.stringify(emptyStates)}`);
  for (const [key, text] of Object.entries(emptyStates)) {
    if (!text || text.length < 10) throw new Error(`automation empty state ${key} missing content`);
  }
  await page.locator(".filter-tab").filter({ hasText: "定时任务" }).click();
  await page.getByText("还没有定时任务").waitFor({ timeout: 15000 });
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-empty.png") });

  // Layout + compact/scrollable rail at all target viewports.
  for (const [width, height] of [
    [1600, 1000],
    [1366, 768],
    [1120, 800],
  ]) {
    await page.setViewportSize({ width, height });
    await page.waitForTimeout(450);
    await readLayout(`${width}x${height}`);
    if (width === 1366) {
      await page.screenshot({ path: path.resolve(outputDir, "jz-automation-1366.png") });
    }
  }
  await page.setViewportSize({ width: 1600, height: 1000 });
  await page.waitForTimeout(350);

  // Clicking the nav entry from another page navigates to /automation.
  await page.goto(`${baseUrl}/#/files`, { waitUntil: "load", timeout: 60000 });
  await page.locator(".tool-rail").waitFor({ timeout: 20000 });
  await page.locator(".rail-item").filter({ hasText: "自动化" }).click();
  await page.locator(".automation-page").waitFor({ state: "visible", timeout: 20000 });
  const clickedHash = await page.evaluate(() => window.location.hash);
  console.log(`AUTOMATION_CLICK_HASH=${clickedHash}`);
  if (!clickedHash.startsWith("#/automation")) throw new Error(`nav click did not reach /automation: ${clickedHash}`);

  // English i18n for the nav, subpage heading and the full AutomationView body.
  await page.evaluate(() => localStorage.setItem("renamehub.locale", "en"));
  await page.reload({ waitUntil: "load", timeout: 60000 });
  await waitForAutomationReady();
  const enHeading = normalizeText(await page.locator(".subpage-head h1").innerText());
  const enSubtitle = normalizeText(await page.locator(".subpage-head p").innerText());
  const enNav = await page
    .locator(".rail-item .rail-label")
    .evaluateAll((nodes) => nodes.map((node) => node.textContent.trim()));
  console.log(`AUTOMATION_EN_HEADING=${enHeading} | ${enSubtitle}`);
  console.log(`AUTOMATION_EN_NAV=${enNav.join(" | ")}`);
  if (enHeading !== "Automation") throw new Error(`English automation heading unexpected: ${enHeading}`);
  if (enSubtitle !== "Scheduled tasks, directory watch and webhooks") {
    throw new Error(`English automation subtitle unexpected: ${enSubtitle}`);
  }
  if (!enNav.includes("Automation")) throw new Error("English nav entry 'Automation' missing");
  if (!enNav.includes("File Rename") || !enNav.includes("Job History") || !enNav.includes("Settings")) {
    throw new Error(`existing English nav labels changed: ${enNav.join(" | ")}`);
  }
  const enTabs = (await page.locator(".filter-tab").allInnerTexts()).map(normalizeText);
  console.log(`AUTOMATION_EN_TABS=${enTabs.join(" | ")}`);
  for (const tab of ["Scheduled tasks", "Directory watch", "Webhook", "Event log"]) {
    if (!enTabs.some((text) => text.startsWith(tab))) {
      throw new Error(`English automation tab missing: ${tab} (${enTabs.join(" | ")})`);
    }
  }
  const enStatLabels = (await page.locator(".stat-label").allInnerTexts()).map(normalizeText);
  console.log(`AUTOMATION_EN_STATS=${enStatLabels.join(" | ")}`);
  if (enStatLabels.join("|") !== "Runtime status|Scheduled tasks|Directory watch|Webhook") {
    throw new Error(`English automation stat labels unexpected: ${enStatLabels.join(" | ")}`);
  }
  await page.getByText("No scheduled tasks yet").waitFor({ timeout: 15000 });
  await page.getByRole("button", { name: "New scheduled task" }).first().waitFor({ timeout: 10000 });
  await page.locator(".filter-tab").filter({ hasText: "Directory watch" }).click();
  await page.getByText("No directory watches yet").waitFor({ timeout: 15000 });
  await page.locator(".filter-tab").filter({ hasText: "Webhook" }).click();
  await page.getByText("No Webhooks yet").waitFor({ timeout: 15000 });
  await page.locator(".filter-tab").filter({ hasText: "Event log" }).click();
  await page.getByText("No automation events yet").waitFor({ timeout: 15000 });
  await page.locator(".filter-tab").filter({ hasText: "Scheduled tasks" }).click();
  await page.getByText("No scheduled tasks yet").waitFor({ timeout: 15000 });
  await page.screenshot({ path: path.resolve(outputDir, "jz-automation-en.png") });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors.");
  console.log("UI_AUTOMATION_PASS=yes");
} finally {
  await browser.close();
  await stop();
}
