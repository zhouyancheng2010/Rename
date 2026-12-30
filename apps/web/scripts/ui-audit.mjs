import { chromium } from "playwright-core";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const baseUrl = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const demoPath = process.argv[3] || "D:\\ProgramData\\RenameHub\\demo";

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});

const errors = [];
const routes = [
  { name: "files", url: `${baseUrl}/#/files?path=${encodeURIComponent(demoPath)}` },
  { name: "folders", url: `${baseUrl}/#/folders` },
  { name: "mixed", url: `${baseUrl}/#/mixed` },
  { name: "time-files", url: `${baseUrl}/#/time/files` },
  { name: "extract-files", url: `${baseUrl}/#/extract/files` },
  { name: "mkdir", url: `${baseUrl}/#/mkdir` },
  { name: "collect", url: `${baseUrl}/#/collect` },
  { name: "flatten", url: `${baseUrl}/#/flatten` },
  { name: "move-copy", url: `${baseUrl}/#/move-copy` },
  { name: "automation", url: `${baseUrl}/#/automation` },
  { name: "jobs", url: `${baseUrl}/#/jobs` },
  { name: "templates-tab", url: `${baseUrl}/#/files?templates=1` },
];
const viewports = [
  { width: 1600, height: 1000 },
  { width: 1366, height: 768 },
  { width: 1120, height: 800 },
];

