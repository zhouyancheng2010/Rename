#include "renamehub/collector.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr std::int64_t kFileTimeUnixEpochDiff = 116444736000000000LL;
constexpr std::int64_t kFileTimeTicksPerSecond = 10000000LL;
constexpr std::size_t kDefaultMaxSources = 100000;

std::int64_t FileTimeToTicks(const FILETIME& value) {
  return static_cast<std::int64_t>(
      (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) |
      static_cast<std::uint64_t>(value.dwLowDateTime));
}

std::int64_t TicksToUnixSeconds(std::int64_t ticks) {
  if (ticks <= 0) {
    return 0;
  }
  return (ticks - kFileTimeUnixEpochDiff) / kFileTimeTicksPerSecond;
}

std::string FormatUnixIso(std::int64_t unixSeconds) {
  const std::time_t time = static_cast<std::time_t>(unixSeconds);
  std::tm utc{};
  if (gmtime_s(&utc, &time) != 0) {
    return {};
  }
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    return {};
  }
  return std::string(buffer);
}

// Case-insensitive, separator-normalised key for path comparisons. Mirrors the
// planner's NormalizePathKey() and additionally folds '/' to '\'.
std::string NormalizePathKey(const FsPath& path) {
  std::string key = LowerAscii(PathToUtf8(path.lexically_normal()));
  for (char& ch : key) {
    if (ch == '/') {
      ch = '\\';
    }
  }
  while (key.size() > 3 && key.back() == '\\') {
    key.pop_back();
  }
  return key;
}

bool IsPathInside(const FsPath& candidate, const FsPath& parent) {
  const std::string candidateKey = NormalizePathKey(candidate);
  const std::string parentKey = NormalizePathKey(parent);
  if (candidateKey == parentKey) {
    return true;
  }
  if (parentKey.empty()) {
    return true;
  }
  std::string prefix = parentKey;
  if (prefix.back() != '\\') {
    prefix.push_back('\\');
  }
  if (candidateKey.size() <= prefix.size()) {
    return false;
  }
  return candidateKey.compare(0, prefix.size(), prefix) == 0;
}

FsPath CommonAncestor(const std::vector<FsPath>& anchors) {
  if (anchors.empty()) {
    return {};
  }
  FsPath root = anchors.front();
  for (std::size_t index = 1; index < anchors.size(); ++index) {
    while (!root.empty() && !IsPathInside(anchors[index], root)) {
      const FsPath parent = root.parent_path();
      if (parent == root) {
        root.clear();
        break;
      }
      root = parent;
    }
    if (root.empty()) {
      break;
    }
  }
  return root;
}

std::optional<FsPath> RelativeTo(const FsPath& path, const FsPath& root) {
  std::error_code error;
  FsPath relative = std::filesystem::relative(path, root, error);
  if (error || relative.empty() || relative.is_absolute() ||
      relative == FsPath(L".")) {
    return std::nullopt;
  }
  for (const FsPath& part : relative) {
    if (part == L"..") {
      return std::nullopt;
    }
  }
  return relative;
}

struct FileTimes {
  bool modified_available = false;
  bool created_available = false;
  std::int64_t modified_ticks = 0;
  std::int64_t created_ticks = 0;
  std::int64_t modified = 0;
  std::int64_t created = 0;
};

bool ReadFileTimes(const FsPath& path, FileTimes& times) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
    return false;
  }
  const std::int64_t modifiedTicks = FileTimeToTicks(data.ftLastWriteTime);
  const std::int64_t createdTicks = FileTimeToTicks(data.ftCreationTime);
  if (modifiedTicks > 0) {
    times.modified_available = true;
    times.modified_ticks = modifiedTicks;
    times.modified = TicksToUnixSeconds(modifiedTicks);
  }
  if (createdTicks > 0) {
    times.created_available = true;
    times.created_ticks = createdTicks;
    times.created = TicksToUnixSeconds(createdTicks);
  }
  return times.modified_available || times.created_available;
}

