#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "httplib.h"
#include "nlohmann/json.hpp"
#include "renamehub/assistant.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"
#include "renamehub/sandbox.hpp"

namespace {

using json = nlohmann::json;
using namespace rh;

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-script-ai-" + GenerateRandomHex(8));
    std::filesystem::create_directories(path);
  }

  ~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

std::filesystem::path WriteFile(const std::filesystem::path& directory,
                                const std::wstring& name,
                                const std::string& content = "x") {
  const std::filesystem::path path = directory / name;
  std::ofstream output(path, std::ios::binary);
  output << content;
  output.close();
  return path;
}

ScriptContext MakeContext(const std::string& name, const std::string& ext,
                          std::size_t index = 0) {
  ScriptContext context;
  context.name = name;
  context.ext = ext;
  context.full = name + ext;
  context.parent = "ParentFolder";
  context.index = index;
  return context;
}

ScriptOutcome RunScriptOn(const std::string& script, const std::string& name,
                          const std::string& ext = ".txt",
                          std::size_t index = 0) {
  return RunScript(script, MakeContext(name, ext, index));
}

std::string ExpectScriptOutput(const std::string& script,
                               const std::string& name,
                               const std::string& ext = ".txt",
                               std::size_t index = 0) {
  const ScriptOutcome outcome = RunScriptOn(script, name, ext, index);
  INFO("script: " << script);
  INFO("code: " << outcome.code);
  INFO("message: " << outcome.message);
  REQUIRE(outcome.ok);
  return outcome.output;
}

bool ParseScriptRule(const std::string& script, RuleSet& rules,
                     std::string& code, std::string& message) {
  const json rule = json::array({json{{"type", "script"}, {"script", script}}});
  return ParseRuleSet(rule, rules, code, message);
}

NameOutcome ApplyScriptRule(const std::string& script,
                            const std::filesystem::path& source,
                            std::size_t index = 0) {
  RuleSet rules;
  std::string code;
  std::string message;
  NameOutcome outcome;
  if (!ParseScriptRule(script, rules, code, message)) {
    outcome.code = code;
    outcome.message = message;
    return outcome;
  }
  return ApplyRuleSet(source, rules, index);
}

void ExpectRejected(const std::string& script, const std::string& code) {
  ScriptOutcome outcome = RunScriptOn(script, "report", ".pdf");
  INFO("script: " << script);
  INFO("code: " << outcome.code);
  INFO("message: " << outcome.message);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == code);

  RuleSet rules;
  std::string parseCode;
  std::string parseMessage;
  const bool parsed = ParseScriptRule(script, rules, parseCode, parseMessage);
  INFO("parse code: " << parseCode);
  INFO("parse message: " << parseMessage);
  CHECK_FALSE(parsed);
  CHECK(parseCode == "invalid_script");
  CHECK_FALSE(parseMessage.empty());
}

}  // namespace

// ---------------------------------------------------------------------------
// RULE-017: whitelisted transformations
// ---------------------------------------------------------------------------

TEST_CASE("script rule exposes whitelisted functions for name transformations") {
  CHECK(ExpectScriptOutput("return lower(name()) + ext();", "Report", ".PDF") ==
        "report.PDF");
  CHECK(ExpectScriptOutput("return upper(name()) + ext();", "Report", ".pdf") ==
        "REPORT.pdf");
  CHECK(ExpectScriptOutput("return title(name()) + ext();", "annual report",
                           ".pdf") == "Annual Report.pdf");
  CHECK(ExpectScriptOutput("return capitalize(name()) + ext();",
                           "report final", ".pdf") == "Report final.pdf");
  CHECK(ExpectScriptOutput("return trim(name()) + ext();", "  report  ",
                           ".pdf") == "report.pdf");
  CHECK(ExpectScriptOutput("return trimStart(name()) + ext();", "  report",
                           ".pdf") == "report.pdf");
  CHECK(ExpectScriptOutput("return trimEnd(name()) + ext();", "report  ",
                           ".pdf") == "report.pdf");
  CHECK(ExpectScriptOutput("return replace(name(), \" \", \"_\") + ext();",
                           "Report Final", ".pdf") == "Report_Final.pdf");
  CHECK(ExpectScriptOutput(
            "return replaceFirst(name(), \"-\", \"_\") + ext();", "a-b-c",
            ".txt") == "a_b-c.txt");
  CHECK(ExpectScriptOutput(
            "return regex(name(), \"^([0-9]+)-(.+)$\", \"$2-$1\") + ext();",
            "001-Report", ".pdf") == "Report-001.pdf");
  CHECK(ExpectScriptOutput(
            "let p = split(name(), \"-\"); return join([p[2], p[1], p[0]], \"-\") + ext();",
            "2026-01-Report", ".pdf") == "Report-01-2026.pdf");
  CHECK(ExpectScriptOutput("return slice(name(), 0, 2) + ext();", "中文报告",
                           ".pdf") == "中文.pdf");
  CHECK(ExpectScriptOutput("return slice(name(), -2) + ext();", "report",
                           ".pdf") == "rt.pdf");
  CHECK(ExpectScriptOutput(
            "return pad(index() + 1, 3) + \"-\" + lower(name()) + ext();",
            "Report", ".pdf", 0) == "001-report.pdf");
  CHECK(ExpectScriptOutput(
            "return pad(index() + 1, 2, \"0\") + ext();", "Report", ".pdf", 41) ==
        "42.pdf");
  CHECK(ExpectScriptOutput(
            "return padStart(name(), 8, \"_\") + ext();", "rep", ".txt") ==
        "_____rep.txt");
  CHECK(ExpectScriptOutput("return padEnd(name(), 6, \".\") + ext();", "ab",
                           ".txt") == "ab.....txt");
  CHECK(ExpectScriptOutput("return repeat(name(), 3) + ext();", "ab", ".txt") ==
        "ababab.txt");
  CHECK(ExpectScriptOutput("return parent() + \"-\" + name() + ext();", "Report",
                           ".pdf") == "ParentFolder-Report.pdf");
  CHECK(ExpectScriptOutput("return full();", "Report", ".pdf") ==
        "Report.pdf");
  CHECK(ExpectScriptOutput("return pinyin(name()) + ext();", "报告", ".pdf") ==
        "baogao.pdf");
  CHECK(ExpectScriptOutput(
            "return pinyin(name(), \"initials\") + ext();", "报告", ".pdf") ==
        "bg.pdf");
  CHECK(ExpectScriptOutput("return isDir() ? \"dir\" : \"file\";", "Report",
                           "") == "file");
}

