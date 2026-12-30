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
           ("renamehub-rules-v2-" + GenerateRandomHex(8));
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

bool Parse(const std::string& text, RuleSet& rules) {
  std::string code;
  std::string message;
  return ParseRuleSet(json::parse(text), rules, code, message);
}

const std::regex kUuidV4(
    R"(^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$)");

}  // namespace

TEST_CASE("numbering uuid v4 is valid, stable, unique and seedable") {
  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","position":"prefix","separator":"_"}])",
      rules));

  const NameOutcome first =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules, 0);
  REQUIRE(first.ok);
  REQUIRE(first.changed);
  CHECK(first.new_name.size() == 36 + 1 + 6 + 4);
  CHECK(std::regex_match(first.new_name.substr(0, 36), kUuidV4));
  CHECK(first.new_name.substr(36) == "_report.pdf");

  // Same item index -> identical token (preview/execute stability).
  const NameOutcome repeated =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules, 0);
  REQUIRE(repeated.ok);
  CHECK(repeated.new_name == first.new_name);

  // Different item index -> different uuid.
  const NameOutcome second =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules, 1);
  REQUIRE(second.ok);
  CHECK(second.new_name.substr(0, 36) != first.new_name.substr(0, 36));
  CHECK(std::regex_match(second.new_name.substr(0, 36), kUuidV4));

  // Explicit string seed is reproducible and diverges from the default seed.
  RuleSet seeded;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","seed":"task-42","position":"only"}])",
      seeded));
  const NameOutcome seededFirst =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), seeded, 0);
  REQUIRE(seededFirst.ok);
  CHECK(seededFirst.new_name.size() == 36 + 4);
  CHECK(std::regex_match(seededFirst.new_name.substr(0, 36), kUuidV4));
  CHECK(seededFirst.new_name.substr(0, 36) != first.new_name.substr(0, 36));
  const NameOutcome seededRepeat =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), seeded, 0);
  REQUIRE(seededRepeat.ok);
  CHECK(seededRepeat.new_name == seededFirst.new_name);

  // Integer seeds are accepted and behave like their decimal string form.
  RuleSet seededInt;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","seed":42,"position":"only"}])",
      seededInt));
  const NameOutcome seededIntFirst =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), seededInt, 0);
  REQUIRE(seededIntFirst.ok);
  RuleSet seededString;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","seed":"42","position":"only"}])",
      seededString));
  const NameOutcome seededStringFirst =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), seededString, 0);
  REQUIRE(seededStringFirst.ok);
  CHECK(seededIntFirst.new_name == seededStringFirst.new_name);

  // A whole BuildPlan produces the same names on every run.
  TempDirectory temp;
  const auto a = WriteFile(temp.path, L"a.pdf");
  const auto b = WriteFile(temp.path, L"b.pdf");
  const std::vector<std::string> sources = {PathToUtf8(a), PathToUtf8(b)};
  RuleSet prefix;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","position":"prefix","separator":"_"}])",
      prefix));
  const Plan planOne = BuildPlan(sources, prefix);
  const Plan planTwo = BuildPlan(sources, prefix);
  REQUIRE(planOne.items.size() == 2);
  REQUIRE(planTwo.items.size() == 2);
  CHECK(planOne.items[0].state == PlanState::Ready);
  CHECK(planOne.items[1].state == PlanState::Ready);
  CHECK(planOne.items[0].new_name == planTwo.items[0].new_name);
  CHECK(planOne.items[1].new_name == planTwo.items[1].new_name);
  CHECK(planOne.items[0].new_name != planOne.items[1].new_name);
  CHECK(std::regex_match(planOne.items[0].new_name.substr(0, 36), kUuidV4));
}

TEST_CASE("numbering random supports length, seeds and legacy padding") {
  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"random","padding":10,"position":"only"}])",
      rules));
  const NameOutcome first =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), rules, 0);
  REQUIRE(first.ok);
  CHECK(first.new_name.size() == 10 + 4);
  CHECK(std::regex_match(first.new_name.substr(0, 10),
                         std::regex(R"(^[a-z0-9]{10}$)")));
  const NameOutcome repeat =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), rules, 0);
  REQUIRE(repeat.ok);
  CHECK(repeat.new_name == first.new_name);
  const NameOutcome next =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), rules, 1);
  REQUIRE(next.ok);
  CHECK(next.new_name != first.new_name);

  // Legacy default length: padding 0 -> 6 characters.
  RuleSet defaults;
  REQUIRE(Parse(R"([{"type":"numbering","mode":"random","position":"only"}])",
                defaults));
  const NameOutcome defaultToken =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), defaults, 0);
  REQUIRE(defaultToken.ok);
  CHECK(defaultToken.new_name.size() == 6 + 4);

  // random_length overrides padding and allows longer tokens.
  RuleSet longer;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"random","padding":3,"random_length":24,"position":"only"}])",
      longer));
  const NameOutcome longToken =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), longer, 0);
  REQUIRE(longToken.ok);
  CHECK(longToken.new_name.size() == 24 + 4);
  CHECK(std::regex_match(longToken.new_name.substr(0, 24),
                         std::regex(R"(^[a-z0-9]{24}$)")));

  // Seeds change the sequence but stay reproducible.
  RuleSet seededA;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"random","seed":"alpha","position":"only"}])",
      seededA));
  RuleSet seededB;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"random","seed":"beta","position":"only"}])",
      seededB));
  const NameOutcome a1 =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), seededA, 0);
  const NameOutcome a2 =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), seededA, 0);
  const NameOutcome b1 =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.pdf"), seededB, 0);
  REQUIRE(a1.ok);
  REQUIRE(a2.ok);
  REQUIRE(b1.ok);
  CHECK(a1.new_name == a2.new_name);
  CHECK(a1.new_name != b1.new_name);
}

TEST_CASE("numbering validates new modes, seeds, scopes and lengths") {
  const std::vector<std::string> invalid = {
      R"([{"type":"numbering","mode":"uuid","seed":[1,2]}])",
      R"([{"type":"numbering","mode":"uuid","seed":true}])",
      R"([{"type":"numbering","mode":"uuid","seed":"01234567890123456789012345678901234567890123456789012345678901234"}])",
      R"([{"type":"numbering","counter_scope":"folder"}])",
      R"([{"type":"numbering","random_length":65}])",
      R"([{"type":"numbering","random_length":-1}])",
      R"([{"type":"numbering","mode":"guid"}])",
      R"([{"type":"numbering","step":0}])",
  };
  for (const std::string& definition : invalid) {
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseRuleSet(json::parse(definition), rules, code, message));
    CHECK(code == "invalid_rules");
  }

  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","seed":123,"counter_scope":"parent"}])",
      rules));
  CHECK(rules.ops.size() == 1);
  CHECK(rules.ops[0].mode == "uuid");
  CHECK(rules.ops[0].seed == "123");
  CHECK(rules.ops[0].counter_scope == "parent");
}

