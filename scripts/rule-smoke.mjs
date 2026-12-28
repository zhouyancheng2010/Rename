import { mkdirSync, mkdtempSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const base = (process.argv[2] || "http://127.0.0.1:18420").replace(/\/+$/, "");
const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const stamp = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
const evidenceDir = path.join(repoRoot, "artifacts", "rule-smoke", stamp);
mkdirSync(evidenceDir, { recursive: true });

const folder = mkdtempSync(path.join(os.tmpdir(), "renamehub-rules-"));
const result = { started_at: new Date().toISOString(), base, checks: {}, passed: false };

const files = [
  " 001-Alpha Report.pdf",
  " 002-Beta Report.pdf",
  " 003-Gamma Report.pdf",
  "005-Strip Prefix.pdf",
  "2026-12-doc.pdf",
  "report_v2.pdf",
  "report final.pdf",
  "Report-Report.pdf",
  "note.txt",
];
for (const name of files) {
  writeFileSync(path.join(folder, name), "RenameHub rule smoke\n", "utf8");
}

const html = await (await fetch(`${base}/`)).text();
const token = /name="rh-token" content="([0-9a-f]+)"/.exec(html)?.[1];
if (!token) {
  throw new Error("Local Hub token was not found in the page");
}
const headers = { "X-RH-Token": token, "Content-Type": "application/json" };

async function api(pathname, options = {}) {
  const response = await fetch(base + pathname, { ...options, headers });
  const body = await response.json();
  if (!response.ok || !body.ok) {
    throw new Error(`${options.method || "GET"} ${pathname} failed: ${body.code} ${body.message}`);
  }
  return body.data;
}

function filePath(name) {
  return path.join(folder, name);
}

async function preview(name, rules) {
  const data = await api("/api/v1/preview", {
    method: "POST",
    body: JSON.stringify({ paths: [filePath(name)], rules }),
  });
  return data.items[0];
}

function expect(label, actual, expected) {
  const ok = actual === expected;
  result.checks[label] = { actual, expected, ok };
  if (!ok) {
    throw new Error(`${label}: expected "${expected}", got "${actual}"`);
  }
}

try {
  expect(
    "strip_prefix",
    (await preview("005-Strip Prefix.pdf", [{ type: "strip_prefix", pattern: "^[0-9]+[-_ ]+" }])).new_name,
    "Strip Prefix.pdf",
  );
  expect(
    "strip_suffix",
    (await preview("report_v2.pdf", [{ type: "strip_suffix", pattern: "[-_ ]v[0-9]+$" }])).new_name,
    "report.pdf",
  );
  expect(
    "trim",
    (await preview(" 001-Alpha Report.pdf", [{ type: "trim", mode: "both" }])).new_name,
    "001-Alpha Report.pdf",
  );
  expect(
    "find_replace_first_case_insensitive",
    (
      await preview("Report-Report.pdf", [
        { type: "find_replace", search: "report", replace: "summary", match: "first", case_sensitive: false },
      ])
    ).new_name,
    "summary-Report.pdf",
  );
  expect(
    "regex_replace_capture",
    (
      await preview("2026-12-doc.pdf", [
        { type: "regex_replace", pattern: "([0-9]{4})-([0-9]{2})", replacement: "$2-$1" },
      ])
    ).new_name,
    "12-2026-doc.pdf",
  );
  expect(
    "case_title",
    (await preview("report final.pdf", [{ type: "case", mode: "title" }])).new_name,
    "Report Final.pdf",
  );
  expect(
    "add_prefix",
    (await preview("note.txt", [{ type: "add_prefix", text: "2026-" }])).new_name,
    "2026-note.txt",
  );
  expect(
    "add_suffix",
    (await preview("note.txt", [{ type: "add_suffix", text: "-v2" }])).new_name,
    "note-v2.txt",
  );
  expect(
    "numbering",
    (
      await preview(" 001-Alpha Report.pdf", [
        { type: "trim", mode: "both" },
        { type: "numbering", start: 1, step: 1, padding: 2, separator: "-", position: "prefix" },
      ])
    ).new_name,
    "01-001-Alpha Report.pdf",
  );
  expect(
    "parent_name",
    (await preview("note.txt", [{ type: "parent_name" }])).new_name,
    `${path.basename(folder)}.txt`,
  );

  const batch = [" 001-Alpha Report.pdf", " 002-Beta Report.pdf", " 003-Gamma Report.pdf"];
  const combinedRules = [
    { type: "trim", mode: "both" },
    { type: "find_replace", search: " ", replace: "_", match: "all", case_sensitive: true },
    { type: "numbering", start: 1, step: 1, padding: 2, separator: "-", position: "prefix" },
  ];
  const previewData = await api("/api/v1/preview", {
    method: "POST",
    body: JSON.stringify({ paths: batch.map(filePath), rules: combinedRules }),
  });
  expect("combined_preview_ready", previewData.summary.ready, 3);

  const job = await api("/api/v1/jobs", {
    method: "POST",
    body: JSON.stringify({ paths: batch.map(filePath), rules: combinedRules }),
  });
  expect("combined_job_state", job.state, "succeeded");
  expect("combined_job_done", job.summary.done, 3);

  const expectedNames = [
    "01-001-Alpha_Report.pdf",
    "02-002-Beta_Report.pdf",
    "03-003-Gamma_Report.pdf",
  ];
  const actualNames = readdirSync(folder).filter((name) => /^\d{2}-/.test(name)).sort();
  result.checks.combined_files = {
    actual: actualNames,
    expected: expectedNames,
    ok: JSON.stringify(actualNames) === JSON.stringify(expectedNames),
  };
  if (!result.checks.combined_files.ok) {
    throw new Error(`combined files mismatch: ${actualNames.join(", ")}`);
  }

  const detail = await api(`/api/v1/jobs/${job.id}`);
  expect("detail_item_count", detail.items.length, 3);
  expect("detail_old_name", detail.items[0].old_name, " 001-Alpha Report.pdf");
  expect("detail_new_name", detail.items[0].new_name, "01-001-Alpha_Report.pdf");
  expect("detail_can_undo", detail.can_undo, true);

  const undone = await api(`/api/v1/jobs/${job.id}/undo`, { method: "POST", body: "{}" });
  expect("undo_state", undone.state, "undone");
  const restored = batch.every((name) => readdirSync(folder).includes(name));
  expect("undo_restored", restored, true);

  const dated = await preview("report_v2.pdf", [
    { type: "date", format: "yyyyMMdd", position: "prefix", separator: "-" },
  ]);
  const dateOk = /^\d{8}-report_v2\.pdf$/.test(dated.new_name);
  result.checks.date_prefix = { actual: dated.new_name, expected: "yyyyMMdd-report_v2.pdf", ok: dateOk };
  if (!dateOk) {
    throw new Error(`date rule produced unexpected name: ${dated.new_name}`);
  }
  expect(
    "template_index",
    (await preview("note.txt", [{ type: "template", text: "{name}-{index:2}{ext}" }])).new_name,
    "note-01.txt",
  );
  expect(
    "template_parent",
    (await preview("note.txt", [{ type: "template", text: "{parent}-{name}{ext}" }])).new_name,
    `${path.basename(folder)}-note.txt`,
  );

  const filterPaths = [filePath("note.txt"), filePath("report_v2.pdf"), filePath(" 001-Alpha Report.pdf")];
  const filterRules = [{ type: "add_prefix", text: "x-" }];
  const filterRequest = {
    paths: filterPaths,
    rules: filterRules,
    filters: { include: ["*.pdf"], exclude: ["~$*"] },
  };
  const filterPreview = await api("/api/v1/preview", {
    method: "POST",
    body: JSON.stringify(filterRequest),
  });
  expect("filter_preview_ready", filterPreview.summary.ready, 2);
  expect("filter_preview_skipped", filterPreview.summary.skipped, 1);
  const filterJob = await api("/api/v1/jobs", {
    method: "POST",
    body: JSON.stringify(filterRequest),
  });
  expect("filter_job_done", filterJob.summary.done, 2);
  expect("filter_job_skipped", filterJob.summary.skipped, 1);
  const filterDetail = await api(`/api/v1/jobs/${filterJob.id}`);
  expect("filter_detail_skipped", filterDetail.summary.skipped, 1);
  const skippedItem = filterDetail.items.find((item) => item.old_name === "note.txt");
  expect("filter_item_status", skippedItem?.status, "skipped");
  const filterUndo = await api(`/api/v1/jobs/${filterJob.id}/undo`, { method: "POST", body: "{}" });
  expect("filter_undo_state", filterUndo.state, "undone");
  expect("filter_undo_restored", readdirSync(folder).includes("note.txt"), true);

  result.passed = true;
  console.log("RULE_SMOKE_PASS=yes");
} catch (error) {
  result.error = error.message;
  console.error(`RULE_SMOKE_FAIL=${error.message}`);
  process.exitCode = 1;
} finally {
  result.finished_at = new Date().toISOString();
  writeFileSync(path.join(evidenceDir, "result.json"), JSON.stringify(result, null, 2), "utf8");
  console.log(`EVIDENCE=${evidenceDir}`);
  rmSync(folder, { recursive: true, force: true });
}
