// Round-3 rules/selection coverage:
//   RULE-001 insert_at (positional insertion)
//   RULE-003 named capture groups + ${name}/$<name> replacement
//   RULE-010 date sources (modified/created/accessed) and local/UTC formatting
//   RULE-016 name import validation (duplicate keys, missing rows/columns,
//            blank lines, invalid UTF-8, BOM)
//   SEL-003 max_depth / exclude_dirs in preview, execute and extraction
//   SEL-007 protected-path non-blocking warnings
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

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
           ("renamehub-rules-v3-" + GenerateRandomHex(8));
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

bool ParseRuleText(const std::string& text, RuleSet& rules, std::string& code,
                   std::string& message) {
  return ParseRuleSet(json::parse(text), rules, code, message);
}

bool ParseRuleText(const std::string& text, RuleSet& rules) {
  std::string code;
  std::string message;
  return ParseRuleText(text, rules, code, message);
}

NameOutcome ApplyJson(const std::string& ruleText, const std::string& path,
                      std::size_t index = 0) {
  RuleSet rules;
  std::string code;
  std::string message;
  if (!ParseRuleText(ruleText, rules, code, message)) {
    NameOutcome failed;
    failed.code = code;
    failed.message = message;
    return failed;
  }
  return ApplyRuleSet(Utf8ToPath(path), rules, index);
}

bool Contains(const std::vector<std::string>& values,
              const std::string& expected) {
  for (const std::string& value : values) {
    if (value == expected) {
      return true;
    }
  }
  return false;
}

// The default 250 ms regex budget is intentionally tight for interactive use;
// under a loaded CI/build machine thread scheduling alone can exceed it, so
// functional tests raise the budget and restore it afterwards.
struct RegexBudget {
  int previous = 0;
  explicit RegexBudget(int milliseconds)
      : previous(RegexTimeoutMilliseconds()) {
    SetRegexTimeoutMilliseconds(milliseconds);
  }
  ~RegexBudget() { SetRegexTimeoutMilliseconds(previous); }
};

#ifdef _WIN32
SYSTEMTIME MakeUtcSystemTime(int year, int month, int day, int hour,
                             int minute, int second) {
  SYSTEMTIME time{};
  time.wYear = static_cast<WORD>(year);
  time.wMonth = static_cast<WORD>(month);
  time.wDay = static_cast<WORD>(day);
  time.wHour = static_cast<WORD>(hour);
  time.wMinute = static_cast<WORD>(minute);
  time.wSecond = static_cast<WORD>(second);
  return time;
}

bool SetFileTimesUtc(const std::filesystem::path& path,
                     const SYSTEMTIME& created, const SYSTEMTIME& accessed,
                     const SYSTEMTIME& modified) {
  FILETIME createdFile{}, accessedFile{}, modifiedFile{};
  if (!SystemTimeToFileTime(&created, &createdFile) ||
      !SystemTimeToFileTime(&accessed, &accessedFile) ||
      !SystemTimeToFileTime(&modified, &modifiedFile)) {
    return false;
  }
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const BOOL ok = SetFileTime(handle, &createdFile, &accessedFile, &modifiedFile);
  CloseHandle(handle);
  return ok != FALSE;
}

bool ReadFileTimesUtc(const std::filesystem::path& path, FILETIME& created,
                      FILETIME& accessed, FILETIME& modified) {
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const BOOL ok = GetFileTime(handle, &created, &accessed, &modified);
  CloseHandle(handle);
  return ok != FALSE;
}

// Formats a UTC FILETIME in local time or UTC using the same tokens as the
// engine's date formatter, so expectations follow the machine's time zone.
std::string FormatFileTimeForTest(const FILETIME& utc, bool asUtc,
                                  const std::string& format) {
  (void)format;
  FILETIME value = utc;
  if (!asUtc) {
    FILETIME local{};
    if (FileTimeToLocalFileTime(&utc, &local)) {
      value = local;
    }
  }
  SYSTEMTIME time{};
  if (!FileTimeToSystemTime(&value, &time)) {
    return {};
  }
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d%02d%02d%02d",
                time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                time.wSecond);
  return std::string(buffer);
}

std::string DateForTest(const FILETIME& utc, bool asUtc,
                        const std::string& format) {
  const std::string compact = FormatFileTimeForTest(utc, asUtc, "yyyyMMddHHmmss");
  if (compact.size() != 14) {
    return {};
  }
  std::string output;
  for (std::size_t index = 0; index < format.size();) {
    if (format.compare(index, 4, "yyyy") == 0) {
      output += compact.substr(0, 4);
      index += 4;
    } else if (format.compare(index, 2, "MM") == 0) {
      output += compact.substr(4, 2);
      index += 2;
    } else if (format.compare(index, 2, "dd") == 0) {
      output += compact.substr(6, 2);
      index += 2;
    } else if (format.compare(index, 2, "HH") == 0) {
      output += compact.substr(8, 2);
      index += 2;
    } else if (format.compare(index, 2, "mm") == 0) {
      output += compact.substr(10, 2);
      index += 2;
    } else if (format.compare(index, 2, "ss") == 0) {
      output += compact.substr(12, 2);
      index += 2;
    } else {
      output += format[index];
      ++index;
    }
  }
  return output;
}
#endif

}  // namespace

// ---------------------------------------------------------------------------
// RULE-001: insert_at
// ---------------------------------------------------------------------------

TEST_CASE("insert_at inserts at code-point positions and clamps out-of-range") {
  // Stem is "report" (6 code points) in report.pdf.
  struct Case {
    const char* position;
    const char* text;
    const char* expected;
  };
  const std::vector<Case> stemCases = {
      {"0", "PRE-", "PRE-report.pdf"},
      {"3", "-X", "rep-Xort.pdf"},
      {"6", "-X", "report-X.pdf"},
      {"99", "-X", "report-X.pdf"},
      {"-1", "-X", "repor-Xt.pdf"},
      {"-3", "-X", "rep-Xort.pdf"},
      {"-100", "-X", "-Xreport.pdf"},
      {"\"end\"", "-X", "report-X.pdf"},
      {"\"start\"", "-X", "-Xreport.pdf"},
  };
  for (const Case& item : stemCases) {
    const std::string rule = std::string(R"J([{"type":"insert_at","position":)J") +
                           item.position + R"J(,"text":")J" + item.text +
                           R"J("}])J";
    const NameOutcome outcome =
        ApplyJson(rule, "C:\\work\\report.pdf", 0);
    REQUIRE_MESSAGE(outcome.ok, item.position << " -> " << outcome.code << " "
                                               << outcome.message);
    CHECK_MESSAGE(outcome.new_name == item.expected,
                  "position " << item.position << " gave " << outcome.new_name);
    CHECK(outcome.changed);
  }

  // Target "full" counts the extension too, then splits the result again.
  const std::string fullPrefix =
      R"J([{"type":"insert_at","position":0,"text":"X","target":"full"}])J";
  CHECK(ApplyJson(fullPrefix, "C:\\work\\report.pdf", 0).new_name ==
        "Xreport.pdf");
  const std::string fullMiddle =
      R"J([{"type":"insert_at","position":3,"text":"_","target":"full"}])J";
  CHECK(ApplyJson(fullMiddle, "C:\\work\\report.pdf", 0).new_name ==
        "rep_ort.pdf");
  // Position 6 is the dot: the inserted text becomes part of the extension.
  const std::string fullDot =
      R"J([{"type":"insert_at","position":6,"text":"X","target":"full"}])J";
  CHECK(ApplyJson(fullDot, "C:\\work\\report.pdf", 0).new_name ==
        "reportX.pdf");
  // Appending at the end of the full name extends the extension.
  const std::string fullEnd =
      R"J([{"type":"insert_at","position":"end","text":"X","target":"full"}])J";
  CHECK(ApplyJson(fullEnd, "C:\\work\\report.pdf", 0).new_name ==
        "report.pdfX");
  // Later rules keep stem/extension semantics after a full-name insert.
  const std::string fullThenCase =
      R"J([{"type":"insert_at","position":0,"text":"X","target":"full"},{"type":"case","mode":"lower"}])J";
  // The case rule only lowercases the stem; the extension keeps its case.
  CHECK(ApplyJson(fullThenCase, "C:\\work\\Report.PDF", 0).new_name ==
        "xreport.PDF");
  // Stem insert keeps the extension untouched even when the position lands at
  // the end of the stem.
  const std::string stemEnd =
      R"J([{"type":"insert_at","position":6,"text":"-X","target":"stem"}])J";
  CHECK(ApplyJson(stemEnd, "C:\\work\\report.pdf", 0).new_name ==
        "report-X.pdf");
}

