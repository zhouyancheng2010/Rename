#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "renamehub/collector.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/rules.hpp"

namespace {

using namespace rh;

constexpr std::int64_t kBase = 1700000000;  // 2023-11-14T22:13:20Z

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-collector-tests-" + GenerateRandomHex(8));
    std::filesystem::create_directories(path);
  }

  ~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

std::filesystem::path MakeDir(const std::filesystem::path& base,
                              const std::wstring& name) {
  const std::filesystem::path path = base / name;
  std::filesystem::create_directories(path);
  return path;
}

std::filesystem::path WriteFile(const std::filesystem::path& directory,
                                const std::wstring& name,
                                const std::string& content = "x") {
  const std::filesystem::path path = directory / name;
  std::ofstream output(path, std::ios::binary);
  output << content;
  output.close();
  return path;
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
}

FILETIME UnixToFileTime(std::int64_t unixSeconds) {
  const std::uint64_t ticks =
      static_cast<std::uint64_t>(unixSeconds) * 10000000ULL +
      116444736000000000ULL;
  FILETIME value{};
  value.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
  value.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
  return value;
}

// Negative values leave the corresponding timestamp unchanged.
bool SetFileTimes(const std::filesystem::path& path, std::int64_t createdUnix,
                  std::int64_t modifiedUnix) {
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  FILETIME created{};
  FILETIME modified{};
  FILETIME* createdPtr = nullptr;
  FILETIME* modifiedPtr = nullptr;
  if (createdUnix >= 0) {
    created = UnixToFileTime(createdUnix);
    createdPtr = &created;
  }
  if (modifiedUnix >= 0) {
    modified = UnixToFileTime(modifiedUnix);
    modifiedPtr = &modified;
  }
  const BOOL ok = SetFileTime(handle, createdPtr, nullptr, modifiedPtr);
  CloseHandle(handle);
  return ok != FALSE;
}

bool SetModifiedTime(const std::filesystem::path& path,
                     std::int64_t unixSeconds) {
  return SetFileTimes(path, -1, unixSeconds);
}

std::vector<std::string> Paths(
    std::initializer_list<std::filesystem::path> paths) {
  std::vector<std::string> result;
  result.reserve(paths.size());
  for (const std::filesystem::path& path : paths) {
    result.push_back(PathToUtf8(path));
  }
  return result;
}

RuleSet MustParseRules(const char* jsonText) {
  RuleSet rules;
  std::string code;
  std::string message;
  if (!ParseRuleSet(nlohmann::json::parse(jsonText), rules, code, message)) {
    throw std::runtime_error("rule parse failed: " + code + " " + message);
  }
  return rules;
}

std::size_t CountFiles(const std::filesystem::path& directory) {
  std::size_t count = 0;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(directory)) {
    if (entry.is_regular_file()) {
      ++count;
    }
  }
  return count;
}

}  // namespace

TEST_CASE("collect latest picks the newest file of every model group") {
  TempDirectory temp;
  const auto src = MakeDir(temp.path, L"src");
  const auto misc = MakeDir(src, L"misc");
  const auto out = MakeDir(temp.path, L"out");

  const auto a1 = WriteFile(src, L"A型-v1.pdf", "a1");
  const auto a2 = WriteFile(src, L"A型-v2.pdf", "a2");
  const auto a3 = WriteFile(src, L"A型-v3.pdf", "a3");
  const auto b1 = WriteFile(src, L"B型-v1.pdf", "b1");
  const auto b2 = WriteFile(src, L"B型-v2.pdf", "b2");
  const auto c1 = WriteFile(src, L"C型-v1.pdf", "c1");
  const auto notes = WriteFile(misc, L"notes.pdf", "notes");
  REQUIRE(SetModifiedTime(a1, kBase + 100));
  REQUIRE(SetModifiedTime(a2, kBase + 300));
  REQUIRE(SetModifiedTime(a3, kBase + 200));
  REQUIRE(SetModifiedTime(b1, kBase + 500));
  REQUIRE(SetModifiedTime(b2, kBase + 400));
  REQUIRE(SetModifiedTime(c1, kBase + 600));
  REQUIRE(SetModifiedTime(notes, kBase + 700));

  CollectOptions options;
  options.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  options.output.mode = "copy";
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";
  options.dry_run = true;

  const std::vector<std::string> sources =
      Paths({a1, a2, a3, b1, b2, c1, notes});
  const CollectResult result = CollectLatest(sources, options);
  REQUIRE(result.ok);
  CHECK(result.dry_run);
  CHECK(result.time_basis == CollectTimeBasis::Modified);
  REQUIRE(result.items.size() == 7);
  CHECK(result.summary.groups == 4);
  CHECK(result.summary.selected == 4);
  CHECK(result.summary.skipped == 3);
  CHECK(result.summary.ready == 4);
  CHECK(result.summary.conflict == 0);
  CHECK(result.summary.error == 0);
  CHECK(result.summary.tied_groups == 0);

  const CollectItem& first = result.items[0];
  CHECK(first.source == PathToUtf8(a1));
  CHECK(first.index == 0);
  CHECK(first.group == "A型");
  CHECK_FALSE(first.selected);
  CHECK_FALSE(first.is_latest);
  CHECK(first.status == CollectStatus::Skipped);
  CHECK(first.code == "not_latest");
  CHECK(first.target.empty());
  CHECK(first.modified == kBase + 100);
  CHECK(first.modified_iso == "2023-11-14T22:15:00Z");
  CHECK(first.time_value == kBase + 100);
  CHECK(first.time_iso == first.modified_iso);
  CHECK_FALSE(first.time_fallback);

  const CollectItem& a2Item = result.items[1];
  CHECK(a2Item.group == "A型");
  CHECK(a2Item.selected);
  CHECK(a2Item.is_latest);
  CHECK(a2Item.status == CollectStatus::Ready);
  CHECK(a2Item.code == "ready");
  CHECK(a2Item.new_name == "A型-v2.pdf");
  CHECK(a2Item.target == PathToUtf8(out / L"A型-v2.pdf"));
  CHECK(a2Item.modified == kBase + 300);

  const CollectItem& a3Item = result.items[2];
  CHECK_FALSE(a3Item.selected);
  CHECK_FALSE(a3Item.is_latest);
  CHECK(a3Item.status == CollectStatus::Skipped);

  const CollectItem& b1Item = result.items[3];
  CHECK(b1Item.group == "B型");
  CHECK(b1Item.selected);
  CHECK(b1Item.is_latest);
  CHECK(b1Item.target == PathToUtf8(out / L"B型-v1.pdf"));

  const CollectItem& b2Item = result.items[4];
  CHECK_FALSE(b2Item.selected);
  CHECK_FALSE(b2Item.is_latest);

  const CollectItem& c1Item = result.items[5];
  CHECK(c1Item.selected);
  CHECK(c1Item.is_latest);
  CHECK(c1Item.target == PathToUtf8(out / L"C型-v1.pdf"));

  // notes.pdf does not match the regex and falls back to its parent folder.
  const CollectItem& notesItem = result.items[6];
  CHECK(notesItem.group == "misc");
  CHECK(notesItem.selected);
  CHECK(notesItem.is_latest);
  CHECK(notesItem.target == PathToUtf8(out / L"notes.pdf"));

  // Planning is read-only: nothing was copied and every source is intact.
  CHECK(std::filesystem::is_empty(out));
  for (const std::string& source : sources) {
    CHECK(std::filesystem::exists(Utf8ToPath(source)));
  }
  CHECK(ReadFile(a2) == "a2");

  // Even with dry_run disabled this module never writes; it only plans.
  options.dry_run = false;
  const CollectResult second = CollectLatest(sources, options);
  REQUIRE(second.ok);
  CHECK_FALSE(second.dry_run);
  CHECK(second.summary.ready == 4);
  CHECK(std::filesystem::is_empty(out));
  CHECK_FALSE(std::filesystem::exists(out / L"A型-v2.pdf"));
}