TEST_CASE("template uuid and counter variables mirror numbering counters") {
  RuleSet numbering;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"uuid","seed":"task-42","position":"only"}])",
      numbering));
  RuleSet templateRules;
  REQUIRE(Parse(R"([{"type":"template","text":"{uuid:task-42}{ext}"}])",
                templateRules));

  const NameOutcome numbered =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), numbering, 3);
  const NameOutcome templated =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), templateRules, 3);
  REQUIRE(numbered.ok);
  REQUIRE(templated.ok);
  CHECK(numbered.new_name == templated.new_name);

  // {counter} is 1-based; {counter:parent} restarts per directory.
  const std::vector<std::string> sources = {
      "C:\\work\\A\\a1.txt", "C:\\work\\A\\a2.txt",
      "C:\\work\\B\\b1.txt", "C:\\work\\B\\b2.txt"};
  RuleSet counters;
  REQUIRE(Parse(
      R"([{"type":"template","text":"{counter:parent}-{counter}-{name}{ext}"}])",
      counters));
  const std::vector<NameOutcome> outcomes =
      ApplyRuleSetBatch(sources, counters);
  REQUIRE(outcomes.size() == 4);
  for (const NameOutcome& outcome : outcomes) {
    REQUIRE(outcome.ok);
  }
  CHECK(outcomes[0].new_name == "1-1-a1.txt");
  CHECK(outcomes[1].new_name == "2-2-a2.txt");
  CHECK(outcomes[2].new_name == "1-3-b1.txt");
  CHECK(outcomes[3].new_name == "2-4-b2.txt");

  RuleSet padded;
  REQUIRE(Parse(
      R"([{"type":"template","text":"{counter:3}-{counter:parent:2}{ext}"}])",
      padded));
  const std::vector<NameOutcome> paddedOutcomes =
      ApplyRuleSetBatch(sources, padded);
  REQUIRE(paddedOutcomes.size() == 4);
  for (const NameOutcome& outcome : paddedOutcomes) {
    REQUIRE(outcome.ok);
  }
  CHECK(paddedOutcomes[0].new_name == "001-01.txt");
  CHECK(paddedOutcomes[1].new_name == "002-02.txt");
  CHECK(paddedOutcomes[2].new_name == "003-01.txt");
  CHECK(paddedOutcomes[3].new_name == "004-02.txt");

  RuleSet explicitGlobal;
  REQUIRE(Parse(
      R"([{"type":"template","text":"{counter:global:3}{ext}"}])",
      explicitGlobal));
  const NameOutcome globalCounter =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.txt"), explicitGlobal, 0);
  REQUIRE(globalCounter.ok);
  CHECK(globalCounter.new_name == "001.txt");
}

TEST_CASE("parent-scoped numbering resets in every directory") {
  TempDirectory temp;
  const std::filesystem::path dirA = temp.path / L"A";
  const std::filesystem::path dirB = temp.path / L"B";
  std::filesystem::create_directories(dirA);
  std::filesystem::create_directories(dirB);
  const auto a1 = WriteFile(dirA, L"a1.txt");
  const auto a2 = WriteFile(dirA, L"a2.txt");
  const auto b1 = WriteFile(dirB, L"b1.txt");
  const auto b2 = WriteFile(dirB, L"b2.txt");
  const std::vector<std::string> sources = {PathToUtf8(a1), PathToUtf8(a2),
                                            PathToUtf8(b1), PathToUtf8(b2)};

  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","counter_scope":"parent","start":10,"step":5,"padding":2,"separator":"-","position":"prefix"}])",
      rules));

  const Plan plan = BuildPlan(sources, rules);
  REQUIRE(plan.items.size() == 4);
  for (const PlanItem& item : plan.items) {
    CHECK(item.state == PlanState::Ready);
  }
  CHECK(plan.items[0].new_name == "10-a1.txt");
  CHECK(plan.items[1].new_name == "15-a2.txt");
  CHECK(plan.items[2].new_name == "10-b1.txt");
  CHECK(plan.items[3].new_name == "15-b2.txt");

  // The same RuleSet can be used for a second batch; counters restart.
  const Plan repeat = BuildPlan(sources, rules);
  REQUIRE(repeat.items.size() == 4);
  CHECK(repeat.items[0].new_name == "10-a1.txt");
  CHECK(repeat.items[1].new_name == "15-a2.txt");
  CHECK(repeat.items[2].new_name == "10-b1.txt");
  CHECK(repeat.items[3].new_name == "15-b2.txt");

  // Stateless batch API produces the same result.
  const std::vector<NameOutcome> batch = ApplyRuleSetBatch(sources, rules);
  REQUIRE(batch.size() == 4);
  CHECK(batch[0].new_name == "10-a1.txt");
  CHECK(batch[1].new_name == "15-a2.txt");
  CHECK(batch[2].new_name == "10-b1.txt");
  CHECK(batch[3].new_name == "15-b2.txt");

  // Explicit context: item_index is global, parent_index drives the counter.
  RuleContext context;
  context.item_index = 5;
  context.parent_index = 2;
  context.has_parent_index = true;
  const NameOutcome contextual = ApplyRuleSet(a1, rules, context);
  REQUIRE(contextual.ok);
  CHECK(contextual.new_name == "20-a1.txt");

  // Alpha counters also reset per directory.
  RuleSet alpha;
  REQUIRE(Parse(
      R"([{"type":"numbering","mode":"alpha","counter_scope":"parent","position":"only"}])",
      alpha));
  const std::vector<NameOutcome> alphaOutcomes =
      ApplyRuleSetBatch(sources, alpha);
  REQUIRE(alphaOutcomes.size() == 4);
  for (const NameOutcome& outcome : alphaOutcomes) {
    REQUIRE(outcome.ok);
  }
  CHECK(alphaOutcomes[0].new_name == "a.txt");
  CHECK(alphaOutcomes[1].new_name == "b.txt");
  CHECK(alphaOutcomes[2].new_name == "a.txt");
  CHECK(alphaOutcomes[3].new_name == "b.txt");
}