TEST_CASE("insert_at counts Unicode code points for Chinese names") {
  const std::string atOne =
      R"J([{"type":"insert_at","position":1,"text":"新"}])J";
  CHECK(ApplyJson(atOne, "C:\\work\\报告.txt", 0).new_name == "报新告.txt");
  const std::string atZero =
      R"J([{"type":"insert_at","position":0,"text":"新"}])J";
  CHECK(ApplyJson(atZero, "C:\\work\\报告.txt", 0).new_name == "新报告.txt");
  const std::string atTwo =
      R"J([{"type":"insert_at","position":2,"text":"新"}])J";
  CHECK(ApplyJson(atTwo, "C:\\work\\报告.txt", 0).new_name == "报告新.txt");
  const std::string atEnd =
      R"J([{"type":"insert_at","position":"end","text":"终"}])J";
  CHECK(ApplyJson(atEnd, "C:\\work\\报告.txt", 0).new_name == "报告终.txt");
  // Negative positions count code points, not UTF-8 bytes.
  const std::string negative =
      R"J([{"type":"insert_at","position":-1,"text":"新"}])J";
  CHECK(ApplyJson(negative, "C:\\work\\报告.txt", 0).new_name == "报新告.txt");
  // Full-name target with Chinese text and extension.
  const std::string full =
      R"J([{"type":"insert_at","position":2,"text":"新","target":"full"}])J";
  CHECK(ApplyJson(full, "C:\\work\\报告.txt", 0).new_name == "报告新.txt");
}

TEST_CASE("insert_at works on folders and rejects invalid parameters") {
  TempDirectory temp;
  const std::filesystem::path folder = temp.path / L"项目资料";
  std::filesystem::create_directories(folder);
  const std::string rule =
      R"J([{"type":"insert_at","position":0,"text":"新-","target":"full"}])J";
  const NameOutcome outcome = ApplyJson(rule, PathToUtf8(folder), 0);
  REQUIRE(outcome.ok);
  CHECK(outcome.new_name == "新-项目资料");

  std::string code;
  std::string message;
  RuleSet rules;
  // Empty text is rejected like add_prefix/add_suffix.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"insert_at","position":0,"text":""}])J", rules, code, message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("text") != std::string::npos);
  // Missing text.
  CHECK_FALSE(ParseRuleText(R"J([{"type":"insert_at","position":0}])J", rules,
                            code, message));
  CHECK(code == "invalid_rules");
  // Unknown target.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"insert_at","position":0,"text":"x","target":"name"}])J",
      rules, code, message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("target") != std::string::npos);
  // Non-integer position.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"insert_at","position":"middle","text":"x"}])J", rules, code,
      message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("position") != std::string::npos);
  // Out-of-range integer position.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"insert_at","position":10001,"text":"x"}])J", rules, code,
      message));
  CHECK(code == "invalid_rules");
}

// ---------------------------------------------------------------------------
// RULE-003: named capture groups
// ---------------------------------------------------------------------------

TEST_CASE("regex_replace supports named groups and ${name}/$<name>") {
  RegexBudget budget(5000);
  const std::string braced =
      R"J([{"type":"regex_replace","pattern":"(?<year>\\d{4})-(?<rest>.+)","replacement":"${rest}-${year}"}])J";
  const NameOutcome bracedOutcome =
      ApplyJson(braced, "C:\\work\\2026-abc.txt", 0);
  REQUIRE_MESSAGE(bracedOutcome.ok, bracedOutcome.code << " | "
                                        << bracedOutcome.message);
  CHECK(bracedOutcome.new_name == "abc-2026.txt");

  const std::string angled =
      R"J([{"type":"regex_replace","pattern":"(?<year>\\d{4})-(?<rest>.+)","replacement":"$<rest>-$<year>"}])J";
  CHECK(ApplyJson(angled, "C:\\work\\2026-abc.txt", 0).new_name ==
        "abc-2026.txt");

  // Named and unnamed groups share the left-to-right numbering.
  const std::string mixed =
      R"J([{"type":"regex_replace","pattern":"([A-Z]+)-(?<mid>\\d+)-(\\d+)","replacement":"${mid}-$1-$3"}])J";
  CHECK(ApplyJson(mixed, "C:\\work\\AB-12-34.txt", 0).new_name ==
        "12-AB-34.txt");
  // $2 still addresses the named group.
  const std::string numbered =
      R"J([{"type":"regex_replace","pattern":"(?<first>[A-Z]+)-(\\d+)","replacement":"$2-$1"}])J";
  CHECK(ApplyJson(numbered, "C:\\work\\AB-12.txt", 0).new_name ==
        "12-AB.txt");
  // $$ stays a literal dollar, $& stays the whole match.
  const std::string literals =
      R"J([{"type":"regex_replace","pattern":"(?<w>[a-z]+)","replacement":"$$${w}-$&"}])J";
  CHECK(ApplyJson(literals, "C:\\work\\abc.txt", 0).new_name ==
        "$abc-abc.txt");

  // strip_prefix/strip_suffix accept named groups too (they only search).
  const std::string strip =
      R"J([{"type":"strip_prefix","pattern":"^(?<num>\\d+)-"}])J";
  CHECK(ApplyJson(strip, "C:\\work\\001-report.txt", 0).new_name ==
        "report.txt");
  const std::string stripSuffix =
      R"J([{"type":"strip_suffix","pattern":"-(?<ver>v\\d+)$"}])J";
  CHECK(ApplyJson(stripSuffix, "C:\\work\\report-v2.txt", 0).new_name ==
        "report.txt");
}

