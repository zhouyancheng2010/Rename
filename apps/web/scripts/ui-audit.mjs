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
    await page.waitForTimeout(600);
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
      };
    });
    const overflow = metrics.scrollWidth > metrics.innerWidth + 1;
    if (overflow || metrics.overflowX.length > 0) failed = true;
    console.log(
      `[${viewport.width}x${viewport.height}] ${route.name} ` +
        `scroll=${metrics.scrollWidth}/${metrics.innerWidth} rail=${metrics.railWidth} topbar=${metrics.topbarHeight} ` +
        `cards=${metrics.cards.length} overflow=${overflow} pageOverflow=${metrics.overflowX.length}`,
    );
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
