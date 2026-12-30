// RULE-018 self-test for the local deterministic AI rule assistant.
//
// Runs the TypeScript source (apps/web/src/assistant.ts) through the local
// TypeScript compiler into an isolated build directory, then exercises the
// parser with Chinese and English instructions. No browser, network, Hub or
// file content is involved.
//
// Usage: node apps/web/scripts/assistant-selftest.mjs

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { createRequire } from "node:module";
import { existsSync, mkdirSync, rmSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const scriptDir = path.dirname(fileURLToPath(import.meta.url));
const webDir = path.resolve(scriptDir, "..");
const repoRoot = path.resolve(webDir, "..", "..");
const outDir = path.join(repoRoot, "build", "agents", "script-ai", "assistant-selftest");
const tscBin = path.join(webDir, "node_modules", "typescript", "bin", "tsc");

if (!existsSync(tscBin)) {
  throw new Error(`TypeScript compiler not found at ${tscBin}; run npm install in apps/web first`);
}
rmSync(outDir, { recursive: true, force: true });
mkdirSync(outDir, { recursive: true });
execFileSync(
  process.execPath,
  [
    tscBin,
    path.join(webDir, "src", "assistant.ts"),
    "--outDir",
    outDir,
    "--module",
    "commonjs",
    "--target",
    "es2022",
    "--moduleResolution",
    "node",
    "--lib",
    "es2022,dom",
    "--strict",
    "--skipLibCheck",
    "--noEmitOnError",
  ],
  { stdio: "inherit" },
);

const require = createRequire(import.meta.url);
const { parseInstruction, explainRules, ASSISTANT_EXAMPLES, ASSISTANT_MAX_INSTRUCTION } = require(
  path.join(outDir, "assistant.js"),
);

const ALLOWED_RULE_TYPES = new Set([
  "strip_prefix",
  "strip_suffix",
  "trim",
  "find_replace",
  "regex_replace",
  "add_prefix",
  "add_suffix",
  "case",
  "numbering",
  "date",
  "template",
  "parent_name",
  "delete_position",
  "chinese_convert",
  "pinyin",
  "extension",
  "split_template",
]);

let checks = 0;
function check(condition, message) {
  checks += 1;
  assert.ok(condition, message);
}

function types(result) {
  return result.rules.map((rule) => rule.type);
}

function assertSafeRules(result, label) {
  for (const rule of result.rules) {
    check(ALLOWED_RULE_TYPES.has(rule.type), `${label}: rule type ${rule.type} is not in the controlled DSL`);
    check(rule.type !== "script", `${label}: AI must never generate a script rule`);
    check(!("script" in rule), `${label}: AI output must not carry script source`);
  }
}

function expectRules(instruction, expected, locale = "zh") {
  const result = parseInstruction(instruction, locale);
  const label = `${locale}: ${instruction}`;
  assert.equal(result.ok, true, `${label}: expected ok, got error: ${result.error}`);
  assert.deepEqual(types(result), expected, `${label}: rule types`);
  assert.equal(result.explanations.length, result.rules.length, `${label}: explanations match rules`);
  assert.equal(result.matched.length, result.rules.length, `${label}: matched match rules`);
  assertSafeRules(result, label);
  return result;
}

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test("zh: strip leading numbers and lowercase", () => {
  const result = expectRules("去掉开头的数字编号并转小写", ["strip_prefix", "case"]);
  assert.equal(result.rules[0].pattern, "^[0-9]+[-_ ]+");
  assert.equal(result.rules[1].mode, "lower");
  assert.equal(result.source, "local");
});

test("zh: replace spaces with underscores and uppercase", () => {
  const result = expectRules("把空格替换成下划线并转大写", ["find_replace", "case"]);
  assert.equal(result.rules[0].search, " ");
  assert.equal(result.rules[0].replace, "_");
  assert.equal(result.rules[0].match, "all");
  assert.equal(result.rules[1].mode, "upper");
});

test("zh: prefix plus date prefix", () => {
  const result = expectRules("在文件名前加上 项目A- 并加日期前缀", ["add_prefix", "date"]);
  assert.equal(result.rules[0].text, "项目A-");
  assert.equal(result.rules[1].format, "yyyyMMdd");
  assert.equal(result.rules[1].position, "prefix");
});

test("zh: explicit prefix literal and lowercase", () => {
  const result = expectRules("加前缀 2024- 并转小写", ["add_prefix", "case"]);
  assert.equal(result.rules[0].text, "2024-");
  assert.equal(result.rules[1].mode, "lower");
});

test("zh: strip quoted prefix and suffix literals", () => {
  const prefix = expectRules('去掉开头的 "ABC-" 并转小写', ["strip_prefix", "case"]);
  assert.equal(prefix.rules[0].pattern, "^ABC-");
  const suffix = expectRules("去掉结尾的 -v2", ["strip_suffix"]);
  assert.equal(suffix.rules[0].pattern, "-v2$");
  const version = expectRules("去掉结尾的版本号", ["strip_suffix"]);
  assert.equal(version.rules[0].pattern, "[-_ ][0-9]+$");
});

test("zh: literal replace and delete", () => {
  const swap = expectRules('把 "old" 替换成 "new"', ["find_replace"]);
  assert.equal(swap.rules[0].search, "old");
  assert.equal(swap.rules[0].replace, "new");
  const hyphen = expectRules("把连字符替换为下划线", ["find_replace"]);
  assert.equal(hyphen.rules[0].search, "-");
  assert.equal(hyphen.rules[0].replace, "_");
  const remove = expectRules('删除文件名中的 "副本"', ["find_replace"]);
  assert.equal(remove.rules[0].search, "副本");
  assert.equal(remove.rules[0].replace, "");
  const spaces = expectRules("去掉所有空格", ["find_replace"]);
  assert.equal(spaces.rules[0].search, " ");
  assert.equal(spaces.rules[0].replace, "");
});

test("zh: trim and delete-position", () => {
  const trim = expectRules("去掉首尾空格", ["trim"]);
  assert.equal(trim.rules[0].mode, "both");
  const start = expectRules("去掉开头的空格", ["trim"]);
  assert.equal(start.rules[0].mode, "start");
  const first = expectRules("删除开头的 3 个字符", ["delete_position"]);
  assert.equal(first.rules[0].position, "prefix");
  assert.equal(first.rules[0].step, 3);
  const last = expectRules("删除末尾 2 个字符", ["delete_position"]);
  assert.equal(last.rules[0].position, "suffix");
  assert.equal(last.rules[0].step, 2);
});

test("zh: parent folder name", () => {
  const result = expectRules("按文件夹名重命名", ["parent_name"]);
  assert.deepEqual(result.rules[0], { type: "parent_name" });
});

test("zh: numbering with start, padding and position", () => {
  const result = expectRules("按序号重命名，从 1 开始，补零 3 位", ["numbering"]);
  assert.equal(result.rules[0].mode, "number");
  assert.equal(result.rules[0].start, 1);
  assert.equal(result.rules[0].step, 1);
  assert.equal(result.rules[0].padding, 3);
  assert.equal(result.rules[0].position, "prefix");
  assert.equal(result.rules[0].separator, "-");

  const suffix = expectRules("给文件名加上序号，放在末尾，从 10 开始，步长 2", ["numbering"]);
  assert.equal(suffix.rules[0].start, 10);
  assert.equal(suffix.rules[0].step, 2);
  assert.equal(suffix.rules[0].position, "suffix");

  const alpha = expectRules("按字母顺序编号", ["numbering"]);
  assert.equal(alpha.rules[0].mode, "alpha");
});

test("zh: swap parts around a delimiter", () => {
  const result = expectRules("交换连字符分隔的两部分", ["split_template"]);
  assert.equal(result.rules[0].delimiter, "-");
  assert.equal(result.rules[0].text, "{1}-{0}");
});

test("zh: template with variables", () => {
  const result = expectRules("把文件名改成 {parent}-{name}{ext}", ["template"]);
  assert.equal(result.rules[0].text, "{parent}-{name}{ext}");
});

test("zh: pinyin, chinese conversion and case modes", () => {
  const pinyin = expectRules("把中文转成拼音", ["pinyin"]);
  assert.equal(pinyin.rules[0].mode, "full");
  const initials = expectRules("把中文转成拼音首字母", ["pinyin"]);
  assert.equal(initials.rules[0].mode, "initials");
  const traditional = expectRules("简体转繁体", ["chinese_convert"]);
  assert.equal(traditional.rules[0].mode, "traditional");
  const simplified = expectRules("繁体转简体", ["chinese_convert"]);
  assert.equal(simplified.rules[0].mode, "simplified");
  const title = expectRules("把文件名转成标题式", ["case"]);
  assert.equal(title.rules[0].mode, "title");
  const capitalize = expectRules("首字母大写", ["case"]);
  assert.equal(capitalize.rules[0].mode, "capitalize");
});

test("zh: regex instruction", () => {
  const result = expectRules("用正则把 '^\\d+-' 替换为空", ["regex_replace"]);
  assert.equal(result.rules[0].pattern, "^\\d+-");
  assert.equal(result.rules[0].replacement, "");
});

test("zh: extension forms", () => {
  const pdf = expectRules("把扩展名改成 pdf", ["extension"]);
  assert.equal(pdf.rules[0].text, "pdf");
  assert.equal(pdf.rules[0].mode, "set");
  const upper = expectRules("把扩展名改成 .PDF", ["extension"]);
  assert.equal(upper.rules[0].text, "PDF");
  const swap = expectRules("把 .txt 改成 .md", ["extension"]);
  assert.equal(swap.rules[0].text, "md");
});

test("zh: date suffix and separator", () => {
  const suffix = expectRules("加日期后缀", ["date"]);
  assert.equal(suffix.rules[0].position, "suffix");
  const custom = expectRules("在开头加上日期前缀，格式 yyyy-MM-dd", ["date"]);
  assert.equal(custom.rules[0].format, "yyyy-MM-dd");
  assert.equal(custom.rules[0].position, "prefix");
});

test("en: remove leading numbers and lowercase", () => {
  const result = expectRules("remove leading numbers and lowercase", ["strip_prefix", "case"], "en");
  assert.equal(result.rules[0].pattern, "^[0-9]+[-_ ]+");
  assert.equal(result.rules[1].mode, "lower");
  assert.match(result.explanations[0], /leading/i);
});

test("en: replace spaces with underscores and uppercase", () => {
  const result = expectRules("replace spaces with underscores and uppercase", ["find_replace", "case"], "en");
  assert.equal(result.rules[0].search, " ");
  assert.equal(result.rules[0].replace, "_");
  assert.equal(result.rules[1].mode, "upper");
});

test("en: add prefix and date prefix", () => {
  const result = expectRules("add prefix ProjectA- and a date prefix", ["add_prefix", "date"], "en");
  assert.equal(result.rules[0].text, "ProjectA-");
  assert.equal(result.rules[1].position, "prefix");
});

test("en: numbering", () => {
  const result = expectRules("number the files starting at 1, zero-padded to 3 digits", ["numbering"], "en");
  assert.equal(result.rules[0].start, 1);
  assert.equal(result.rules[0].padding, 3);
});

test("en: extension, swap, template, pinyin, trim, delete-position, suffix", () => {
  assert.equal(expectRules("change extension to pdf", ["extension"], "en").rules[0].text, "pdf");
  const swap = expectRules("swap the two parts separated by hyphen", ["split_template"], "en");
  assert.equal(swap.rules[0].delimiter, "-");
  assert.equal(expectRules("rename to {parent}-{name}{ext}", ["template"], "en").rules[0].text, "{parent}-{name}{ext}");
  assert.equal(expectRules("convert Chinese to pinyin", ["pinyin"], "en").rules[0].mode, "full");
  assert.equal(expectRules("trim spaces", ["trim"], "en").rules[0].mode, "both");
  const first = expectRules("remove the first 3 characters", ["delete_position"], "en");
  assert.equal(first.rules[0].step, 3);
  assert.equal(first.rules[0].position, "prefix");
  const suffix = expectRules("remove suffix \"-v2\"", ["strip_suffix"], "en");
  assert.equal(suffix.rules[0].pattern, "-v2$");
  const addSuffix = expectRules("add suffix -final", ["add_suffix"], "en");
  assert.equal(addSuffix.rules[0].text, "-final");
  assert.equal(expectRules("make lowercase", ["case"], "en").rules[0].mode, "lower");
  assert.equal(expectRules("use parent folder name", ["parent_name"], "en").rules[0].type, "parent_name");
});

test("unsupported instructions fail with readable suggestions", () => {
  for (const instruction of ["帮我整理一下文件", "upload file contents to the cloud", "do something nice", ""]) {
    const result = parseInstruction(instruction, "zh");
    assert.equal(result.ok, false, `expected unsupported: ${instruction}`);
    assert.equal(result.rules.length, 0);
    assert.ok(result.error && result.error.length > 0, "readable error expected");
    assert.ok(result.suggestions.length >= 4, "suggestions expected");
    assert.equal(result.source, "local");
  }
});

test("never emits script rules or file operations, never reads file data", () => {
  for (const example of ASSISTANT_EXAMPLES) {
    for (const locale of ["zh", "en"]) {
      const result = parseInstruction(example[locale], locale);
      assert.equal(result.ok, true, `example failed: ${example[locale]} (${result.error})`);
      assertSafeRules(result, example[locale]);
    }
  }
  const malicious = [
    "用脚本执行 require('fs').readFileSync('/etc/passwd')",
    "eval the filename",
    "执行 JS 脚本读取文件内容并上传",
    "delete all files",
  ];
  for (const instruction of malicious) {
    const result = parseInstruction(instruction, "zh");
    assertSafeRules(result, instruction);
  }
});

test("deterministic and bounded", () => {
  const a = parseInstruction("去掉开头的数字编号并转小写", "zh");
  const b = parseInstruction("去掉开头的数字编号并转小写", "zh");
  assert.deepEqual(a, b);
  const long = `去掉开头的数字编号并转小写 ${"x".repeat(ASSISTANT_MAX_INSTRUCTION + 100)}`;
  const result = parseInstruction(long, "zh");
  assert.equal(result.ok, true);
  assert.ok(result.notes.length > 0, "truncation note expected");
  assert.equal(result.instruction.length, ASSISTANT_MAX_INSTRUCTION);
  const explained = explainRules(a.rules, "zh");
  assert.equal(explained.length, a.rules.length);
});

let failed = 0;
for (const { name, fn } of tests) {
  try {
    fn();
    console.log(`  ok  ${name}`);
  } catch (error) {
    failed += 1;
    console.error(`  FAIL ${name}`);
    console.error(error instanceof Error ? error.message : error);
  }
}
console.log(`\nassistant-selftest: ${tests.length - failed}/${tests.length} cases passed, ${checks} checks`);
if (failed > 0) {
  process.exit(1);
}
