import { chromium } from "playwright-core";
import path from "node:path";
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
  { name: "dashboard", url: `${baseUrl}/#/` },
  { name: "workbench", url: `${baseUrl}/#/workbench?path=${encodeURIComponent(demoPath)}` },
  { name: "jobs", url: `${baseUrl}/#/jobs` },
  { name: "templates", url: `${baseUrl}/#/templates` },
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
    await page.waitForTimeout(500);
    const metrics = await page.evaluate(() => {
      const sidebar = document.querySelector(".sidebar");
      const topbar = document.querySelector(".topbar");
      const pageEl = document.querySelector(".page");
      const cards = Array.from(document.querySelectorAll(".rh-card, .stat-card")).map((el) => {
        const rect = el.getBoundingClientRect();
        return {
          cls: el.className,
          width: Math.round(rect.width),
          height: Math.round(rect.height),
          left: Math.round(rect.left),
          right: Math.round(rect.right),
        };
      });
      const overflowX = Array.from(document.querySelectorAll("body *"))
        .filter((el) => {
          const style = getComputedStyle(el);
          if (style.position === "fixed" || style.position === "absolute") return false;
          if (style.visibility === "hidden" || style.display === "none") return false;
          const rect = el.getBoundingClientRect();
          if (rect.width === 0 || rect.height === 0) return false;
          return rect.right > window.innerWidth + 1;
        })
        .slice(0, 8)
        .map((el) => ({
          tag: el.tagName,
          cls: typeof el.className === "string" ? el.className.slice(0, 80) : "",
          right: Math.round(el.getBoundingClientRect().right),
        }));
      const clippedText = Array.from(document.querySelectorAll("h1, h2, h3, .stat-value, .stat-label, .panel-title, .rh-card-title, .step-title, .step-desc, .btn, .el-button"))
        .filter((el) => el.scrollWidth > el.clientWidth + 2 && getComputedStyle(el).overflow !== "visible")
        .slice(0, 6)
        .map((el) => ({
          cls: typeof el.className === "string" ? el.className.slice(0, 60) : "",
          text: (el.textContent || "").trim().slice(0, 30),
          sw: el.scrollWidth,
          cw: el.clientWidth,
        }));
      return {
        innerWidth: window.innerWidth,
        scrollWidth: document.documentElement.scrollWidth,
        scrollHeight: document.documentElement.scrollHeight,
        sidebarWidth: sidebar ? Math.round(sidebar.getBoundingClientRect().width) : null,
        topbarHeight: topbar ? Math.round(topbar.getBoundingClientRect().height) : null,
        pagePaddingLeft: pageEl ? getComputedStyle(pageEl).paddingLeft : null,
        cards,
        overflowX,
        clippedText,
        dark: document.documentElement.classList.contains("dark"),
      };
    });
    const overflow = metrics.scrollWidth > metrics.innerWidth + 1;
    if (overflow || metrics.overflowX.length > 0 || metrics.clippedText.length > 0) {
      failed = true;
    }
    console.log(`[${viewport.width}x${viewport.height}] ${route.name} ` +
      `scroll=${metrics.scrollWidth}/${metrics.innerWidth} sidebar=${metrics.sidebarWidth} topbar=${metrics.topbarHeight} ` +
      `cards=${metrics.cards.length} overflow=${overflow} pageOverflow=${metrics.overflowX.length} clipped=${metrics.clippedText.length}`);
    if (metrics.overflowX.length > 0) {
      for (const item of metrics.overflowX) console.log(`  overflow: ${item.tag}.${item.cls} right=${item.right}`);
    }
    if (metrics.clippedText.length > 0) {
      for (const item of metrics.clippedText) console.log(`  clipped: ${item.cls} "${item.text}" ${item.sw}>${item.cw}`);
    }
    if (route.name === "dashboard") {
      console.log(`  dashboard cards: ${metrics.cards.map((c) => `${c.width}x${c.height}`).join(", ")}`);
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
