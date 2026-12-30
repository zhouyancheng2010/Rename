#include "renamehub/planner.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

enum class FilterMatch {
  Matched,
  NotMatched,
  Error,
};

FilterMatch MatchesFilters(const FsPath& source, const std::string& name,
                           bool isDirectory, const FileIdentity& identity,
                           const Filters& filters, std::string& errorCode,
                           std::string& errorMessage) {
  errorCode.clear();
  errorMessage.clear();
  if (!filters.include.empty()) {
    bool included = false;
    for (const std::string& pattern : filters.include) {
      if (GlobMatch(pattern, name)) {
        included = true;
        break;
      }
    }
    if (!included) {
      return FilterMatch::NotMatched;
    }
  }
  for (const std::string& pattern : filters.exclude) {
    if (GlobMatch(pattern, name)) {
      return FilterMatch::NotMatched;
    }
  }
  if (!filters.include_regex.empty() || !filters.exclude_regex.empty()) {
    bool included = true;
    std::string regexMessage;
    std::string regexCode;
    if (!MatchesRegexFilters(name, filters.include_regex,
                             filters.exclude_regex, included,
                             regexMessage, &regexCode)) {
      errorCode = regexCode.empty() ? "invalid_filters" : regexCode;
      errorMessage = regexMessage;
      return FilterMatch::Error;
    }
    if (!included) {
      return FilterMatch::NotMatched;
    }
  }
  if (isDirectory) {
    return FilterMatch::Matched;
  }
  if (!filters.extensions.empty()) {
    const std::string extension =
        LowerAscii(PathToUtf8(source.extension()));
    const std::string bare =
        extension.size() > 1 && extension[0] == '.'
            ? extension.substr(1)
            : extension;
    bool matched = false;
    for (const std::string& candidate : filters.extensions) {
      std::string normalized = LowerAscii(candidate);
      if (!normalized.empty() && normalized[0] == '.') {
        normalized.erase(0, 1);
      }
      if (normalized == "*" || normalized == bare) {
        matched = true;
        break;
      }
    }
    if (!matched) {
      return FilterMatch::NotMatched;
    }
  }
  if (filters.min_size > 0 && identity.size < filters.min_size) {
    return FilterMatch::NotMatched;
  }
  if (filters.max_size > 0 && identity.size > filters.max_size) {
    return FilterMatch::NotMatched;
  }
  if (filters.modified_after > 0 || filters.modified_before > 0) {
    if (identity.last_write_filetime <= 0) {
      return FilterMatch::NotMatched;
    }
    const std::int64_t unixSeconds =
        identity.last_write_filetime / 10000000LL - 11644473600LL;
    if (filters.modified_after > 0 && unixSeconds < filters.modified_after) {
      return FilterMatch::NotMatched;
    }
    if (filters.modified_before > 0 && unixSeconds > filters.modified_before) {
      return FilterMatch::NotMatched;
    }
  }
  if (filters.only_readonly && (identity.attributes & 0x1) == 0) {
    return FilterMatch::NotMatched;
  }
  if (filters.only_hidden && (identity.attributes & 0x2) == 0) {
    return FilterMatch::NotMatched;
  }
  return FilterMatch::Matched;
}

std::string FoldComponentKey(const std::string& value);

std::string NormalizePathKey(const FsPath& path) {
  std::string key = PathToUtf8(path.lexically_normal());
  // Treat \\?\C:\x and C:\x (and \\?\UNC\server\share and \\server\share) as
  // the same key so lexical containment checks work across long-path forms.
  if (key.rfind("\\\\?\\UNC\\", 0) == 0) {
    key = "\\\\" + key.substr(8);
  } else if (key.rfind("\\\\?\\", 0) == 0) {
    key = key.substr(4);
  }
  for (char& ch : key) {
    if (ch == '/') {
      ch = '\\';
    }
  }
  // Windows paths are case-insensitive; fold with the same Unicode-aware
  // mapping NTFS uses instead of ASCII-only lowercasing.
  key = FoldComponentKey(key);
  while (key.size() > 3 && (key.back() == '\\' || key.back() == '/')) {
    key.pop_back();
  }
  return key;
}

