import { chromium } from "playwright-core";
import { mkdir } from "node:fs/promises";
import path from "node:path";
import process from "node:process";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const url = process.argv[2] || "http://127.0.0.1:18420/";
const outputDir = process.argv[3] || "artifacts/ui";
const lightOutputPath = path.resolve(outputDir, "workbench-preview-light.png");
const darkOutputPath = path.resolve(outputDir, "workbench-preview-dark.png");

await mkdir(outputDir, { recursive: true });

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});

const errors = [];
const page = await browser.newPage({
  viewport: { width: 1600, height: 1000 },
  deviceScaleFactor: 1,
});

page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") {
    errors.push(`console: ${message.text()}`);
  }
});

try {
  await page.goto(url, { waitUntil: "networkidle" });
  await page.getByText("项目概况说明.txt").waitFor({ timeout: 20000 });
  if (await page.locator("html.dark").count()) {
    throw new Error("default theme must be light");
  }
  const lightSidebar = await page
    .locator(".sidebar")
    .evaluate((element) => getComputedStyle(element).backgroundImage);
  await page.getByRole("button", { name: "全选文件" }).click();
  await page.getByRole("button", { name: "预览改名" }).click();
  await page.getByRole("button", { name: /执行 \d+ 项/ }).waitFor({ timeout: 20000 });
  await page.screenshot({ path: lightOutputPath, fullPage: false });

  await page.locator(".theme-toggle").click();
  await page.locator("html.dark").waitFor({ timeout: 5000 });
  const darkSidebar = await page
    .locator(".sidebar")
    .evaluate((element) => getComputedStyle(element).backgroundImage);
  await page.screenshot({ path: darkOutputPath, fullPage: false });

  console.log(`LIGHT_SCREENSHOT=${lightOutputPath}`);
  console.log(`DARK_SCREENSHOT=${darkOutputPath}`);
  console.log(`LIGHT_SIDEBAR=${lightSidebar}`);
  console.log(`DARK_SIDEBAR=${darkSidebar}`);
  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) {
    console.log(error);
  }
} finally {
  await browser.close();
}
