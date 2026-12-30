#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/metadata.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#endif

namespace {

using json = nlohmann::json;
using namespace rh;

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-tests-" + GenerateRandomHex(8));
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

std::string ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("rule transformations preserve extension and order") {
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])"),
      rules, code, message));

  const NameOutcome stripped =
      ApplyRuleSet(Utf8ToPath("C:\\work\\001-blueprint.pdf"), rules);
  REQUIRE(stripped.ok);
  CHECK(stripped.changed);
  CHECK(stripped.new_name == "blueprint.pdf");

  const NameOutcome unchanged =
      ApplyRuleSet(Utf8ToPath("C:\\work\\blueprint.pdf"), rules);
  REQUIRE(unchanged.ok);
  CHECK_FALSE(unchanged.changed);

  REQUIRE(ParseRuleSet(json::parse(R"([{"type":"parent_name"}])"), rules, code,
                       message));
  const NameOutcome parent =
      ApplyRuleSet(Utf8ToPath("C:\\projects\\medical\\001-blueprint.pdf"), rules);
  REQUIRE(parent.ok);
  CHECK(parent.new_name == "medical.pdf");

  const NameOutcome root =
      ApplyRuleSet(Utf8ToPath("C:\\001-blueprint.pdf"), rules);
  CHECK_FALSE(root.ok);
  CHECK(root.code == "parent_name_unavailable");
}

TEST_CASE("rule parsing rejects invalid rule definitions") {
  RuleSet rules;
  std::string code;
  std::string message;
  CHECK_FALSE(ParseRuleSet(json::parse(R"({"type":"strip_prefix"})"), rules,
                           code, message));
  CHECK(code == "invalid_rules");

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"strip_prefix","pattern":"["}])"), rules, code,
      message));
  CHECK(code == "invalid_rules");

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"unsupported"}])"), rules, code, message));
  CHECK(code == "invalid_rules");
}

TEST_CASE("file name validation catches Windows restrictions") {
  std::string reason;
  CHECK(ValidateFileNameUtf8("正常名称.txt", reason));
  CHECK_FALSE(ValidateFileNameUtf8("CON.txt", reason));
  CHECK(reason == "reserved_name");
  CHECK_FALSE(ValidateFileNameUtf8("bad:name.txt", reason));
  CHECK(reason == "illegal_character");
  CHECK_FALSE(ValidateFileNameUtf8("trailing.", reason));
  CHECK(reason == "trailing_space_or_dot");
  CHECK_FALSE(ValidateFileNameUtf8("a/b.txt", reason));
}

TEST_CASE("planner detects conflicts and never overwrites") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"drawings";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-alpha.txt");
  const auto second = WriteFile(folder, L"002-beta.txt");
  WriteFile(folder, L"alpha.txt");

  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])"),
      rules, code, message));

  const Plan plan = BuildPlan({PathToUtf8(first), PathToUtf8(second)}, rules);
  REQUIRE(plan.items.size() == 2);
  CHECK(plan.items[0].state == PlanState::Conflict);
  CHECK(plan.items[0].code == "target_exists");
  CHECK(plan.items[1].state == PlanState::Ready);
  CHECK(plan.summary.conflict == 1);

  const Plan unchanged = BuildPlan({PathToUtf8(folder / L"alpha.txt")}, rules);
  REQUIRE(unchanged.items.size() == 1);
  CHECK(unchanged.items[0].state == PlanState::Unchanged);
}

TEST_CASE("parent name duplicate targets are blocked") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"medical";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"a.pdf");
  const auto second = WriteFile(folder, L"b.pdf");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(json::parse(R"([{"type":"parent_name"}])"), rules, code,
                       message));
  const Plan plan = BuildPlan({PathToUtf8(first), PathToUtf8(second)}, rules);
  REQUIRE(plan.items.size() == 2);
  CHECK(plan.items[0].state == PlanState::Conflict);
  CHECK(plan.items[1].state == PlanState::Conflict);
  CHECK(plan.items[0].code == "duplicate_target");
}

TEST_CASE("local hub executes and undoes a batch") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"batch";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-alpha.txt");
  const auto second = WriteFile(folder, L"002-beta.txt");
  const std::filesystem::path dataDir = temp.path / L"data";

  LocalHub hub(PathToUtf8(dataDir));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = {PathToUtf8(first), PathToUtf8(second)};
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");

  int status = 200;
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(applied["data"]["summary"]["done"] == 2);
  CHECK(std::filesystem::exists(folder / L"alpha.txt"));
  CHECK(std::filesystem::exists(folder / L"beta.txt"));
  CHECK_FALSE(std::filesystem::exists(first));
  CHECK_FALSE(std::filesystem::exists(second));

  const std::string jobId = applied["data"]["id"].get<std::string>();
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(undone["ok"].get<bool>());
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(first));
  CHECK(std::filesystem::exists(second));
  CHECK_FALSE(std::filesystem::exists(folder / L"alpha.txt"));
  CHECK_FALSE(std::filesystem::exists(folder / L"beta.txt"));
}

TEST_CASE("local hub refuses to apply a conflicted plan") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"drawings";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-alpha.txt");
  WriteFile(folder, L"alpha.txt");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  json request;
  request["paths"] = {PathToUtf8(first)};
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  int status = 200;
  const json result = hub.Apply(request, status, code, message);
  CHECK(status == 409);
  CHECK_FALSE(result["ok"].get<bool>());
  CHECK(result["code"] == "plan_blocked");
  CHECK(std::filesystem::exists(first));
  CHECK(std::filesystem::exists(folder / L"alpha.txt"));
}

TEST_CASE("local hub web requirements need absolute paths") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  json request;
  request["paths"] = json::array({"relative.txt"});
  request["rules"] = json::array();
  int status = 200;
  const json preview = hub.Preview(request, status, code, message);
  CHECK(status == 200);
  REQUIRE(preview["ok"].get<bool>());
  REQUIRE(preview["data"]["items"].size() == 1);
  CHECK(preview["data"]["items"][0]["code"] == "path_not_absolute");
}

TEST_CASE("find replace and regex replace transform the stem") {
  RuleSet rules;
  std::string code;
  std::string message;

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"find_replace","search":" ","replace":"_","match":"all","case_sensitive":false}])"),
      rules, code, message));
  const NameOutcome replaced =
      ApplyRuleSet(Utf8ToPath("C:\\work\\Report Final.PDF"), rules);
  REQUIRE(replaced.ok);
  CHECK(replaced.new_name == "Report_Final.PDF");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"find_replace","search":"report","replace":"summary","match":"first","case_sensitive":false}])"),
      rules, code, message));
  const NameOutcome firstOnly =
      ApplyRuleSet(Utf8ToPath("C:\\work\\Report-Report.pdf"), rules);
  REQUIRE(firstOnly.ok);
  CHECK(firstOnly.new_name == "summary-Report.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"json([{"type":"regex_replace","pattern":"([0-9]{4})-([0-9]{2})","replacement":"$2-$1"}])json"),
      rules, code, message));
  const NameOutcome regrouped =
      ApplyRuleSet(Utf8ToPath("C:\\work\\2026-12-doc.pdf"), rules);
  REQUIRE(regrouped.ok);
  CHECK(regrouped.new_name == "12-2026-doc.pdf");
}

TEST_CASE("case, prefix, suffix and trim rules") {
  RuleSet rules;
  std::string code;
  std::string message;

  REQUIRE(ParseRuleSet(json::parse(R"([{"type":"case","mode":"title"}])"),
                       rules, code, message));
  const NameOutcome title =
      ApplyRuleSet(Utf8ToPath("C:\\work\\annual report-final_v2.pdf"), rules);
  REQUIRE(title.ok);
  CHECK(title.new_name == "Annual Report-Final_V2.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"add_prefix","text":"2026-"},{"type":"add_suffix","text":"-v2"}])"),
      rules, code, message));
  const NameOutcome decorated =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules);
  REQUIRE(decorated.ok);
  CHECK(decorated.new_name == "2026-report-v2.pdf");

  REQUIRE(ParseRuleSet(json::parse(R"([{"type":"trim","mode":"both"}])"), rules,
                       code, message));
  const NameOutcome trimmed =
      ApplyRuleSet(Utf8ToPath("C:\\work\\  report  .pdf"), rules);
  REQUIRE(trimmed.ok);
  CHECK(trimmed.new_name == "report.pdf");

  REQUIRE(ParseRuleSet(json::parse(R"([{"type":"case","mode":"upper"}])"), rules,
                       code, message));
  const NameOutcome upper =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules);
  REQUIRE(upper.ok);
  CHECK(upper.new_name == "REPORT.pdf");
}