TEST_CASE("named group syntax errors use stable codes") {
  std::string code;
  std::string message;
  RuleSet rules;
  // Duplicate names.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"(?<dup>a)(?<dup>b)","replacement":"x"}])J",
      rules, code, message));
  CHECK(code == "regex_group_name_duplicate");
  CHECK(message.find("dup") != std::string::npos);
  CHECK(message.find("rule at index 0") != std::string::npos);
  // Invalid names: leading digit, empty, hyphen, missing '>'.
  for (const char* pattern : {"(?<1bad>a)", "(?<>a)", "(?<a-b>a)",
                              "(?<name a)"}) {
    code.clear();
    message.clear();
    const std::string rule = std::string(R"J([{"type":"regex_replace","pattern":")J") +
                           pattern + R"J(","replacement":"x"}])J";
    CHECK_MESSAGE(!ParseRuleText(rule, rules, code, message),
                  "pattern should be rejected: " << pattern);
    CHECK_MESSAGE(code == "regex_group_name_invalid",
                  "pattern " << pattern << " gave " << code);
  }
  // Unsupported named-group dialects.
  for (const char* pattern : {"(?P<name>a)", "(?'name'a)"}) {
    code.clear();
    message.clear();
    const std::string rule = std::string(R"J([{"type":"regex_replace","pattern":")J") +
                           pattern + R"J(","replacement":"x"}])J";
    CHECK(!ParseRuleText(rule, rules, code, message));
    CHECK(code == "regex_named_group_unsupported");
  }
  // Replacement referencing an undeclared name fails at parse time.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"(?<year>\\d{4})","replacement":"${month}"}])J",
      rules, code, message));
  CHECK(code == "regex_group_name_unknown");
  CHECK(message.find("month") != std::string::npos);
  // Unterminated / invalid reference.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"(?<year>\\d{4})","replacement":"${year"}])J",
      rules, code, message));
  CHECK(code == "regex_group_name_invalid");
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"(?<year>\\d{4})","replacement":"${1year}"}])J",
      rules, code, message));
  CHECK(code == "regex_group_name_invalid");

  // Programmatic rules bypass ParseRuleSet: execution still returns the code.
  RuleOp op;
  op.type = "regex_replace";
  op.pattern = "(?<year>\\d{4})";
  op.replacement = "${missing}";
  RuleSet manual;
  manual.ops.push_back(op);
  const NameOutcome outcome =
      ApplyRuleSet(Utf8ToPath("C:\\work\\2026.txt"), manual, 0);
  CHECK_FALSE(outcome.ok);
  CHECK(outcome.code == "regex_group_name_unknown");

  // Ordinary syntax errors keep the historical invalid_rules code.
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"[","replacement":"x"}])J", rules,
      code, message));
  CHECK(code == "invalid_rules");
}

TEST_CASE("named groups keep the complexity guard and timeout budget") {
  std::string code;
  std::string message;
  RuleSet rules;
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"regex_replace","pattern":"(?<x>a+)+$","replacement":"y"}])J",
      rules, code, message));
  CHECK(code == "regex_too_complex");

  // Group-count limit counts named groups as well.
  std::string many;
  for (int index = 0; index < 33; ++index) {
    many += "(?<g" + std::to_string(index) + ">a)";
  }
  const std::string manyRule = std::string(R"J([{"type":"regex_replace","pattern":")J") +
                              many + R"J(","replacement":"x"}])J";
  CHECK_FALSE(ParseRuleText(manyRule, rules, code, message));
  CHECK(code == "regex_too_complex");

  // Named groups are subject to the same bounded executor.
  RegexBudget restore(RegexTimeoutMilliseconds());
  SetRegexTimeoutMilliseconds(1);
  RuleOp op;
  op.type = "regex_replace";
  op.pattern =
      "(?<slow>(?:a|b)*(?:b|a)*(?:a|b)*(?:b|a)*(?:a|b)*c)";
  op.replacement = "${slow}";
  RuleSet slowRules;
  slowRules.ops.push_back(op);
  const NameOutcome timedOut =
      ApplyRuleSet(Utf8ToPath("C:\\work\\" + std::string(40, 'a') + ".txt"),
                   slowRules, 0);
  CHECK_FALSE(timedOut.ok);
  CHECK(timedOut.code == "regex_timeout");

  // Regex filters accept named groups and still enforce the timeout.
  SetRegexTimeoutMilliseconds(5000);
  bool included = false;
  std::string filterMessage;
  std::string filterCode;
  CHECK(MatchesRegexFilters("report-2026.pdf", {"(?<word>report)"}, {},
                            included, filterMessage, &filterCode));
  CHECK(included);
  CHECK(filterCode.empty());
  CHECK(MatchesRegexFilters("photo.png", {"(?<word>report)"}, {}, included,
                            filterMessage, &filterCode));
  CHECK_FALSE(included);
}

// ---------------------------------------------------------------------------
// RULE-010: date sources and time zones
// ---------------------------------------------------------------------------

#ifdef _WIN32
TEST_CASE("date rule reads modified, created and accessed times") {
  TempDirectory temp;
  const auto file = WriteFile(temp.path, L"report.txt", "x");
  const SYSTEMTIME created = MakeUtcSystemTime(2024, 1, 2, 3, 4, 5);
  const SYSTEMTIME accessed = MakeUtcSystemTime(2023, 6, 7, 8, 9, 10);
  const SYSTEMTIME modified = MakeUtcSystemTime(2025, 12, 31, 20, 30, 0);
  REQUIRE(SetFileTimesUtc(file, created, accessed, modified));

  FILETIME createdFile{}, accessedFile{}, modifiedFile{};
  REQUIRE(ReadFileTimesUtc(file, createdFile, accessedFile, modifiedFile));
  REQUIRE(createdFile.dwHighDateTime + createdFile.dwLowDateTime > 0);
  REQUIRE(accessedFile.dwHighDateTime + accessedFile.dwLowDateTime > 0);
  REQUIRE(modifiedFile.dwHighDateTime + modifiedFile.dwLowDateTime > 0);

  const std::string path = PathToUtf8(file);
  const std::string createdLocal = DateForTest(createdFile, false, "yyyyMMdd");
  const std::string accessedLocal = DateForTest(accessedFile, false, "yyyyMMdd");
  const std::string modifiedLocal = DateForTest(modifiedFile, false, "yyyyMMdd");
  const std::string modifiedUtc = DateForTest(modifiedFile, true, "yyyyMMdd");
  REQUIRE(createdLocal.size() == 8);
  REQUIRE(accessedLocal.size() == 8);

  // Default remains modified + local (backwards compatible).
  const std::string defaultRule =
      R"J([{"type":"date","format":"yyyyMMdd","position":"prefix","separator":"-"}])J";
  CHECK(ApplyJson(defaultRule, path, 0).new_name ==
        modifiedLocal + "-report.txt");
  // Explicit source and timezone.
  const std::string createdRule =
      R"J([{"type":"date","source":"created","format":"yyyyMMdd","position":"prefix","separator":"-"}])J";
  CHECK(ApplyJson(createdRule, path, 0).new_name ==
        createdLocal + "-report.txt");
  const std::string accessedRule =
      R"J([{"type":"date","source":"accessed","format":"yyyyMMdd","position":"prefix","separator":"-"}])J";
  CHECK(ApplyJson(accessedRule, path, 0).new_name ==
        accessedLocal + "-report.txt");
  const std::string utcRule =
      R"J([{"type":"date","source":"modified","timezone":"utc","format":"yyyyMMdd","position":"prefix","separator":"-"}])J";
  CHECK(ApplyJson(utcRule, path, 0).new_name == modifiedUtc + "-report.txt");

  // Suffix placement works with the new sources too.
  const std::string suffixRule =
      R"J([{"type":"date","source":"created","timezone":"utc","format":"yyyyMMdd","position":"suffix","separator":"_"}])J";
  CHECK(ApplyJson(suffixRule, path, 0).new_name ==
        "report_" + DateForTest(createdFile, true, "yyyyMMdd") + ".txt");

  // Time of day and separators are formatted consistently.
  const std::string timeRule =
      R"J([{"type":"date","source":"modified","timezone":"utc","format":"yyyy-MM-dd HH-mm-ss","position":"prefix","separator":"_"}])J";
  CHECK(ApplyJson(timeRule, path, 0).new_name ==
        DateForTest(modifiedFile, true, "yyyy-MM-dd HH-mm-ss") + "_report.txt");

  // Empty format falls back to yyyyMMdd instead of failing.
  const std::string emptyFormat =
      R"J([{"type":"date","source":"created","format":"","position":"prefix","separator":"-"}])J";
  CHECK(ApplyJson(emptyFormat, path, 0).new_name ==
        createdLocal + "-report.txt");
  // Unknown format tokens are emitted literally (no crash, no error).
  const std::string literalFormat =
      R"J([{"type":"date","source":"modified","timezone":"utc","format":"yyyy-MM-dd","position":"prefix","separator":"_"}])J";
  CHECK(ApplyJson(literalFormat, path, 0).new_name ==
        DateForTest(modifiedFile, true, "yyyy-MM-dd") + "_report.txt");
}