std::string ParentDirectoryGroup(const FsPath& path) {
  std::string parent = PathToUtf8(path.parent_path().filename());
  if (parent.empty()) {
    parent = PathToUtf8(path.filename());
  }
  return parent;
}

std::string ExtractGroup(const FsPath& path, const std::regex* regex,
                         const CollectOptions& options) {
  if (regex != nullptr) {
    const std::string text = options.group_from_path
                                 ? PathToUtf8(path)
                                 : PathToUtf8(path.filename());
    std::smatch match;
    if (std::regex_search(text, match, *regex)) {
      std::string key;
      if (match.size() > 1) {
        if (match[1].matched) {
          key = match[1].str();
        }
      } else {
        key = match[0].str();
      }
      if (!key.empty()) {
        return key;
      }
    }
  }
  if (options.group_fallback == GroupFallback::FileName) {
    return PathToUtf8(path.filename());
  }
  return ParentDirectoryGroup(path);
}

bool IsValidConflictPolicy(const std::string& policy) {
  return policy == "fail" || policy == "skip" || policy == "suffix" ||
         policy == "replace";
}

bool IsValidOutputMode(const std::string& mode) {
  return mode == "inplace" || mode == "move" || mode == "copy";
}

struct PendingFile {
  std::size_t item_index = 0;
  FsPath path;
  std::string origin;
  bool from_directory = false;
};

}  // namespace

const char* CollectTimeBasisName(CollectTimeBasis basis) {
  switch (basis) {
    case CollectTimeBasis::Modified:
      return "modified";
    case CollectTimeBasis::Created:
      return "created";
  }
  return "modified";
}

const char* CollectStatusName(CollectStatus status) {
  switch (status) {
    case CollectStatus::Ready:
      return "ready";
    case CollectStatus::Conflict:
      return "conflict";
    case CollectStatus::Error:
      return "error";
    case CollectStatus::Skipped:
      return "skipped";
  }
  return "error";
}

const char* FlattenLayoutName(FlattenLayout layout) {
  switch (layout) {
    case FlattenLayout::Flatten:
      return "flatten";
    case FlattenLayout::PreserveRelative:
      return "preserve_relative";
  }
  return "flatten";
}