let failed = false;
for (const viewport of viewports) {
  const page = await browser.newPage({ viewport, deviceScaleFactor: 1 });
  page.on("pageerror", (error) => errors.push(`${viewport.width}: ${error.message}`));
  page.on("console", (message) => {
    if (message.type() === "error") errors.push(`${viewport.width}: ${message.text()}`);
  });
  for (const route of routes) {
    await page.goto(route.url, { waitUntil: "load", timeout: 60000 });
    await page.locator(".tool-rail").waitFor({ timeout: 20000 });
    if (route.name === "files") {
      await page.locator(".live-bar").waitFor({ state: "visible", timeout: 20000 });
      await page.locator(".live-table .preview-row:not(.is-head)").first().waitFor({ timeout: 20000 });
      await page.waitForFunction(
        () => {
          const bar = document.querySelector(".live-bar");
          return Boolean(bar) && !bar.classList.contains("is-loading") && !bar.querySelector(".live-loading");
        },
        null,
        { timeout: 20000 },
      );
    } else if (route.name === "templates-tab") {
      await page.locator(".template-item").first().waitFor({ timeout: 20000 });
    } else if (route.name === "jobs") {
      await page.getByText("任务列表").waitFor({ timeout: 20000 });
    } else if (route.name === "automation") {
      await page.locator(".automation-page").waitFor({ timeout: 20000 });
      await page.locator(".automation-card").waitFor({ timeout: 20000 });
      await page.waitForTimeout(700);
    } else {
      await page.locator(".tool-panel").waitFor({ timeout: 20000 });
      await page.waitForTimeout(300);
    }
    await page.waitForTimeout(500);
    const metrics = await page.evaluate(() => {
      const rail = document.querySelector(".tool-rail");
      const topbar = document.querySelector(".app-topbar");
      const cards = Array.from(
        document.querySelectorAll(".tool-center, .tool-panel, .rh-card, .stat-card"),
      ).map((el) => {
        const rect = el.getBoundingClientRect();
        return {
          cls: el.className,
          width: Math.round(rect.width),
          height: Math.round(rect.height),
        };
      });
      const box = (selector) => {
        const el = document.querySelector(selector);
        if (!el) return null;
        const rect = el.getBoundingClientRect();
        return { left: Math.round(rect.left), right: Math.round(rect.right), width: Math.round(rect.width) };
      };
      const overflowX = Array.from(document.querySelectorAll("body *"))
        .filter((el) => {
          const style = getComputedStyle(el);
          if (style.position === "fixed" || style.position === "absolute") return false;
          if (style.visibility === "hidden" || style.display === "none") return false;
          const rect = el.getBoundingClientRect();
          if (rect.width === 0 || rect.height === 0) return false;
          // Elements inside a scroll container are expected to exceed the viewport.
          let parent = el.parentElement;
          while (parent && parent !== document.body) {
            const parentStyle = getComputedStyle(parent);
            if (
              parentStyle.overflowX === "auto" ||
              parentStyle.overflowX === "scroll" ||
              parentStyle.overflowX === "hidden"
            ) {
              return false;
            }
            parent = parent.parentElement;
          }
          return rect.right > window.innerWidth + 1;
        })
        .slice(0, 8)
        .map((el) => ({
          tag: el.tagName,
          cls: typeof el.className === "string" ? el.className.slice(0, 80) : "",
          right: Math.round(el.getBoundingClientRect().right),
        }));
      return {
        innerWidth: window.innerWidth,
        scrollWidth: document.documentElement.scrollWidth,
        railWidth: rail ? Math.round(rail.getBoundingClientRect().width) : null,
        topbarHeight: topbar ? Math.round(topbar.getBoundingClientRect().height) : null,
        cards,
        overflowX,
        dark: document.documentElement.classList.contains("dark"),
        accent: getComputedStyle(document.documentElement).getPropertyValue("--rh-accent").trim(),
        liveBar: box(".live-bar"),
        liveTable: box(".live-table"),
        panel: box(".tool-panel"),
        previewRows: document.querySelectorAll(".live-table .preview-row:not(.is-head)").length,
        templates: document.querySelectorAll(".template-item").length,
        templateActive: Boolean(document.querySelector(".template-active")),
        legacyPreviewModal: document.querySelectorAll(".preview-modal").length,
        legacyPreviewTable: document.querySelectorAll(".preview-table").length,
        modalCloseButtons: document.querySelectorAll(".modal-close").length,
      };
    });
    const overflow = metrics.scrollWidth > metrics.innerWidth + 1;
    if (overflow || metrics.overflowX.length > 0) failed = true;
    console.log(
      `[${viewport.width}x${viewport.height}] ${route.name} ` +
        `scroll=${metrics.scrollWidth}/${metrics.innerWidth} rail=${metrics.railWidth} topbar=${metrics.topbarHeight} ` +
        `cards=${metrics.cards.length} overflow=${overflow} pageOverflow=${metrics.overflowX.length} ` +
        `liveRows=${metrics.previewRows} templates=${metrics.templates} ` +
        `liveBar=${metrics.liveBar ? metrics.liveBar.right : "-"} liveTable=${metrics.liveTable ? metrics.liveTable.right : "-"} ` +
        `panel=${metrics.panel ? metrics.panel.right : "-"} legacyModal=${metrics.legacyPreviewModal}`,
    );
    if (metrics.accent.toLowerCase() !== "#2563eb") {
      failed = true;
      console.log(`  accent: expected blue #2563eb, got ${metrics.accent}`);
    }
    if (metrics.legacyPreviewModal || metrics.legacyPreviewTable) {
      failed = true;
      console.log(
        `  legacy preview modal still present: modal=${metrics.legacyPreviewModal} table=${metrics.legacyPreviewTable}`,
      );
    }
    for (const key of ["liveBar", "liveTable", "panel"]) {
      const current = metrics[key];
      if (current && current.right > metrics.innerWidth + 1) {
        failed = true;
        console.log(`  ${key} overflows viewport: right=${current.right} viewport=${metrics.innerWidth}`);
      }
    }
    if (route.name === "files") {
      if (metrics.previewRows === 0) {
        failed = true;
        console.log("  files route: live preview rows missing");
      }
      if (!metrics.liveBar) {
        failed = true;
        console.log("  files route: live bar missing");
      }
    }
    if (route.name === "templates-tab") {
      if (metrics.templates === 0) {
        failed = true;
        console.log("  templates-tab: template cards missing");
      }
    }
    if (metrics.overflowX.length > 0) {
      for (const item of metrics.overflowX) {
        console.log(`  overflow: ${item.tag}.${item.cls} right=${item.right}`);
      }
    }
    if (route.name === "files") {
      console.log(`  layout: ${metrics.cards.map((c) => `${c.width}x${c.height}`).join(", ")}`);
    }
  }
  await page.close();
}

console.log(`PAGE_ERRORS=${errors.length}`);
for (const error of errors) console.log(error);
if (errors.length > 0) failed = true;
await browser.close();
console.log(failed ? "AUDIT_FAILED" : "AUDIT_OK");
process.exit(failed ? 1 : 0);