TEST_CASE("script rule supports variables, templates, conditionals and loops") {
  CHECK(ExpectScriptOutput(
            "let parts = split(name(), \"-\"); if (parts.length > 1) { return parts[1] + \"-\" + parts[0] + ext(); } return name() + ext();",
            "001-Report", ".pdf") == "Report-001.pdf");
  CHECK(ExpectScriptOutput(
            "let parts = split(name(), \"-\"); if (parts.length > 1) { return parts[1] + \"-\" + parts[0] + ext(); } return name() + ext();",
            "Report", ".pdf") == "Report.pdf");
  CHECK(ExpectScriptOutput(
            "return `第${index() + 1}章-${name()}${ext()}`;", "报告", ".pdf", 1) ==
        "第2章-报告.pdf");
  CHECK(ExpectScriptOutput(
            "let out = \"\"; for (let i = 0; i < 3; i++) { out = out + name(); } return out + ext();",
            "ab", ".txt") == "ababab.txt");
  CHECK(ExpectScriptOutput(
            "let n = 0; while (n < 3) { n = n + 1; } return pad(n, 2) + \"-\" + name() + ext();",
            "Report", ".txt") == "03-Report.txt");
  CHECK(ExpectScriptOutput(
            "let out = \"\"; for (let i = 0; i < 5; i++) { if (i === 2) { continue; } if (i === 4) { break; } out = out + i; } return out;",
            "Report") == "013");
  CHECK(ExpectScriptOutput(
            "let out = \"\"; for (let i = 0; i < 3; i++) { if (i === 1) { continue; } out = out + i; } return out;",
            "Report") == "02");
  CHECK(ExpectScriptOutput(
            "let p = split(name(), \"-\"); return p[5] === null ? \"none\" : \"some\";",
            "a-b") == "none");
  CHECK(ExpectScriptOutput(
            "return contains(name(), \"port\") && startsWith(name(), \"Re\") && endsWith(name(), \"ort\") ? \"yes\" : \"no\";",
            "Report") == "yes");
  CHECK(ExpectScriptOutput(
            "let a = 10; a += 5; a -= 3; a *= 2; a /= 4; a %= 4; return pad(a, 2);",
            "Report") == "02");
  CHECK(ExpectScriptOutput(
            "let i = 0; i++; ++i; return pad(i, 2);", "Report") == "02");
  CHECK(ExpectScriptOutput(
            "let x = name(); x = x + \"!\"; return x + ext();", "Report",
            ".txt") == "Report!.txt");
  CHECK(ExpectScriptOutput("return name().length > 3 ? \"long\" : \"short\";",
                           "abcdef") == "long");
  CHECK(ExpectScriptOutput("return slice(\"abcdef\", 1, 3);", "x") == "bc");
  CHECK(ExpectScriptOutput("return \"中文\".length + \"\";", "x") == "2");
  CHECK(ExpectScriptOutput("return \"中文\"[1];", "x") == "文");
}

TEST_CASE("script rule returns the complete new file name") {
  TempDirectory temp;
  const std::filesystem::path source = WriteFile(temp.path, L"001-Report.TXT");

  NameOutcome outcome =
      ApplyScriptRule("return lower(name()) + ext();", source);
  REQUIRE(outcome.ok);
  CHECK(outcome.changed);
  CHECK(outcome.new_name == "001-report.TXT");

  // The script may change the extension by returning a complete name.
  outcome = ApplyScriptRule("return lower(name()) + \".md\";", source);
  REQUIRE(outcome.ok);
  CHECK(outcome.new_name == "001-report.md");

  // Documented semantics: returning only a stem drops the original extension.
  outcome = ApplyScriptRule("return lower(name());", source);
  REQUIRE(outcome.ok);
  CHECK(outcome.new_name == "001-report");

  // Returning the original name marks the item unchanged.
  outcome = ApplyScriptRule("return full();", source);
  REQUIRE(outcome.ok);
  CHECK_FALSE(outcome.changed);
  CHECK(outcome.new_name == "001-Report.TXT");

  // Invalid target names are rejected by the shared file-name validator.
  outcome = ApplyScriptRule("return \"bad/name.txt\";", source);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "invalid_target_name");

  // Empty and non-string returns are script errors, not empty renames.
  outcome = ApplyScriptRule("return \"\";", source);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "script_error");
  outcome = ApplyScriptRule("return 42;", source);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "script_error");
}