TEST_CASE("template date variables accept source and timezone") {
  TempDirectory temp;
  const auto file = WriteFile(temp.path, L"report.txt", "x");
  const SYSTEMTIME created = MakeUtcSystemTime(2024, 1, 2, 3, 4, 5);
  const SYSTEMTIME accessed = MakeUtcSystemTime(2023, 6, 7, 8, 9, 10);
  const SYSTEMTIME modified = MakeUtcSystemTime(2025, 12, 31, 20, 30, 0);
  REQUIRE(SetFileTimesUtc(file, created, accessed, modified));
  FILETIME createdFile{}, accessedFile{}, modifiedFile{};
  REQUIRE(ReadFileTimesUtc(file, createdFile, accessedFile, modifiedFile));
  const std::string path = PathToUtf8(file);

  const auto templateOutcome = [&](const std::string& text) {
    const std::string rule =
        std::string(R"J([{"type":"template","text":")J") + text + R"J("}])J";
    return ApplyJson(rule, path, 0);
  };
  CHECK(templateOutcome("{date:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(modifiedFile, false, "yyyyMMdd") + "-report.txt");
  CHECK(templateOutcome("{date:created:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(createdFile, false, "yyyyMMdd") + "-report.txt");
  CHECK(templateOutcome("{date:accessed:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(accessedFile, false, "yyyyMMdd") + "-report.txt");
  CHECK(templateOutcome("{date:utc:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(modifiedFile, true, "yyyyMMdd") + "-report.txt");
  CHECK(templateOutcome("{date:modified:utc:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(modifiedFile, true, "yyyyMMdd") + "-report.txt");
  CHECK(templateOutcome("{date:utc:created:yyyyMMdd}-{name}{ext}").new_name ==
        DateForTest(createdFile, true, "yyyyMMdd") + "-report.txt");
  // A format with a colon after the source keyword still parses (the colon
  // itself is illegal in Windows names, so this uses '-' as the separator).
  CHECK(templateOutcome("{date:utc:HH-mm}-{name}{ext}").new_name ==
        DateForTest(modifiedFile, true, "HH-mm") + "-report.txt");
  // {date:created} without a format uses yyyyMMdd.
  CHECK(templateOutcome("{date:created}-{name}{ext}").new_name ==
        DateForTest(createdFile, false, "yyyyMMdd") + "-report.txt");

  // Invalid template date format is rejected at parse time.
  std::string code;
  std::string message;
  RuleSet rules;
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"template","text":"{date:yyyy{MM}}"}])J", rules, code,
      message));
  CHECK(code == "invalid_rules");
}
#endif

TEST_CASE("date rule rejects invalid source, timezone and format") {
  std::string code;
  std::string message;
  RuleSet rules;
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"date","source":"birth","format":"yyyyMMdd"}])J", rules, code,
      message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("source") != std::string::npos);
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"date","timezone":"mars","format":"yyyyMMdd"}])J", rules, code,
      message));
  CHECK(code == "invalid_rules");
  CHECK(message.find("timezone") != std::string::npos);
  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"date","format":"yyyy{MM}"}])J", rules, code, message));
  CHECK(code == "invalid_rules");
  // Missing source falls back to modified; nonexistent file reports
  // date_unavailable rather than crashing.
  const NameOutcome missing =
      ApplyJson(R"J([{"type":"date","source":"created","format":"yyyyMMdd"}])J",
                "C:\\work\\definitely-missing-" + GenerateRandomHex(8) + ".txt",
                0);
  CHECK_FALSE(missing.ok);
  CHECK(missing.code == "date_unavailable");
}

// ---------------------------------------------------------------------------
// RULE-016: name import validation
// ---------------------------------------------------------------------------

TEST_CASE("name_map reports duplicate keys, missing rows and invalid names") {
  std::string code;
  std::string message;
  RuleSet rules;

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt=>x.txt\na.txt=>y.txt"}])J", rules,
      code, message));
  CHECK(code == "name_map_duplicate_key");
  CHECK(message.find("line 2") != std::string::npos);
  CHECK(message.find("a.txt") != std::string::npos);

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt"}])J", rules, code, message));
  CHECK(code == "name_map_missing_column");
  CHECK(message.find("line 1") != std::string::npos);

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"=>x.txt"}])J", rules, code, message));
  CHECK(code == "name_map_missing_key");

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt=>"}])J", rules, code, message));
  CHECK(code == "name_map_missing_value");

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt\tx.txt\textra"}])J", rules, code,
      message));
  CHECK(code == "name_map_extra_columns");

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt=>bad/name.txt"}])J", rules, code,
      message));
  CHECK(code == "name_map_invalid_name");

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_map","text":"\n \n\t\n"}])J", rules, code, message));
  CHECK(code == "name_map_empty");

  // Blank lines, CRLF and a UTF-8 BOM are tolerated; tab separators work.
  const std::string bomMap =
      "\xEF\xBB\xBF" "a.txt=>x.txt\r\n\r\nb.txt\tx.txt\r\n  \r\n";
  REQUIRE(ParseRuleSet(
      json::array({json{{"type", "name_map"}, {"text", bomMap}}}), rules, code,
      message));
  CHECK(rules.ops.size() == 1);
  CHECK(rules.ops[0].name_map.size() == 2);
}

TEST_CASE("name_list reports invalid names, empty lists and bad UTF-8") {
  std::string code;
  std::string message;
  RuleSet rules;

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_list","text":"\n\n  \n"}])J", rules, code, message));
  CHECK(code == "name_list_empty");

  CHECK_FALSE(ParseRuleText(
      R"J([{"type":"name_list","text":"good.txt\nbad:name.txt"}])J", rules, code,
      message));
  CHECK(code == "name_list_invalid_name");
  CHECK(message.find("line 2") != std::string::npos);

  // Raw invalid UTF-8 (overlong / truncated sequence) and NUL bytes.
  const json invalidUtf8 = json::array(
      {json{{"type", "name_list"},
            {"text", std::string("a.txt\n") + "\xC3\x28"}}});
  CHECK_FALSE(ParseRuleSet(invalidUtf8, rules, code, message));
  CHECK(code == "name_import_invalid_utf8");
  CHECK(message.find("UTF-8") != std::string::npos);

  const json nulBytes = json::array(
      {json{{"type", "name_map"},
            {"text", std::string("a.txt=>x\0.txt", 13)}}});
  CHECK_FALSE(ParseRuleSet(nulBytes, rules, code, message));
  CHECK(code == "name_import_invalid_utf8");

  // UTF-16 BOM gets a readable hint instead of being silently mangled.
  const json utf16 = json::array(
      {json{{"type", "name_list"},
            {"text", std::string("\xFF\xFE" "a\x00" ".\x00", 6)}}});
  CHECK_FALSE(ParseRuleSet(utf16, rules, code, message));
  CHECK(code == "name_import_invalid_utf8");
  CHECK(message.find("UTF-16") != std::string::npos);

  // BOM + blank lines + CRLF are accepted and ignored.
  const json bomList = json::array(
      {json{{"type", "name_list"},
            {"text", std::string("\xEF\xBB\xBF") +
                         "甲.txt\r\n\r\n 乙.txt \r\n"}}});
  REQUIRE(ParseRuleSet(bomList, rules, code, message));
  CHECK(rules.ops[0].text.find("\xEF\xBB\xBF") == std::string::npos);
  const NameOutcome first = ApplyRuleSet(Utf8ToPath("C:\\work\\a.txt"), rules, 0);
  REQUIRE(first.ok);
  CHECK(first.new_name == "甲.txt");
  const NameOutcome second = ApplyRuleSet(Utf8ToPath("C:\\work\\b.txt"), rules, 1);
  REQUIRE(second.ok);
  CHECK(second.new_name == "乙.txt");
  // A short list still reports name_list_exhausted for extra items.
  const NameOutcome third = ApplyRuleSet(Utf8ToPath("C:\\work\\c.txt"), rules, 2);
  CHECK_FALSE(third.ok);
  CHECK(third.code == "name_list_exhausted");
}