TEST_CASE("suffix strip and numbering rules") {
  RuleSet rules;
  std::string code;
  std::string message;

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"strip_suffix","pattern":"[-_ ]v[0-9]+$"}])"),
      rules, code, message));
  const NameOutcome stripped =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report_v2.pdf"), rules);
  REQUIRE(stripped.ok);
  CHECK(stripped.new_name == "report.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"numbering","start":10,"step":5,"padding":3,"separator":"-","position":"prefix"}])"),
      rules, code, message));
  const NameOutcome prefixed =
      ApplyRuleSet(Utf8ToPath("C:\\work\\photo.jpg"), rules, 2);
  REQUIRE(prefixed.ok);
  CHECK(prefixed.new_name == "020-photo.jpg");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"numbering","start":1,"step":1,"padding":2,"separator":"_","position":"suffix"}])"),
      rules, code, message));
  const NameOutcome suffixed =
      ApplyRuleSet(Utf8ToPath("C:\\work\\scan.pdf"), rules, 0);
  REQUIRE(suffixed.ok);
  CHECK(suffixed.new_name == "scan_01.pdf");
}

TEST_CASE("new rule definitions are validated") {
  RuleSet rules;
  std::string code;
  std::string message;
  const std::vector<std::string> invalid = {
      R"([{"type":"find_replace","replace":"x"}])",
      R"([{"type":"case","mode":"snake"}])",
      R"([{"type":"numbering","step":0}])",
      R"([{"type":"regex_replace","pattern":"["}])",
      R"([{"type":"add_prefix"}])",
      R"([{"type":"trim","mode":"middle"}])",
      R"([{"type":"strip_suffix","pattern":"("}])",
  };
  for (const std::string& definition : invalid) {
    CHECK_FALSE(ParseRuleSet(json::parse(definition), rules, code, message));
    CHECK(code == "invalid_rules");
  }
}

TEST_CASE("numbering gives each batch item a distinct target") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"scans";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"a.pdf");
  const auto second = WriteFile(folder, L"b.pdf");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"numbering","start":1,"step":1,"padding":2,"separator":"-","position":"prefix"}])"),
      rules, code, message));
  const Plan plan = BuildPlan({PathToUtf8(first), PathToUtf8(second)}, rules);
  REQUIRE(plan.items.size() == 2);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].new_name == "01-a.pdf");
  CHECK(plan.items[1].state == PlanState::Ready);
  CHECK(plan.items[1].new_name == "02-b.pdf");
}

TEST_CASE("date and template rules render file metadata") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"metadata";
  std::filesystem::create_directories(folder);
  const auto file = WriteFile(folder, L"report.pdf", "x");
  RuleSet rules;
  std::string code;
  std::string message;

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"date","format":"yyyyMMdd","position":"prefix","separator":"-"}])"),
      rules, code, message));
  const NameOutcome dated = ApplyRuleSet(file, rules);
  REQUIRE(dated.ok);
  CHECK(std::regex_match(dated.new_name,
                         std::regex(R"(^[0-9]{8}-report\.pdf$)")));

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"template","text":"{name}-{index:3}{ext}"}])"),
      rules, code, message));
  const NameOutcome indexed = ApplyRuleSet(file, rules, 4);
  REQUIRE(indexed.ok);
  CHECK(indexed.new_name == "report-005.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"template","text":"{parent}-{name}{ext}"}])"),
      rules, code, message));
  const NameOutcome parented = ApplyRuleSet(file, rules);
  REQUIRE(parented.ok);
  CHECK(parented.new_name == "metadata-report.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"template","text":"{name}-{date:yyyy}{ext}"}])"),
      rules, code, message));
  const NameOutcome yearTemplate = ApplyRuleSet(file, rules);
  REQUIRE(yearTemplate.ok);
  CHECK(std::regex_match(yearTemplate.new_name,
                         std::regex(R"(^report-[0-9]{4}\.pdf$)")));

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"template","text":"{name}-{size}{ext}"}])"),
      rules, code, message));
  const NameOutcome sized = ApplyRuleSet(file, rules);
  REQUIRE(sized.ok);
  CHECK(sized.new_name == "report-1.pdf");
}

TEST_CASE("template and date definitions are validated") {
  RuleSet rules;
  std::string code;
  std::string message;
  const std::vector<std::string> invalid = {
      R"([{"type":"template"}])",
      R"([{"type":"template","text":"{unknown}"}])",
      R"([{"type":"template","text":"{name"}])",
      R"([{"type":"template","text":"{name:x}"}])",
      R"([{"type":"template","text":"{index:0}"}])",
      R"([{"type":"template","text":"{index:99999999999999999999}"}])",
      R"([{"type":"template","text":"name}"}])",
      R"([{"type":"date","format":"yyyy{MM}"}])",
      R"([{"type":"date","position":"middle"}])",
  };
  for (const std::string& definition : invalid) {
    CHECK_FALSE(ParseRuleSet(json::parse(definition), rules, code, message));
    CHECK(code == "invalid_rules");
  }
}

TEST_CASE("filters skip files by include and exclude globs") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"filters";
  std::filesystem::create_directories(folder);
  const auto pdf = WriteFile(folder, L"a.pdf");
  const auto txt = WriteFile(folder, L"b.txt");
  const auto lock = WriteFile(folder, L"~$a.pdf");
  const auto upper = WriteFile(folder, L"c.PDF");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"add_prefix","text":"new-"}])"), rules, code,
      message));
  Filters filters;
  filters.include = {"*.pdf"};
  filters.exclude = {"~$*"};
  const Plan plan = BuildPlan(
      {PathToUtf8(pdf), PathToUtf8(txt), PathToUtf8(lock), PathToUtf8(upper)},
      rules, filters);
  REQUIRE(plan.items.size() == 4);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[1].state == PlanState::Skipped);
  CHECK(plan.items[1].code == "filtered_out");
  CHECK(plan.items[2].state == PlanState::Skipped);
  CHECK(plan.items[3].state == PlanState::Ready);
  CHECK(plan.summary.ready == 2);
  CHECK(plan.summary.skipped == 2);
}

TEST_CASE("local hub applies filters and records skipped items") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"filter-hub";
  std::filesystem::create_directories(folder);
  const auto pdf = WriteFile(folder, L"a.pdf");
  const auto txt = WriteFile(folder, L"b.txt");
  const auto lock = WriteFile(folder, L"~$a.pdf");
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = {PathToUtf8(pdf), PathToUtf8(txt), PathToUtf8(lock)};
  request["rules"] = json::parse(R"([{"type":"add_prefix","text":"new-"}])");
  request["filters"] = json::parse(R"({"include":"*.pdf","exclude":["~$*"]})");

  int status = 200;
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(preview["data"]["summary"]["ready"] == 1);
  CHECK(preview["data"]["summary"]["skipped"] == 2);

  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(applied["data"]["summary"]["done"] == 1);
  CHECK(applied["data"]["summary"]["skipped"] == 2);
  CHECK(std::filesystem::exists(folder / L"new-a.pdf"));
  CHECK(std::filesystem::exists(txt));
  CHECK(std::filesystem::exists(lock));

  const std::string jobId = applied["data"]["id"].get<std::string>();
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(pdf));
}