TEST_CASE("script rule date() uses the source modified time") {
  TempDirectory temp;
  const std::filesystem::path source = WriteFile(temp.path, L"report.pdf");
  const std::string script = "return date(\"yyyy\") + \"-\" + name() + ext();";
  NameOutcome outcome = ApplyScriptRule(script, source);
  INFO(outcome.message);
  REQUIRE(outcome.ok);
  REQUIRE(outcome.new_name.size() >= 6);
  CHECK(outcome.new_name.substr(4) == "-report.pdf");
  for (std::size_t index = 0; index < 4; ++index) {
    CHECK(outcome.new_name[index] >= '0');
    CHECK(outcome.new_name[index] <= '9');
  }

  // Unsupported date format tokens are rejected by the shared validator.
  outcome = ApplyScriptRule("return date(\"{bad}\");", source);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "script_error");
}

TEST_CASE("script rule composes with other rules and the planner") {
  TempDirectory temp;
  const std::filesystem::path first = WriteFile(temp.path, L"001-Report.TXT");
  const std::filesystem::path second = WriteFile(temp.path, L"002-Data.TXT");

  RuleSet rules;
  std::string code;
  std::string message;
  const json ruleSet = json::parse(R"json([
    {"type":"strip_prefix"},
    {"type":"script","script":"return pad(index() + 1, 2) + \"-\" + lower(name()) + ext();"}
  ])json");
  REQUIRE(ParseRuleSet(ruleSet, rules, code, message));

  const std::vector<std::string> sources = {PathToUtf8(first),
                                            PathToUtf8(second)};
  const Plan plan = BuildPlan(sources, rules);
  REQUIRE(plan.items.size() == 2);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].old_name == "001-Report.TXT");
  // strip_prefix runs first, so the script sees name() == "Report".
  CHECK(plan.items[0].new_name == "01-report.TXT");
  CHECK(plan.items[1].state == PlanState::Ready);
  CHECK(plan.items[1].new_name == "02-data.TXT");
  CHECK(plan.summary.ready == 2);

  // A failing script becomes an error item with a stable code; the rest of
  // the batch still plans normally.
  RuleSet failing;
  const json failingSet = json::parse(R"json([
    {"type":"script","script":"return pad(index(), 2) + \"-\" + name() + ext();"}
  ])json");
  REQUIRE(ParseRuleSet(failingSet, failing, code, message));
  const Plan mixed = BuildPlan(sources, failing);
  REQUIRE(mixed.items.size() == 2);
  CHECK(mixed.items[0].state == PlanState::Ready);
  CHECK(mixed.items[0].new_name == "00-001-Report.TXT");

  RuleSet loop;
  const json loopSet = json::parse(R"json([
    {"type":"script","script":"while (true) {}"}
  ])json");
  REQUIRE(ParseRuleSet(loopSet, loop, code, message));
  const Plan loopPlan = BuildPlan(sources, loop);
  REQUIRE(loopPlan.items.size() == 2);
  CHECK(loopPlan.items[0].state == PlanState::Error);
  CHECK(loopPlan.items[0].code == "script_too_complex");
  CHECK(loopPlan.summary.error == 2);
  CHECK(loopPlan.summary.ready == 0);
}

TEST_CASE("script rule works for directories when directories are allowed") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"Project Folder";
  std::filesystem::create_directories(folder);
  NameOutcome outcome = ApplyScriptRule(
      "return (isDir() ? \"D-\" : \"F-\") + name() + ext();", folder);
  INFO(outcome.message);
  REQUIRE(outcome.ok);
  CHECK(outcome.new_name == "D-Project Folder");

  RuleSet rules;
  std::string code;
  std::string message;
  const json ruleSet = json::parse(
      R"json([{"type":"script","script":"return (isDir() ? \"D-\" : \"F-\") + name() + ext();"}])json");
  REQUIRE(ParseRuleSet(ruleSet, rules, code, message));
  const Plan plan = BuildPlan({PathToUtf8(folder)}, rules, {}, true);
  REQUIRE(plan.items.size() == 1);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].new_name == "D-Project Folder");
}

// ---------------------------------------------------------------------------
// RULE-017: rule parsing and API surface
// ---------------------------------------------------------------------------