TEST_CASE("two numbering rules act as independent counters") {
  TempDirectory temp;
  const std::filesystem::path dirA = temp.path / L"A";
  const std::filesystem::path dirB = temp.path / L"B";
  std::filesystem::create_directories(dirA);
  std::filesystem::create_directories(dirB);
  const auto a1 = WriteFile(dirA, L"a1.txt");
  const auto a2 = WriteFile(dirA, L"a2.txt");
  const auto b1 = WriteFile(dirB, L"b1.txt");
  const auto b2 = WriteFile(dirB, L"b2.txt");
  const std::vector<std::string> sources = {PathToUtf8(a1), PathToUtf8(a2),
                                            PathToUtf8(b1), PathToUtf8(b2)};

  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","counter_scope":"global","start":1,"padding":2,"separator":"-","position":"prefix"},{"type":"numbering","counter_scope":"parent","start":1,"padding":2,"separator":"-","position":"suffix"}])",
      rules));
  const Plan plan = BuildPlan(sources, rules);
  REQUIRE(plan.items.size() == 4);
  for (const PlanItem& item : plan.items) {
    CHECK(item.state == PlanState::Ready);
  }
  CHECK(plan.items[0].new_name == "01-a1-01.txt");
  CHECK(plan.items[1].new_name == "02-a2-02.txt");
  CHECK(plan.items[2].new_name == "03-b1-01.txt");
  CHECK(plan.items[3].new_name == "04-b2-02.txt");

  const std::vector<NameOutcome> batch = ApplyRuleSetBatch(sources, rules);
  REQUIRE(batch.size() == 4);
  CHECK(batch[0].new_name == "01-a1-01.txt");
  CHECK(batch[1].new_name == "02-a2-02.txt");
  CHECK(batch[2].new_name == "03-b1-01.txt");
  CHECK(batch[3].new_name == "04-b2-02.txt");
}

TEST_CASE("parent counters skip filtered items without gaps") {
  TempDirectory temp;
  const auto first = WriteFile(temp.path, L"x1.pdf");
  const auto skipped = WriteFile(temp.path, L"x2.txt");
  const auto third = WriteFile(temp.path, L"x3.pdf");
  const std::vector<std::string> sources = {PathToUtf8(first),
                                            PathToUtf8(skipped),
                                            PathToUtf8(third)};

  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"numbering","counter_scope":"parent","start":1,"padding":2,"separator":"-","position":"prefix"}])",
      rules));
  Filters filters;
  filters.include = {"*.pdf"};
  const Plan plan = BuildPlan(sources, rules, filters);
  REQUIRE(plan.items.size() == 3);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].new_name == "01-x1.pdf");
  CHECK(plan.items[1].state == PlanState::Skipped);
  CHECK(plan.items[2].state == PlanState::Ready);
  CHECK(plan.items[2].new_name == "02-x3.pdf");
}

TEST_CASE("split_template reorders fields and keeps the extension") {
  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{1}-{0}"}])",
      rules));
  const NameOutcome two =
      ApplyRuleSet(Utf8ToPath("C:\\work\\001-报告.pdf"), rules);
  REQUIRE(two.ok);
  CHECK(two.new_name == "报告-001.pdf");

  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{2}_{0}_{1}"}])",
      rules));
  const NameOutcome three =
      ApplyRuleSet(Utf8ToPath("C:\\work\\2026-项目-报告.pdf"), rules);
  REQUIRE(three.ok);
  CHECK(three.new_name == "报告_2026_项目.pdf");

  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{3}{2}{1}{0}"}])",
      rules));
  const NameOutcome four =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a-b-c-d.txt"), rules);
  REQUIRE(four.ok);
  CHECK(four.new_name == "dcba.txt");

  // Consecutive and edge delimiters keep empty fields.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{0}_{1}_{2}"}])",
      rules));
  const NameOutcome consecutive =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a--b.txt"), rules);
  REQUIRE(consecutive.ok);
  CHECK(consecutive.new_name == "a__b.txt");
  const NameOutcome edges =
      ApplyRuleSet(Utf8ToPath("C:\\work\\-a-.txt"), rules);
  REQUIRE(edges.ok);
  CHECK(edges.new_name == "_a_.txt");

  // Fields beyond the available range render as empty strings.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{2}{0}"}])",
      rules));
  const NameOutcome missing =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a-b.txt"), rules);
  REQUIRE(missing.ok);
  CHECK(missing.new_name == "a.txt");

  // Chinese and multi-character delimiters.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"、","text":"{2}-{1}-{0}"}])",
      rules));
  const NameOutcome chinese =
      ApplyRuleSet(Utf8ToPath("C:\\work\\项目、报告、2026.pdf"), rules);
  REQUIRE(chinese.ok);
  CHECK(chinese.new_name == "2026-报告-项目.pdf");

  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"--","text":"{2}-{0}"}])",
      rules));
  const NameOutcome multi =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a--b--c.txt"), rules);
  REQUIRE(multi.ok);
  CHECK(multi.new_name == "c-a.txt");

  // trim_fields trims ASCII whitespace around every field.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{0}-{1}","trim_fields":true}])",
      rules));
  const NameOutcome trimmed =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a - b.txt"), rules);
  REQUIRE(trimmed.ok);
  CHECK(trimmed.new_name == "a-b.txt");

  // trim_fields defaults to false, so surrounding spaces stay intact.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{0}-{1}"}])",
      rules));
  const NameOutcome untrimmed =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a - b.txt"), rules);
  REQUIRE(untrimmed.ok);
  CHECK(untrimmed.new_name == "a - b.txt");
  CHECK_FALSE(untrimmed.changed);

  // A missing referenced field that leaves the whole name empty is rejected.
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{1}"}])", rules));
  const NameOutcome empty =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.txt"), rules);
  CHECK_FALSE(empty.ok);
  CHECK(empty.code == "empty_result");

  // Folders are split as a whole name and keep no extension.
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"2026-项目-报告";
  std::filesystem::create_directories(folder);
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{2}-{0}"}])",
      rules));
  const NameOutcome directory = ApplyRuleSet(folder, rules);
  REQUIRE(directory.ok);
  CHECK(directory.new_name == "报告-2026");

  // BuildPlan keeps the extension and produces the reordered target.
  const auto file = WriteFile(temp.path, L"2026-项目-报告.pdf");
  RuleSet planRules;
  REQUIRE(Parse(
      R"([{"type":"split_template","delimiter":"-","text":"{1}-{0}"}])",
      planRules));
  const Plan plan = BuildPlan({PathToUtf8(file)}, planRules);
  REQUIRE(plan.items.size() == 1);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].new_name == "项目-2026.pdf");
}