TEST_CASE("new rule types cover name list, position delete, extension and chinese") {
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"name_list","text":"甲.pdf\n乙.pdf"}])"), rules,
      code, message));
  const NameOutcome first =
      ApplyRuleSet(Utf8ToPath("C:\\work\\001-a.txt"), rules, 0);
  REQUIRE(first.ok);
  CHECK(first.new_name == "甲.pdf");
  const NameOutcome second =
      ApplyRuleSet(Utf8ToPath("C:\\work\\002-b.txt"), rules, 1);
  REQUIRE(second.ok);
  CHECK(second.new_name == "乙.pdf");
  const NameOutcome exhausted =
      ApplyRuleSet(Utf8ToPath("C:\\work\\003-c.txt"), rules, 2);
  CHECK_FALSE(exhausted.ok);
  CHECK(exhausted.code == "name_list_exhausted");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"delete_position","start":1,"step":4}])"), rules,
      code, message));
  const NameOutcome deleted =
      ApplyRuleSet(Utf8ToPath("C:\\work\\001-report.pdf"), rules);
  REQUIRE(deleted.ok);
  CHECK(deleted.new_name == "report.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"extension","mode":"set","text":"pdf"}])"), rules,
      code, message));
  const NameOutcome extension =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.txt"), rules);
  REQUIRE(extension.ok);
  CHECK(extension.new_name == "report.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"numbering","mode":"alpha","position":"only"}])"),
      rules, code, message));
  const NameOutcome alpha =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules, 1);
  REQUIRE(alpha.ok);
  CHECK(alpha.new_name == "b.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"chinese_convert","mode":"simplified"}])"),
      rules, code, message));
  const NameOutcome converted =
      ApplyRuleSet(Utf8ToPath("C:\\work\\001-報告.pdf"), rules);
  REQUIRE(converted.ok);
  CHECK(converted.new_name == "001-报告.pdf");
}

TEST_CASE("mixed batches rename files and folders to the same base name") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"mixed";
  std::filesystem::create_directories(folder / L"001-报告");
  const auto file = WriteFile(folder, L"001-报告.pdf");
  const auto dir = folder / L"001-报告";

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = {PathToUtf8(dir), PathToUtf8(file)};
  request["kind"] = "mixed";
  request["rules"] = json::parse(R"([{"type":"strip_prefix"}])");

  int status = 200;
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(preview["data"]["summary"]["ready"] == 2);
  CHECK(preview["data"]["items"][0]["new_name"] == "报告");
  CHECK(preview["data"]["items"][1]["new_name"] == "报告.pdf");

  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(std::filesystem::is_directory(folder / L"报告"));
  CHECK(std::filesystem::exists(folder / L"报告.pdf"));

  const std::string jobId = applied["data"]["id"].get<std::string>();
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::is_directory(folder / L"001-报告"));
  CHECK(std::filesystem::exists(folder / L"001-报告.pdf"));
}