TEST_CASE("collect latest tie-breaks deterministically by path") {
  TempDirectory temp;
  const auto tieDir = MakeDir(temp.path, L"tie");
  const auto dirA = MakeDir(temp.path, L"dirA");
  const auto dirB = MakeDir(temp.path, L"dirB");
  const auto out = MakeDir(temp.path, L"out");

  const auto m1 = WriteFile(tieDir, L"M型-v1.pdf", "m1");
  const auto m2 = WriteFile(tieDir, L"M型-v2.pdf", "m2");
  const auto nA = WriteFile(dirA, L"N型-v1.pdf", "nA");
  const auto nB = WriteFile(dirB, L"N型-v1.pdf", "nB");
  REQUIRE(SetModifiedTime(m1, kBase + 50));
  REQUIRE(SetModifiedTime(m2, kBase + 50));
  REQUIRE(SetModifiedTime(nA, kBase + 50));
  REQUIRE(SetModifiedTime(nB, kBase + 50));

  CollectOptions options;
  options.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";

  const std::vector<std::string> sources = Paths({m1, m2, nA, nB});
  const CollectResult result = CollectLatest(sources, options);
  REQUIRE(result.ok);
  REQUIRE(result.items.size() == 4);
  CHECK(result.summary.groups == 2);
  CHECK(result.summary.tied_groups == 2);
  CHECK(result.summary.selected == 2);
  CHECK(result.summary.skipped == 2);
  CHECK(result.summary.ready == 2);

  // M型: the lexicographically greatest path ("v2" > "v1") wins the tie.
  CHECK_FALSE(result.items[0].is_latest);
  CHECK(result.items[0].status == CollectStatus::Skipped);
  CHECK(result.items[0].code == "not_latest");
  CHECK(result.items[0].reason.find("tie") != std::string::npos);
  CHECK(result.items[1].is_latest);
  CHECK(result.items[1].tie_break);
  CHECK(result.items[1].selected);
  CHECK(result.items[1].target == PathToUtf8(out / L"M型-v2.pdf"));

  // N型: dirB sorts after dirA, so dirB/N型-v1.pdf wins.
  CHECK_FALSE(result.items[2].is_latest);
  CHECK(result.items[3].is_latest);
  CHECK(result.items[3].tie_break);
  CHECK(result.items[3].source == PathToUtf8(nB));
  CHECK(result.items[3].target == PathToUtf8(out / L"N型-v1.pdf"));
  CHECK(std::filesystem::is_empty(out));

  // Case-sensitive matching is the default: lowercase pattern misses and the
  // files fall back to their parent folders.
  CollectOptions caseSensitive;
  caseSensitive.group_regex = R"(^([a-z]+型)-v[0-9]+\.pdf$)";
  caseSensitive.output.dir = PathToUtf8(out);
  const CollectResult sensitive = CollectLatest(sources, caseSensitive);
  REQUIRE(sensitive.ok);
  CHECK(sensitive.summary.groups == 3);
  CHECK(sensitive.items[0].group == "tie");
  CHECK(sensitive.items[2].group == "dirA");
  CHECK(sensitive.items[3].group == "dirB");

  CollectOptions insensitive = caseSensitive;
  insensitive.group_case_insensitive = true;
  const CollectResult folded = CollectLatest(sources, insensitive);
  REQUIRE(folded.ok);
  CHECK(folded.summary.groups == 2);
  CHECK(folded.items[1].group == "M型");
  CHECK(folded.items[1].is_latest);
  CHECK(folded.items[3].is_latest);
}