TEST_CASE("script rule parsing validates fields and rejects bad sources") {
  RuleSet rules;
  std::string code;
  std::string message;

  CHECK_FALSE(ParseRuleSet(json::parse(R"json([{"type":"script"}])json"), rules,
                           code, message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("script") != std::string::npos);

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"json([{"type":"script","script":123}])json"), rules, code,
      message));
  CHECK(code == "invalid_rules");

  CHECK_FALSE(ParseRuleSet(json::parse(R"json([{"type":"script","script":""}])json"),
                           rules, code, message));
  CHECK(code == "invalid_rules");

  const std::string tooLong(5000, 'x');
  CHECK_FALSE(ParseRuleSet(
      json::array({json{{"type", "script"}, {"script", tooLong}}}), rules, code,
      message));
  CHECK(code == "invalid_rules");

  // A script without a return statement is syntactically valid; it fails at
  // run time with script_error (a clear message, never an empty rename).
  CHECK(ParseScriptRule("let x = 1;", rules, code, message));
  {
    const ScriptOutcome outcome = RunScriptOn("let x = 1;", "report");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_error");
    CHECK(outcome.message.find("return") != std::string::npos);
  }

  CHECK_FALSE(ParseScriptRule("return name() +;", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK(message.find("line 1") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("return unknownFunction(name());", rules, code,
                              message));
  CHECK(code == "invalid_script");
  CHECK(message.find("unknown function") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("return missingVariable;", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK(message.find("unknown identifier") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("return name(1);", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK(message.find("wrong number of arguments") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("let a = 1; let a = 2; return name();", rules,
                              code, message));
  CHECK(code == "invalid_script");
  CHECK(message.find("duplicate variable") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("const a = 1; a = 2; return name();", rules, code,
                              message));
  CHECK(code == "invalid_script");
  CHECK(message.find("constant") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("break; return name();", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK(message.find("break") != std::string::npos);

  CHECK_FALSE(ParseScriptRule("return name().toUpperCase();", rules, code,
                              message));
  CHECK(code == "invalid_script");
  const bool mentionsWhitelist =
      message.find("whitelisted") != std::string::npos ||
      message.find("property access") != std::string::npos;
  CHECK(mentionsWhitelist);

  CHECK_FALSE(ParseScriptRule("return name().length();", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK_FALSE(ParseScriptRule("return lower(name(), ext());", rules, code,
                              message));
  CHECK(code == "invalid_script");
  CHECK_FALSE(ParseScriptRule("let a = 1; a(); return name();", rules, code,
                              message));
  CHECK(code == "invalid_script");
  CHECK(message.find("unknown function") != std::string::npos);

  // Valid scripts with modern syntax we do not support fail cleanly.
  CHECK_FALSE(ParseScriptRule("function f() { return name(); } return f();",
                              rules, code, message));
  CHECK(code == "invalid_script");
  CHECK_FALSE(ParseScriptRule("return (() => name())();", rules, code, message));
  CHECK(code == "invalid_script");
  CHECK_FALSE(ParseScriptRule("return {a: 1};", rules, code, message));
  CHECK(code == "invalid_script");
}

TEST_CASE("script whitelist is explicit and excludes host capabilities") {
  const std::vector<std::string> names = ScriptFunctionNames();
  REQUIRE_FALSE(names.empty());
  CHECK(std::is_sorted(names.begin(), names.end()));
  const auto has = [&](const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
  };
  for (const char* expected :
       {"name", "ext", "full", "parent", "index", "isDir", "lower", "upper",
        "title", "capitalize", "trim", "trimStart", "trimEnd", "replace",
        "replaceFirst", "regex", "split", "join", "slice", "pad", "padStart",
        "padEnd", "repeat", "contains", "startsWith", "endsWith", "date",
        "pinyin"}) {
    INFO(expected);
    CHECK(has(expected));
  }
  for (const char* forbidden :
       {"eval", "Function", "require", "process", "fetch", "import", "new",
        "this", "constructor", "__proto__", "prototype", "setTimeout",
        "XMLHttpRequest", "WebSocket", "Deno", "Bun", "console", "fs", "os"}) {
    INFO(forbidden);
    CHECK_FALSE(has(forbidden));
  }
  const std::string summary = ScriptSubsetSummary();
  CHECK(summary.find("NOT full JavaScript") != std::string::npos);
  CHECK(summary.find("50 ms") != std::string::npos);
  CHECK(summary.find("10000 steps") != std::string::npos);
}

// ---------------------------------------------------------------------------
// RULE-017: sandbox boundary (forbidden capabilities)
// ---------------------------------------------------------------------------

TEST_CASE("script sandbox rejects file, network, process, reflection and eval") {
  const std::vector<std::string> forbidden = {
      "return require(\"fs\");",
      "return require('child_process').execSync('whoami');",
      "return process.exit(0);",
      "return process.env;",
      "return fetch(\"http://127.0.0.1:18420/api/v1/health\");",
      "return eval(\"name()\");",
      "return Function(\"return 1\")();",
      "return globalThis.process;",
      "return window.location;",
      "return document.cookie;",
      "return console.log(name());",
      "return setTimeout(\"x\", 1);",
      "return setInterval(\"x\", 1);",
      "return XMLHttpRequest;",
      "return WebSocket;",
      "return Deno.readTextFile(\"/etc/passwd\");",
      "return Bun.file(\"x\");",
      "return module.exports;",
      "return exports;",
      "return __dirname;",
      "return name.constructor;",
      "return name.__proto__;",
      "return name.prototype;",
      "return this.name;",
      "return new Date();",
      "return import(\"fs\");",
      "function f() { return name(); } return f();",
      "return {a: 1};",
      "return name().toUpperCase();",
  };
  for (const std::string& script : forbidden) {
    ExpectRejected(script, "invalid_script");
  }

  // Even if a caller bypasses ParseRuleSet, the sandbox itself refuses the
  // same scripts (defence in depth) and never touches the host.
  for (const char* script : {"return require(\"fs\");",
                             "return process.exit(1);",
                             "return fetch(\"http://x\");",
                             "return eval(\"1\");"}) {
    const ScriptOutcome outcome = RunScriptOn(script, "report", ".txt");
    INFO(script);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "invalid_script");
  }
}

TEST_CASE("script sandbox enforces loop, time, string, array and output budgets") {
  // Default budgets: 10000 steps / 50 ms.
  {
    const auto start = std::chrono::steady_clock::now();
    const ScriptOutcome outcome = RunScriptOn("while (true) {}", "report");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("step budget") != std::string::npos);
    CHECK(elapsed < 2000);
  }
  {
    const ScriptOutcome outcome = RunScriptOn("for (;;) {}", "report");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
  }
  {
    const ScriptOutcome outcome =
        RunScriptOn("let s = \"x\"; while (true) { s = s + s; } return s;",
                    "report");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("string") != std::string::npos);
  }
  {
    const ScriptOutcome outcome =
        RunScriptOn("return repeat(repeat(\"x\", 64), 64);", "report");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("output") != std::string::npos);
  }
  {
    const ScriptOutcome outcome =
        RunScriptOn("return repeat(repeat(\"x\", 64), 64) + \"y\";", "report");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
  }
  {
    // 301 split fields exceed the 256-element array limit.
    std::string longName;
    for (int index = 0; index < 300; ++index) {
      longName += "a-";
    }
    longName += "a";
    const ScriptOutcome outcome =
        RunScriptOn("return join(split(name(), \"-\"), \"|\");", longName, "");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("array") != std::string::npos);
  }
  {
    ScriptContext context = MakeContext("report", ".txt");
    context.name.assign(2000, 'a');
    const ScriptOutcome outcome =
        RunScript("return name() + ext();", context);
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("input") != std::string::npos);
  }
  {
    // 300-element array literal is rejected statically.
    std::string script = "return join([";
    for (int index = 0; index < 300; ++index) {
      script += (index == 0 ? "1" : ",1");
    }
    script += "], \"\");";
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseScriptRule(script, rules, code, message));
    CHECK(code == "invalid_script");
    CHECK(message.find("array literal") != std::string::npos);
  }
}

TEST_CASE("script sandbox wall-clock timeout is enforced and returns script_timeout") {
  ScriptLimits limits;
  limits.timeout_ms = 1;
  limits.max_steps = 1000000;
  const auto start = std::chrono::steady_clock::now();
  const ScriptOutcome outcome =
      RunScript("while (true) {}", MakeContext("report", ".txt"), limits);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  INFO(outcome.message);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "script_timeout");
  CHECK(outcome.message.find("ms execution budget") != std::string::npos);
  CHECK(elapsed < 2000);
}

TEST_CASE("script sandbox survives malformed and hostile input without crashing") {
  const std::vector<std::string> malformed = {
      "",
      "return (",
      "return name(",
      "return name())",
      "return 'unterminated",
      "return `unterminated",
      "return `a${`;",
      "/* unterminated comment",
      "return 1e999;",
      "return 0x10;",
      "return name() @ ext();",
      "return a & b;",
      "return a | b;",
      "return a ^ b;",
      "return ~a;",
      "return name() ** 2;",
      "let x = 1; x = ; return name();",
      "return \"\\uD800\";",
      "return \"\\q\";",
      "return \"\\0\";",
      "return \\u0041;",
  };
  for (const std::string& script : malformed) {
    const ScriptOutcome outcome = RunScriptOn(script, "report", ".txt");
    INFO("script: " << script);
    INFO("code: " << outcome.code);
    INFO("message: " << outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "invalid_script");
    CHECK_FALSE(outcome.message.empty());
  }

  // Deeply nested expressions are rejected statically instead of overflowing
  // the stack.
  {
    const std::string deep = "return " + std::string(150, '(') + "name()" +
                             std::string(150, ')') + ";";
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseScriptRule(deep, rules, code, message));
    CHECK(code == "invalid_script");
    CHECK(message.find("nested") != std::string::npos);
  }
  {
    const std::string deep = "return " + std::string(2000, '!') + "name();";
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseScriptRule(deep, rules, code, message));
    CHECK(code == "invalid_script");
  }
  {
    // A very long but syntactically valid chain must not blow the stack.
    std::string script = "return name()";
    for (int index = 0; index < 1500; ++index) {
      script += " + \"a\"";
    }
    script += ";";
    const ScriptOutcome outcome = RunScriptOn(script, "report", ".txt");
    INFO(outcome.code);
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    const bool bounded =
        outcome.code == "invalid_script" || outcome.code == "script_error" ||
        outcome.code == "script_too_complex";
    CHECK(bounded);
  }
  {
    // Oversized source is rejected before parsing.
    const std::string huge = "return name();" + std::string(5000, ' ');
    const ScriptOutcome outcome = RunScriptOn(huge, "report", ".txt");
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "invalid_script");
    CHECK(outcome.message.find("too long") != std::string::npos);
  }
  {
    // Valid unicode escapes (including a surrogate pair) still work.
    CHECK(ExpectScriptOutput("return \"\\u4E2D\\u6587\" + ext();", "x", ".txt") ==
          "中文.txt");
    CHECK(ExpectScriptOutput("return \"\\uD83D\\uDE00\" + ext();", "x", ".txt") ==
          "😀.txt");
  }
}

