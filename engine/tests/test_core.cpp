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