TEST_CASE("split_template definitions are validated") {
  const std::vector<std::string> invalid = {
      R"([{"type":"split_template","text":"{1}-{0}"}])",
      R"([{"type":"split_template","delimiter":"","text":"{1}-{0}"}])",
      R"([{"type":"split_template","delimiter":"-"}])",
      R"([{"type":"split_template","delimiter":"-","text":""}])",
      R"([{"type":"split_template","delimiter":"-","text":"abc"}])",
      R"([{"type":"split_template","delimiter":"-","text":"{1"}])",
      R"([{"type":"split_template","delimiter":"-","text":"{x}"}])",
      R"([{"type":"split_template","delimiter":"-","text":"a}"}])",
      R"([{"type":"split_template","delimiter":"-","text":"{1000}"}])",
      R"([{"type":"split_template","delimiter":"-","text":"{1}","trim_fields":"yes"}])",
  };
  for (const std::string& definition : invalid) {
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseRuleSet(json::parse(definition), rules, code, message));
    CHECK(code == "invalid_rules");
  }
}

// ---------------------------------------------------------------------------
// RULE-003: regex complexity guard and execution timeout
// ---------------------------------------------------------------------------

TEST_CASE("regex complexity guard rejects catastrophic patterns") {
  const std::vector<std::string> tooComplex = {
      "(a+)+$",
      "(a*)*",
      "(a|aa)+$",
      "(a|ab)+",
      "(.|a)+",
      "(\\d|\\w)+",
      "((a+))+",
      "(a+){2,}",
      "(a|)+",
      "(a+)\\1+",
      "a{1,1001}",
      ".*.*",
      "((((((((((a))))))))))",
  };
  for (const std::string& pattern : tooComplex) {
    std::string message;
    CHECK_MESSAGE(!ValidateRegexPattern(pattern, message),
                  "pattern should be rejected: " << pattern);
    CHECK(message.find("regex_too_complex") != std::string::npos);
  }

  // Group-count and pattern-length limits.
  std::string manyGroups;
  for (int i = 0; i < 33; ++i) {
    manyGroups += "(a)";
  }
  std::string message;
  CHECK_FALSE(ValidateRegexPattern(manyGroups, message));
  CHECK(message.find("regex_too_complex") != std::string::npos);
  CHECK_FALSE(ValidateRegexPattern(std::string(1025, 'a'), message));
  CHECK(message.find("regex_too_complex") != std::string::npos);

  // Patterns that are common and safe must keep working, including bounded
  // optional groups, simple backreferences and disjoint alternations.
  const std::vector<std::string> safe = {
      "^[0-9]+[-_ ]+",
      "[-_ ][0-9]+$",
      "([0-9]{4})-([0-9]{2})",
      "(?:a|b)+",
      "(?:foo|bar)+",
      "(?:\\.pdf|\\.docx)+",
      "(a+)?",
      "(a|aa)?",
      "(\\w)\\1+",
      "(\\d|,)+",
      "a*a*",
      "a{1000}",
      "(?:a|b)*(?:b|a)*c",
      "^[A-Za-z0-9_]+$",
      "\\bword\\b",
  };
  for (const std::string& pattern : safe) {
    std::string safeMessage;
    CHECK_MESSAGE(ValidateRegexPattern(pattern, safeMessage),
                  "pattern should be accepted: " << pattern << " -> "
                                                 << safeMessage);
  }
}

TEST_CASE("regex complexity errors surface from parsing and execution") {
  RuleSet rules;
  std::string code;
  std::string message;

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"regex_replace","pattern":"(a+)+","replacement":"x"}])"),
      rules, code, message));
  CHECK(code == "regex_too_complex");
  CHECK(message.find("rule at index 0") != std::string::npos);

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"strip_prefix","pattern":"(a|aa)+"}])"), rules,
      code, message));
  CHECK(code == "regex_too_complex");

  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"strip_suffix","pattern":"(a*)*"}])"), rules,
      code, message));
  CHECK(code == "regex_too_complex");

  // Syntax errors keep the original invalid_rules code.
  CHECK_FALSE(ParseRuleSet(
      json::parse(R"([{"type":"regex_replace","pattern":"[","replacement":"x"}])"),
      rules, code, message));
  CHECK(code == "invalid_rules");

  // Rules built programmatically bypass ParseRuleSet, so the execution path
  // must enforce the same guard.
  RuleOp replaceOp;
  replaceOp.type = "regex_replace";
  replaceOp.pattern = "(a+)+";
  replaceOp.replacement = "x";
  RuleSet manual;
  manual.ops.push_back(replaceOp);
  const NameOutcome complex =
      ApplyRuleSet(Utf8ToPath("C:\\work\\aaaa.txt"), manual, 0);
  CHECK_FALSE(complex.ok);
  CHECK(complex.code == "regex_too_complex");
  CHECK(complex.message.find("regex_too_complex") != std::string::npos);

  RuleOp stripOp;
  stripOp.type = "strip_prefix";
  stripOp.pattern = "(a*)*";
  RuleSet manualStrip;
  manualStrip.ops.push_back(stripOp);
  const NameOutcome stripComplex =
      ApplyRuleSet(Utf8ToPath("C:\\work\\aaaa.txt"), manualStrip, 0);
  CHECK_FALSE(stripComplex.ok);
  CHECK(stripComplex.code == "regex_too_complex");

  RuleOp longRepeat;
  longRepeat.type = "regex_replace";
  longRepeat.pattern = "a{1,2000}";
  longRepeat.replacement = "x";
  RuleSet manualRepeat;
  manualRepeat.ops.push_back(longRepeat);
  const NameOutcome repeatOutcome =
      ApplyRuleSet(Utf8ToPath("C:\\work\\aaaa.txt"), manualRepeat, 0);
  CHECK_FALSE(repeatOutcome.ok);
  CHECK(repeatOutcome.code == "regex_too_complex");

  // Input length limit (a programmatically long stem bypasses filename checks
  // because the regex runs first).
  RuleOp inputOp;
  inputOp.type = "regex_replace";
  inputOp.pattern = "a+";
  inputOp.replacement = "x";
  RuleSet manualInput;
  manualInput.ops.push_back(inputOp);
  const std::string longStem(5000, 'a');
  const NameOutcome inputOutcome =
      ApplyRuleSet(Utf8ToPath("C:\\work\\" + longStem + ".txt"), manualInput,
                   0);
  CHECK_FALSE(inputOutcome.ok);
  CHECK(inputOutcome.code == "regex_input_too_long");

  // A syntax error in a programmatic rule is still reported as invalid_rule.
  RuleOp badOp;
  badOp.type = "regex_replace";
  badOp.pattern = "[";
  badOp.replacement = "x";
  RuleSet manualBad;
  manualBad.ops.push_back(badOp);
  const NameOutcome badOutcome =
      ApplyRuleSet(Utf8ToPath("C:\\work\\a.txt"), manualBad, 0);
  CHECK_FALSE(badOutcome.ok);
  CHECK(badOutcome.code == "invalid_rule");
}