TEST_CASE("name_map maps original names and skips unknown ones") {
  TempDirectory temp;
  const auto a = WriteFile(temp.path, L"a.txt");
  const auto b = WriteFile(temp.path, L"b.txt");
  const auto c = WriteFile(temp.path, L"c.txt");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleText(
      R"J([{"type":"name_map","text":"a.txt=>x.txt\nb.txt=>y.pdf"}])J", rules,
      code, message));
  const Plan plan = BuildPlan({PathToUtf8(a), PathToUtf8(b), PathToUtf8(c)},
                              rules);
  REQUIRE(plan.items.size() == 3);
  CHECK(plan.items[0].new_name == "x.txt");
  CHECK(plan.items[1].new_name == "y.pdf");
  CHECK(plan.items[2].new_name == "c.txt");
  CHECK(plan.items[2].state == PlanState::Unchanged);
}

// ---------------------------------------------------------------------------
// SEL-003: max_depth and exclude_dirs
// ---------------------------------------------------------------------------

namespace {

struct FilterFixture {
  TempDirectory temp;
  std::filesystem::path root;
  std::vector<std::string> sources;

  FilterFixture() {
    root = temp.path / L"root";
    std::filesystem::create_directories(root / L"sub" / L"deep");
    std::filesystem::create_directories(root / L"node_modules" / L"pkg");
    std::filesystem::create_directories(root / L"Build");
    WriteFile(root, L"a.txt");
    WriteFile(root / L"sub", L"b.txt");
    WriteFile(root / L"sub" / L"deep", L"c.txt");
    WriteFile(root / L"node_modules", L"x.txt");
    WriteFile(root / L"node_modules" / L"pkg", L"y.txt");
    WriteFile(root / L"Build", L"z.txt");
    sources = {PathToUtf8(root / L"a.txt"),
               PathToUtf8(root / L"sub" / L"b.txt"),
               PathToUtf8(root / L"sub" / L"deep" / L"c.txt"),
               PathToUtf8(root / L"node_modules" / L"x.txt"),
               PathToUtf8(root / L"node_modules" / L"pkg" / L"y.txt"),
               PathToUtf8(root / L"Build" / L"z.txt")};
  }
};

RuleSet PrefixRules() {
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleText(R"J([{"type":"add_prefix","text":"n-"}])J", rules, code,
                        message));
  return rules;
}

std::vector<std::string> ReadySources(const Plan& plan) {
  std::vector<std::string> ready;
  for (const PlanItem& item : plan.items) {
    if (item.state == PlanState::Ready) {
      ready.push_back(item.new_name);
    }
  }
  return ready;
}

std::string StateOf(const Plan& plan, const std::string& name) {
  for (const PlanItem& item : plan.items) {
    if (item.old_name == name) {
      return std::string(PlanStateName(item.state)) + ":" + item.code;
    }
  }
  return "missing";
}

}  // namespace

TEST_CASE("max_depth filters relative to the source root with boundary depths") {
  FilterFixture fixture;
  const RuleSet rules = PrefixRules();

  Filters depth0;
  depth0.base_dir = PathToUtf8(fixture.root);
  depth0.max_depth = 0;
  const Plan plan0 = BuildPlan(fixture.sources, rules, depth0);
  REQUIRE(plan0.items.size() == 6);
  CHECK(ReadySources(plan0) == std::vector<std::string>{"n-a.txt"});
  CHECK(StateOf(plan0, "b.txt") == "skipped:depth_exceeded");
  CHECK(StateOf(plan0, "c.txt") == "skipped:depth_exceeded");
  CHECK(StateOf(plan0, "x.txt") == "skipped:depth_exceeded");
  CHECK(StateOf(plan0, "z.txt") == "skipped:depth_exceeded");

  Filters depth1;
  depth1.base_dir = PathToUtf8(fixture.root);
  depth1.max_depth = 1;
  const Plan plan1 = BuildPlan(fixture.sources, rules, depth1);
  CHECK(ReadySources(plan1) ==
        (std::vector<std::string>{"n-a.txt", "n-b.txt", "n-x.txt", "n-z.txt"}));
  CHECK(StateOf(plan1, "c.txt") == "skipped:depth_exceeded");
  CHECK(StateOf(plan1, "y.txt") == "skipped:depth_exceeded");

  Filters depth2;
  depth2.base_dir = PathToUtf8(fixture.root);
  depth2.max_depth = 2;
  const Plan plan2 = BuildPlan(fixture.sources, rules, depth2);
  CHECK(ReadySources(plan2).size() == 6);

  // Without base_dir the root is the deepest common ancestor of the sources'
  // parents, which is the same `root` directory here.
  Filters derived;
  derived.max_depth = 1;
  const Plan planDerived = BuildPlan(fixture.sources, rules, derived);
  CHECK(ReadySources(planDerived) ==
        (std::vector<std::string>{"n-a.txt", "n-b.txt", "n-x.txt", "n-z.txt"}));
  CHECK(StateOf(planDerived, "c.txt") == "skipped:depth_exceeded");
}

TEST_CASE("exclude_dirs prunes by name, glob, case and relative path") {
  FilterFixture fixture;
  const RuleSet rules = PrefixRules();
  const std::string rootText = PathToUtf8(fixture.root);

  // Name patterns are case-insensitive; globs use * and ?.
  Filters byName;
  byName.base_dir = rootText;
  byName.exclude_dirs = {"NODE_MODULES", "build*"};
  const Plan namePlan = BuildPlan(fixture.sources, rules, byName);
  CHECK(ReadySources(namePlan) ==
        (std::vector<std::string>{"n-a.txt", "n-b.txt", "n-c.txt"}));
  CHECK(StateOf(namePlan, "x.txt") == "skipped:excluded_dir");
  CHECK(StateOf(namePlan, "y.txt") == "skipped:excluded_dir");
  CHECK(StateOf(namePlan, "z.txt") == "skipped:excluded_dir");

  // A relative path pattern prunes that subtree only.
  Filters byPath;
  byPath.base_dir = rootText;
  byPath.exclude_dirs = {"sub/deep"};
  const Plan pathPlan = BuildPlan(fixture.sources, rules, byPath);
  CHECK(StateOf(pathPlan, "c.txt") == "skipped:excluded_dir");
  CHECK(StateOf(pathPlan, "b.txt") == "ready:");
  CHECK(StateOf(pathPlan, "a.txt") == "ready:");

  // Glob patterns with '?' work on directory names.
  Filters question;
  question.base_dir = rootText;
  question.exclude_dirs = {"buil?"};
  const Plan questionPlan = BuildPlan(fixture.sources, rules, question);
  CHECK(StateOf(questionPlan, "z.txt") == "skipped:excluded_dir");
  CHECK(StateOf(questionPlan, "a.txt") == "ready:");

  // max_depth and exclude_dirs combine: excluded wins for depth-filtered paths
  // inside excluded directories, depth_exceeded applies elsewhere.
  Filters combined;
  combined.base_dir = rootText;
  combined.max_depth = 1;
  combined.exclude_dirs = {"node_modules", "build*"};
  const Plan combinedPlan = BuildPlan(fixture.sources, rules, combined);
  CHECK(ReadySources(combinedPlan) ==
        (std::vector<std::string>{"n-a.txt", "n-b.txt"}));
  CHECK(StateOf(combinedPlan, "c.txt") == "skipped:depth_exceeded");
  CHECK(StateOf(combinedPlan, "x.txt") == "skipped:excluded_dir");
  CHECK(StateOf(combinedPlan, "y.txt") == "skipped:excluded_dir");
  CHECK(StateOf(combinedPlan, "z.txt") == "skipped:excluded_dir");
}

