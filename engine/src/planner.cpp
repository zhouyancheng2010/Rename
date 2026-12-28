#include "renamehub/planner.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rh {
namespace {

std::vector<std::uint32_t> DecodeUtf8(const std::string& text) {
  std::vector<std::uint32_t> result;
  result.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    std::uint32_t value = lead;
    std::size_t length = 1;
    if ((lead & 0xE0) == 0xC0) {
      value = lead & 0x1F;
      length = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      value = lead & 0x0F;
      length = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      value = lead & 0x07;
      length = 4;
    }
    if (index + length > text.size()) {
      length = 1;
      value = lead;
    } else {
      for (std::size_t offset = 1; offset < length; ++offset) {
        const unsigned char continuation =
            static_cast<unsigned char>(text[index + offset]);
        if ((continuation & 0xC0) != 0x80) {
          length = 1;
          value = lead;
          break;
        }
        value = (value << 6) | (continuation & 0x3F);
      }
    }
    result.push_back(value);
    index += length;
  }
  return result;
}

std::uint32_t FoldAscii(std::uint32_t value) {
  if (value >= 'A' && value <= 'Z') {
    return value - 'A' + 'a';
  }
  return value;
}

bool GlobMatch(const std::string& pattern, const std::string& text) {
  const std::vector<std::uint32_t> patternChars = DecodeUtf8(pattern);
  const std::vector<std::uint32_t> textChars = DecodeUtf8(text);
  std::size_t patternIndex = 0;
  std::size_t textIndex = 0;
  std::size_t starIndex = std::string::npos;
  std::size_t starTextIndex = 0;
  while (textIndex < textChars.size()) {
    if (patternIndex < patternChars.size() &&
        (patternChars[patternIndex] == '?' ||
         FoldAscii(patternChars[patternIndex]) ==
             FoldAscii(textChars[textIndex]))) {
      ++patternIndex;
      ++textIndex;
    } else if (patternIndex < patternChars.size() &&
               patternChars[patternIndex] == '*') {
      starIndex = patternIndex++;
      starTextIndex = textIndex;
    } else if (starIndex != std::string::npos) {
      patternIndex = starIndex + 1;
      textIndex = ++starTextIndex;
    } else {
      return false;
    }
  }
  while (patternIndex < patternChars.size() &&
         patternChars[patternIndex] == '*') {
    ++patternIndex;
  }
  return patternIndex == patternChars.size();
}

bool MatchesFilters(const std::string& name, const Filters& filters) {
  if (!filters.include.empty()) {
    bool included = false;
    for (const std::string& pattern : filters.include) {
      if (GlobMatch(pattern, name)) {
        included = true;
        break;
      }
    }
    if (!included) {
      return false;
    }
  }
  for (const std::string& pattern : filters.exclude) {
    if (GlobMatch(pattern, name)) {
      return false;
    }
  }
  return true;
}

}  // namespace

const char* PlanStateName(PlanState state) {
  switch (state) {
    case PlanState::Ready:
      return "ready";
    case PlanState::Conflict:
      return "conflict";
    case PlanState::Error:
      return "error";
    case PlanState::Unchanged:
      return "unchanged";
    case PlanState::Skipped:
      return "skipped";
  }
  return "error";
}

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules,
               const Filters& filters) {
  Plan plan;
  plan.items.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) {
    PlanItem item;
    item.index = index;
    item.source = sources[index];
    if (item.source.empty()) {
      item.state = PlanState::Error;
      item.code = "path_empty";
      item.message = "source path is empty";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!IsAbsoluteUtf8(item.source)) {
      item.state = PlanState::Error;
      item.code = "path_not_absolute";
      item.message = "source path must be absolute";
      plan.items.push_back(std::move(item));
      continue;
    }
    const FsPath sourcePath = Utf8ToPath(item.source);
    if (!PathExists(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "not_found";
      item.message = "source path does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (IsDirectory(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "unsupported_directory";
      item.message = "directory rename is not supported in M0";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!IsRegularFile(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "unsupported_source";
      item.message = "source is not a regular file";
      plan.items.push_back(std::move(item));
      continue;
    }
    const std::optional<FileIdentity> identity = GetFileIdentity(sourcePath);
    if (!identity.has_value()) {
      item.state = PlanState::Error;
      item.code = "identity_failed";
      item.message = "could not read source file identity";
      plan.items.push_back(std::move(item));
      continue;
    }
    item.identity = *identity;
    item.has_identity = true;
    item.old_name = PathToUtf8(sourcePath.filename());

    if (!MatchesFilters(item.old_name, filters)) {
      item.state = PlanState::Skipped;
      item.code = "filtered_out";
      item.message = "file did not match the include/exclude filters";
      item.new_name = item.old_name;
      plan.items.push_back(std::move(item));
      continue;
    }

    const NameOutcome outcome = ApplyRuleSet(sourcePath, rules, index);
    if (!outcome.ok) {
      item.state = PlanState::Error;
      item.code = outcome.code.empty() ? "rule_failed" : outcome.code;
      item.message = outcome.message;
      plan.items.push_back(std::move(item));
      continue;
    }
    item.new_name = outcome.new_name;
    if (!outcome.changed) {
      item.state = PlanState::Unchanged;
      item.target = item.source;
      plan.items.push_back(std::move(item));
      continue;
    }
    const FsPath targetPath = sourcePath.parent_path() / Utf8ToPath(item.new_name);
    item.target = PathToUtf8(targetPath);
    if (!PathExists(targetPath.parent_path()) ||
        !IsDirectory(targetPath.parent_path())) {
      item.state = PlanState::Error;
      item.code = "target_parent_missing";
      item.message = "target parent directory does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (PathExists(targetPath)) {
      item.state = PlanState::Conflict;
      item.code = "target_exists";
      item.message = "target already exists";
      plan.items.push_back(std::move(item));
      continue;
    }
    item.state = PlanState::Ready;
    plan.items.push_back(std::move(item));
  }

  std::unordered_map<std::string, std::vector<std::size_t>> targetBuckets;
  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    if (plan.items[index].target.empty()) {
      continue;
    }
    targetBuckets[LowerAscii(plan.items[index].target)].push_back(index);
  }
  for (const auto& [target, indices] : targetBuckets) {
    (void)target;
    std::size_t readyCount = 0;
    for (const std::size_t index : indices) {
      if (plan.items[index].state == PlanState::Ready) {
        ++readyCount;
      }
    }
    if (readyCount > 1) {
      for (const std::size_t index : indices) {
        if (plan.items[index].state == PlanState::Ready) {
          plan.items[index].state = PlanState::Conflict;
          plan.items[index].code = "duplicate_target";
          plan.items[index].message =
              "multiple sources resolve to the same target";
        }
      }
    }
  }

  for (const PlanItem& item : plan.items) {
    switch (item.state) {
      case PlanState::Ready:
        ++plan.summary.ready;
        break;
      case PlanState::Conflict:
        ++plan.summary.conflict;
        break;
      case PlanState::Error:
        ++plan.summary.error;
        break;
      case PlanState::Unchanged:
        ++plan.summary.unchanged;
        break;
      case PlanState::Skipped:
        ++plan.summary.skipped;
        break;
    }
  }
  return plan;
}

}  // namespace rh