TEST_CASE("group fallback uses parent folder or full file name") {
  TempDirectory temp;
  const auto dirA = MakeDir(temp.path, L"dirA");
  const auto dirB = MakeDir(temp.path, L"dirB");
  const auto out = MakeDir(temp.path, L"out");

  const auto a1 = WriteFile(dirA, L"alpha.pdf", "a1");
  const auto b1 = WriteFile(dirA, L"beta.pdf", "b1");
  const auto a2 = WriteFile(dirB, L"alpha.pdf", "a2");
  const auto g1 = WriteFile(dirB, L"gamma.pdf", "g1");
  REQUIRE(SetModifiedTime(a1, kBase + 100));
  REQUIRE(SetModifiedTime(b1, kBase + 200));
  REQUIRE(SetModifiedTime(a2, kBase + 300));
  REQUIRE(SetModifiedTime(g1, kBase + 400));

  const std::vector<std::string> sources = Paths({a1, b1, a2, g1});

  CollectOptions options;
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";

  // No regex: fallback applies to every file (parent folder by default).
  const CollectResult byParent = CollectLatest(sources, options);
  REQUIRE(byParent.ok);
  REQUIRE(byParent.items.size() == 4);
  CHECK(byParent.summary.groups == 2);
  CHECK(byParent.items[0].group == "dirA");
  CHECK(byParent.items[1].group == "dirA");
  CHECK(byParent.items[2].group == "dirB");
  CHECK(byParent.items[3].group == "dirB");
  // dirA: beta (200) beats alpha (100); dirB: gamma (400) beats alpha (300).
  CHECK_FALSE(byParent.items[0].is_latest);
  CHECK(byParent.items[1].is_latest);
  CHECK_FALSE(byParent.items[2].is_latest);
  CHECK(byParent.items[3].is_latest);
  CHECK(byParent.summary.selected == 2);
  CHECK(byParent.summary.skipped == 2);
  CHECK(byParent.items[1].target == PathToUtf8(out / L"beta.pdf"));
  CHECK(byParent.items[3].target == PathToUtf8(out / L"gamma.pdf"));

  // A regex that matches nothing falls back to the parent folder too.
  options.group_regex = R"(^([0-9]+)-)";
  const CollectResult noMatch = CollectLatest(sources, options);
  REQUIRE(noMatch.ok);
  CHECK(noMatch.summary.groups == 2);
  CHECK(noMatch.items[1].is_latest);
  CHECK(noMatch.items[3].is_latest);

  // FileName fallback: same-named files in different folders share a group.
  options.group_regex.clear();
  options.group_fallback = GroupFallback::FileName;
  const CollectResult byName = CollectLatest(sources, options);
  REQUIRE(byName.ok);
  CHECK(byName.summary.groups == 3);
  CHECK(byName.items[0].group == "alpha.pdf");
  CHECK(byName.items[2].group == "alpha.pdf");
  CHECK(byName.items[1].group == "beta.pdf");
  CHECK(byName.items[3].group == "gamma.pdf");
  // alpha: dirB/alpha (300) beats dirA/alpha (100).
  CHECK_FALSE(byName.items[0].is_latest);
  CHECK(byName.items[2].is_latest);
  CHECK(byName.items[1].is_latest);
  CHECK(byName.items[3].is_latest);
  CHECK(byName.summary.selected == 3);
  CHECK(byName.summary.skipped == 1);

  // A regex without capture groups uses the whole match as the key.
  options.group_fallback = GroupFallback::ParentDirectory;
  options.group_regex = R"(^[A-Za-z]+)";
  const CollectResult wholeMatch = CollectLatest(sources, options);
  REQUIRE(wholeMatch.ok);
  CHECK(wholeMatch.summary.groups == 3);
  CHECK(wholeMatch.items[0].group == "alpha");
  CHECK(wholeMatch.items[2].group == "alpha");
  CHECK(wholeMatch.items[2].is_latest);
  CHECK_FALSE(wholeMatch.items[0].is_latest);

  // group_from_path matches the full path instead of the file name.
  options.group_from_path = true;
  options.group_regex = R"(([^\\]+)\\[^\\]+$)";
  const CollectResult byPath = CollectLatest(sources, options);
  REQUIRE(byPath.ok);
  CHECK(byPath.summary.groups == 2);
  CHECK(byPath.items[0].group == "dirA");
  CHECK(byPath.items[2].group == "dirB");
  CHECK(byPath.items[1].is_latest);
  CHECK(byPath.items[3].is_latest);

  // An empty capture group also falls back instead of creating an empty group.
  options.group_from_path = false;
  options.group_regex = R"((x?))";
  const CollectResult emptyCapture = CollectLatest(sources, options);
  REQUIRE(emptyCapture.ok);
  CHECK(emptyCapture.summary.groups == 2);
  CHECK(emptyCapture.items[0].group == "dirA");
  CHECK(emptyCapture.items[2].group == "dirB");
  CHECK(emptyCapture.items[1].is_latest);
  CHECK(emptyCapture.items[3].is_latest);
}