TEST_CASE("script sandbox handles runtime type errors as script_error") {
  const std::vector<std::string> runtimeErrors = {
      "return",
      "return lower(123);",
      "return join(name(), \"-\");",
      "return slice(123, 0, 1);",
      "let a = split(name(), \"-\"); return a[\"constructor\"];",
      "return pad(name(), -1);",
      "return pad(name(), 65);",
      "return pad(name(), 3, \"\");",
      "return repeat(name(), -1);",
      "return repeat(name(), 65);",
      "return replace(name(), \"\", \"x\");",
      "return 1 / 0;",
      "return 1 % 0;",
      "return -name();",
      "return name() < 1;",
  };
  for (const std::string& script : runtimeErrors) {
    const ScriptOutcome outcome = RunScriptOn(script, "report", ".txt");
    INFO("script: " << script);
    INFO("code: " << outcome.code);
    INFO("message: " << outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_error");
    CHECK_FALSE(outcome.message.empty());
  }
  CHECK(ExpectScriptOutput("return name() + 1;", "report") == "report1");
  CHECK(ExpectScriptOutput("return 1 + name();", "report") == "1report");

  // Runtime regex guards reuse the rules-layer safety checks.
  {
    const ScriptOutcome outcome =
        RunScriptOn("return regex(name(), \"(a+)+$\", \"x\");", "aaaaaa");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_too_complex");
    CHECK(outcome.message.find("regex") != std::string::npos);
  }
  {
    const ScriptOutcome outcome =
        RunScriptOn("return regex(name(), \"[\", \"x\");", "report");
    INFO(outcome.message);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.code == "script_error");
    CHECK(outcome.message.find("regex") != std::string::npos);
  }
}