TEST_CASE("output modes copy and move into another directory and undo") {
  TempDirectory temp;
  const std::filesystem::path source = temp.path / L"source";
  const std::filesystem::path copyTarget = temp.path / L"copies";
  const std::filesystem::path moveTarget = temp.path / L"moved";
  std::filesystem::create_directories(source);
  std::filesystem::create_directories(copyTarget);
  std::filesystem::create_directories(moveTarget);
  const auto file = WriteFile(source, L"001-report.txt");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json copyRequest;
  copyRequest["paths"] = {PathToUtf8(file)};
  copyRequest["rules"] = json::parse(R"([{"type":"add_prefix","text":"new-"}])");
  copyRequest["output"] = {
      {"mode", "copy"}, {"dir", PathToUtf8(copyTarget)}};
  int status = 200;
  const json copied = hub.Apply(copyRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(copied["data"]["state"] == "succeeded");
  CHECK(copied["data"]["output_mode"] == "copy");
  CHECK(std::filesystem::exists(source / L"001-report.txt"));
  CHECK(std::filesystem::exists(copyTarget / L"new-001-report.txt"));

  const json copyUndone = hub.Undo(copied["data"]["id"].get<std::string>(),
                                   status, code, message);
  REQUIRE(status == 200);
  CHECK(copyUndone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(source / L"001-report.txt"));
  CHECK_FALSE(std::filesystem::exists(copyTarget / L"new-001-report.txt"));

  json moveRequest;
  moveRequest["paths"] = {PathToUtf8(file)};
  moveRequest["rules"] = json::parse(R"([{"type":"add_prefix","text":"moved-"}])");
  moveRequest["output"] = {
      {"mode", "move"}, {"dir", PathToUtf8(moveTarget)}};
  const json moved = hub.Apply(moveRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(moved["data"]["state"] == "succeeded");
  CHECK_FALSE(std::filesystem::exists(source / L"001-report.txt"));
  CHECK(std::filesystem::exists(moveTarget / L"moved-001-report.txt"));

  const json moveUndone = hub.Undo(moved["data"]["id"].get<std::string>(),
                                   status, code, message);
  REQUIRE(status == 200);
  CHECK(moveUndone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(source / L"001-report.txt"));
  CHECK_FALSE(std::filesystem::exists(moveTarget / L"moved-001-report.txt"));
}

TEST_CASE("time attributes, extraction and folder creation") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"tools";
  std::filesystem::create_directories(folder);
  const auto file = WriteFile(folder, L"report.txt", "hello");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  int status = 200;
  json timeRequest;
  timeRequest["paths"] = {PathToUtf8(file)};
  timeRequest["preview"] = true;
  const json timePreview = hub.TimeAttributes(timeRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(timePreview["data"]["items"][0]["exists"] == true);

  timeRequest["preview"] = false;
  timeRequest["set_modified"] = true;
  timeRequest["modified"] = "2026-01-02T03:04:05";
  const json timeApplied = hub.TimeAttributes(timeRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(timeApplied["data"]["updated"] == 1);

  json extractRequest;
  extractRequest["paths"] = {PathToUtf8(file)};
  extractRequest["include_extension"] = true;
  extractRequest["include_path"] = true;
  extractRequest["include_modified"] = true;
  extractRequest["output_dir"] = PathToUtf8(folder);
  extractRequest["file_name"] = "清单";
  const json extracted = hub.Extract(extractRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(extracted["data"]["count"] == 1);
  CHECK(std::filesystem::exists(folder / L"清单.csv"));

  json mkdirRequest;
  mkdirRequest["parent"] = PathToUtf8(folder);
  mkdirRequest["name"] = "项目";
  mkdirRequest["count"] = 3;
  mkdirRequest["padding"] = 2;
  mkdirRequest["start"] = 1;
  mkdirRequest["step"] = 1;
  mkdirRequest["separator"] = "-";
  mkdirRequest["position"] = "prefix";
  const json made = hub.MakeFolders(mkdirRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(made["data"]["created"].size() == 3);
  CHECK(std::filesystem::is_directory(folder / L"01-项目"));
  CHECK(std::filesystem::is_directory(folder / L"03-项目"));
}

TEST_CASE("extraction exports CSV, TXT and XLSX with selected columns") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"export-src";
  const std::filesystem::path output = temp.path / L"export-out";
  std::filesystem::create_directories(folder);
  std::filesystem::create_directories(output);
  const auto alpha = WriteFile(folder, L"alpha.txt", "alpha");
  const auto beta = WriteFile(folder, L"beta,report.csv", "beta");
  const auto ampersand = WriteFile(folder, L"A&B.txt", "ampersand");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  auto baseRequest = [&]() {
    json request;
    request["paths"] = {
        PathToUtf8(alpha), PathToUtf8(beta), PathToUtf8(ampersand)};
    request["include_extension"] = true;
    request["include_path"] = true;
    request["include_modified"] = true;
    request["output_dir"] = PathToUtf8(output);
    request["file_name"] = "清单";
    return request;
  };

  // Default format stays CSV (backwards compatible) and quotes every field.
  const json csvResult = hub.Extract(baseRequest(), status, code, message);
  REQUIRE(status == 200);
  CHECK(csvResult["data"]["count"] == 3);
  CHECK(csvResult["data"]["format"] == "csv");
  CHECK(csvResult["data"]["file"] == PathToUtf8(output / L"清单.csv"));
  const std::string csv = ReadFileBytes(output / L"清单.csv");
  REQUIRE(csv.size() > 3);
  CHECK(csv.substr(0, 3) == "\xEF\xBB\xBF");
  CHECK(csv.find("\"名称\",\"路径\",\"修改时间\"\r\n") != std::string::npos);
  CHECK(csv.find("\"alpha.txt\",\"" + PathToUtf8(alpha) + "\"") !=
        std::string::npos);
  CHECK(csv.find("\"beta,report.csv\",\"" + PathToUtf8(beta) + "\"") !=
        std::string::npos);
  CHECK(csv.find("\"A&B.txt\"") != std::string::npos);

  // TXT: UTF-8 BOM, tab separated, same columns and row order.
  json txtRequest = baseRequest();
  txtRequest["format"] = "txt";
  const json txtResult = hub.Extract(txtRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(txtResult["data"]["count"] == 3);
  CHECK(txtResult["data"]["format"] == "txt");
  CHECK(txtResult["data"]["file"] == PathToUtf8(output / L"清单.txt"));
  const std::string txt = ReadFileBytes(output / L"清单.txt");
  REQUIRE(txt.size() > 3);
  CHECK(txt.substr(0, 3) == "\xEF\xBB\xBF");
  CHECK(txt.find("名称\t路径\t修改时间\r\n") != std::string::npos);
  CHECK(txt.find("alpha.txt\t" + PathToUtf8(alpha) + "\t") !=
        std::string::npos);
  CHECK(txt.find("A&B.txt\t" + PathToUtf8(ampersand) + "\t") !=
        std::string::npos);
  CHECK(txt.find("\"") == std::string::npos);
  CHECK(txt.find("\t\r\n") == std::string::npos);

  // XLSX: stored ZIP archive with the minimal OOXML package. This request
  // also exercises include_extension=false + include_created=true.
  json xlsxRequest = baseRequest();
  xlsxRequest["format"] = "xlsx";
  xlsxRequest["include_extension"] = false;
  xlsxRequest["include_modified"] = false;
  xlsxRequest["include_created"] = true;
  const json xlsxResult = hub.Extract(xlsxRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK(xlsxResult["data"]["count"] == 3);
  CHECK(xlsxResult["data"]["format"] == "xlsx");
  CHECK(xlsxResult["data"]["file"] == PathToUtf8(output / L"清单.xlsx"));
  const std::filesystem::path xlsxPath = output / L"清单.xlsx";
  REQUIRE(std::filesystem::exists(xlsxPath));
  CHECK_FALSE(std::filesystem::exists(output / L"清单.csv.csv"));
  const std::string xlsx = ReadFileBytes(xlsxPath);
  REQUIRE(xlsx.size() > 4);
  CHECK(xlsx.substr(0, 4) == std::string("PK\x03\x04", 4));
  // A valid ZIP ends with the end-of-central-directory record and lists its
  // entries in the central directory. Entries are stored uncompressed, so the
  // OOXML part names and XML text are visible directly in the archive.
  CHECK(xlsx.find("PK\x05\x06") != std::string::npos);
  CHECK(xlsx.find("PK\x01\x02") != std::string::npos);
  for (const char* name :
       {"[Content_Types].xml", "_rels/.rels", "xl/workbook.xml",
        "xl/_rels/workbook.xml.rels", "xl/worksheets/sheet1.xml"}) {
    INFO(name);
    CHECK(xlsx.find(name) != std::string::npos);
  }
  CHECK(xlsx.find("<c r=\"A1\" t=\"inlineStr\">") != std::string::npos);
  CHECK(xlsx.find("名称（不含扩展名）") != std::string::npos);
  CHECK(xlsx.find("路径") != std::string::npos);
  CHECK(xlsx.find("创建时间") != std::string::npos);
  CHECK(xlsx.find("修改时间") == std::string::npos);
  CHECK(xlsx.find("alpha") != std::string::npos);
  CHECK(xlsx.find("beta,report") != std::string::npos);
  CHECK(xlsx.find("A&amp;B") != std::string::npos);
  CHECK(xlsx.find("<row r=\"4\">") != std::string::npos);
  CHECK(xlsx.find("Sheet1") != std::string::npos);
  CHECK(xlsx.find("spreadsheetml.sheet.main+xml") != std::string::npos);
  CHECK(xlsx.find("worksheets/sheet1.xml") != std::string::npos);

  // Invalid formats are rejected before anything is written.
  std::filesystem::remove(output / L"清单.csv");
  json badRequest = baseRequest();
  badRequest["format"] = "pdf";
  status = 200;
  const json badFormat = hub.Extract(badRequest, status, code, message);
  CHECK(status == 422);
  CHECK(badFormat["ok"] == false);
  CHECK(badFormat["code"] == "invalid_request");
  CHECK_FALSE(std::filesystem::exists(output / L"清单.pdf"));
  CHECK_FALSE(std::filesystem::exists(output / L"清单.csv"));
  badRequest["format"] = 42;
  status = 200;
  const json badType = hub.Extract(badRequest, status, code, message);
  CHECK(status == 422);
  CHECK(badType["code"] == "invalid_request");

  // A file name that is invalid for the chosen extension is rejected.
  json badNameRequest = baseRequest();
  badNameRequest["format"] = "xlsx";
  badNameRequest["file_name"] = "CON";
  status = 200;
  const json badName = hub.Extract(badNameRequest, status, code, message);
  CHECK(status == 422);
  CHECK(badName["code"] == "invalid_file_name");

  // write_failed is reported when the target path cannot be written.
  std::filesystem::create_directory(output / L"占用.xlsx");
  json blockedRequest = baseRequest();
  blockedRequest["format"] = "xlsx";
  blockedRequest["file_name"] = "占用";
  status = 200;
  const json blocked = hub.Extract(blockedRequest, status, code, message);
  CHECK(status == 500);
  CHECK(blocked["code"] == "write_failed");
}

TEST_CASE("local hub clears job history without touching renamed files") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"clear-jobs";
  std::filesystem::create_directories(folder);
  const auto file = WriteFile(folder, L"001-report.txt");
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = {PathToUtf8(file)};
  request["rules"] = json::parse(R"([{"type":"add_prefix","text":"new-"}])");
  int status = 200;
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(std::filesystem::exists(folder / L"new-001-report.txt"));

  const json jobs = hub.Jobs(50, status, code, message);
  REQUIRE(status == 200);
  CHECK(jobs["data"]["jobs"].size() == 1);

  int deleted = 0;
  const json cleared = hub.ClearJobs(deleted, status, code, message);
  REQUIRE(status == 200);
  CHECK(deleted == 1);
  CHECK(cleared["data"]["deleted"] == 1);
  const json after = hub.Jobs(50, status, code, message);
  REQUIRE(status == 200);
  CHECK(after["data"]["jobs"].empty());
  // Clearing history must not rename, delete or restore any file.
  CHECK(std::filesystem::exists(folder / L"new-001-report.txt"));
  CHECK_FALSE(std::filesystem::exists(folder / L"001-report.txt"));
}

TEST_CASE("pinyin, name map and metadata template rules") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"advanced-rules";
  std::filesystem::create_directories(folder);
  const auto textFile = WriteFile(folder, L"报告A.txt");
  const auto pdfFile = WriteFile(
      folder, L"采购合同.pdf",
      "%PDF-1.4\n7 0 obj\n<</Title<FEFF62A5544A>/Author<FEFF5F204E09>>>>\n"
      "endobj\n%%EOF\n");

  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"pinyin","mode":"full"}])"), rules, code,
      message));
  const NameOutcome full =
      ApplyRuleSet(Utf8ToPath(PathToUtf8(textFile)), rules);
  REQUIRE(full.ok);
  CHECK(full.new_name == "baogaoA.txt");
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"pinyin","mode":"initials"}])"), rules, code,
      message));
  const NameOutcome initials =
      ApplyRuleSet(Utf8ToPath(PathToUtf8(textFile)), rules);
  REQUIRE(initials.ok);
  CHECK(initials.new_name == "bgA.txt");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"name_map","text":"a.pdf=>new-a.pdf\nb.txt=>new-b"}])"),
      rules, code, message));
  const NameOutcome mappedA =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), rules);
  REQUIRE(mappedA.ok);
  CHECK(mappedA.new_name == "new-a.pdf");
  const NameOutcome mappedB =
      ApplyRuleSet(Utf8ToPath("C:\\work\\b.txt"), rules);
  REQUIRE(mappedB.ok);
  CHECK(mappedB.new_name == "new-b.txt");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"template","text":"{meta:title}-{meta:author}{ext}"}])"),
      rules, code, message));
  const NameOutcome metadata =
      ApplyRuleSet(Utf8ToPath(PathToUtf8(pdfFile)), rules);
  REQUIRE(metadata.ok);
  CHECK(metadata.new_name == "报告-张三.pdf");

  REQUIRE(ParseRuleSet(
      json::parse(
          R"([{"type":"template","text":"{meta:title|无题}-{pinyin:initials}{ext}"}])"),
      rules, code, message));
  const NameOutcome fallback =
      ApplyRuleSet(Utf8ToPath(PathToUtf8(textFile)), rules);
  REQUIRE(fallback.ok);
  CHECK(fallback.new_name == "无题-bgA.txt");
}