TEST_CASE("collect reports invalid sources and empty input") {
  TempDirectory temp;
  const auto out = MakeDir(temp.path, L"out");
  const auto folder = MakeDir(temp.path, L"folder");
  const auto file = WriteFile(folder, L"a.pdf", "a");
  REQUIRE(SetModifiedTime(file, kBase + 100));

  CollectOptions options;
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";

  const CollectResult empty = CollectLatest({}, options);
  CHECK(empty.ok);
  CHECK(empty.items.empty());
  CHECK(empty.summary.groups == 0);
  CHECK(empty.summary.selected == 0);
  CHECK(empty.summary.skipped == 0);
  CHECK(empty.summary.ready == 0);
  CHECK(empty.summary.conflict == 0);
  CHECK(empty.summary.error == 0);

  const std::vector<std::string> sources = {
      PathToUtf8(file),
      PathToUtf8(temp.path / L"missing.pdf"),
      "relative.pdf",
      PathToUtf8(folder),
  };
  const CollectResult result = CollectLatest(sources, options);
  REQUIRE(result.ok);
  REQUIRE(result.items.size() == 4);
  CHECK(result.items[0].status == CollectStatus::Ready);
  CHECK(result.items[0].group == "folder");
  CHECK(result.items[0].target == PathToUtf8(out / L"a.pdf"));
  CHECK(result.items[1].status == CollectStatus::Error);
  CHECK(result.items[1].code == "not_found");
  CHECK_FALSE(result.items[1].selected);
  CHECK_FALSE(result.items[1].is_latest);
  CHECK(result.items[2].status == CollectStatus::Error);
  CHECK(result.items[2].code == "path_not_absolute");
  CHECK(result.items[3].status == CollectStatus::Error);
  CHECK(result.items[3].code == "unsupported_directory");
  CHECK(result.summary.groups == 1);
  CHECK(result.summary.selected == 1);
  CHECK(result.summary.ready == 1);
  CHECK(result.summary.error == 3);

  // A missing output directory is reported per selected item, like planner.
  CollectOptions missingOut = options;
  missingOut.output.dir = PathToUtf8(temp.path / L"missing-out");
  const CollectResult outResult =
      CollectLatest({PathToUtf8(file)}, missingOut);
  REQUIRE(outResult.ok);
  REQUIRE(outResult.items.size() == 1);
  CHECK(outResult.items[0].status == CollectStatus::Error);
  CHECK(outResult.items[0].code == "output_dir_invalid");
  CHECK(outResult.items[0].selected);
  CHECK(outResult.items[0].is_latest);
  CHECK(outResult.summary.selected == 1);
  CHECK(outResult.summary.error == 1);
  CHECK(outResult.summary.ready == 0);

  // Invalid call-level options fail before any item is planned.
  CollectOptions badRegex = options;
  badRegex.group_regex = "(";
  const CollectResult regexResult = CollectLatest(sources, badRegex);
  CHECK_FALSE(regexResult.ok);
  CHECK(regexResult.code == "invalid_group_regex");

  CollectOptions badPolicy = options;
  badPolicy.conflict.policy = "overwrite";
  const CollectResult policyResult = CollectLatest(sources, badPolicy);
  CHECK_FALSE(policyResult.ok);
  CHECK(policyResult.code == "invalid_conflict_policy");

  CollectOptions badMode = options;
  badMode.output.mode = "sync";
  const CollectResult modeResult = CollectLatest(sources, badMode);
  CHECK_FALSE(modeResult.ok);
  CHECK(modeResult.code == "invalid_output_mode");
}

TEST_CASE("collect applies conflict policies without writing files") {
  TempDirectory temp;
  const auto src = MakeDir(temp.path, L"src");
  const auto out = MakeDir(temp.path, L"out");
  const auto file = WriteFile(src, L"X型-v1.pdf", "NEW");
  REQUIRE(SetModifiedTime(file, kBase + 100));
  const auto existing = WriteFile(out, L"X型-v1.pdf", "OLD");
  REQUIRE(SetModifiedTime(existing, kBase + 10));

  CollectOptions options;
  options.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  options.output.mode = "copy";
  options.output.dir = PathToUtf8(out);
  const std::vector<std::string> sources = {PathToUtf8(file)};

  options.conflict.policy = "fail";
  const CollectResult failed = CollectLatest(sources, options);
  REQUIRE(failed.ok);
  REQUIRE(failed.items.size() == 1);
  CHECK(failed.items[0].status == CollectStatus::Conflict);
  CHECK(failed.items[0].code == "target_exists");
  CHECK(failed.items[0].selected);
  CHECK(failed.items[0].is_latest);
  CHECK(failed.items[0].target == PathToUtf8(existing));
  CHECK_FALSE(failed.items[0].replace_existing);
  CHECK(failed.summary.conflict == 1);
  CHECK(failed.summary.ready == 0);
  CHECK(failed.summary.selected == 1);

  options.conflict.policy = "skip";
  const CollectResult skipped = CollectLatest(sources, options);
  REQUIRE(skipped.ok);
  CHECK(skipped.items[0].status == CollectStatus::Skipped);
  CHECK(skipped.items[0].code == "target_exists_skipped");
  CHECK_FALSE(skipped.items[0].selected);
  CHECK(skipped.items[0].is_latest);
  CHECK(skipped.summary.skipped == 1);
  CHECK(skipped.summary.selected == 0);
  CHECK(skipped.summary.conflict == 0);

  options.conflict.policy = "suffix";
  const CollectResult suffixed = CollectLatest(sources, options);
  REQUIRE(suffixed.ok);
  CHECK(suffixed.items[0].status == CollectStatus::Ready);
  CHECK(suffixed.items[0].code == "target_suffixed");
  CHECK(suffixed.items[0].new_name == "X型-v1 (1).pdf");
  CHECK(suffixed.items[0].target == PathToUtf8(out / L"X型-v1 (1).pdf"));
  CHECK(suffixed.summary.ready == 1);
  CHECK_FALSE(std::filesystem::exists(out / L"X型-v1 (1).pdf"));

  options.conflict.policy = "replace";
  const CollectResult replaced = CollectLatest(sources, options);
  REQUIRE(replaced.ok);
  CHECK(replaced.items[0].status == CollectStatus::Ready);
  CHECK(replaced.items[0].code == "target_exists_replace");
  CHECK(replaced.items[0].replace_existing);
  CHECK(replaced.items[0].target == PathToUtf8(existing));
  CHECK(replaced.summary.ready == 1);
  CHECK(replaced.summary.replace == 1);

  // Every call above was read-only: existing and source files are untouched.
  CHECK(ReadFile(existing) == "OLD");
  CHECK(ReadFile(file) == "NEW");
  CHECK(std::filesystem::exists(file));
  CHECK(std::filesystem::file_size(existing) == 3);
}