TEST_CASE("script sandbox limits are configurable and clamped") {
  const ScriptLimits defaults = DefaultScriptLimits();
  CHECK(defaults.timeout_ms == 50);
  CHECK(defaults.max_steps == 10000);
  CHECK(defaults.max_source_length == 4096);
  CHECK(defaults.max_input_length == 1024);
  CHECK(defaults.max_output_length == 1024);
  CHECK(defaults.max_string_length == 4096);
  CHECK(defaults.max_array_length == 256);
  CHECK(defaults.max_depth == 32);

  ScriptLimits tiny;
  tiny.max_steps = 5;
  SetScriptLimits(tiny);
  CHECK(CurrentScriptLimits().max_steps == 5);
  const ScriptOutcome stepped = RunScriptOn("while (true) {}", "report");
  INFO(stepped.message);
  CHECK_FALSE(stepped.ok);
  CHECK(stepped.code == "script_too_complex");
  CHECK(stepped.message.find("5 steps") != std::string::npos);

  ScriptLimits clamped;
  clamped.timeout_ms = -10;
  clamped.max_steps = 0;
  clamped.max_source_length = 0;
  clamped.max_input_length = 0;
  clamped.max_output_length = 0;
  clamped.max_string_length = 0;
  clamped.max_array_length = 0;
  clamped.max_depth = 0;
  SetScriptLimits(clamped);
  const ScriptLimits current = CurrentScriptLimits();
  CHECK(current.timeout_ms == 1);
  CHECK(current.max_steps == 1);
  CHECK(current.max_source_length == 16);
  CHECK(current.max_input_length == 16);
  CHECK(current.max_output_length == 1);
  CHECK(current.max_string_length == 16);
  CHECK(current.max_array_length == 1);
  CHECK(current.max_depth == 4);
  ResetScriptLimits();
  CHECK(CurrentScriptLimits().max_steps == 10000);
  CHECK(CurrentScriptLimits().timeout_ms == 50);
}

// ---------------------------------------------------------------------------
// RULE-018: optional remote OpenAI-compatible assistant (library-level)
// ---------------------------------------------------------------------------

namespace {

class MockAiServer {
 public:
  MockAiServer() {
    server_.Post("/v1/chat/completions",
                 [this](const httplib::Request& request,
                        httplib::Response& response) {
                   int status = 200;
                   std::string body;
                   int delay = 0;
                   {
                     std::lock_guard<std::mutex> lock(mutex_);
                     ++request_count_;
                     last_body_ = request.body;
                     last_authorization_ =
                         request.get_header_value("Authorization");
                     status = status_;
                     body = response_body_;
                     delay = delay_ms_;
                   }
                   if (delay > 0) {
                     std::this_thread::sleep_for(
                         std::chrono::milliseconds(delay));
                   }
                   response.status = status;
                   response.set_content(body, "application/json");
                 });
    port_ = server_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }

  ~MockAiServer() {
    server_.stop();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  MockAiServer(const MockAiServer&) = delete;
  MockAiServer& operator=(const MockAiServer&) = delete;

  int port() const { return port_; }
  std::string base_url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/v1";
  }

  void set_response(int status, const std::string& body) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = status;
    response_body_ = body;
  }

  void set_delay(int milliseconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    delay_ms_ = milliseconds;
  }

  int request_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return request_count_;
  }

  std::string last_body() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_body_;
  }

  std::string last_authorization() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_authorization_;
  }

 private:
  httplib::Server server_;
  std::thread thread_;
  int port_ = 0;
  mutable std::mutex mutex_;
  int request_count_ = 0;
  std::string last_body_;
  std::string last_authorization_;
  int status_ = 200;
  std::string response_body_;
  int delay_ms_ = 0;
};

std::string ChatCompletionBody(const std::string& content) {
  json message;
  message["role"] = "assistant";
  message["content"] = content;
  json choice;
  choice["message"] = message;
  json body;
  body["choices"] = json::array({choice});
  return body.dump();
}

AssistantRemoteConfig MockAssistantConfig(const MockAiServer& server) {
  AssistantRemoteConfig config;
  config.enabled = true;
  config.base_url = server.base_url();
  config.model = "mock-model";
  config.api_key = "sk-test-secret-key-123";
  config.timeout_ms = 2000;
  return config;
}

void SetEnvVar(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (value == nullptr || value[0] == '\0') {
    unsetenv(name);
  } else {
    setenv(name, value, 1);
  }
#endif
}

void ClearAssistantEnv() {
  SetEnvVar("RENAMEHUB_AI_ENABLED", "");
  SetEnvVar("RENAMEHUB_AI_BASE_URL", "");
  SetEnvVar("RENAMEHUB_AI_MODEL", "");
  SetEnvVar("RENAMEHUB_AI_API_KEY", "");
  SetEnvVar("RENAMEHUB_AI_TIMEOUT_MS", "");
}

}  // namespace