TEST_CASE("conflict policies skip, suffix and backup replace") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"conflict";
  std::filesystem::create_directories(folder);
  const auto source = WriteFile(folder, L"a.txt", "A");
  WriteFile(folder, L"new-a.txt", "OLD");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"add_prefix","text":"new-"}])"), rules, code,
      message));
  const std::vector<std::string> sources = {PathToUtf8(source)};

  ConflictOptions skip;
  skip.policy = "skip";
  const Plan skipped = BuildPlan(sources, rules, {}, false, {}, true, skip);
  REQUIRE(skipped.items.size() == 1);
  CHECK(skipped.items[0].state == PlanState::Skipped);
  CHECK(skipped.items[0].code == "target_exists_skipped");

  ConflictOptions suffix;
  suffix.policy = "suffix";
  const Plan suffixed = BuildPlan(sources, rules, {}, false, {}, true, suffix);
  REQUIRE(suffixed.items.size() == 1);
  CHECK(suffixed.items[0].state == PlanState::Ready);
  CHECK(suffixed.items[0].new_name == "new-a (1).txt");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  REQUIRE(hub.Init(code, message));
  json request;
  request["paths"] = {PathToUtf8(source)};
  request["rules"] = json::parse(R"([{"type":"add_prefix","text":"new-"}])");
  request["conflict"] = {{"policy", "replace"}};
  int status = 200;
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(applied["data"]["conflict_policy"] == "replace");
  CHECK(applied["data"]["items"][0]["backup"].get<std::string>().size() > 0);
  CHECK(std::filesystem::exists(folder / L"new-a.txt"));

  const json undone = hub.Undo(applied["data"]["id"].get<std::string>(),
                               status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(folder / L"a.txt"));
  CHECK(std::filesystem::exists(folder / L"new-a.txt"));
  std::ifstream restored(folder / L"new-a.txt");
  std::string content((std::istreambuf_iterator<char>(restored)),
                      std::istreambuf_iterator<char>());
  CHECK(content == "OLD");
}

TEST_CASE("filters and recursive scan") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"scan";
  std::filesystem::create_directories(folder / L"sub" / L"deep");
  const auto smallPdf = WriteFile(folder, L"a.pdf", "a");
  WriteFile(folder, L"b.txt", "bbbbb");
  WriteFile(folder / L"sub", L"c.pdf", "cccccccccc");
  WriteFile(folder / L"sub" / L"deep", L"d.docx", "dddd");

  bool hasMore = false;
  std::string code;
  std::string message;
  const auto files = ScanDirectoryTree(folder, true, true, false, 100, hasMore,
                                       code, message);
  REQUIRE(files.has_value());
  CHECK(files->size() == 4);
  CHECK_FALSE(hasMore);
  const auto directories = ScanDirectoryTree(folder, true, false, true, 100,
                                              hasMore, code, message);
  REQUIRE(directories.has_value());
  CHECK(directories->size() == 2);
  const auto direct = ScanDirectoryTree(folder, false, true, false, 100,
                                        hasMore, code, message);
  REQUIRE(direct.has_value());
  CHECK(direct->size() == 2);

  RuleSet rules;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"add_prefix","text":"new-"}])"), rules, code,
      message));
  Filters filters;
  filters.extensions = {"pdf"};
  filters.min_size = 2;
  const std::vector<std::string> sources = {PathToUtf8(smallPdf),
                                            PathToUtf8(folder / L"sub" / L"c.pdf")};
  const Plan plan = BuildPlan(sources, rules, filters);
  REQUIRE(plan.items.size() == 2);
  CHECK(plan.items[0].state == PlanState::Skipped);
  CHECK(plan.items[1].state == PlanState::Ready);
  CHECK(plan.summary.ready == 1);
  CHECK(plan.summary.skipped == 1);
}

// ===========================================================================
// Round-1: job queue, pause/resume/cancel, priority, retry, idempotency
// (SAFE-006 / ENT-012). The tests use RH_TEST_ITEM_DELAY_MS to pace the worker
// so pause/cancel/priority boundaries are deterministic.
// ===========================================================================

#include <chrono>
#include <functional>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace {

void SetItemDelay(int milliseconds) {
#ifdef _WIN32
  _putenv_s("RH_TEST_ITEM_DELAY_MS", std::to_string(milliseconds).c_str());
#else
  (void)milliseconds;
#endif
}

json PollJob(LocalHub& hub, const std::string& jobId,
             const std::function<bool(const json&)>& predicate,
             int timeoutMs = 12000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  json last;
  while (std::chrono::steady_clock::now() < deadline) {
    int status = 200;
    std::string code;
    std::string message;
    last = hub.Job(jobId, status, code, message);
    if (last.value("ok", false) && predicate(last["data"])) {
      return last;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return last;
}

bool IsTerminalJob(const json& job) {
  const std::string state = job.value("state", std::string());
  return state == "succeeded" || state == "partial" || state == "failed" ||
         state == "cancelled" || state == "undone" || state == "undo_partial";
}

json SubmitAsync(LocalHub& hub, const json& request, int expectedStatus = 200) {
  int status = 200;
  std::string code;
  std::string message;
  json result = hub.ApplyAsync(request, status, code, message);
  CHECK(status == expectedStatus);
  return result;
}

}  // namespace

TEST_CASE("async job pauses between items and resumes to completion") {
  SetItemDelay(150);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-pause";
  std::filesystem::create_directories(folder);
  std::vector<std::filesystem::path> files;
  json paths = json::array();
  for (int index = 1; index <= 6; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "%03d-item%d.txt", index, index);
    files.push_back(WriteFile(folder, Utf8ToPath(name).wstring(), "data"));
    paths.push_back(PathToUtf8(files.back()));
  }

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = paths;
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["async"] = true;
  request["priority"] = 5;
  request["max_attempts"] = 2;

  const json accepted = SubmitAsync(hub, request);
  REQUIRE(accepted["ok"].get<bool>());
  const std::string jobId = accepted["data"]["id"].get<std::string>();
  CHECK(accepted["data"]["state"] == "running");
  CHECK(accepted["data"]["priority"] == 5);
  CHECK(accepted["data"]["max_attempts"] == 2);
  CHECK(accepted["data"]["can_pause"].get<bool>());

  // Wait until the worker has completed at least two items.
  const json running = PollJob(hub, jobId, [](const json& job) {
    return job["summary"]["done"].get<int>() >= 2;
  });
  REQUIRE(running["ok"].get<bool>());
  CHECK(running["data"]["state"] == "running");

  int status = 200;
  const json paused = hub.PauseJob(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(paused["ok"].get<bool>());
  CHECK(paused["data"]["state"] == "paused");
  CHECK(paused["data"]["can_resume"].get<bool>());
  CHECK_FALSE(paused["data"]["can_pause"].get<bool>());
  const int doneAtPause = paused["data"]["summary"]["done"].get<int>();
  CHECK(doneAtPause >= 2);
  CHECK(doneAtPause < 6);
  CHECK(paused["data"]["summary"]["pending"].get<int>() == 6 - doneAtPause);

  // While paused nothing else may run.
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  const json stillPaused = PollJob(hub, jobId, [](const json& job) {
    return job["state"] == "paused";
  });
  CHECK(stillPaused["data"]["state"] == "paused");
  CHECK(stillPaused["data"]["summary"]["done"].get<int>() == doneAtPause);

  // Resume: the worker picks the job up again and finishes the rest.
  const json resumed = hub.ResumeJob(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(resumed["ok"].get<bool>());
  CHECK(resumed["data"]["state"] == "running");
  const json finished = PollJob(hub, jobId, IsTerminalJob);
  REQUIRE(finished["ok"].get<bool>());
  CHECK(finished["data"]["state"] == "succeeded");
  CHECK(finished["data"]["summary"]["done"].get<int>() == 6);
  CHECK(finished["data"]["summary"]["failed"].get<int>() == 0);
  for (int index = 1; index <= 6; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "item%d.txt", index);
    CHECK(std::filesystem::exists(folder / Utf8ToPath(name)));
  }
  CHECK_FALSE(std::filesystem::exists(files.front()));

  // A paused/succeeded job rejects pause/resume transitions cleanly.
  const json pauseAgain = hub.PauseJob(jobId, status, code, message);
  CHECK(status == 409);
  CHECK(pauseAgain["code"] == "invalid_state");

  // Undo still works after pause/resume.
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(files.front()));
  SetItemDelay(0);
}

