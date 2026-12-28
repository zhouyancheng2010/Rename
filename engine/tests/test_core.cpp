#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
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