TEST_CASE("regex execution enforces the timeout budget") {
  const int previousTimeout = RegexTimeoutMilliseconds();
  CHECK(previousTimeout == 250);
  struct TimeoutRestore {
    int value;
    ~TimeoutRestore() { SetRegexTimeoutMilliseconds(value); }
  } restore{previousTimeout};

  // This pattern passes the static guard (each quantified group is a
  // deterministic alternation) but backtracks heavily on a run of 'a's.
  const std::string slowPattern =
      "(?:a|b)*(?:b|a)*(?:a|b)*(?:b|a)*(?:a|b)*c";
  const std::string slowStem(40, 'a');
  {
    std::string message;
    CHECK(ValidateRegexPattern(slowPattern, message));
  }

  SetRegexTimeoutMilliseconds(1);
  RuleOp op;
  op.type = "regex_replace";
  op.pattern = slowPattern;
  op.replacement = "x";
  RuleSet rules;
  rules.ops.push_back(op);
  const NameOutcome timedOut =
      ApplyRuleSet(Utf8ToPath("C:\\work\\" + slowStem + ".txt"), rules, 0);
  CHECK_FALSE(timedOut.ok);
  CHECK(timedOut.code == "regex_timeout");
  CHECK(timedOut.message.find("regex_timeout") != std::string::npos);

  // Filter regexes share the same bounded executor.
  bool included = true;
  std::string filterMessage;
  std::string filterCode;
  CHECK_FALSE(MatchesRegexFilters(slowStem + ".txt", {slowPattern}, {},
                                  included, filterMessage, &filterCode));
  CHECK_FALSE(included);
  CHECK(filterCode == "regex_timeout");
  CHECK(filterMessage.find("regex_timeout") != std::string::npos);

  // Input limit for filter regexes.
  included = true;
  filterMessage.clear();
  filterCode.clear();
  CHECK_FALSE(MatchesRegexFilters(std::string(5000, 'a'), {"a+"}, {},
                                  included, filterMessage, &filterCode));
  CHECK_FALSE(included);
  CHECK(filterCode == "regex_input_too_long");

  // After a timeout the executor recovers: a fresh worker handles the next
  // regex normally.
  SetRegexTimeoutMilliseconds(previousTimeout);
  RuleSet normal;
  REQUIRE(ParseRuleSet(
      json::parse(R"([{"type":"regex_replace","pattern":"^a","replacement":"b"}])"),
      normal, filterCode, filterMessage));
  const NameOutcome recovered =
      ApplyRuleSet(Utf8ToPath("C:\\work\\aaa.txt"), normal, 0);
  REQUIRE(recovered.ok);
  CHECK(recovered.new_name == "baa.txt");
}

// ---------------------------------------------------------------------------
// RULE-007: extended Latin case conversion
// ---------------------------------------------------------------------------

TEST_CASE("case rule handles extended Latin letters and keeps ASCII behaviour") {
  const auto makeCaseRules = [](const std::string& mode) {
    RuleSet rules;
    std::string code;
    std::string message;
    const json definition = json::array(
        {json{{"type", "case"}, {"mode", mode}}});
    if (!ParseRuleSet(definition, rules, code, message)) {
      return std::optional<RuleSet>{};
    }
    return std::optional<RuleSet>{rules};
  };
  const auto applyCase = [](const std::wstring& name, const RuleSet& rules) {
    return ApplyRuleSet(FsPath(L"C:\\work\\") / name, rules, 0);
  };

  const auto lowerRules = makeCaseRules("lower");
  REQUIRE(lowerRules.has_value());
  const NameOutcome lower =
      applyCase(L"ÉCOLE ÜBER ÑANDÚ STRAẞE.PDF", *lowerRules);
  REQUIRE(lower.ok);
  CHECK(lower.new_name == "école über ñandú straße.PDF");

  const auto upperRules = makeCaseRules("upper");
  REQUIRE(upperRules.has_value());
  const NameOutcome upper =
      applyCase(L"école über ñandú straße.pdf", *upperRules);
  REQUIRE(upper.ok);
  CHECK(upper.new_name == "ÉCOLE ÜBER ÑANDÚ STRASSE.pdf");

  const auto titleRules = makeCaseRules("title");
  REQUIRE(titleRules.has_value());
  const NameOutcome title =
      applyCase(L"élan vital über-ñandú.pdf", *titleRules);
  REQUIRE(title.ok);
  CHECK(title.new_name == "Élan Vital Über-Ñandú.pdf");

  const NameOutcome titleSharpS =
      applyCase(L"straße test ßeta.pdf", *titleRules);
  REQUIRE(titleSharpS.ok);
  CHECK(titleSharpS.new_name == "Straße Test Sseta.pdf");

  const auto capitalizeRules = makeCaseRules("capitalize");
  REQUIRE(capitalizeRules.has_value());
  const NameOutcome capitalize =
      applyCase(L"élan vital.pdf", *capitalizeRules);
  REQUIRE(capitalize.ok);
  CHECK(capitalize.new_name == "Élan vital.pdf");

  const NameOutcome capitalizeSharpS =
      applyCase(L"ßeta.pdf", *capitalizeRules);
  REQUIRE(capitalizeSharpS.ok);
  CHECK(capitalizeSharpS.new_name == "SSeta.pdf");

  // Existing ASCII behaviour: a leading digit stops capitalize, and title
  // treats digits as word characters.
  const NameOutcome capitalizeDigit =
      applyCase(L"123abc.pdf", *capitalizeRules);
  REQUIRE(capitalizeDigit.ok);
  CHECK(capitalizeDigit.new_name == "123abc.pdf");
  const NameOutcome titleDigit =
      applyCase(L"2fast 2furious.pdf", *titleRules);
  REQUIRE(titleDigit.ok);
  CHECK(titleDigit.new_name == "2fast 2furious.pdf");
  const NameOutcome asciiTitle =
      applyCase(L"annual report-final_v2.pdf", *titleRules);
  REQUIRE(asciiTitle.ok);
  CHECK(asciiTitle.new_name == "Annual Report-Final_V2.pdf");

  // Chinese and emoji pass through unchanged and still form word boundaries.
  const NameOutcome mixedLower = applyCase(L"中文😀ABC.txt", *lowerRules);
  REQUIRE(mixedLower.ok);
  CHECK(mixedLower.new_name == "中文😀abc.txt");
  const NameOutcome mixedUpper = applyCase(L"中文😀abc.txt", *upperRules);
  REQUIRE(mixedUpper.ok);
  CHECK(mixedUpper.new_name == "中文😀ABC.txt");
  const NameOutcome mixedTitle = applyCase(L"中文😀abc.txt", *titleRules);
  REQUIRE(mixedTitle.ok);
  CHECK(mixedTitle.new_name == "中文😀Abc.txt");
}