TEST_CASE("cancel marks remaining items and retry completes them") {
  SetItemDelay(150);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-cancel";
  std::filesystem::create_directories(folder);
  std::vector<std::filesystem::path> files;
  json paths = json::array();
  for (int index = 1; index <= 5; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "%03d-part%d.txt", index, index);
    files.push_back(WriteFile(folder, Utf8ToPath(name).wstring(), "data"));
    paths.push_back(PathToUtf8(files.back()));
  }

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = paths;
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["async"] = true;
  const json accepted = SubmitAsync(hub, request);
  REQUIRE(accepted["ok"].get<bool>());
  const std::string jobId = accepted["data"]["id"].get<std::string>();

  const json running = PollJob(hub, jobId, [](const json& job) {
    return job["summary"]["done"].get<int>() >= 2;
  });
  REQUIRE(running["ok"].get<bool>());

  int status = 200;
  const json cancelled = hub.CancelJob(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(cancelled["ok"].get<bool>());
  CHECK(cancelled["data"]["state"] == "cancelled");
  const int done = cancelled["data"]["summary"]["done"].get<int>();
  const int cancelledItems = cancelled["data"]["summary"]["cancelled"].get<int>();
  CHECK(done >= 2);
  CHECK(cancelledItems == 5 - done);
  CHECK(cancelled["data"]["summary"]["failed"].get<int>() == 0);
  CHECK(cancelled["data"]["can_undo"].get<bool>());
  CHECK(cancelled["data"]["can_retry"].get<bool>());
  CHECK_FALSE(cancelled["data"]["can_cancel"].get<bool>());
  for (const auto& item : cancelled["data"]["items"]) {
    if (item["status"] == "cancelled") {
      CHECK(item["code"] == "job_cancelled");
    }
  }
  // Executed items are renamed, cancelled items are still untouched.
  int renamed = 0;
  int untouched = 0;
  for (int index = 1; index <= 5; ++index) {
    char renamedName[32];
    std::snprintf(renamedName, sizeof(renamedName), "part%d.txt", index);
    if (std::filesystem::exists(folder / Utf8ToPath(renamedName))) {
      ++renamed;
    }
    if (std::filesystem::exists(files[static_cast<std::size_t>(index - 1)])) {
      ++untouched;
    }
  }
  CHECK(renamed == done);
  CHECK(untouched == 5 - done);

  // Cancelling again is idempotent; retrying a finished job is rejected.
  const json cancelAgain = hub.CancelJob(jobId, status, code, message);
  CHECK(status == 200);
  CHECK(cancelAgain["data"]["state"] == "cancelled");

  const json retried = hub.RetryJob(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(retried["ok"].get<bool>());
  CHECK(retried["data"]["state"] == "running");
  CHECK(retried["data"]["can_pause"].get<bool>());
  const json finished = PollJob(hub, jobId, IsTerminalJob);
  REQUIRE(finished["ok"].get<bool>());
  CHECK(finished["data"]["state"] == "succeeded");
  CHECK(finished["data"]["summary"]["done"].get<int>() == 5);
  CHECK(finished["data"]["summary"]["cancelled"].get<int>() == 0);
  CHECK(finished["data"]["attempt"].get<int>() == 2);

  const json retryAgain = hub.RetryJob(jobId, status, code, message);
  CHECK(status == 409);
  CHECK(retryAgain["code"] == "nothing_to_retry");

  // Undo the fully retried job.
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(files.front()));
  SetItemDelay(0);
}

TEST_CASE("priority queue runs high priority jobs first") {
  SetItemDelay(120);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-priority";
  std::filesystem::create_directories(folder);
  auto makeJob = [&](const wchar_t* prefix, int count) {
    json paths = json::array();
    for (int index = 1; index <= count; ++index) {
      wchar_t name[64];
      std::swprintf(name, 64, L"%ls-%03d.txt", prefix, index);
      paths.push_back(PathToUtf8(WriteFile(folder, name, "data")));
    }
    return paths;
  };
  const json pathsA = makeJob(L"a", 4);
  const json pathsLow = makeJob(L"l", 4);
  const json pathsHigh = makeJob(L"h", 1);

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json requestA;
  requestA["paths"] = pathsA;
  requestA["rules"] = json::parse(R"([{"type":"add_prefix","text":"done-"}])");
  requestA["async"] = true;
  requestA["priority"] = 5;
  const json acceptedA = SubmitAsync(hub, requestA);
  REQUIRE(acceptedA["ok"].get<bool>());
  const std::string jobA = acceptedA["data"]["id"].get<std::string>();
  // Wait until A is actively running so low/high queue behind it.
  const json aRunning = PollJob(hub, jobA, [](const json& job) {
    return job["summary"]["done"].get<int>() >= 1;
  });
  REQUIRE(aRunning["ok"].get<bool>());

  json requestLow;
  requestLow["paths"] = pathsLow;
  requestLow["rules"] = json::parse(R"([{"type":"add_prefix","text":"done-"}])");
  requestLow["async"] = true;
  requestLow["priority"] = 0;
  const json acceptedLow = SubmitAsync(hub, requestLow);
  REQUIRE(acceptedLow["ok"].get<bool>());
  const std::string jobLow = acceptedLow["data"]["id"].get<std::string>();

  json requestHigh;
  requestHigh["paths"] = pathsHigh;
  requestHigh["rules"] = json::parse(R"([{"type":"add_prefix","text":"done-"}])");
  requestHigh["async"] = true;
  requestHigh["priority"] = 20;
  const json acceptedHigh = SubmitAsync(hub, requestHigh);
  REQUIRE(acceptedHigh["ok"].get<bool>());
  const std::string jobHigh = acceptedHigh["data"]["id"].get<std::string>();

  const json highFinished = PollJob(hub, jobHigh, IsTerminalJob);
  REQUIRE(highFinished["ok"].get<bool>());
  CHECK(highFinished["data"]["state"] == "succeeded");
  // High priority (20) must finish before low priority (0) even though low
  // was submitted first.
  int lowStatus = 200;
  const json lowAtHighFinish = hub.Job(jobLow, lowStatus, code, message);
  REQUIRE(lowAtHighFinish["ok"].get<bool>());
  CHECK(lowAtHighFinish["data"]["state"] != "succeeded");
  CHECK(lowAtHighFinish["data"]["summary"]["done"].get<int>() < 4);

  const json lowFinished = PollJob(hub, jobLow, IsTerminalJob);
  CHECK(lowFinished["data"]["state"] == "succeeded");
  const json aFinished = PollJob(hub, jobA, IsTerminalJob);
  CHECK(aFinished["data"]["state"] == "succeeded");

  // Reprioritizing a finished job is rejected; filters use priority/state.
  int status = 200;
  const json reprioritized = hub.SetJobPriority(jobHigh, 1, status, code, message);
  CHECK(status == 409);
  CHECK(reprioritized["code"] == "invalid_state");

  JobListQuery highQuery;
  highQuery.limit = 50;
  highQuery.min_priority = 20;
  const json highList = hub.Jobs(highQuery, status, code, message);
  REQUIRE(status == 200);
  CHECK(highList["data"]["jobs"].size() == 1);
  CHECK(highList["data"]["jobs"][0]["id"] == jobHigh);

  JobListQuery succeededQuery;
  succeededQuery.limit = 50;
  succeededQuery.state = "succeeded";
  const json succeededList = hub.Jobs(succeededQuery, status, code, message);
  CHECK(succeededList["data"]["jobs"].size() == 3);

  JobListQuery failedQuery;
  failedQuery.limit = 50;
  failedQuery.state = "failed";
  const json failedList = hub.Jobs(failedQuery, status, code, message);
  CHECK(failedList["data"]["jobs"].empty());

  JobListQuery priorityOrder;
  priorityOrder.limit = 50;
  priorityOrder.order = "priority";
  const json ordered = hub.Jobs(priorityOrder, status, code, message);
  REQUIRE(ordered["data"]["jobs"].size() == 3);
  CHECK(ordered["data"]["jobs"][0]["id"] == jobHigh);
  SetItemDelay(0);
}