TEST_CASE("exclude_dirs never excludes the source root itself") {
  TempDirectory temp;
  // The root directory is itself named "node_modules"; excluding that name
  // must not remove everything below the root.
  const std::filesystem::path root = temp.path / L"node_modules";
  std::filesystem::create_directories(root / L"inner");
  const auto top = WriteFile(root, L"top.txt");
  const auto inner = WriteFile(root / L"inner", L"deep.txt");

  Filters filters;
  filters.base_dir = PathToUtf8(root);
  filters.exclude_dirs = {"node_modules"};
  const Plan plan =
      BuildPlan({PathToUtf8(top), PathToUtf8(inner)}, PrefixRules(), filters);
  CHECK(StateOf(plan, "top.txt") == "ready:");
  CHECK(StateOf(plan, "deep.txt") == "ready:");

  // A nested directory with the excluded name is still pruned.
  const auto nested = WriteFile(root / L"inner", L"nested.txt");
  const std::filesystem::path excludedDir = root / L"inner" / L"node_modules";
  std::filesystem::create_directories(excludedDir);
  const auto hidden = WriteFile(excludedDir, L"hidden.txt");
  const Plan nestedPlan = BuildPlan(
      {PathToUtf8(top), PathToUtf8(nested), PathToUtf8(hidden)},
      PrefixRules(), filters);
  CHECK(StateOf(nestedPlan, "nested.txt") == "ready:");
  CHECK(StateOf(nestedPlan, "hidden.txt") == "skipped:excluded_dir");
}

TEST_CASE("advanced filter helpers agree with the planner") {
  FilterFixture fixture;
  Filters filters;
  filters.base_dir = PathToUtf8(fixture.root);
  filters.max_depth = 1;
  filters.exclude_dirs = {"node_modules"};
  const std::vector<bool> keep =
      ApplyAdvancedFilters(fixture.sources, filters);
  REQUIRE(keep.size() == 6);
  CHECK(keep[0]);   // a.txt (depth 0)
  CHECK(keep[1]);   // sub/b.txt (depth 1)
  CHECK_FALSE(keep[2]);  // sub/deep/c.txt (depth 2)
  CHECK_FALSE(keep[3]);  // node_modules/x.txt
  CHECK_FALSE(keep[4]);  // node_modules/pkg/y.txt
  CHECK(keep[5]);   // Build/z.txt

  // A source outside base_dir is left untouched.
  Filters outside;
  outside.base_dir = PathToUtf8(fixture.root / L"sub");
  outside.max_depth = 0;
  const std::vector<bool> outsideKeep =
      ApplyAdvancedFilters(fixture.sources, outside);
  CHECK(outsideKeep[0]);   // a.txt is outside base_dir -> keep
  CHECK(outsideKeep[1]);   // sub/b.txt is the root child -> keep
  CHECK_FALSE(outsideKeep[2]);  // sub/deep/c.txt -> depth 1 > 0
  CHECK(outsideKeep[3]);   // node_modules/x.txt outside base_dir -> keep

  CHECK(ComputeRelativeDepth(PathToUtf8(fixture.root / L"a.txt"),
                             PathToUtf8(fixture.root)) == 0);
  CHECK(ComputeRelativeDepth(PathToUtf8(fixture.root / L"sub" / L"b.txt"),
                             PathToUtf8(fixture.root)) == 1);
  CHECK(ComputeRelativeDepth(PathToUtf8(fixture.root / L"sub" / L"deep" /
                                        L"c.txt"),
                             PathToUtf8(fixture.root)) == 2);
  CHECK(RelativeDirectoryPath(PathToUtf8(fixture.root / L"sub" / L"b.txt"),
                              PathToUtf8(fixture.root), false) == "SUB");
  CHECK(RelativeDirectoryPath(PathToUtf8(fixture.root / L"sub"),
                              PathToUtf8(fixture.root), true) == "SUB");
  CHECK(ExcludedByDirPatterns("SUB/DEEP", {"sub/deep"}));
  CHECK(ExcludedByDirPatterns("NODE_MODULES/PKG", {"node_modules"}));
  CHECK_FALSE(ExcludedByDirPatterns("SUB", {"node_modules", "build*"}));
}

TEST_CASE("ParseAdvancedFilters validates max_depth, exclude_dirs and base_dir") {
  Filters filters;
  std::string message;
  CHECK(ParseAdvancedFilters(
      json::parse(R"J({"max_depth":2,"exclude_dirs":["node_modules","build*"],"base_dir":"C:\\work"})J"),
      filters, message));
  CHECK(filters.max_depth == 2);
  CHECK(filters.exclude_dirs ==
        (std::vector<std::string>{"node_modules", "build*"}));
  CHECK(filters.base_dir == "C:\\work");

  // String form is split on commas/semicolons; unrelated keys are ignored.
  Filters stringFilters;
  CHECK(ParseAdvancedFilters(
      json::parse(R"J({"exclude_dirs":"a; b,c","include":["*.txt"]})J"),
      stringFilters, message));
  CHECK(stringFilters.exclude_dirs ==
        (std::vector<std::string>{"a", "b", "c"}));

  Filters invalid;
  CHECK_FALSE(ParseAdvancedFilters(json::parse(R"J({"max_depth":-1})J"), invalid,
                                   message));
  CHECK(message.find("max_depth") != std::string::npos);
  CHECK_FALSE(ParseAdvancedFilters(json::parse(R"J({"max_depth":513})J"), invalid,
                                   message));
  CHECK_FALSE(ParseAdvancedFilters(json::parse(R"J({"max_depth":"1"})J"), invalid,
                                   message));
  CHECK_FALSE(ParseAdvancedFilters(json::parse(R"J({"exclude_dirs":123})J"),
                                   invalid, message));
  CHECK_FALSE(ParseAdvancedFilters(
      json::parse(R"J({"exclude_dirs":[1]})J"), invalid, message));
  CHECK_FALSE(ParseAdvancedFilters(json::parse(R"J({"base_dir":"relative"})J"),
                                   invalid, message));
  std::string tooMany = R"J({"exclude_dirs":[)J";
  for (int index = 0; index < 65; ++index) {
    if (index > 0) {
      tooMany += ",";
    }
    tooMany += "\"d" + std::to_string(index) + "\"";
  }
  tooMany += "]}";
  CHECK_FALSE(ParseAdvancedFilters(json::parse(tooMany), invalid, message));
}

// ---------------------------------------------------------------------------
// Hub-level: filters in preview, scan and extract
// ---------------------------------------------------------------------------