// ---------------------------------------------------------------------------
// RULE-019: rule output validation (reserved names, illegal characters, length)
// ---------------------------------------------------------------------------

TEST_CASE("rule output is validated for Windows names") {
  const auto makeReplaceRules = [](const std::string& replacement) {
    RuleSet rules;
    std::string code;
    std::string message;
    const json definition = json::array({json{{"type", "regex_replace"},
                                              {"pattern", "^.*$"},
                                              {"replacement", replacement}}});
    if (!ParseRuleSet(definition, rules, code, message)) {
      return std::optional<RuleSet>{};
    }
    return std::optional<RuleSet>{rules};
  };
  const auto replaceWhole = [](const std::wstring& name, const RuleSet& rules) {
    return ApplyRuleSet(FsPath(L"C:\\work\\") / name, rules, 0);
  };

  const auto reservedRules = makeReplaceRules("CON");
  REQUIRE(reservedRules.has_value());
  const NameOutcome reserved = replaceWhole(L"a.txt", *reservedRules);
  CHECK_FALSE(reserved.ok);
  CHECK(reserved.code == "invalid_target_name");
  CHECK(reserved.message == "reserved_name");

  const auto nulRules = makeReplaceRules("nul");
  REQUIRE(nulRules.has_value());
  const NameOutcome reservedWithExt = replaceWhole(L"a.txt", *nulRules);
  CHECK_FALSE(reservedWithExt.ok);
  CHECK(reservedWithExt.code == "invalid_target_name");
  CHECK(reservedWithExt.message == "reserved_name");

  const auto illegalRules = makeReplaceRules("bad:name");
  REQUIRE(illegalRules.has_value());
  const NameOutcome illegal = replaceWhole(L"a.txt", *illegalRules);
  CHECK_FALSE(illegal.ok);
  CHECK(illegal.code == "invalid_target_name");
  CHECK(illegal.message == "illegal_character");

  const auto longRules = makeReplaceRules(std::string(256, 'x'));
  REQUIRE(longRules.has_value());
  const NameOutcome tooLong = replaceWhole(L"a.txt", *longRules);
  CHECK_FALSE(tooLong.ok);
  CHECK(tooLong.code == "invalid_target_name");
  CHECK(tooLong.message == "name_too_long");

  // No extension: a trailing dot/space in the produced name is rejected.
  const auto dotRules = makeReplaceRules("report.");
  REQUIRE(dotRules.has_value());
  const NameOutcome trailingDot = replaceWhole(L"a", *dotRules);
  CHECK_FALSE(trailingDot.ok);
  CHECK(trailingDot.code == "invalid_target_name");
  CHECK(trailingDot.message == "trailing_space_or_dot");
  const auto spaceRules = makeReplaceRules("report ");
  REQUIRE(spaceRules.has_value());
  const NameOutcome trailingSpace = replaceWhole(L"a", *spaceRules);
  CHECK_FALSE(trailingSpace.ok);
  CHECK(trailingSpace.code == "invalid_target_name");
  CHECK(trailingSpace.message == "trailing_space_or_dot");

  // Chinese/emoji output is valid.
  const auto unicodeRules = makeReplaceRules("报告😀");
  REQUIRE(unicodeRules.has_value());
  const NameOutcome unicode = replaceWhole(L"a.txt", *unicodeRules);
  REQUIRE(unicode.ok);
  CHECK(unicode.new_name == "报告😀.txt");
}

TEST_CASE("template ancestor, depth and relpath variables") {
  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"template","text":"{ancestor}-{name}{ext}"}])", rules));
  const NameOutcome ancestor =
      ApplyRuleSet(Utf8ToPath("C:\\work\\project\\report.pdf"), rules);
  REQUIRE(ancestor.ok);
  CHECK(ancestor.new_name == "work-report.pdf");

  const NameOutcome noAncestor =
      ApplyRuleSet(Utf8ToPath("C:\\report.pdf"), rules);
  CHECK_FALSE(noAncestor.ok);
  CHECK(noAncestor.code == "ancestor_unavailable");

  REQUIRE(Parse(R"([{"type":"template","text":"{depth}-{name}{ext}"}])",
                rules));
  const NameOutcome depthTwo =
      ApplyRuleSet(Utf8ToPath("C:\\work\\project\\report.pdf"), rules);
  REQUIRE(depthTwo.ok);
  CHECK(depthTwo.new_name == "2-report.pdf");
  const NameOutcome depthOne =
      ApplyRuleSet(Utf8ToPath("C:\\work\\report.pdf"), rules);
  REQUIRE(depthOne.ok);
  CHECK(depthOne.new_name == "1-report.pdf");
  const NameOutcome depthZero =
      ApplyRuleSet(Utf8ToPath("C:\\report.pdf"), rules);
  REQUIRE(depthZero.ok);
  CHECK(depthZero.new_name == "0-report.pdf");

  REQUIRE(Parse(
      R"([{"type":"template","text":"{relpath}-{name}{ext}"}])", rules));
  const NameOutcome relative =
      ApplyRuleSet(Utf8ToPath("C:\\work\\project\\report.pdf"), rules);
  REQUIRE(relative.ok);
  CHECK(relative.new_name == "work_project-report.pdf");

  // A root-level file has an empty relative directory path.
  REQUIRE(Parse(R"([{"type":"template","text":"{relpath}{name}{ext}"}])",
                rules));
  const NameOutcome rootFile =
      ApplyRuleSet(Utf8ToPath("C:\\report.pdf"), rules);
  REQUIRE(rootFile.ok);
  CHECK(rootFile.new_name == "report.pdf");
  CHECK_FALSE(rootFile.changed);

  // UNC paths ignore the share root when computing depth/relpath.
  REQUIRE(Parse(
      R"([{"type":"template","text":"{relpath}-{depth}{ext}"}])", rules));
  const NameOutcome unc = ApplyRuleSet(
      Utf8ToPath("\\\\server\\share\\dir\\sub\\a.txt"), rules);
  REQUIRE(unc.ok);
  CHECK(unc.new_name == "dir_sub-2.txt");

  // An explicit base directory anchors relpath and depth.
  REQUIRE(Parse(
      R"([{"type":"template","text":"{relpath}-{depth}-{name}{ext}"}])",
      rules));
  RuleContext context;
  context.item_index = 0;
  context.base_dir = "C:\\work";
  const NameOutcome based = ApplyRuleSet(
      Utf8ToPath("C:\\work\\project\\report.pdf"), rules, context);
  REQUIRE(based.ok);
  CHECK(based.new_name == "project-1-report.pdf");

  // Existing template variables keep their behaviour.
  REQUIRE(Parse(
      R"([{"type":"template","text":"{parent}-{index:2}-{name}{ext}"}])",
      rules));
  const NameOutcome existing =
      ApplyRuleSet(Utf8ToPath("C:\\work\\project\\report.pdf"), rules, 4);
  REQUIRE(existing.ok);
  CHECK(existing.new_name == "project-05-report.pdf");
}