TEST_CASE("partial failure can be retried after the blocker is removed") {
  SetItemDelay(120);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-retry";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-a.txt", "A");
  const auto second = WriteFile(folder, L"002-b.txt", "B");
  const auto third = WriteFile(folder, L"003-c.txt", "C");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = json::array(
      {PathToUtf8(first), PathToUtf8(second), PathToUtf8(third)});
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["async"] = true;
  const json accepted = SubmitAsync(hub, request);
  REQUIRE(accepted["ok"].get<bool>());
  const std::string jobId = accepted["data"]["id"].get<std::string>();

  // The planner saw no conflicts; create the blocker before the worker reaches
  // item 2 (the worker is paced by RH_TEST_ITEM_DELAY_MS).
  WriteFile(folder, L"b.txt", "blocker");

  const json finished = PollJob(hub, jobId, IsTerminalJob);
  REQUIRE(finished["ok"].get<bool>());
  CHECK(finished["data"]["state"] == "partial");
  CHECK(finished["data"]["summary"]["done"].get<int>() == 2);
  CHECK(finished["data"]["summary"]["failed"].get<int>() == 1);
  CHECK(finished["data"]["can_retry"].get<bool>());
  const json failedItem = finished["data"]["items"][1];
  CHECK(failedItem["status"] == "failed");
  CHECK(failedItem["code"] == "target_exists");
  CHECK(std::filesystem::exists(folder / L"a.txt"));
  CHECK(std::filesystem::exists(folder / L"c.txt"));
  CHECK(ReadFileBytes(folder / L"b.txt") == "blocker");

  // Remove the blocker, then retry: only the failed item runs again.
  std::filesystem::remove(folder / L"b.txt");
  int status = 200;
  const json retried = hub.RetryJob(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(retried["ok"].get<bool>());
  CHECK(retried["data"]["state"] == "running");
  const json retriedDone = PollJob(hub, jobId, IsTerminalJob);
  REQUIRE(retriedDone["ok"].get<bool>());
  CHECK(retriedDone["data"]["state"] == "succeeded");
  CHECK(retriedDone["data"]["summary"]["done"].get<int>() == 3);
  CHECK(retriedDone["data"]["summary"]["failed"].get<int>() == 0);
  CHECK(retriedDone["data"]["attempt"].get<int>() == 2);
  CHECK(ReadFileBytes(folder / L"b.txt") == "B");

  // Undo restores all three originals.
  const json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(ReadFileBytes(first) == "A");
  CHECK(ReadFileBytes(second) == "B");
  CHECK(ReadFileBytes(third) == "C");
  SetItemDelay(0);
}

TEST_CASE("idempotency key replays the existing job") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-idem";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-idem.txt", "X");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = json::array({PathToUtf8(first)});
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["async"] = true;
  request["idempotency_key"] = "idem-key-001";

  const json firstSubmit = SubmitAsync(hub, request);
  REQUIRE(firstSubmit["ok"].get<bool>());
  const std::string jobId = firstSubmit["data"]["id"].get<std::string>();
  CHECK(firstSubmit["data"]["idempotency_key"] == "idem-key-001");

  const json secondSubmit = SubmitAsync(hub, request);
  REQUIRE(secondSubmit["ok"].get<bool>());
  CHECK(secondSubmit["data"]["id"] == jobId);
  CHECK(secondSubmit["data"]["idempotent_replay"].get<bool>());

  const json finished = PollJob(hub, jobId, IsTerminalJob);
  CHECK(finished["data"]["state"] == "succeeded");
  CHECK(std::filesystem::exists(folder / L"idem.txt"));

  int status = 200;
  const json jobs = hub.Jobs(50, status, code, message);
  REQUIRE(status == 200);
  CHECK(jobs["data"]["jobs"].size() == 1);
  CHECK(jobs["data"]["jobs"][0]["id"] == jobId);
}

TEST_CASE("auto retry re-runs a failed item until max_attempts") {
  SetItemDelay(250);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-autoretry";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-locked.txt", "LOCK");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  // Hold the source file without share-delete so the first rename attempt
  // fails; close it before the automatic retry runs.
  HANDLE lock = CreateFileW(first.c_str(), GENERIC_READ, 0, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(lock != INVALID_HANDLE_VALUE);

  json request;
  request["paths"] = json::array({PathToUtf8(first)});
  request["rules"] = json::parse(
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["async"] = true;
  request["max_attempts"] = 2;
  const json accepted = SubmitAsync(hub, request);
  REQUIRE(accepted["ok"].get<bool>());
  const std::string jobId = accepted["data"]["id"].get<std::string>();

  // Wait until the worker has started attempt 1, then release the lock while
  // the worker is inside the retry delay of the second attempt.
  const json started = PollJob(hub, jobId, [](const json& job) {
    return job["attempt"].get<int>() >= 1;
  });
  REQUIRE(started["ok"].get<bool>());
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  CloseHandle(lock);

  const json finished = PollJob(hub, jobId, IsTerminalJob, 15000);
  REQUIRE(finished["ok"].get<bool>());
  CHECK(finished["data"]["state"] == "succeeded");
  CHECK(finished["data"]["attempt"].get<int>() == 2);
  CHECK(finished["data"]["summary"]["done"].get<int>() == 1);
  CHECK(std::filesystem::exists(folder / L"locked.txt"));
  SetItemDelay(0);
}

TEST_CASE("clear jobs keeps active jobs and undo refuses active jobs") {
  SetItemDelay(150);
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"queue-clear";
  std::filesystem::create_directories(folder);
  json paths = json::array();
  for (int index = 1; index <= 5; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "%03d-keep%d.txt", index, index);
    paths.push_back(PathToUtf8(WriteFile(folder, Utf8ToPath(name).wstring(), "k")));
  }
  const auto quickFile = WriteFile(folder, L"000-quick.txt", "q");

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  // One completed job and one still-running job.
  json quick;
  quick["paths"] = json::array({PathToUtf8(quickFile)});
  quick["rules"] = json::parse(R"([{"type":"add_prefix","text":"done-"}])");
  int status = 200;
  const json quickApplied = hub.Apply(quick, status, code, message);
  REQUIRE(status == 200);
  CHECK(quickApplied["data"]["state"] == "succeeded");

  json slow;
  slow["paths"] = paths;
  slow["rules"] = json::parse(R"([{"type":"add_prefix","text":"run-"}])");
  slow["async"] = true;
  const json accepted = SubmitAsync(hub, slow);
  REQUIRE(accepted["ok"].get<bool>());
  const std::string slowId = accepted["data"]["id"].get<std::string>();
  const json running = PollJob(hub, slowId, [](const json& job) {
    return job["summary"]["done"].get<int>() >= 1;
  });
  REQUIRE(running["ok"].get<bool>());

  // Undo of an active job is refused.
  const json undoActive = hub.Undo(slowId, status, code, message);
  CHECK(status == 409);
  CHECK(undoActive["code"] == "job_active");

  // Clear removes finished history but never deletes an active job row.
  int deleted = 0;
  const json cleared = hub.ClearJobs(deleted, status, code, message);
  REQUIRE(status == 200);
  CHECK(cleared["data"]["deleted"].get<int>() == 1);
  CHECK(cleared["data"]["skipped_active"].get<int>() == 1);

  const json finished = PollJob(hub, slowId, IsTerminalJob);
  REQUIRE(finished["ok"].get<bool>());
  CHECK(finished["data"]["state"] == "succeeded");
  CHECK(finished["data"]["summary"]["done"].get<int>() == 5);
  SetItemDelay(0);
}