CollectResult CollectLatest(const std::vector<std::string>& sources,
                            const CollectOptions& options) {
  CollectResult result;
  result.dry_run = options.dry_run;
  result.time_basis = options.time_basis;
  result.group_regex = options.group_regex;

  const std::string policy =
      options.conflict.policy.empty() ? "fail" : options.conflict.policy;
  if (!IsValidConflictPolicy(policy)) {
    result.ok = false;
    result.code = "invalid_conflict_policy";
    result.message = "conflict.policy must be fail, skip, suffix or replace";
    return result;
  }
  const std::string mode =
      options.output.mode.empty() ? "inplace" : options.output.mode;
  if (!IsValidOutputMode(mode)) {
    result.ok = false;
    result.code = "invalid_output_mode";
    result.message = "output.mode must be inplace, move or copy";
    return result;
  }
  const std::size_t maxSources =
      options.max_sources == 0 ? kDefaultMaxSources : options.max_sources;
  if (sources.size() > maxSources) {
    result.ok = false;
    result.code = "too_many_sources";
    result.message = "too many sources; limit is " + std::to_string(maxSources);
    return result;
  }

  std::regex groupRegex;
  const bool hasRegex = !options.group_regex.empty();
  if (hasRegex) {
    try {
      auto flags = std::regex_constants::ECMAScript;
      if (options.group_case_insensitive) {
        flags |= std::regex_constants::icase;
      }
      groupRegex = std::regex(options.group_regex, flags);
    } catch (const std::regex_error& error) {
      result.ok = false;
      result.code = "invalid_group_regex";
      result.message =
          std::string("group_regex is not a valid ECMAScript regex: ") +
          error.what();
      return result;
    }
  }

  std::vector<CollectItem> items;
  std::vector<std::int64_t> ticks;  // selection timestamp in FILETIME ticks
  std::vector<std::string> pathKeys;
  items.reserve(sources.size());
  ticks.reserve(sources.size());
  pathKeys.reserve(sources.size());

  for (std::size_t index = 0; index < sources.size(); ++index) {
    const std::string& source = sources[index];
    auto pushError = [&](const std::string& code, const std::string& reason) {
      CollectItem item;
      item.index = index;
      item.source = source;
      item.status = CollectStatus::Error;
      item.code = code;
      item.reason = reason;
      items.push_back(std::move(item));
      ticks.push_back(0);
      pathKeys.emplace_back();
    };
    if (source.empty()) {
      pushError("path_empty", "source path is empty");
      continue;
    }
    if (!IsAbsoluteUtf8(source)) {
      pushError("path_not_absolute", "source path must be absolute");
      continue;
    }
    const FsPath sourcePath = Utf8ToPath(source);
    if (!PathExists(sourcePath)) {
      pushError("not_found", "source path does not exist");
      continue;
    }
    if (IsDirectory(sourcePath)) {
      pushError("unsupported_directory",
                "collect latest supports files only; use Flatten for folders");
      continue;
    }
    if (!IsRegularFile(sourcePath)) {
      pushError("unsupported_source", "source is not a regular file");
      continue;
    }
    FileTimes times;
    if (!ReadFileTimes(sourcePath, times)) {
      pushError("time_unavailable", "could not read source file times");
      continue;
    }

    CollectItem item;
    item.index = index;
    item.source = source;
    if (times.modified_available) {
      item.modified = times.modified;
      item.modified_iso = FormatUnixIso(times.modified);
    }
    if (times.created_available) {
      item.created = times.created;
      item.created_iso = FormatUnixIso(times.created);
    }

    std::int64_t chosenTicks = 0;
    if (options.time_basis == CollectTimeBasis::Created) {
      if (times.created_available) {
        chosenTicks = times.created_ticks;
        item.time_value = times.created;
        item.time_iso = item.created_iso;
      } else {
        chosenTicks = times.modified_ticks;
        item.time_value = times.modified;
        item.time_iso = item.modified_iso;
        item.time_fallback = true;
      }
    } else {
      if (times.modified_available) {
        chosenTicks = times.modified_ticks;
        item.time_value = times.modified;
        item.time_iso = item.modified_iso;
      } else {
        chosenTicks = times.created_ticks;
        item.time_value = times.created;
        item.time_iso = item.created_iso;
        item.time_fallback = true;
      }
    }
    item.group = ExtractGroup(sourcePath, hasRegex ? &groupRegex : nullptr,
                              options);
    items.push_back(std::move(item));
    ticks.push_back(chosenTicks);
    pathKeys.push_back(NormalizePathKey(sourcePath));
  }

  // Group valid entries by their key and pick the latest member.
  std::map<std::string, std::vector<std::size_t>> groups;
  for (std::size_t index = 0; index < items.size(); ++index) {
    if (!items[index].group.empty()) {
      groups[items[index].group].push_back(index);
    }
  }
  result.summary.groups = groups.size();

  std::vector<std::size_t> selectedIndices;
  selectedIndices.reserve(groups.size());
  for (auto& entry : groups) {
    std::vector<std::size_t>& members = entry.second;
    std::int64_t maxTicks = -1;
    for (const std::size_t member : members) {
      maxTicks = std::max(maxTicks, ticks[member]);
    }
    std::vector<std::size_t> tied;
    for (const std::size_t member : members) {
      if (ticks[member] == maxTicks) {
        tied.push_back(member);
      }
    }
    // Deterministic tie-break: greatest normalised path, then greatest raw
    // path, then greatest input index. "A型-v2.pdf" therefore beats
    // "A型-v1.pdf" when both carry the same timestamp.
    auto tieGreater = [&](std::size_t left, std::size_t right) {
      if (pathKeys[left] != pathKeys[right]) {
        return pathKeys[left] > pathKeys[right];
      }
      if (items[left].source != items[right].source) {
        return items[left].source > items[right].source;
      }
      return left > right;
    };
    std::size_t winner = tied.front();
    for (std::size_t index = 1; index < tied.size(); ++index) {
      if (tieGreater(tied[index], winner)) {
        winner = tied[index];
      }
    }
    const bool isTie = tied.size() > 1;
    if (isTie) {
      ++result.summary.tied_groups;
    }
    for (const std::size_t member : members) {
      if (member == winner) {
        items[member].is_latest = true;
        items[member].tie_break = isTie;
        continue;
      }
      items[member].status = CollectStatus::Skipped;
      items[member].code = "not_latest";
      if (ticks[member] == maxTicks) {
        items[member].reason =
            "same timestamp as the selected file; path tie-break kept the "
            "lexicographically greater path";
      } else {
        items[member].reason = "a newer file exists in the same group";
      }
    }
    selectedIndices.push_back(winner);
  }
  std::sort(selectedIndices.begin(), selectedIndices.end());

  // Plan the selected latest files through the shared planner so rename
  // rules, output directories and conflict policies stay identical.
  std::vector<std::string> selectedSources;
  selectedSources.reserve(selectedIndices.size());
  for (const std::size_t index : selectedIndices) {
    selectedSources.push_back(items[index].source);
  }
  OutputOptions effectiveOutput = options.output;
  effectiveOutput.mode = mode;
  ConflictOptions effectiveConflict = options.conflict;
  effectiveConflict.policy = policy;
  const Plan plan =
      BuildPlan(selectedSources, options.rules, Filters{}, false,
                effectiveOutput, true, effectiveConflict);
  if (plan.items.size() != selectedIndices.size()) {
    result.ok = false;
    result.code = "internal_plan_mismatch";
    result.message = "planner returned an unexpected number of items";
    result.items = std::move(items);
    return result;
  }
  for (std::size_t index = 0; index < selectedIndices.size(); ++index) {
    CollectItem& item = items[selectedIndices[index]];
    const PlanItem& planItem = plan.items[index];
    item.new_name = planItem.new_name;
    item.target = planItem.target;
    item.replace_existing = planItem.replace_existing;
    switch (planItem.state) {
      case PlanState::Ready:
        item.status = CollectStatus::Ready;
        item.selected = true;
        item.code = planItem.code.empty() ? "ready" : planItem.code;
        item.reason = planItem.message.empty() ? "target path is available"
                                               : planItem.message;
        break;
      case PlanState::Conflict:
        item.status = CollectStatus::Conflict;
        item.selected = true;
        item.code = planItem.code.empty() ? "target_exists" : planItem.code;
        item.reason = planItem.message.empty() ? "target path is not available"
                                               : planItem.message;
        break;
      case PlanState::Skipped:
        item.status = CollectStatus::Skipped;
        item.selected = false;
        item.code = planItem.code.empty() ? "skipped" : planItem.code;
        item.reason = planItem.message.empty() ? "skipped by policy"
                                               : planItem.message;
        break;
      case PlanState::Unchanged:
        item.status = CollectStatus::Skipped;
        item.selected = false;
        item.code = "target_unchanged";
        item.reason = "source is already at the target path; nothing to do";
        break;
      case PlanState::Error:
        item.status = CollectStatus::Error;
        item.selected = true;
        item.code = planItem.code.empty() ? "plan_error" : planItem.code;
        item.reason =
            planItem.message.empty() ? "planning failed" : planItem.message;
        break;
    }
  }

  CollectSummary summary;
  summary.groups = result.summary.groups;
  summary.tied_groups = result.summary.tied_groups;
  for (const CollectItem& item : items) {
    if (item.selected) {
      ++summary.selected;
    }
    switch (item.status) {
      case CollectStatus::Ready:
        ++summary.ready;
        break;
      case CollectStatus::Conflict:
        ++summary.conflict;
        break;
      case CollectStatus::Error:
        ++summary.error;
        break;
      case CollectStatus::Skipped:
        ++summary.skipped;
        break;
    }
    if (item.status == CollectStatus::Ready && item.replace_existing) {
      ++summary.replace;
    }
  }
  result.items = std::move(items);
  result.summary = summary;
  return result;
}