TEST_CASE("assistant sanitizer and allowed rule types") {
  CHECK(SanitizeAssistantInstruction("  去掉开头的\n数字\t编号  ") ==
        "去掉开头的 数字 编号");
  CHECK(SanitizeAssistantInstruction("a\x01" "b\x7f" "c") == "abc");
  CHECK(SanitizeAssistantInstruction("   \n\t ") == "");
  const std::string long_input(600, 'x');
  CHECK(SanitizeAssistantInstruction(long_input).size() == 512);
  std::string chinese;
  for (int index = 0; index < 200; ++index) {
    chinese += "中";
  }
  const std::string cut = SanitizeAssistantInstruction(chinese);
  CHECK(cut.size() == 510);
  CHECK(cut.size() % 3 == 0);

  const std::vector<std::string> types = AssistantAllowedRuleTypes();
  CHECK(std::is_sorted(types.begin(), types.end()));
  const auto has = [&](const std::string& name) {
    return std::find(types.begin(), types.end(), name) != types.end();
  };
  CHECK(has("strip_prefix"));
  CHECK(has("case"));
  CHECK(has("extension"));
  CHECK(has("template"));
  CHECK(has("split_template"));
  CHECK_FALSE(has("script"));
  CHECK_FALSE(has("name_list"));
  CHECK_FALSE(has("name_map"));
  CHECK_FALSE(has("eval"));
}

TEST_CASE("assistant validates AI-proposed rule DSL") {
  std::string normalized;
  std::string code;
  std::string message;
  const auto validate = [&](const json& rules) {
    normalized.clear();
    code.clear();
    message.clear();
    return ValidateAssistantRulesJson(rules, normalized, code, message);
  };

  CHECK(validate(json::parse(
      R"json([{"type":"strip_prefix"},{"type":"case","mode":"lower"}])json")));
  CHECK(code.empty());
  const json parsed = json::parse(normalized);
  REQUIRE(parsed.is_array());
  CHECK(parsed.size() == 2);
  CHECK(parsed[0]["type"] == "strip_prefix");
  CHECK(parsed[1]["type"] == "case");
  CHECK(parsed[1]["mode"] == "lower");
  CHECK(normalized.find("script") == std::string::npos);

  // Script rules are never accepted from a remote model.
  CHECK_FALSE(validate(json::parse(
      R"json([{"type":"script","script":"return name();"}])json")));
  CHECK(code == "assistant_rejected_rules");
  CHECK(message.find("not allowed") != std::string::npos);

  // Unknown rule types are rejected.
  CHECK_FALSE(validate(json::parse(R"json([{"type":"rm_rf"}])json")));
  CHECK(code == "assistant_rejected_rules");

  // Unknown keys (including an injected script field) are stripped.
  CHECK(validate(json::parse(
      R"json([{"type":"strip_prefix","pattern":"^x","script":"return name();","command":"rm -rf /"}])json")));
  CHECK(normalized.find("script") == std::string::npos);
  CHECK(normalized.find("command") == std::string::npos);
  CHECK(normalized.find("^x") != std::string::npos);

  // The shared regex guard and field validation still apply.
  CHECK_FALSE(validate(json::parse(
      R"json([{"type":"regex_replace","pattern":"(a+)+$","replacement":"x"}])json")));
  CHECK(code == "assistant_rejected_rules");
  CHECK(message.find("DSL validation") != std::string::npos);
  CHECK_FALSE(validate(json::parse(R"json([{"type":"find_replace"}])json")));
  CHECK(code == "assistant_rejected_rules");

  CHECK_FALSE(validate(json::parse("[]")));
  CHECK(message.find("no rules") != std::string::npos);
  CHECK_FALSE(validate(json::parse("{}")));
  json many = json::array();
  for (int index = 0; index < 17; ++index) {
    many.push_back(json{{"type", "case"}, {"mode", "lower"}});
  }
  CHECK_FALSE(validate(many));
  CHECK(message.find("too many") != std::string::npos);
  CHECK_FALSE(validate(json::parse(
      R"json([{"type":"name_list","text":"a\nb"}])json")));
}

TEST_CASE("assistant remote config is disabled by default and read from env") {
  ClearAssistantEnv();
  AssistantRemoteConfig config = LoadAssistantRemoteConfigFromEnvironment();
  CHECK_FALSE(config.enabled);
  CHECK(config.config_error.empty());

  SetEnvVar("RENAMEHUB_AI_ENABLED", "1");
  config = LoadAssistantRemoteConfigFromEnvironment();
  CHECK(config.enabled);
  CHECK(config.config_error.find("RENAMEHUB_AI_BASE_URL") != std::string::npos);

  SetEnvVar("RENAMEHUB_AI_BASE_URL", "https://api.openai.com/v1");
  SetEnvVar("RENAMEHUB_AI_MODEL", "gpt-test");
  config = LoadAssistantRemoteConfigFromEnvironment();
  CHECK(config.enabled);
  CHECK(config.config_error.find("https") != std::string::npos);

  SetEnvVar("RENAMEHUB_AI_BASE_URL", "http://127.0.0.1:11434/v1");
  SetEnvVar("RENAMEHUB_AI_API_KEY", "sk-env-secret");
  SetEnvVar("RENAMEHUB_AI_TIMEOUT_MS", "1234");
  config = LoadAssistantRemoteConfigFromEnvironment();
  CHECK(config.enabled);
  CHECK(config.config_error.empty());
  CHECK(config.base_url == "http://127.0.0.1:11434/v1");
  CHECK(config.model == "gpt-test");
  CHECK(config.api_key == "sk-env-secret");
  CHECK(config.timeout_ms == 1234);

  SetEnvVar("RENAMEHUB_AI_TIMEOUT_MS", "999999");
  CHECK(LoadAssistantRemoteConfigFromEnvironment().timeout_ms == 60000);
  SetEnvVar("RENAMEHUB_AI_TIMEOUT_MS", "not-a-number");
  CHECK(LoadAssistantRemoteConfigFromEnvironment().timeout_ms == 8000);

  SetEnvVar("RENAMEHUB_AI_ENABLED", "0");
  config = LoadAssistantRemoteConfigFromEnvironment();
  CHECK_FALSE(config.enabled);
  ClearAssistantEnv();
}