TEST_CASE("crash recovery marks unfinished items interrupted and keeps undo safe") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"recover";
  const std::filesystem::path dataDir = temp.path / L"data";
  std::filesystem::create_directories(folder);
  const auto first = WriteFile(folder, L"001-alpha.txt", "A");
  const auto second = WriteFile(folder, L"002-beta.txt", "B");
  const auto firstTarget = folder / L"alpha.txt";
  const auto secondTarget = folder / L"beta.txt";
  // Simulate a process that crashed after executing item 0 but before item 1.
  std::filesystem::rename(first, firstTarget);
  const auto doneIdentity = GetFileIdentity(firstTarget);
  const auto pendingIdentity = GetFileIdentity(second);
  REQUIRE(doneIdentity.has_value());
  REQUIRE(pendingIdentity.has_value());
  const std::string runningJobId = "abcdef0123456789abcdef0123456789";
  const std::string pausedJobId = "22222222222222222222222222222222";
  {
    JobStore store(dataDir / L"jobs.db");
    std::string code;
    std::string message;
    REQUIRE(store.Open(code, message));
    JobRecord job;
    job.id = runningJobId;
    job.created_at = "2026-12-30T00:00:00Z";
    job.state = "running";
    job.rules_json = "[]";
    job.attempt = 1;
    job.item_count = 2;
    JobItemRecord doneItem;
    doneItem.index = 0;
    doneItem.source = PathToUtf8(first);
    doneItem.target = PathToUtf8(firstTarget);
    doneItem.status = "done";
    doneItem.size = doneIdentity->size;
    doneItem.last_write_filetime = doneIdentity->last_write_filetime;
    doneItem.volume_serial = doneIdentity->volume_serial;
    doneItem.file_index = doneIdentity->file_index;
    JobItemRecord pendingItem;
    pendingItem.index = 1;
    pendingItem.source = PathToUtf8(second);
    pendingItem.target = PathToUtf8(secondTarget);
    pendingItem.status = "pending";
    pendingItem.size = pendingIdentity->size;
    pendingItem.last_write_filetime = pendingIdentity->last_write_filetime;
    pendingItem.volume_serial = pendingIdentity->volume_serial;
    pendingItem.file_index = pendingIdentity->file_index;
    job.items = {doneItem, pendingItem};
    REQUIRE(store.CreateJob(job, code, message));

    // A second job was paused (nothing executed) when the process died.
    JobRecord paused;
    paused.id = pausedJobId;
    paused.created_at = "2026-12-30T00:00:01Z";
    paused.state = "paused";
    paused.rules_json = "[]";
    paused.attempt = 1;
    paused.item_count = 1;
    JobItemRecord pausedItem = pendingItem;
    pausedItem.index = 0;
    paused.items = {pausedItem};
    REQUIRE(store.CreateJob(paused, code, message));
  }

  LocalHub hub(PathToUtf8(dataDir));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  int status = 200;
  const json recovered = hub.Job(runningJobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(recovered["ok"].get<bool>());
  CHECK(recovered["data"]["state"] == "partial");
  CHECK(recovered["data"]["items"][0]["status"] == "done");
  CHECK(recovered["data"]["items"][1]["status"] == "failed");
  CHECK(recovered["data"]["items"][1]["code"] == "interrupted");
  CHECK(recovered["data"]["summary"]["failed"].get<int>() == 1);
  CHECK(recovered["data"]["can_undo"].get<bool>());
  CHECK(recovered["data"]["can_retry"].get<bool>());

  // A paused job that never executed anything is recovered as failed.
  const json pausedJob = hub.Job(pausedJobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(pausedJob["data"]["state"] == "failed");
  CHECK(pausedJob["data"]["items"][0]["status"] == "failed");
  CHECK(pausedJob["data"]["items"][0]["code"] == "interrupted");

  // Undo only restores the item that actually completed.
  const json undone = hub.Undo(runningJobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(undone["data"]["state"] == "undone");
  CHECK(std::filesystem::exists(first));
  CHECK_FALSE(std::filesystem::exists(firstTarget));
  CHECK(std::filesystem::exists(second));
  CHECK_FALSE(std::filesystem::exists(secondTarget));

  // The interrupted item can be retried: it re-runs with identity checks and
  // completes normally.
  const json retried = hub.RetryJob(pausedJobId, status, code, message);
  REQUIRE(status == 200);
  CHECK(retried["data"]["state"] == "running");
  const json retriedDone = PollJob(hub, pausedJobId, IsTerminalJob);
  REQUIRE(retriedDone["ok"].get<bool>());
  CHECK(retriedDone["data"]["state"] == "succeeded");
  CHECK(retriedDone["data"]["summary"]["done"].get<int>() == 1);
  CHECK(std::filesystem::exists(secondTarget));
  CHECK_FALSE(std::filesystem::exists(second));
}

TEST_CASE("LocalHub upgrades a legacy jobs database without queue columns") {
#ifdef _WIN32
  TempDirectory temp;
  const std::filesystem::path dataDir = temp.path / L"legacy-data";
  std::filesystem::create_directories(dataDir);
  const std::filesystem::path dbPath = dataDir / L"jobs.db";
  sqlite3* db = nullptr;
  REQUIRE(sqlite3_open16(dbPath.wstring().c_str(), &db) == SQLITE_OK);
  const char* legacySchema =
      "CREATE TABLE jobs ("
      "id TEXT PRIMARY KEY,"
      "created_at TEXT NOT NULL,"
      "state TEXT NOT NULL,"
      "rules_json TEXT NOT NULL,"
      "item_count INTEGER NOT NULL"
      ");"
      "CREATE TABLE job_items ("
      "job_id TEXT NOT NULL,"
      "idx INTEGER NOT NULL,"
      "source TEXT NOT NULL,"
      "target TEXT NOT NULL,"
      "status TEXT NOT NULL,"
      "code TEXT NOT NULL DEFAULT '',"
      "message TEXT NOT NULL DEFAULT '',"
      "size INTEGER NOT NULL DEFAULT 0,"
      "mtime INTEGER NOT NULL DEFAULT 0,"
      "volume_serial INTEGER NOT NULL DEFAULT 0,"
      "file_index INTEGER NOT NULL DEFAULT 0,"
      "PRIMARY KEY(job_id, idx)"
      ");";
  REQUIRE(sqlite3_exec(db, legacySchema, nullptr, nullptr, nullptr) ==
          SQLITE_OK);
  sqlite3_close(db);

  LocalHub hub(PathToUtf8(dataDir));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;
  const json listed = hub.Jobs(20, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(listed["ok"].get<bool>());
  CHECK(listed["data"]["jobs"].is_array());

  // The migrated database accepts a new queue job with priority metadata.
  const std::filesystem::path source =
      WriteFile(temp.path, L"legacy-1.txt", "legacy");
  json request;
  request["paths"] = json::array({PathToUtf8(source)});
  request["rules"] = json::parse(R"([{"type":"add_prefix","text":"new-"}])");
  request["priority"] = 5;
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(applied["data"]["priority"].get<int>() == 5);
#endif
}