FlattenResult Flatten(const std::vector<std::string>& sources,
                      const FlattenOptions& options) {
  FlattenResult result;
  result.dry_run = options.dry_run;
  result.layout = options.layout;

  const std::string policy =
      options.conflict.policy.empty() ? "fail" : options.conflict.policy;
  if (!IsValidConflictPolicy(policy)) {
    result.ok = false;
    result.code = "invalid_conflict_policy";
    result.message = "conflict.policy must be fail, skip, suffix or replace";
    return result;
  }
  const std::string mode = options.output.mode;
  if (mode != "move" && mode != "copy") {
    result.ok = false;
    result.code = "invalid_output_mode";
    result.message = "flatten requires output.mode to be move or copy";
    return result;
  }
  if (options.layout == FlattenLayout::PreserveRelative &&
      !options.source_root.empty()) {
    if (!IsAbsoluteUtf8(options.source_root)) {
      result.ok = false;
      result.code = "invalid_source_root";
      result.message = "source_root must be an absolute path";
      return result;
    }
    const FsPath rootPath = Utf8ToPath(options.source_root);
    if (!PathExists(rootPath) || !IsDirectory(rootPath)) {
      result.ok = false;
      result.code = "invalid_source_root";
      result.message = "source_root must be an existing directory";
      return result;
    }
  }
  const std::size_t maxSources =
      options.max_sources == 0 ? kDefaultMaxSources : options.max_sources;
  if (sources.size() > maxSources) {
    result.ok = false;
    result.code = "too_many_sources";
    result.message = "too many sources; limit is " + std::to_string(maxSources);
    return result;
  }

  std::vector<FlattenItem> items;
  std::vector<PendingFile> pending;
  auto addError = [&](const std::string& source, const std::string& origin,
                      bool fromDirectory, const std::string& code,
                      const std::string& reason) {
    FlattenItem item;
    item.index = items.size();
    item.source = source;
    item.origin = origin;
    item.from_directory = fromDirectory;
    item.status = CollectStatus::Error;
    item.code = code;
    item.reason = reason;
    items.push_back(std::move(item));
  };
  auto addPending = [&](const FsPath& path, const std::string& origin,
                        bool fromDirectory) {
    FlattenItem item;
    item.index = items.size();
    item.source = PathToUtf8(path);
    item.origin = origin;
    item.from_directory = fromDirectory;
    items.push_back(std::move(item));
    PendingFile file;
    file.item_index = items.size() - 1;
    file.path = path;
    file.origin = origin;
    file.from_directory = fromDirectory;
    pending.push_back(std::move(file));
  };

  for (const std::string& source : sources) {
    if (source.empty()) {
      addError("", "", false, "path_empty", "source path is empty");
      continue;
    }
    if (!IsAbsoluteUtf8(source)) {
      addError(source, source, false, "path_not_absolute",
               "source path must be absolute");
      continue;
    }
    const FsPath path = Utf8ToPath(source);
    if (!PathExists(path)) {
      addError(source, source, false, "not_found",
               "source path does not exist");
      continue;
    }
    if (IsDirectory(path)) {
      bool hasMore = false;
      std::string scanCode;
      std::string scanMessage;
      const auto entries =
          ScanDirectoryTree(path, options.recursive, true, false,
                            options.max_entries, hasMore, scanCode,
                            scanMessage);
      if (!entries.has_value()) {
        addError(source, source, true,
                 scanCode.empty() ? "scan_failed" : scanCode,
                 scanMessage.empty() ? "could not scan directory" : scanMessage);
        continue;
      }
      if (hasMore) {
        result.truncated = true;
      }
      for (const DirectoryEntry& entry : *entries) {
        addPending(Utf8ToPath(entry.path), source, true);
      }
      continue;
    }
    if (!IsRegularFile(path)) {
      addError(source, source, false, "unsupported_source",
               "source is not a regular file or directory");
      continue;
    }
    addPending(path, source, false);
  }

  if (items.size() > maxSources) {
    result.ok = false;
    result.code = "too_many_sources";
    result.message =
        "too many flattened files; limit is " + std::to_string(maxSources);
    return result;
  }

  // Resolve the root used by PreserveRelative.
  FsPath root;
  bool rootUsable = false;
  if (options.layout == FlattenLayout::PreserveRelative) {
    if (!options.source_root.empty()) {
      root = Utf8ToPath(options.source_root);
      rootUsable = true;
      result.source_root = PathToUtf8(root);
    } else {
      std::vector<FsPath> anchors;
      anchors.reserve(pending.size());
      for (const PendingFile& file : pending) {
        anchors.push_back(file.from_directory ? Utf8ToPath(file.origin)
                                              : file.path.parent_path());
      }
      root = CommonAncestor(anchors);
      rootUsable = !root.empty();
      if (rootUsable) {
        result.source_root = PathToUtf8(root);
      }
    }
  }

  const FsPath outputDir = Utf8ToPath(options.output.dir);
  const bool outputDirValid =
      !options.output.dir.empty() && IsAbsoluteUtf8(options.output.dir) &&
      PathExists(outputDir) && IsDirectory(outputDir);
  std::unordered_set<std::string> reservedTargets;

  for (std::size_t ordinal = 0; ordinal < pending.size(); ++ordinal) {
    const PendingFile& file = pending[ordinal];
    FlattenItem& item = items[file.item_index];

    if (options.layout == FlattenLayout::PreserveRelative) {
      if (!rootUsable) {
        item.status = CollectStatus::Error;
        item.code = "source_root_unavailable";
        item.reason =
            "could not infer a common source root; provide source_root";
        continue;
      }
      const std::optional<FsPath> relative = RelativeTo(file.path, root);
      if (!relative.has_value()) {
        item.status = CollectStatus::Error;
        item.code = "outside_source_root";
        item.reason = "source is not inside source_root";
        continue;
      }
      item.relative_path = PathToUtf8(*relative);
    } else {
      item.relative_path = PathToUtf8(file.path.filename());
    }

    if (!PathExists(file.path) || !IsRegularFile(file.path)) {
      item.status = CollectStatus::Error;
      item.code = "not_found";
      item.reason = "source file no longer exists";
      continue;
    }

    if (!outputDirValid) {
      item.status = CollectStatus::Error;
      item.code = "output_dir_invalid";
      item.reason = "output directory does not exist";
      continue;
    }

    const NameOutcome outcome = ApplyRuleSet(file.path, options.rules, ordinal);
    if (!outcome.ok) {
      item.status = CollectStatus::Error;
      item.code = outcome.code.empty() ? "rule_failed" : outcome.code;
      item.reason = outcome.message;
      continue;
    }
    item.new_name = outcome.new_name;
    const FsPath relativePath = Utf8ToPath(item.relative_path);
    const FsPath targetParent = outputDir / relativePath.parent_path();
    const FsPath targetPath = targetParent / Utf8ToPath(item.new_name);
    item.target = PathToUtf8(targetPath);

    if (!outcome.changed &&
        NormalizePathKey(targetPath) == NormalizePathKey(file.path)) {
      item.status = CollectStatus::Skipped;
      item.code = "target_unchanged";
      item.reason = "source is already at the target path; nothing to do";
      continue;
    }

    const bool parentExists = PathExists(targetParent);
    if (!parentExists || !IsDirectory(targetParent)) {
      if (!parentExists && options.allow_missing_target_parents) {
        // The executor is responsible for creating the missing folders.
      } else {
        item.status = CollectStatus::Error;
        item.code = "target_parent_missing";
        item.reason = "target parent directory does not exist";
        continue;
      }
    }

    const std::string targetKey = NormalizePathKey(targetPath);
    const bool reserved =
        reservedTargets.find(targetKey) != reservedTargets.end();
    const bool targetTaken =
        PathExists(targetPath) ||
        (reserved && (policy == "suffix" || policy == "skip"));
    if (targetTaken) {
      if (policy == "skip") {
        item.status = CollectStatus::Skipped;
        item.code = "target_exists_skipped";
        item.reason = "target already exists; skipped by policy";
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
          if (!PathExists(candidatePath) &&
              reservedTargets.find(candidateKey) == reservedTargets.end()) {
            item.new_name = candidate;
            item.target = PathToUtf8(candidatePath);
            item.status = CollectStatus::Ready;
            item.code = "target_suffixed";
            item.reason = "target already exists; added a numeric suffix";
            reservedTargets.insert(candidateKey);
            resolved = true;
            break;
          }
        }
        if (resolved) {
          continue;
        }
        item.status = CollectStatus::Conflict;
        item.code = "target_exists";
        item.reason = "target already exists";
        continue;
      }
      if (policy == "replace") {
        item.replace_existing = true;
        item.status = CollectStatus::Ready;
        item.code = "target_exists_replace";
        item.reason = "target will be backed up and replaced";
        reservedTargets.insert(targetKey);
        continue;
      }
      item.status = CollectStatus::Conflict;
      item.code = "target_exists";
      item.reason = "target already exists";
      continue;
    }
    reservedTargets.insert(targetKey);
    item.status = CollectStatus::Ready;
    item.code = "ready";
    item.reason = "target path is available";
  }

  // Two ready items resolving to the same target are a conflict, exactly like
  // the planner's duplicate-target pass.
  std::unordered_map<std::string, std::vector<std::size_t>> buckets;
  for (std::size_t index = 0; index < items.size(); ++index) {
    if (items[index].status == CollectStatus::Ready &&
        !items[index].target.empty()) {
      buckets[LowerAscii(items[index].target)].push_back(index);
    }
  }
  for (const auto& entry : buckets) {
    if (entry.second.size() > 1) {
      for (const std::size_t index : entry.second) {
        items[index].status = CollectStatus::Conflict;
        items[index].code = "duplicate_target";
        items[index].reason = "multiple sources resolve to the same target";
      }
    }
  }

  FlattenSummary summary;
  summary.total = items.size();
  for (const FlattenItem& item : items) {
    switch (item.status) {
      case CollectStatus::Ready:
        ++summary.ready;
        break;
      case CollectStatus::Conflict:
        ++summary.conflict;
        break;
      case CollectStatus::Error:
        ++summary.error;
        break;
      case CollectStatus::Skipped:
        ++summary.skipped;
        break;
    }
    if (item.status == CollectStatus::Ready && item.replace_existing) {
      ++summary.replace;
    }
  }
  result.items = std::move(items);
  result.summary = summary;
  return result;
}

FlattenResult Flatten(const CollectResult& collected,
                      const FlattenOptions& options) {
  std::vector<std::string> sources;
  sources.reserve(collected.items.size());
  for (const CollectItem& item : collected.items) {
    if (item.is_latest && !item.source.empty()) {
      sources.push_back(item.source);
    }
  }
  return Flatten(sources, options);
}

}  // namespace rh