TEST_CASE("template definitions validate new variables") {
  const std::vector<std::string> invalid = {
      R"([{"type":"template","text":"{ancestor:x}"}])",
      R"([{"type":"template","text":"{depth:1}"}])",
      R"([{"type":"template","text":"{relpath:x}"}])",
      R"([{"type":"template","text":"{counter:foo}"}])",
      R"([{"type":"template","text":"{counter:parent:99}"}])",
      R"([{"type":"template","text":"{counter:parent:}"}])",
      R"([{"type":"template","text":"{uuid:01234567890123456789012345678901234567890123456789012345678901234}"}])",
      R"([{"type":"template","text":"{nope}"}])",
  };
  for (const std::string& definition : invalid) {
    RuleSet rules;
    std::string code;
    std::string message;
    CHECK_FALSE(ParseRuleSet(json::parse(definition), rules, code, message));
    CHECK(code == "invalid_rules");
  }

  RuleSet rules;
  REQUIRE(Parse(
      R"([{"type":"template","text":"{ancestor}-{depth}-{relpath}-{counter:parent:2}-{uuid:seed}{ext}"}])",
      rules));
  CHECK(rules.ops.size() == 1);
}

TEST_CASE("regex filename filter helpers parse and compose") {
  std::vector<std::string> include;
  std::vector<std::string> exclude;
  std::string message;
  const json filters = json::parse(
      R"({"include":"*.pdf","include_regex":"\\.pdf$","exclude_regex":["^~\\$","draft"]})");
  REQUIRE(ParseRegexFilters(filters, include, exclude, message));
  REQUIRE(include.size() == 1);
  CHECK(include[0] == R"(\.pdf$)");
  REQUIRE(exclude.size() == 2);
  CHECK(exclude[0] == R"(^~\$)");
  CHECK(exclude[1] == "draft");

  bool included = false;
  REQUIRE(MatchesRegexFilters("a.pdf", include, exclude, included, message));
  CHECK(included);
  REQUIRE(MatchesRegexFilters("a.txt", include, exclude, included, message));
  CHECK_FALSE(included);
  REQUIRE(MatchesRegexFilters("~$a.pdf", include, exclude, included, message));
  CHECK_FALSE(included);
  REQUIRE(MatchesRegexFilters("draft.pdf", include, exclude, included, message));
  CHECK_FALSE(included);
  // Regex matching is case-sensitive (use character classes for case folding).
  REQUIRE(MatchesRegexFilters("DRAFT.pdf", include, exclude, included, message));
  CHECK(included);

  // Empty groups pass everything.
  std::vector<std::string> noInclude;
  std::vector<std::string> noExclude;
  REQUIRE(ParseRegexFilters(json::parse("{}"), noInclude, noExclude, message));
  CHECK(noInclude.empty());
  CHECK(noExclude.empty());
  REQUIRE(MatchesRegexFilters("anything.bin", noInclude, noExclude, included,
                              message));
  CHECK(included);

  // Array form and exclude-only form.
  std::vector<std::string> arrayInclude;
  std::vector<std::string> arrayExclude;
  REQUIRE(ParseRegexFilters(
      json::parse(R"({"include_regex":["\\.pdf$","\\.docx$"],"exclude_regex":"^~\\$"})"),
      arrayInclude, arrayExclude, message));
  REQUIRE(arrayInclude.size() == 2);
  REQUIRE(MatchesRegexFilters("a.docx", arrayInclude, arrayExclude, included,
                              message));
  CHECK(included);
  REQUIRE(MatchesRegexFilters("a.txt", arrayInclude, arrayExclude, included,
                              message));
  CHECK_FALSE(included);
  REQUIRE(MatchesRegexFilters("~$a.pdf", arrayInclude, arrayExclude, included,
                              message));
  CHECK_FALSE(included);

  // Regex patterns are not split on commas, so quantifiers survive.
  std::vector<std::string> quantifierInclude;
  std::vector<std::string> quantifierExclude;
  REQUIRE(ParseRegexFilters(json::parse(R"({"include_regex":"^a{1,3}\\.pdf$"})"),
                            quantifierInclude, quantifierExclude, message));
  REQUIRE(quantifierInclude.size() == 1);
  CHECK(quantifierInclude[0] == R"(^a{1,3}\.pdf$)");
  REQUIRE(MatchesRegexFilters("aa.pdf", quantifierInclude, quantifierExclude,
                              included, message));
  CHECK(included);
  REQUIRE(MatchesRegexFilters("aaaa.pdf", quantifierInclude, quantifierExclude,
                              included, message));
  CHECK_FALSE(included);

  // Invalid definitions are rejected with a message.
  const std::vector<std::string> invalid = {
      R"({"include_regex":"["})",
      R"({"exclude_regex":"("})",
      R"({"include_regex":123})",
      R"({"include_regex":[123]})",
      R"({"include_regex":""})",
      R"({"include_regex":["ok",null]})",
  };
  for (const std::string& definition : invalid) {
    std::vector<std::string> badInclude;
    std::vector<std::string> badExclude;
    std::string badMessage;
    CHECK_FALSE(ParseRegexFilters(json::parse(definition), badInclude,
                                  badExclude, badMessage));
    CHECK_FALSE(badMessage.empty());
  }

  // Direct matching also reports compile failures instead of throwing.
  bool directIncluded = true;
  std::string directMessage;
  CHECK_FALSE(MatchesRegexFilters("a.pdf", {"["}, {}, directIncluded,
                                  directMessage));
  CHECK_FALSE(directIncluded);
  CHECK_FALSE(directMessage.empty());

  // Public single-pattern validator used by future wiring.
  std::string patternMessage;
  CHECK(ValidateRegexPattern(R"(\.pdf$)", patternMessage));
  CHECK(patternMessage.empty());
  CHECK_FALSE(ValidateRegexPattern("[", patternMessage));
  CHECK_FALSE(patternMessage.empty());
}

TEST_CASE("local hub preview and apply agree for uuid and parent counters") {
  SUBCASE("uuid numbering is stable between preview and apply") {
    TempDirectory temp;
    const std::filesystem::path dirA = temp.path / L"A";
    const std::filesystem::path dirB = temp.path / L"B";
    std::filesystem::create_directories(dirA);
    std::filesystem::create_directories(dirB);
    const auto a1 = WriteFile(dirA, L"a1.txt");
    const auto a2 = WriteFile(dirA, L"a2.txt");
    const auto b1 = WriteFile(dirB, L"b1.txt");
    const auto b2 = WriteFile(dirB, L"b2.txt");
    LocalHub hub(PathToUtf8(temp.path / L"data"));
    std::string code;
    std::string message;
    REQUIRE(hub.Init(code, message));

    json request;
    request["paths"] = {PathToUtf8(a1), PathToUtf8(a2), PathToUtf8(b1),
                        PathToUtf8(b2)};
    request["rules"] = json::parse(
        R"([{"type":"numbering","mode":"uuid","seed":"task-7","position":"prefix","separator":"_"}])");
    int status = 200;
    const json previewOne = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    const json previewTwo = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(previewOne["data"]["items"].size() == 4);
    REQUIRE(previewTwo["data"]["items"].size() == 4);
    for (std::size_t index = 0; index < 4; ++index) {
      const std::string firstName =
          previewOne["data"]["items"][index]["new_name"].get<std::string>();
      CHECK(firstName ==
            previewTwo["data"]["items"][index]["new_name"].get<std::string>());
      CHECK(std::regex_match(firstName.substr(0, 36), kUuidV4));
    }
    CHECK(previewOne["data"]["summary"]["ready"] == 4);

    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(applied["data"]["state"] == "succeeded");
    CHECK(applied["data"]["summary"]["done"] == 4);
    for (std::size_t index = 0; index < 4; ++index) {
      const std::string newName =
          previewOne["data"]["items"][index]["new_name"].get<std::string>();
      const std::string source =
          previewOne["data"]["items"][index]["source"].get<std::string>();
      const std::filesystem::path target =
          Utf8ToPath(source).parent_path() / Utf8ToPath(newName);
      CHECK(std::filesystem::exists(target));
    }
    const std::string jobId = applied["data"]["id"].get<std::string>();
    const json undone = hub.Undo(jobId, status, code, message);
    REQUIRE(status == 200);
    CHECK(undone["data"]["state"] == "undone");
    CHECK(std::filesystem::exists(a1));
    CHECK(std::filesystem::exists(b2));
  }

  SUBCASE("parent numbering resets in every directory through the hub") {
    TempDirectory temp;
    const std::filesystem::path dirA = temp.path / L"A";
    const std::filesystem::path dirB = temp.path / L"B";
    std::filesystem::create_directories(dirA);
    std::filesystem::create_directories(dirB);
    const auto a1 = WriteFile(dirA, L"a1.txt");
    const auto a2 = WriteFile(dirA, L"a2.txt");
    const auto b1 = WriteFile(dirB, L"b1.txt");
    const auto b2 = WriteFile(dirB, L"b2.txt");
    LocalHub hub(PathToUtf8(temp.path / L"data"));
    std::string code;
    std::string message;
    REQUIRE(hub.Init(code, message));

    json request;
    request["paths"] = {PathToUtf8(a1), PathToUtf8(a2), PathToUtf8(b1),
                        PathToUtf8(b2)};
    request["rules"] = json::parse(
        R"([{"type":"numbering","counter_scope":"parent","start":1,"step":1,"padding":2,"separator":"-","position":"prefix"}])");
    int status = 200;
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(preview["data"]["items"].size() == 4);
    CHECK(preview["data"]["items"][0]["new_name"] == "01-a1.txt");
    CHECK(preview["data"]["items"][1]["new_name"] == "02-a2.txt");
    CHECK(preview["data"]["items"][2]["new_name"] == "01-b1.txt");
    CHECK(preview["data"]["items"][3]["new_name"] == "02-b2.txt");

    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(applied["data"]["state"] == "succeeded");
    CHECK(std::filesystem::exists(dirA / L"01-a1.txt"));
    CHECK(std::filesystem::exists(dirA / L"02-a2.txt"));
    CHECK(std::filesystem::exists(dirB / L"01-b1.txt"));
    CHECK(std::filesystem::exists(dirB / L"02-b2.txt"));
  }

  SUBCASE("template parent counter is stable through the hub") {
    TempDirectory temp;
    const std::filesystem::path dirA = temp.path / L"A";
    const std::filesystem::path dirB = temp.path / L"B";
    std::filesystem::create_directories(dirA);
    std::filesystem::create_directories(dirB);
    const auto a1 = WriteFile(dirA, L"a1.txt");
    const auto a2 = WriteFile(dirA, L"a2.txt");
    const auto b1 = WriteFile(dirB, L"b1.txt");
    const auto b2 = WriteFile(dirB, L"b2.txt");
    LocalHub hub(PathToUtf8(temp.path / L"data"));
    std::string code;
    std::string message;
    REQUIRE(hub.Init(code, message));

    json request;
    request["paths"] = {PathToUtf8(a1), PathToUtf8(a2), PathToUtf8(b1),
                        PathToUtf8(b2)};
    request["rules"] = json::parse(
        R"([{"type":"template","text":"{counter:parent}-{counter}-{name}{ext}"}])");
    int status = 200;
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(preview["data"]["items"].size() == 4);
    CHECK(preview["data"]["items"][0]["new_name"] == "1-1-a1.txt");
    CHECK(preview["data"]["items"][1]["new_name"] == "2-2-a2.txt");
    CHECK(preview["data"]["items"][2]["new_name"] == "1-3-b1.txt");
    CHECK(preview["data"]["items"][3]["new_name"] == "2-4-b2.txt");

    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(applied["data"]["state"] == "succeeded");
    CHECK(std::filesystem::exists(dirA / L"1-1-a1.txt"));
    CHECK(std::filesystem::exists(dirB / L"2-4-b2.txt"));
  }
}
