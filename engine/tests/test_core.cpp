#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <filesystem>
#include <fstream>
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