TEST_CASE("collect applies rules to selected files and detects duplicate targets") {
  TempDirectory temp;
  const auto src = MakeDir(temp.path, L"src");
  const auto out = MakeDir(temp.path, L"out");
  const auto a0 = WriteFile(src, L"A型-v0.pdf", "a0");
  const auto a1 = WriteFile(src, L"A型-v1.pdf", "a1");
  const auto b1 = WriteFile(src, L"B型-v1.pdf", "b1");
  REQUIRE(SetModifiedTime(a0, kBase + 50));
  REQUIRE(SetModifiedTime(a1, kBase + 100));
  REQUIRE(SetModifiedTime(b1, kBase + 200));

  CollectOptions options;
  options.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  options.output.mode = "copy";
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";
  options.rules =
      MustParseRules(R"([{"type":"strip_suffix","pattern":"-v[0-9]+$"}])");
  const std::vector<std::string> sources = Paths({a0, a1, b1});

  const CollectResult renamed = CollectLatest(sources, options);
  REQUIRE(renamed.ok);
  REQUIRE(renamed.items.size() == 3);
  // The non-latest file is never passed through the rules.
  CHECK(renamed.items[0].status == CollectStatus::Skipped);
  CHECK(renamed.items[0].target.empty());
  CHECK(renamed.items[0].new_name.empty());
  CHECK(renamed.items[1].status == CollectStatus::Ready);
  CHECK(renamed.items[1].new_name == "A型.pdf");
  CHECK(renamed.items[1].target == PathToUtf8(out / L"A型.pdf"));
  CHECK(renamed.items[2].status == CollectStatus::Ready);
  CHECK(renamed.items[2].new_name == "B型.pdf");
  CHECK(renamed.items[2].target == PathToUtf8(out / L"B型.pdf"));
  CHECK(renamed.summary.ready == 2);
  CHECK(renamed.summary.skipped == 1);

  // Both selected files collapse to "report.pdf".
  options.rules = MustParseRules(
      R"([{"type":"regex_replace","pattern":"^[AB]型-v[0-9]+$","replacement":"report"}])");
  const CollectResult duplicateFail = CollectLatest(sources, options);
  REQUIRE(duplicateFail.ok);
  CHECK(duplicateFail.items[1].status == CollectStatus::Conflict);
  CHECK(duplicateFail.items[1].code == "duplicate_target");
  CHECK(duplicateFail.items[2].status == CollectStatus::Conflict);
  CHECK(duplicateFail.items[2].code == "duplicate_target");
  CHECK(duplicateFail.items[1].target == PathToUtf8(out / L"report.pdf"));
  CHECK(duplicateFail.items[2].target == PathToUtf8(out / L"report.pdf"));
  CHECK(duplicateFail.summary.conflict == 2);
  CHECK(duplicateFail.summary.ready == 0);
  CHECK(duplicateFail.summary.selected == 2);

  options.conflict.policy = "suffix";
  const CollectResult duplicateSuffix = CollectLatest(sources, options);
  REQUIRE(duplicateSuffix.ok);
  CHECK(duplicateSuffix.items[1].status == CollectStatus::Ready);
  CHECK(duplicateSuffix.items[1].target == PathToUtf8(out / L"report.pdf"));
  CHECK(duplicateSuffix.items[2].status == CollectStatus::Ready);
  CHECK(duplicateSuffix.items[2].new_name == "report (1).pdf");
  CHECK(duplicateSuffix.items[2].target == PathToUtf8(out / L"report (1).pdf"));
  CHECK(duplicateSuffix.summary.ready == 2);

  // A rule producing an invalid Windows name becomes an error item.
  options.conflict.policy = "fail";
  options.rules = MustParseRules(R"([{"type":"add_prefix","text":"bad:"}])");
  const CollectResult invalidName = CollectLatest(sources, options);
  REQUIRE(invalidName.ok);
  CHECK(invalidName.items[1].status == CollectStatus::Error);
  CHECK(invalidName.items[1].code == "invalid_target_name");
  CHECK(invalidName.items[1].selected);
  CHECK(invalidName.items[2].status == CollectStatus::Error);
  CHECK(invalidName.summary.error == 2);
  CHECK(invalidName.summary.ready == 0);
  CHECK(std::filesystem::is_empty(out));
}

TEST_CASE("collect can choose the latest file by creation time") {
  TempDirectory temp;
  const auto src = MakeDir(temp.path, L"src");
  const auto out = MakeDir(temp.path, L"out");
  const auto v1 = WriteFile(src, L"T型-v1.pdf", "v1");
  const auto v2 = WriteFile(src, L"T型-v2.pdf", "v2");
  // v1: older modification, newer creation. v2: newer modification, older creation.
  REQUIRE(SetFileTimes(v1, kBase + 500, kBase + 100));
  REQUIRE(SetFileTimes(v2, kBase + 100, kBase + 500));

  CollectOptions options;
  options.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  options.output.mode = "copy";
  options.output.dir = PathToUtf8(out);
  options.conflict.policy = "fail";
  const std::vector<std::string> sources = Paths({v1, v2});

  const CollectResult byModified = CollectLatest(sources, options);
  REQUIRE(byModified.ok);
  REQUIRE(byModified.items.size() == 2);
  CHECK(byModified.time_basis == CollectTimeBasis::Modified);
  CHECK(byModified.items[0].modified == kBase + 100);
  CHECK(byModified.items[0].created == kBase + 500);
  CHECK(byModified.items[0].time_value == kBase + 100);
  CHECK(byModified.items[0].status == CollectStatus::Skipped);
  CHECK(byModified.items[1].is_latest);
  CHECK(byModified.items[1].selected);
  CHECK(byModified.items[1].modified == kBase + 500);
  CHECK(byModified.items[1].created == kBase + 100);
  CHECK(byModified.items[1].time_value == kBase + 500);
  CHECK(byModified.items[1].target == PathToUtf8(out / L"T型-v2.pdf"));
  CHECK(byModified.summary.ready == 1);

  options.time_basis = CollectTimeBasis::Created;
  const CollectResult byCreated = CollectLatest(sources, options);
  REQUIRE(byCreated.ok);
  CHECK(byCreated.time_basis == CollectTimeBasis::Created);
  CHECK(byCreated.items[0].is_latest);
  CHECK(byCreated.items[0].selected);
  CHECK(byCreated.items[0].modified == kBase + 100);
  CHECK(byCreated.items[0].time_value == kBase + 500);
  CHECK(byCreated.items[0].time_iso == byCreated.items[0].created_iso);
  CHECK(byCreated.items[0].time_iso == "2023-11-14T22:21:40Z");
  CHECK_FALSE(byCreated.items[0].time_fallback);
  CHECK(byCreated.items[1].status == CollectStatus::Skipped);
  CHECK(byCreated.items[0].target == PathToUtf8(out / L"T型-v1.pdf"));
  CHECK(byCreated.summary.ready == 1);
  CHECK(byCreated.summary.skipped == 1);
  CHECK(std::filesystem::is_empty(out));
}

