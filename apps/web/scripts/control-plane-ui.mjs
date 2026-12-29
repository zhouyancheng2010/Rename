import { chromium } from "playwright-core";
import { mkdir, readFile } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const edgePath = "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe";
const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");
const baseUrl = (process.argv[2] || "http://127.0.0.1:18081").replace(/\/+$/, "");
const outputDir = process.argv[3] || path.join(repoRoot, "artifacts", "control-plane");
await mkdir(outputDir, { recursive: true });

const envText = await readFile(path.join(repoRoot, ".env"), "utf8");
const passwordMatch = /^RH_BOOTSTRAP_ADMIN_PASSWORD=(.+)$/m.exec(envText);
const adminPassword = process.env.RH_ADMIN_PASSWORD || (passwordMatch ? passwordMatch[1].trim() : "");
if (!adminPassword) throw new Error("Admin password was not found");

const browser = await chromium.launch({
  executablePath: edgePath,
  headless: true,
  args: ["--disable-gpu"],
});
const errors = [];
const page = await browser.newPage({ viewport: { width: 1440, height: 900 }, deviceScaleFactor: 1 });
page.on("pageerror", (error) => errors.push(`pageerror: ${error.message}`));
page.on("console", (message) => {
  if (message.type() === "error") errors.push(`console: ${message.text()}`);
});

async function overflow(label) {
  const metrics = await page.evaluate(() => ({
    scrollWidth: document.documentElement.scrollWidth,
    innerWidth: window.innerWidth,
  }));
  if (metrics.scrollWidth > metrics.innerWidth + 1) {
    throw new Error(`${label} overflow: ${metrics.scrollWidth} > ${metrics.innerWidth}`);
  }
}

try {
  await page.goto(`${baseUrl}/?noauto=1`, { waitUntil: "load", timeout: 60000 });
  await page.getByRole("heading", { name: /登录 RenameHub 控制台/ }).waitFor({ timeout: 20000 });
  await page.getByText("控制面在线").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  await overflow("login-desktop");
  await page.screenshot({ path: path.join(outputDir, "login-light.png"), fullPage: false });

  await page.locator("#togglePassword").click();
  const revealed = await page.locator("#password").getAttribute("type");
  const toggleState = await page.locator("#togglePassword").getAttribute("data-visible");
  console.log(`PASSWORD_REVEAL_TYPE=${revealed}`);
  console.log(`PASSWORD_TOGGLE_STATE=${toggleState}`);
  if (revealed !== "text" || toggleState !== "true") {
    throw new Error("Password icon toggle did not reveal the password");
  }
  await page.locator("#togglePassword").click();

  await page.locator("#name").fill("admin");
  await page.locator("#password").fill(adminPassword);
  await page.locator("#loginButton").click();
  await page.getByText("当前登录信息").waitFor({ timeout: 20000 });
  await page.waitForTimeout(400);
  await overflow("console-desktop");
  const welcome = await page.locator("#welcomeTitle").innerText();
  const role = await page.locator("#statRole").innerText();
  const health = await page.locator("#statHealth").innerText();
  const workbenchHref = await page.locator("#openWorkbench").getAttribute("href");
  console.log(`WELCOME=${welcome}`);
  console.log(`ROLE=${role}`);
  console.log(`HEALTH=${health}`);
  console.log(`WORKBENCH_HREF=${workbenchHref}`);
  await page.screenshot({ path: path.join(outputDir, "console-light.png"), fullPage: false });

  await page.locator("#logout").click();
  await page.getByRole("heading", { name: /登录 RenameHub 控制台/ }).waitFor({ timeout: 20000 });

  await page.setViewportSize({ width: 390, height: 844 });
  await page.waitForTimeout(300);
  await overflow("login-mobile");
  await page.screenshot({ path: path.join(outputDir, "login-mobile.png"), fullPage: false });

  console.log(`PAGE_ERRORS=${errors.length}`);
  for (const error of errors) console.log(error);
  if (errors.length > 0) throw new Error("Renderer reported errors");
  console.log("CONTROL_PLANE_UI_OK");
} finally {
  await browser.close();
}