TEST_CASE("local hub preview applies max_depth and exclude_dirs") {
  FilterFixture fixture;
  LocalHub hub(PathToUtf8(fixture.temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  json request;
  request["paths"] = fixture.sources;
  request["rules"] = json::parse(R"J([{"type":"add_prefix","text":"n-"}])J");
  request["filters"] = {
      {"base_dir", PathToUtf8(fixture.root)},
      {"max_depth", 1},
      {"exclude_dirs", {"node_modules", "build*"}},
  };
  int status = 200;
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(preview["data"]["items"].size() == 6);
  CHECK(preview["data"]["summary"]["ready"] == 2);
  CHECK(preview["data"]["summary"]["skipped"] == 4);
  const auto& items = preview["data"]["items"];
  CHECK(items[0]["status"] == "ready");
  CHECK(items[0]["new_name"] == "n-a.txt");
  CHECK(items[1]["status"] == "ready");
  CHECK(items[1]["new_name"] == "n-b.txt");
  CHECK(items[2]["status"] == "skipped");
  CHECK(items[2]["code"] == "depth_exceeded");
  CHECK(items[3]["status"] == "skipped");
  CHECK(items[3]["code"] == "excluded_dir");
  CHECK(items[4]["code"] == "excluded_dir");
  CHECK(items[5]["code"] == "excluded_dir");

  // Invalid filter values are rejected with invalid_filters.
  json bad = request;
  bad["filters"]["max_depth"] = -2;
  const json badPreview = hub.Preview(bad, status, code, message);
  CHECK(status == 422);
  CHECK(code == "invalid_filters");
  CHECK(badPreview["code"] == "invalid_filters");

  // execute (apply) uses the same filters: only a.txt and sub/b.txt are renamed.
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(applied["data"]["summary"]["done"] == 2);
  CHECK(applied["data"]["summary"]["skipped"] == 4);
  CHECK(std::filesystem::exists(fixture.root / L"n-a.txt"));
  CHECK(std::filesystem::exists(fixture.root / L"sub" / L"n-b.txt"));
  CHECK(std::filesystem::exists(fixture.root / L"sub" / L"deep" / L"c.txt"));
  CHECK(std::filesystem::exists(fixture.root / L"node_modules" / L"x.txt"));
  CHECK(std::filesystem::exists(fixture.root / L"Build" / L"z.txt"));
}

TEST_CASE("local hub scan prunes excluded dirs and caps depth") {
  FilterFixture fixture;
  LocalHub hub(PathToUtf8(fixture.temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  const std::string rootText = PathToUtf8(fixture.root);

  const auto scanNames = [&](const std::string& excludeDirs, int maxDepth,
                             bool recursive, bool includeDirs,
                             int& status) {
    const json result =
        hub.Scan(rootText, recursive, true, includeDirs, 5000, status, code,
                 message, excludeDirs, maxDepth);
    std::vector<std::string> names;
    if (status == 200) {
      for (const auto& entry : result["data"]["entries"]) {
        names.push_back(entry["name"].get<std::string>());
      }
    }
    return names;
  };

  int status = 200;
  // Unfiltered recursive scan sees every file.
  std::vector<std::string> all = scanNames("", -1, true, false, status);
  REQUIRE(status == 200);
  CHECK(all.size() == 6);

  // max_depth 0: only entries directly inside the scan root.
  std::vector<std::string> depth0 = scanNames("", 0, true, false, status);
  REQUIRE(status == 200);
  CHECK(depth0 == std::vector<std::string>{"a.txt"});

  // max_depth 1: direct children plus one level of subdirectories.
  // Entries are sorted by path (root\a.txt, root\Build\z.txt,
  // root\node_modules\x.txt, root\sub\b.txt), matching the unfiltered scan.
  std::vector<std::string> depth1 = scanNames("", 1, true, false, status);
  REQUIRE(status == 200);
  CHECK(depth1 == (std::vector<std::string>{"a.txt", "z.txt", "x.txt", "b.txt"}));

  // Excluded directories are not returned and not descended into.
  std::vector<std::string> excluded =
      scanNames("node_modules;build*", -1, true, false, status);
  REQUIRE(status == 200);
  CHECK(excluded == (std::vector<std::string>{"a.txt", "b.txt", "c.txt"}));

  // Directory entries matching exclude_dirs are omitted too.
  std::vector<std::string> dirs =
      scanNames("NODE_MODULES;build*", -1, true, true, status);
  REQUIRE(status == 200);
  CHECK(Contains(dirs, "sub"));
  CHECK(Contains(dirs, "deep"));
  CHECK_FALSE(Contains(dirs, "node_modules"));
  CHECK_FALSE(Contains(dirs, "Build"));

  // Combined depth + exclusion.
  std::vector<std::string> combined =
      scanNames("node_modules;build*", 1, true, false, status);
  REQUIRE(status == 200);
  CHECK(combined == (std::vector<std::string>{"a.txt", "b.txt"}));

  // Path pattern prunes only the matching subtree.
  std::vector<std::string> pathPattern =
      scanNames("sub/deep", -1, true, false, status);
  REQUIRE(status == 200);
  CHECK(pathPattern ==
        (std::vector<std::string>{"a.txt", "z.txt", "y.txt", "x.txt", "b.txt"}));

  // Excluding the scan root's own name never removes the root's contents.
  TempDirectory namedTemp;
  const std::filesystem::path namedRoot = namedTemp.path / L"node_modules";
  std::filesystem::create_directories(namedRoot / L"inner");
  WriteFile(namedRoot, L"top.txt");
  WriteFile(namedRoot / L"inner", L"deep.txt");
  status = 200;
  const json namedResult = hub.Scan(
      PathToUtf8(namedRoot), true, true, false, 5000, status, code, message,
      "node_modules", -1);
  REQUIRE(status == 200);
  std::vector<std::string> namedNames;
  for (const auto& entry : namedResult["data"]["entries"]) {
    namedNames.push_back(entry["name"].get<std::string>());
  }
  CHECK(namedNames == (std::vector<std::string>{"deep.txt", "top.txt"}));

  // Invalid max_depth / too many patterns are rejected.
  status = 200;
  const json tooDeep = hub.Scan(rootText, true, true, false, 5000, status, code,
                               message, "", 513);
  CHECK(status == 422);
  CHECK(tooDeep["code"] == "invalid_query");
  status = 200;
  const json negativeDepth = hub.Scan(rootText, true, true, false, 5000,
                                      status, code, message, "", -2);
  CHECK(status == 422);
  CHECK(negativeDepth["code"] == "invalid_query");
}

TEST_CASE("local hub extract applies the same filters as preview") {
  FilterFixture fixture;
  LocalHub hub(PathToUtf8(fixture.temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  const std::filesystem::path outDir = fixture.temp.path / L"out";
  std::filesystem::create_directories(outDir);

  json request;
  request["paths"] = fixture.sources;
  request["include_extension"] = true;
  request["include_path"] = true;
  request["output_dir"] = PathToUtf8(outDir);
  request["file_name"] = "names";
  request["format"] = "csv";
  request["filters"] = {
      {"base_dir", PathToUtf8(fixture.root)},
      {"max_depth", 1},
      {"exclude_dirs", {"node_modules", "build*"}},
  };
  int status = 200;
  const json result = hub.Extract(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(result["data"]["count"] == 2);
  CHECK(result["data"]["filtered"] == 4);
  const std::filesystem::path outputFile =
      Utf8ToPath(result["data"]["file"].get<std::string>());
  REQUIRE(std::filesystem::exists(outputFile));
  std::ifstream input(outputFile, std::ios::binary);
  const std::string content((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
  CHECK(content.find("a.txt") != std::string::npos);
  CHECK(content.find("b.txt") != std::string::npos);
  CHECK(content.find("c.txt") == std::string::npos);
  CHECK(content.find("x.txt") == std::string::npos);
  CHECK(content.find("z.txt") == std::string::npos);

  // Without filters the extraction includes every supplied path.
  json plain = request;
  plain.erase("filters");
  plain["file_name"] = "all";
  const json plainResult = hub.Extract(plain, status, code, message);
  REQUIRE(status == 200);
  CHECK(plainResult["data"]["count"] == 6);
  CHECK_FALSE(plainResult["data"].contains("filtered"));

  // Invalid filters are rejected with invalid_filters.
  json bad = request;
  bad["filters"]["exclude_dirs"] = 5;
  const json badResult = hub.Extract(bad, status, code, message);
  CHECK(status == 422);
  CHECK(badResult["code"] == "invalid_filters");
}

// ---------------------------------------------------------------------------
// SEL-007: protected path warnings
// ---------------------------------------------------------------------------

namespace {

std::string FindProtectedWindowsFile() {
  const std::string systemRoot = GetEnvUtf8("SystemRoot");
  const std::vector<std::string> candidates = {
      systemRoot + "\\win.ini", systemRoot + "\\System32\\drivers\\etc\\hosts",
      "C:\\Windows\\win.ini", "C:\\Windows\\System32\\drivers\\etc\\hosts"};
  for (const std::string& candidate : candidates) {
    if (!candidate.empty() && PathExists(Utf8ToPath(candidate))) {
      return candidate;
    }
  }
  return {};
}

}  // namespace

TEST_CASE("protected system locations produce non-blocking warnings") {
  TempDirectory temp;
  const auto normalFile = WriteFile(temp.path, L"normal.txt");
  const auto otherNormal = WriteFile(temp.path, L"other.txt");
  RuleSet rules;
  std::string code;
  std::string message;
  REQUIRE(ParseRuleText(R"J([{"type":"add_prefix","text":"n-"}])J", rules, code,
                        message));

  // Ordinary temp paths (under %TEMP%) do not warn.
  const Plan plain = BuildPlan({PathToUtf8(normalFile), PathToUtf8(otherNormal)},
                               rules);
  CHECK(plain.warnings.empty());
  CHECK(plain.items.size() == 2);
  CHECK(plain.items[0].state == PlanState::Ready);

  // A file inside the Windows directory warns but is still planned normally.
  const std::string windowsFile = FindProtectedWindowsFile();
  if (!windowsFile.empty()) {
    const Plan protectedPlan =
        BuildPlan({PathToUtf8(normalFile), windowsFile}, rules);
    REQUIRE(protectedPlan.warnings.size() == 1);
    const PlanWarning& warning = protectedPlan.warnings[0];
    CHECK(warning.code == "protected_path_warning");
    CHECK(warning.message.find("Windows directory") != std::string::npos);
    CHECK(Contains(warning.paths, windowsFile));
    CHECK(protectedPlan.items.size() == 2);
    CHECK(protectedPlan.items[0].state == PlanState::Ready);
    CHECK(protectedPlan.items[1].state == PlanState::Ready);
    CHECK(protectedPlan.items[1].new_name.find("n-") == 0);
  }

  // Program Files, ProgramData, user profile and drive roots.
  struct DirCase {
    const char* env;
    const char* fallback;
    const char* expectedLabel;
  };
  const std::vector<DirCase> dirCases = {
      {"ProgramFiles", "C:\\Program Files", "Program Files"},
      {"ProgramData", "C:\\ProgramData", "ProgramData"},
      {"USERPROFILE", nullptr, "user profile directory"},
  };
  for (const DirCase& item : dirCases) {
    std::string value = GetEnvUtf8(item.env);
    if (value.empty() && item.fallback != nullptr) {
      value = item.fallback;
    }
    if (value.empty() || !IsDirectory(Utf8ToPath(value))) {
      continue;
    }
    const Plan dirPlan = BuildPlan({value}, rules, Filters{}, true, {}, false);
    REQUIRE_MESSAGE(!dirPlan.warnings.empty(), "no warning for " << value);
    bool found = false;
    for (const PlanWarning& warning : dirPlan.warnings) {
      if (warning.code == "protected_path_warning" &&
          warning.message.find(item.expectedLabel) != std::string::npos) {
        found = true;
      }
    }
    CHECK_MESSAGE(found, "missing label " << item.expectedLabel << " for "
                                          << value);
  }

  // Any drive root warns.
  const std::string systemDrive = GetEnvUtf8("SystemDrive");
  if (!systemDrive.empty()) {
    const std::string driveRoot = systemDrive + "\\";
    if (IsDirectory(Utf8ToPath(driveRoot))) {
      const Plan rootPlan =
          BuildPlan({driveRoot}, rules, Filters{}, true, {}, false);
      bool found = false;
      for (const PlanWarning& warning : rootPlan.warnings) {
        if (warning.code == "protected_path_warning" &&
            warning.message.find("drive root") != std::string::npos) {
          found = true;
        }
      }
      CHECK(found);
    }
  }

  // AppData warns, but the OS temp directory below it does not.
  const std::string appData = GetEnvUtf8("APPDATA");
  if (!appData.empty() && IsDirectory(Utf8ToPath(appData))) {
    const Plan appDataPlan =
        BuildPlan({appData}, rules, Filters{}, true, {}, false);
    bool found = false;
    for (const PlanWarning& warning : appDataPlan.warnings) {
      if (warning.message.find("AppData") != std::string::npos) {
        found = true;
      }
    }
    CHECK(found);
  }
  const std::string tempRoot = PathToUtf8(temp.path);
  bool tempWarned = false;
  for (const PlanWarning& warning : plain.warnings) {
    for (const std::string& path : warning.paths) {
      if (path == tempRoot || path.find(tempRoot) == 0) {
        tempWarned = true;
      }
    }
  }
  CHECK_FALSE(tempWarned);
}

TEST_CASE("local hub preview exposes warnings without changing results") {
  TempDirectory temp;
  const auto normalFile = WriteFile(temp.path, L"normal.txt");
  const std::string windowsFile = FindProtectedWindowsFile();
  if (windowsFile.empty()) {
    return;
  }
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  // Ordinary path: no warnings key at all (existing response shape kept).
  json plainRequest;
  plainRequest["paths"] = {PathToUtf8(normalFile)};
  plainRequest["rules"] =
      json::parse(R"J([{"type":"add_prefix","text":"n-"}])J");
  int status = 200;
  const json plain = hub.Preview(plainRequest, status, code, message);
  REQUIRE(status == 200);
  CHECK_FALSE(plain["data"].contains("warnings"));
  CHECK(plain["data"]["items"][0]["status"] == "ready");

  // Protected path: warnings array present, items still ready, no blocking.
  json protectedRequest = plainRequest;
  protectedRequest["paths"] = {PathToUtf8(normalFile), windowsFile};
  const json preview = hub.Preview(protectedRequest, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(preview["data"].contains("warnings"));
  REQUIRE(preview["data"]["warnings"].size() == 1);
  const auto& warning = preview["data"]["warnings"][0];
  CHECK(warning["code"] == "protected_path_warning");
  CHECK(warning["message"].get<std::string>().find("Windows directory") !=
        std::string::npos);
  CHECK(warning["paths"].size() == 1);
  CHECK(warning["paths"][0] == windowsFile);
  CHECK(preview["data"]["summary"]["ready"] == 2);
  CHECK(preview["data"]["summary"]["error"] == 0);
  CHECK(preview["data"]["summary"]["conflict"] == 0);
  CHECK(preview["data"]["items"][0]["status"] == "ready");
  CHECK(preview["data"]["items"][1]["status"] == "ready");
  CHECK(preview["data"]["items"][1]["new_name"] == "n-win.ini");
}