TEST_CASE("flatten maps nested directories into the target root") {
  TempDirectory temp;
  const auto tree = MakeDir(temp.path, L"tree");
  const auto sub1 = MakeDir(tree, L"sub1");
  const auto deep = MakeDir(sub1, L"deep");
  const auto sub2 = MakeDir(tree, L"sub2");
  const auto flat = MakeDir(temp.path, L"flat");

  const auto c = WriteFile(tree, L"c.pdf", "c");
  const auto a1 = WriteFile(sub1, L"a.pdf", "a1");
  const auto b = WriteFile(deep, L"b.pdf", "b");
  const auto a2 = WriteFile(sub2, L"a.pdf", "a2");
  (void)a1;
  (void)b;

  FlattenOptions options;
  options.output.mode = "move";
  options.output.dir = PathToUtf8(flat);
  options.conflict.policy = "suffix";
  options.dry_run = true;

  const FlattenResult result = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(result.ok);
  CHECK(result.dry_run);
  CHECK(result.layout == FlattenLayout::Flatten);
  CHECK_FALSE(result.truncated);
  REQUIRE(result.items.size() == 4);
  CHECK(result.summary.total == 4);
  CHECK(result.summary.ready == 4);
  CHECK(result.summary.conflict == 0);
  CHECK(result.summary.error == 0);

  // Scan order is path order: c, sub1/a, sub1/deep/b, sub2/a.
  CHECK(result.items[0].source == PathToUtf8(c));
  CHECK(result.items[0].origin == PathToUtf8(tree));
  CHECK(result.items[0].from_directory);
  CHECK(result.items[0].relative_path == "c.pdf");
  CHECK(result.items[0].status == CollectStatus::Ready);
  CHECK(result.items[0].target == PathToUtf8(flat / L"c.pdf"));
  CHECK(result.items[1].relative_path == "a.pdf");
  CHECK(result.items[1].target == PathToUtf8(flat / L"a.pdf"));
  CHECK(result.items[2].relative_path == "b.pdf");
  CHECK(result.items[2].target == PathToUtf8(flat / L"b.pdf"));
  CHECK(result.items[3].source == PathToUtf8(a2));
  CHECK(result.items[3].relative_path == "a.pdf");
  CHECK(result.items[3].status == CollectStatus::Ready);
  CHECK(result.items[3].code == "target_suffixed");
  CHECK(result.items[3].new_name == "a (1).pdf");
  CHECK(result.items[3].target == PathToUtf8(flat / L"a (1).pdf"));
  CHECK(std::filesystem::is_empty(flat));

  // dry_run is echoed; flatten stays planning-only even when it is false.
  options.dry_run = false;
  const FlattenResult dryRunOff = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(dryRunOff.ok);
  CHECK_FALSE(dryRunOff.dry_run);
  CHECK(dryRunOff.summary.ready == 4);
  CHECK(std::filesystem::is_empty(flat));
  options.dry_run = true;

  // fail policy: duplicate basenames conflict, the rest stay ready.
  options.conflict.policy = "fail";
  const FlattenResult failed = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(failed.ok);
  REQUIRE(failed.items.size() == 4);
  CHECK(failed.items[0].status == CollectStatus::Ready);
  CHECK(failed.items[1].status == CollectStatus::Conflict);
  CHECK(failed.items[1].code == "duplicate_target");
  CHECK(failed.items[2].status == CollectStatus::Ready);
  CHECK(failed.items[3].status == CollectStatus::Conflict);
  CHECK(failed.items[3].code == "duplicate_target");
  CHECK(failed.summary.ready == 2);
  CHECK(failed.summary.conflict == 2);
  CHECK(std::filesystem::is_empty(flat));

  // skip policy: the second a.pdf is skipped because the first reserved a.pdf.
  options.conflict.policy = "skip";
  const FlattenResult skipped = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(skipped.ok);
  CHECK(skipped.items[1].status == CollectStatus::Ready);
  CHECK(skipped.items[3].status == CollectStatus::Skipped);
  CHECK(skipped.items[3].code == "target_exists_skipped");
  CHECK(skipped.summary.ready == 3);
  CHECK(skipped.summary.skipped == 1);

  // An existing target on disk shifts the suffix sequence.
  const auto existing = WriteFile(flat, L"a.pdf", "OLD");
  options.conflict.policy = "suffix";
  const FlattenResult withExisting = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(withExisting.ok);
  CHECK(withExisting.items[1].new_name == "a (1).pdf");
  CHECK(withExisting.items[3].new_name == "a (2).pdf");
  CHECK(withExisting.items[3].target == PathToUtf8(flat / L"a (2).pdf"));
  CHECK(withExisting.summary.ready == 4);
  CHECK(ReadFile(existing) == "OLD");
  CHECK(CountFiles(flat) == 1);

  // Rename rules apply before conflict resolution, in scan order.
  options.rules = MustParseRules(R"([{"type":"add_prefix","text":"f-"}])");
  const FlattenResult renamed = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(renamed.ok);
  CHECK(renamed.items[0].target == PathToUtf8(flat / L"f-c.pdf"));
  CHECK(renamed.items[1].target == PathToUtf8(flat / L"f-a.pdf"));
  CHECK(renamed.items[2].target == PathToUtf8(flat / L"f-b.pdf"));
  CHECK(renamed.items[3].new_name == "f-a (1).pdf");
  CHECK(renamed.items[3].target == PathToUtf8(flat / L"f-a (1).pdf"));
  CHECK(renamed.summary.ready == 4);
  CHECK(CountFiles(flat) == 1);

  // A small max_entries flags truncation instead of silently dropping files.
  options.rules = RuleSet{};
  options.max_entries = 2;
  const FlattenResult truncated = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(truncated.ok);
  CHECK(truncated.truncated);
  CHECK(truncated.items.size() == 2);

  // replace policy: existing targets are flagged, and two sources replacing
  // the same target still collide as duplicate_target (planner semantics).
  options.max_entries = 50000;
  options.conflict.policy = "replace";
  const auto existingC = WriteFile(flat, L"c.pdf", "OLDC");
  const FlattenResult replaced = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(replaced.ok);
  CHECK(replaced.items[0].status == CollectStatus::Ready);
  CHECK(replaced.items[0].code == "target_exists_replace");
  CHECK(replaced.items[0].replace_existing);
  CHECK(replaced.items[0].target == PathToUtf8(flat / L"c.pdf"));
  CHECK(replaced.items[1].status == CollectStatus::Conflict);
  CHECK(replaced.items[1].code == "duplicate_target");
  CHECK(replaced.items[1].replace_existing);
  CHECK(replaced.items[2].status == CollectStatus::Ready);
  CHECK_FALSE(replaced.items[2].replace_existing);
  CHECK(replaced.items[3].status == CollectStatus::Conflict);
  CHECK(replaced.items[3].code == "duplicate_target");
  CHECK(replaced.summary.ready == 2);
  CHECK(replaced.summary.conflict == 2);
  CHECK(replaced.summary.replace == 1);
  CHECK(ReadFile(existingC) == "OLDC");
  CHECK(ReadFile(existing) == "OLD");
}

