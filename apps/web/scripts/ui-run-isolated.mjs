// Runs a legacy UI script that expects a baseUrl argument against a fresh
// isolated Hub (temporary data dir, free loopback port, temp web build), so
// tests never touch the installed service on 127.0.0.1:18420.
//
// Usage:
//   node apps/web/scripts/ui-run-isolated.mjs <script> [script args...]
//   node apps/web/scripts/ui-run-isolated.mjs ui-smoke.mjs D:\path\to\demo artifacts\ui
//
// Requires RENAMEHUB_WEB_ROOT (temporary Vite build) and optionally
// RENAMEHUB_HUB_EXE. The selected script receives the Hub base URL as its first
// argument followed by the extra arguments.
import { spawn } from "node:child_process";
import { access } from "node:fs/promises";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";
import { ensureHub } from "./ui-hub.mjs";

const scriptsDir = path.dirname(fileURLToPath(import.meta.url));
const [scriptArg, ...extraArgs] = process.argv.slice(2);
if (!scriptArg) {
  console.error("用法: node apps/web/scripts/ui-run-isolated.mjs <script> [script args...]");
  process.exit(2);
}
const scriptPath = path.isAbsolute(scriptArg)
  ? scriptArg
  : path.join(scriptsDir, scriptArg.endsWith(".mjs") ? scriptArg : `${scriptArg}.mjs`);
try {
  await access(scriptPath);
} catch {
  console.error(`找不到脚本: ${scriptPath}`);
  process.exit(2);
}

const { baseUrl, stop } = await ensureHub("", { port: 18460 });
console.log(`ISOLATED_HUB=${baseUrl}`);
console.log(`RUN_SCRIPT=${scriptPath} ${extraArgs.join(" ")}`.trim());
let exitCode = 1;
try {
  exitCode = await new Promise((resolve) => {
    const child = spawn(process.execPath, [scriptPath, baseUrl, ...extraArgs], {
      stdio: "inherit",
      env: process.env,
    });
    child.on("error", (error) => {
      console.error(`无法启动脚本: ${error.message}`);
      resolve(1);
    });
    child.on("exit", (code, signal) => {
      resolve(code ?? (signal ? 1 : 0));
    });
  });
} finally {
  await stop();
}
process.exit(exitCode);