// Shared by NormalizePathKey and the target-directory existence cache. ASCII
// paths are the common case for large batches; folding them in place avoids
// the LCMapStringEx round-trip (UTF-8 -> UTF-16 -> LCMapStringEx -> UTF-8) that
// FoldCaseKey performs per component.
std::string FoldComponentKey(const std::string& value) {
  bool ascii = true;
  for (const char ch : value) {
    if (static_cast<unsigned char>(ch) >= 0x80) {
      ascii = false;
      break;
    }
  }
  if (!ascii) {
    return FoldCaseKey(value);
  }
  std::string folded = value;
  for (char& ch : folded) {
    if (ch >= 'a' && ch <= 'z') {
      ch = static_cast<char>(ch - 'a' + 'A');
    }
  }
  return folded;
}

// Cache of directory-entry names used for target-existence checks. For a
// flat directory holding thousands of files, one FindFirstFile/FindNextFile
// pass replaces thousands of individual GetFileAttributesW calls (each of
// which can be intercepted by real-time antivirus filters). The cache is
// built lazily on the second lookup for a directory so directories with one
// or two items never pay for an enumeration.
class TargetExistenceCache {
 public:
  bool Exists(const FsPath& targetParent, const std::string& targetName,
              const FsPath& targetPath) {
    const std::string parentKey = PathToUtf8(targetParent);
    DirState& state = directories_[parentKey];
    if (state.disabled) {
      return PathExists(targetPath);
    }
    if (!state.built) {
      ++state.lookups;
      if (state.lookups < 2 || builtCount_ >= kMaxCachedDirectories) {
        if (state.lookups >= 2) {
          state.disabled = true;
        }
        return PathExists(targetPath);
      }
      Build(targetParent, state);
      if (!state.built) {
        state.disabled = true;
        return PathExists(targetPath);
      }
      ++builtCount_;
    }
    return state.names.find(FoldComponentKey(targetName)) !=
           state.names.end();
  }

 private:
  struct DirState {
    int lookups = 0;
    bool built = false;
    bool disabled = false;
    std::unordered_set<std::string> names;
  };

  static constexpr std::size_t kMaxCachedDirectories = 8;
  static constexpr std::size_t kMaxCachedEntries = 1000000;

  void Build(const FsPath& directory, DirState& state) {
    std::error_code ec;
    std::filesystem::directory_iterator iterator(directory, ec);
    if (ec) {
      return;
    }
    try {
      for (const auto& entry : iterator) {
        if (state.names.size() >= kMaxCachedEntries) {
          state.names.clear();
          return;
        }
        state.names.insert(
            FoldComponentKey(PathToUtf8(entry.path().filename())));
      }
    } catch (...) {
      state.names.clear();
      return;
    }
    state.built = true;
  }

  std::unordered_map<std::string, DirState> directories_;
  std::size_t builtCount_ = 0;
};