TEST_CASE("flatten preserves relative paths into a normalised tree") {
  TempDirectory temp;
  const auto tree = MakeDir(temp.path, L"tree");
  const auto sub1 = MakeDir(tree, L"sub1");
  const auto deep = MakeDir(sub1, L"deep");
  const auto sub2 = MakeDir(tree, L"sub2");
  const auto norm = MakeDir(temp.path, L"norm");
  MakeDir(norm, L"sub1");
  MakeDir(norm / L"sub1", L"deep");
  MakeDir(norm, L"sub2");

  const auto c = WriteFile(tree, L"c.pdf", "c");
  const auto a1 = WriteFile(sub1, L"a.pdf", "a1");
  const auto b = WriteFile(deep, L"b.pdf", "b");
  const auto a2 = WriteFile(sub2, L"a.pdf", "a2");
  (void)c;
  (void)a1;
  (void)b;
  (void)a2;

  FlattenOptions options;
  options.output.mode = "copy";
  options.output.dir = PathToUtf8(norm);
  options.conflict.policy = "fail";
  options.layout = FlattenLayout::PreserveRelative;
  options.source_root = PathToUtf8(tree);

  const FlattenResult result = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(result.ok);
  CHECK(result.layout == FlattenLayout::PreserveRelative);
  CHECK(result.source_root == PathToUtf8(tree));
  REQUIRE(result.items.size() == 4);
  CHECK(result.summary.ready == 4);
  CHECK(result.items[0].relative_path == "c.pdf");
  CHECK(result.items[0].target == PathToUtf8(norm / L"c.pdf"));
  CHECK(result.items[1].relative_path == "sub1\\a.pdf");
  CHECK(result.items[1].target == PathToUtf8(norm / L"sub1" / L"a.pdf"));
  CHECK(result.items[2].relative_path == "sub1\\deep\\b.pdf");
  CHECK(result.items[2].target ==
        PathToUtf8(norm / L"sub1" / L"deep" / L"b.pdf"));
  CHECK(result.items[3].relative_path == "sub2\\a.pdf");
  CHECK(result.items[3].target == PathToUtf8(norm / L"sub2" / L"a.pdf"));
  // Same file names in different folders no longer collide.
  CHECK(result.items[1].new_name == "a.pdf");
  CHECK(result.items[3].new_name == "a.pdf");
  CHECK(result.items[1].status == CollectStatus::Ready);
  CHECK(result.items[3].status == CollectStatus::Ready);
  CHECK(CountFiles(norm) == 0);

  // Inferred root: a single directory source is its own root.
  options.source_root.clear();
  const FlattenResult inferred = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(inferred.ok);
  CHECK(inferred.source_root == PathToUtf8(tree));
  CHECK(inferred.items[2].target ==
        PathToUtf8(norm / L"sub1" / L"deep" / L"b.pdf"));

  // Missing target subdirectories follow planner semantics unless allowed.
  const auto normMissing = MakeDir(temp.path, L"normMissing");
  options.source_root = PathToUtf8(tree);
  options.output.dir = PathToUtf8(normMissing);
  const FlattenResult missing = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(missing.ok);
  CHECK(missing.items[0].status == CollectStatus::Ready);
  CHECK(missing.items[1].status == CollectStatus::Error);
  CHECK(missing.items[1].code == "target_parent_missing");
  CHECK(missing.items[2].status == CollectStatus::Error);
  CHECK(missing.items[3].status == CollectStatus::Error);
  CHECK(missing.summary.ready == 1);
  CHECK(missing.summary.error == 3);

  options.allow_missing_target_parents = true;
  const FlattenResult allowed = Flatten({PathToUtf8(tree)}, options);
  REQUIRE(allowed.ok);
  CHECK(allowed.items[1].status == CollectStatus::Ready);
  CHECK(allowed.items[2].status == CollectStatus::Ready);
  CHECK(allowed.items[3].status == CollectStatus::Ready);
  CHECK(allowed.items[2].target ==
        PathToUtf8(normMissing / L"sub1" / L"deep" / L"b.pdf"));
  CHECK(allowed.summary.ready == 4);
  CHECK(std::filesystem::is_empty(normMissing));
}