TEST_CASE("assistant remote sends only the sanitized instruction and validates answers") {
  MockAiServer server;
  const std::string content = R"json({"rules":[{"type":"strip_prefix"},{"type":"case","mode":"lower"}],"explanations":["去掉开头编号","转小写"]})json";
  server.set_response(200, ChatCompletionBody(content));
  AssistantRemoteConfig config = MockAssistantConfig(server);
  const std::string instruction = "  去掉开头的\n数字编号并转小写  ";
  const AssistantRemoteResult result =
      RequestRemoteRuleSuggestion(config, instruction);
  INFO(result.code);
  INFO(result.message);
  REQUIRE(result.ok);
  const json rules = json::parse(result.rules_json);
  REQUIRE(rules.is_array());
  CHECK(rules.size() == 2);
  CHECK(rules[0]["type"] == "strip_prefix");
  CHECK(rules[1]["mode"] == "lower");
  REQUIRE(result.explanations.size() == 2);
  CHECK(result.explanations[0] == "去掉开头编号");
  CHECK(result.explanations[1] == "转小写");

  CHECK(server.request_count() == 1);
  CHECK(server.last_authorization() == "Bearer sk-test-secret-key-123");
  const std::string raw = server.last_body();
  const json request = json::parse(raw);
  CHECK(request["model"] == "mock-model");
  REQUIRE(request["messages"].size() == 2);
  CHECK(request["messages"][0]["role"] == "system");
  CHECK(request["messages"][1]["role"] == "user");
  CHECK(request["messages"][1]["content"] == "去掉开头的 数字编号并转小写");
  // Only the user instruction is sent: no file names, paths or contents.
  CHECK(raw.find("report.pdf") == std::string::npos);
  CHECK(raw.find("C:\\\\") == std::string::npos);
  CHECK(raw.find("file_content") == std::string::npos);
  CHECK(raw.find("sk-test-secret-key-123") == std::string::npos);
}

TEST_CASE("assistant remote rejects invalid or unsafe answers without leaking keys") {
  MockAiServer server;
  AssistantRemoteConfig config = MockAssistantConfig(server);
  const std::string secret = "sk-test-secret-key-123";
  const auto expect_failure = [&](const std::string& expected_code,
                                  const std::string& expected_text) {
    const AssistantRemoteResult result =
        RequestRemoteRuleSuggestion(config, "转小写");
    INFO(result.code);
    INFO(result.message);
    CHECK_FALSE(result.ok);
    CHECK(result.code == expected_code);
    CHECK(result.message.find(expected_text) != std::string::npos);
    CHECK(result.message.find(secret) == std::string::npos);
  };

  server.set_response(200, ChatCompletionBody("not json at all"));
  expect_failure("assistant_invalid_response", "JSON object");

  server.set_response(200, ChatCompletionBody(
      R"json({"rules":[{"type":"script","script":"return require('fs');"}]})json"));
  expect_failure("assistant_rejected_rules", "not allowed");

  server.set_response(200, ChatCompletionBody(
      R"json({"rules":[{"type":"regex_replace","pattern":"(a+)+$","replacement":"x"}]})json"));
  expect_failure("assistant_rejected_rules", "DSL validation");

  server.set_response(500, R"json({"error":"boom"})json");
  expect_failure("assistant_http_error", "500");

  server.set_response(401, R"json({"error":"bad key"})json");
  expect_failure("assistant_http_error", "401");

  server.set_response(200, R"json({"choices":[]})json");
  expect_failure("assistant_invalid_response", "choices");
}

TEST_CASE("assistant remote enforces timeouts and stays off unless enabled") {
  MockAiServer server;
  server.set_delay(250);
  server.set_response(200, ChatCompletionBody(
      R"json({"rules":[{"type":"case","mode":"lower"}]})json"));
  AssistantRemoteConfig config = MockAssistantConfig(server);
  const auto start = std::chrono::steady_clock::now();
  const AssistantRemoteResult timed_out =
      RequestRemoteRuleSuggestion(config, "lowercase", 80);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
  INFO(timed_out.code);
  INFO(timed_out.message);
  CHECK_FALSE(timed_out.ok);
  CHECK(timed_out.code == "assistant_timeout");
  CHECK(timed_out.message.find("timeout") != std::string::npos);
  CHECK(timed_out.message.find("sk-test-secret-key-123") == std::string::npos);
  CHECK(elapsed < 3000);
  // Let the mock handler finish before the server is destroyed.
  std::this_thread::sleep_for(std::chrono::milliseconds(400));

  AssistantRemoteConfig disabled;
  disabled.enabled = false;
  disabled.base_url = server.base_url();
  disabled.model = "mock-model";
  const int before = server.request_count();
  const AssistantRemoteResult off =
      RequestRemoteRuleSuggestion(disabled, "lowercase");
  CHECK_FALSE(off.ok);
  CHECK(off.code == "assistant_disabled");
  CHECK(server.request_count() == before);

  AssistantRemoteConfig https = MockAssistantConfig(server);
  https.base_url = "https://api.openai.com/v1";
  const AssistantRemoteResult tls =
      RequestRemoteRuleSuggestion(https, "lowercase");
  CHECK_FALSE(tls.ok);
  CHECK(tls.code == "assistant_config");
  CHECK(tls.message.find("https") != std::string::npos);
  CHECK(server.request_count() == before);
}