bool IsInsideDirectory(const FsPath& candidate, const FsPath& parent) {
  const std::string candidateKey = NormalizePathKey(candidate);
  const std::string parentKey = NormalizePathKey(parent);
  if (candidateKey == parentKey) {
    return true;
  }
  if (candidateKey.size() <= parentKey.size()) {
    return false;
  }
  if (candidateKey.compare(0, parentKey.size(), parentKey) != 0) {
    return false;
  }
  const char separator = candidateKey[parentKey.size()];
  return separator == '\\' || separator == '/';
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
               const Filters& filters, bool allow_directories,
               const OutputOptions& output, bool allow_files,
               const ConflictOptions& conflict,
               const NameOverrides& overrides) {
  Plan plan;
  plan.items.reserve(sources.size());
  const std::string policy =
      conflict.policy.empty() ? "fail" : conflict.policy;
  std::unordered_set<std::string> reservedTargets;
  const bool toDirectory = output.mode == "move" || output.mode == "copy";
  const FsPath outputDir = toDirectory ? Utf8ToPath(output.dir) : FsPath{};
  const bool outputDirValid =
      !toDirectory ||
      (!output.dir.empty() && IsAbsoluteUtf8(output.dir) &&
       PathExists(outputDir) && IsDirectory(outputDir));
  TargetExistenceCache targetCache;
  std::unordered_map<std::string, std::vector<std::size_t>> readyBuckets;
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
    std::string pathReason;
    if (!ValidatePathLengthUtf8(item.source, pathReason)) {
      item.state = PlanState::Error;
      item.code =
          pathReason == "path_too_long" ? "path_too_long" : "invalid_path";
      item.message = pathReason;
      plan.items.push_back(std::move(item));
      continue;
    }
    const FsPath sourcePath = Utf8ToPath(item.source);
    // One handle open yields existence, type, reparse flag and the identity
    // that execution later verifies. The previous code issued four
    // GetFileAttributesW calls plus a CreateFileW for every item, which
    // dominated preview latency on large lists under real-time AV filtering.
    const std::optional<FileIdentity> identity = GetFileIdentity(sourcePath);
    if (!identity.has_value()) {
      item.state = PlanState::Error;
      if (!PathExists(sourcePath)) {
        item.code = "not_found";
        item.message = "source path does not exist";
      } else {
        item.code = "identity_failed";
        item.message = "could not read source file identity";
      }
      plan.items.push_back(std::move(item));
      continue;
    }
    const bool isDirectory = (identity->attributes & 0x10U) != 0;
    if (isDirectory && !allow_directories) {
      item.state = PlanState::Error;
      item.code = "unsupported_directory";
      item.message = "directory rename is not supported in M0";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!allow_files && !isDirectory) {
      item.state = PlanState::Error;
      item.code = "unsupported_source";
      item.message = "source is not a folder";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!outputDirValid) {
      item.state = PlanState::Error;
      item.code = "output_dir_invalid";
      item.message = "output directory does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    // Reparse points are safe to rename in place (only the link entry moves).
    // Copying them would follow or duplicate the link target, and moving them
    // across volumes would fall back to copying, so refuse both explicitly.
    if ((identity->attributes & 0x400U) != 0) {
      const bool crossVolumeMove =
          output.mode == "move" && !SameVolume(sourcePath, outputDir);
      if (output.mode == "copy" || crossVolumeMove) {
        item.state = PlanState::Error;
        item.code = "reparse_point_unsupported";
        item.message =
            output.mode == "copy"
                ? "symbolic links and junctions cannot be copied; rename the "
                  "link in place instead"
                : "symbolic links and junctions cannot be moved across "
                  "volumes";
        plan.items.push_back(std::move(item));
        continue;
      }
    }
    if (isDirectory && toDirectory) {
      bool insideSource = IsInsideDirectory(outputDir, sourcePath);
      if (!insideSource) {
        // A junction can make the output directory physically sit inside the
        // source folder even when the lexical paths look unrelated.
        const auto finalSource = GetFinalPathUtf8(sourcePath);
        const auto finalOutput = GetFinalPathUtf8(outputDir);
        if (finalSource.has_value() && finalOutput.has_value()) {
          insideSource = IsInsideDirectory(Utf8ToPath(*finalOutput),
                                           Utf8ToPath(*finalSource));
        }
      }
      if (insideSource) {
        item.state = PlanState::Error;
        item.code = "output_inside_source";
        item.message = "output directory cannot be inside the folder itself";
        plan.items.push_back(std::move(item));
        continue;
      }
    }
    item.identity = *identity;
    item.has_identity = true;
    item.old_name = PathToUtf8(sourcePath.filename());

    std::string filterCode;
    std::string filterMessage;
    const FilterMatch filterMatch =
        MatchesFilters(sourcePath, item.old_name, isDirectory, *identity,
                       filters, filterCode, filterMessage);
    if (filterMatch == FilterMatch::Error) {
      item.state = PlanState::Error;
      item.code = filterCode.empty() ? "invalid_filters" : filterCode;
      item.message = filterMessage;
      plan.items.push_back(std::move(item));
      continue;
    }
    if (filterMatch == FilterMatch::NotMatched) {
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
    std::string effectiveName = outcome.new_name;
    bool overrideApplied = false;
    for (const auto& entry : overrides) {
      if (entry.first == item.source) {
        effectiveName = entry.second;
        overrideApplied = true;
        break;
      }
    }
    if (overrideApplied) {
      std::string reason;
      if (!ValidateFileNameUtf8(effectiveName, reason)) {
        item.state = PlanState::Error;
        item.code = "invalid_target_name";
        item.message = reason;
        plan.items.push_back(std::move(item));
        continue;
      }
    }
    item.new_name = effectiveName;
    const FsPath targetParent =
        toDirectory ? outputDir : sourcePath.parent_path();
    const FsPath targetPath = targetParent / Utf8ToPath(item.new_name);
    const bool changed =
        overrideApplied ? (effectiveName != item.old_name) : outcome.changed;
    const std::string sourceKey = NormalizePathKey(sourcePath);
    if (!changed && NormalizePathKey(targetPath) == sourceKey) {
      item.state = PlanState::Unchanged;
      item.target = item.source;
      plan.items.push_back(std::move(item));
      continue;
    }
    item.target = PathToUtf8(targetPath);
    std::string targetLengthReason;
    if (!ValidatePathLengthUtf8(item.target, targetLengthReason)) {
      item.state = PlanState::Error;
      item.code = targetLengthReason == "path_too_long" ? "path_too_long"
                                                         : "invalid_path";
      item.message = targetLengthReason;
      plan.items.push_back(std::move(item));
      continue;
    }
    // For in-place renames the source already exists, so its parent is a
    // directory; for move/copy the output directory was validated above.
    // Only a root-level source (empty parent) can still miss a target parent.
    if (targetParent.empty()) {
      item.state = PlanState::Error;
      item.code = "target_parent_missing";
      item.message = "target parent directory does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    const std::string targetKey = NormalizePathKey(targetPath);
    const bool targetExists =
        targetCache.Exists(targetParent, item.new_name, targetPath);
    // Case-only rename: on a case-insensitive volume the target "exists" but
    // it is the very same directory entry. Detect it via identity so it is
    // planned as a rename instead of a target_exists conflict.
    bool caseOnlyRename = false;
    if (targetExists && targetKey == sourceKey && item.target != item.source) {
      const auto targetIdentity = GetFileIdentity(targetPath);
      if (targetIdentity.has_value() &&
          SameIdentity(*identity, *targetIdentity)) {
        caseOnlyRename = true;
      }
    }
    const bool reserved =
        reservedTargets.find(targetKey) != reservedTargets.end();
    const bool targetTaken =
        (targetExists && !caseOnlyRename) ||
        (reserved && (policy == "suffix" || policy == "skip"));
    if (targetTaken) {
      if (policy == "skip") {
        item.state = PlanState::Skipped;
        item.code = "target_exists_skipped";
        item.message = "target already exists; skipped by policy";
        plan.items.push_back(std::move(item));
        continue;
      }
      if (policy == "suffix") {
        const FsPath namePath = Utf8ToPath(item.new_name);
        const std::string stem = PathToUtf8(namePath.stem());
        const std::string extension = PathToUtf8(namePath.extension());
        bool resolved = false;
        for (int attempt = 1; attempt <= 9999; ++attempt) {
          const std::string candidate =
              stem + " (" + std::to_string(attempt) + ")" + extension;
          const FsPath candidatePath = targetParent / Utf8ToPath(candidate);
          const std::string candidateKey = NormalizePathKey(candidatePath);
          std::string candidateLengthReason;
          if (!targetCache.Exists(targetParent, candidate, candidatePath) &&
              ValidatePathLengthUtf8(PathToUtf8(candidatePath),
                                     candidateLengthReason) &&
              reservedTargets.find(candidateKey) == reservedTargets.end()) {
            item.new_name = candidate;
            item.target = PathToUtf8(candidatePath);
            item.state = PlanState::Ready;
            item.code = "target_suffixed";
            item.message = "target already exists; added a numeric suffix";
            reservedTargets.insert(candidateKey);
            readyBuckets[candidateKey].push_back(plan.items.size());
            resolved = true;
            break;
          }
        }
        if (resolved) {
          plan.items.push_back(std::move(item));
          continue;
        }
        item.state = PlanState::Conflict;
        item.code = "target_exists";
        item.message = "target already exists";
        plan.items.push_back(std::move(item));
        continue;
      }
      if (policy == "replace") {
        item.replace_existing = true;
        item.state = PlanState::Ready;
        item.code = "target_exists_replace";
        item.message = "target will be backed up and replaced";
        reservedTargets.insert(targetKey);
        readyBuckets[targetKey].push_back(plan.items.size());
        plan.items.push_back(std::move(item));
        continue;
      }
      item.state = PlanState::Conflict;
      item.code = "target_exists";
      item.message = "target already exists";
      plan.items.push_back(std::move(item));
      continue;
    }
    reservedTargets.insert(targetKey);
    item.state = PlanState::Ready;
    if (caseOnlyRename) {
      item.code = "case_only_rename";
      item.message = "rename changes letter case only";
    }
    readyBuckets[targetKey].push_back(plan.items.size());
    plan.items.push_back(std::move(item));
  }

  // Only Ready items were added to readyBuckets while planning, so the
  // duplicate-target pass needs no second NormalizePathKey sweep over the
  // whole plan.
  for (const auto& [target, indices] : readyBuckets) {
    (void)target;
    if (indices.size() > 1) {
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