TEST_CASE("flatten reuses the latest selection of a collect result") {
  TempDirectory temp;
  const auto multi = MakeDir(temp.path, L"multi");
  const auto modelA = MakeDir(multi, L"modelA");
  const auto modelB = MakeDir(multi, L"modelB");
  const auto misc = MakeDir(multi, L"misc");
  const auto stage = MakeDir(temp.path, L"stage");
  const auto root = MakeDir(temp.path, L"root");

  const auto a1 = WriteFile(modelA, L"A型-v1.pdf", "a1");
  const auto a2 = WriteFile(modelA, L"A型-v2.pdf", "a2");
  const auto b1 = WriteFile(modelB, L"B型-v1.pdf", "b1");
  const auto b2 = WriteFile(modelB, L"B型-v2.pdf", "b2");
  const auto note = WriteFile(misc, L"readme.txt", "note");
  REQUIRE(SetModifiedTime(a1, kBase + 100));
  REQUIRE(SetModifiedTime(a2, kBase + 300));
  REQUIRE(SetModifiedTime(b1, kBase + 200));
  REQUIRE(SetModifiedTime(b2, kBase + 400));
  REQUIRE(SetModifiedTime(note, kBase + 500));

  CollectOptions collectOptions;
  collectOptions.group_regex = R"(^([A-Za-z0-9]+型)-v[0-9]+\.pdf$)";
  collectOptions.output.mode = "copy";
  collectOptions.output.dir = PathToUtf8(stage);
  collectOptions.conflict.policy = "fail";
  const std::vector<std::string> sources = Paths({a1, a2, b1, b2, note});
  const CollectResult collected = CollectLatest(sources, collectOptions);
  REQUIRE(collected.ok);
  CHECK(collected.summary.groups == 3);
  CHECK(collected.summary.selected == 3);
  CHECK(collected.summary.ready == 3);
  CHECK(collected.summary.skipped == 2);
  CHECK(std::filesystem::is_empty(stage));

  FlattenOptions flattenOptions;
  flattenOptions.output.mode = "move";
  flattenOptions.output.dir = PathToUtf8(root);
  flattenOptions.conflict.policy = "suffix";
  const FlattenResult flattened = Flatten(collected, flattenOptions);
  REQUIRE(flattened.ok);
  REQUIRE(flattened.items.size() == 3);
  CHECK(flattened.summary.ready == 3);
  // Only the latest files are mapped; previous targets in stage are ignored.
  CHECK(flattened.items[0].source == PathToUtf8(a2));
  CHECK(flattened.items[0].target == PathToUtf8(root / L"A型-v2.pdf"));
  CHECK(flattened.items[1].source == PathToUtf8(b2));
  CHECK(flattened.items[1].target == PathToUtf8(root / L"B型-v2.pdf"));
  CHECK(flattened.items[2].source == PathToUtf8(note));
  CHECK(flattened.items[2].target == PathToUtf8(root / L"readme.txt"));
  CHECK(std::filesystem::is_empty(root));
  CHECK(std::filesystem::is_empty(stage));
}

TEST_CASE("flatten reports empty input and invalid options") {
  TempDirectory temp;
  const auto out = MakeDir(temp.path, L"out");

  FlattenOptions options;
  options.output.mode = "move";
  options.output.dir = PathToUtf8(out);
  const FlattenResult empty = Flatten(std::vector<std::string>{}, options);
  CHECK(empty.ok);
  CHECK(empty.items.empty());
  CHECK(empty.summary.total == 0);
  CHECK(empty.summary.ready == 0);
  CHECK(empty.summary.error == 0);

  FlattenOptions badMode = options;
  badMode.output.mode = "inplace";
  const FlattenResult modeResult =
      Flatten(std::vector<std::string>{}, badMode);
  CHECK_FALSE(modeResult.ok);
  CHECK(modeResult.code == "invalid_output_mode");

  FlattenOptions badPolicy = options;
  badPolicy.conflict.policy = "overwrite";
  const FlattenResult policyResult =
      Flatten(std::vector<std::string>{}, badPolicy);
  CHECK_FALSE(policyResult.ok);
  CHECK(policyResult.code == "invalid_conflict_policy");

  FlattenOptions badRoot = options;
  badRoot.layout = FlattenLayout::PreserveRelative;
  badRoot.source_root = "relative-root";
  const FlattenResult rootResult = Flatten(std::vector<std::string>{}, badRoot);
  CHECK_FALSE(rootResult.ok);
  CHECK(rootResult.code == "invalid_source_root");

  FlattenOptions badRootPath = options;
  badRootPath.layout = FlattenLayout::PreserveRelative;
  badRootPath.source_root = PathToUtf8(temp.path / L"does-not-exist");
  const FlattenResult rootPathResult =
      Flatten(std::vector<std::string>{}, badRootPath);
  CHECK_FALSE(rootPathResult.ok);
  CHECK(rootPathResult.code == "invalid_source_root");
}
