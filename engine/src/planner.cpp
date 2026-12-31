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

// Defined later in this file; forward-declared so the SEL-003 helpers below
// can reuse the same path normalization and containment checks.
std::string FoldComponentKey(const std::string& value);
std::string NormalizePathKey(const FsPath& path);
bool IsInsideDirectory(const FsPath& candidate, const FsPath& parent);

constexpr int kMaxFilterDepth = 512;
constexpr std::size_t kMaxExcludeDirPatterns = 64;
constexpr std::size_t kMaxExcludeDirPatternLength = 256;

std::string TrimFilterPattern(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end &&
         (value[begin] == ' ' || value[begin] == '\t' ||
          value[begin] == '\r' || value[begin] == '\n')) {
    ++begin;
  }
  while (end > begin &&
         (value[end - 1] == ' ' || value[end - 1] == '\t' ||
          value[end - 1] == '\r' || value[end - 1] == '\n')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

// Splits a normalized path into the components strictly below rootKey.
// Returns false when pathKey is not inside rootKey; pathKey == rootKey yields
// an empty component list and true.
bool RelativeComponents(const std::string& pathKey, const std::string& rootKey,
                        std::vector<std::string>& components) {
  components.clear();
  if (rootKey.empty()) {
    return false;
  }
  if (pathKey == rootKey) {
    return true;
  }
  if (pathKey.size() <= rootKey.size() ||
      pathKey.compare(0, rootKey.size(), rootKey) != 0) {
    return false;
  }
  std::size_t offset = rootKey.size();
  if (rootKey.back() != '\\') {
    if (pathKey[offset] != '\\') {
      return false;
    }
    ++offset;
  }
  std::size_t start = offset;
  for (std::size_t index = offset; index <= pathKey.size(); ++index) {
    if (index == pathKey.size() || pathKey[index] == '\\') {
      if (index > start) {
        components.push_back(pathKey.substr(start, index - start));
      }
      start = index + 1;
    }
  }
  return true;
}

std::vector<std::string> SplitRelativeComponents(const std::string& relative) {
  std::vector<std::string> components;
  std::size_t start = 0;
  for (std::size_t index = 0; index <= relative.size(); ++index) {
    if (index == relative.size() || relative[index] == '/' ||
        relative[index] == '\\') {
      if (index > start) {
        components.push_back(relative.substr(start, index - start));
      }
      start = index + 1;
    }
  }
  return components;
}

struct AdvancedFilterDecision {
  bool keep = true;
  const char* code = nullptr;
};

// Applies exclude_dirs/max_depth to one source. `commonRoot` is the root
// derived from the batch (or empty when the sources share no common root).
// When filters.base_dir is set, sources outside it are left untouched.
AdvancedFilterDecision EvaluateAdvancedFilters(
    const std::string& source, bool isDirectory, const std::string& commonRoot,
    const Filters& filters) {
  AdvancedFilterDecision decision;
  if (filters.max_depth < 0 && filters.exclude_dirs.empty()) {
    return decision;
  }
  if (source.empty() || !IsAbsoluteUtf8(source)) {
    return decision;
  }
  std::string root;
  if (!filters.base_dir.empty()) {
    root = PathToUtf8(Utf8ToPath(filters.base_dir).lexically_normal());
    if (!IsInsideDirectory(Utf8ToPath(source), Utf8ToPath(root))) {
      return decision;
    }
  } else if (!commonRoot.empty()) {
    root = commonRoot;
  } else {
    // Sources span drives / roots: fall back to each source's drive root so
    // exclude_dirs still prunes directory names and max_depth stays defined.
    root = PathToUtf8(Utf8ToPath(source).root_path());
  }
  const std::string relativeDir =
      RelativeDirectoryPath(source, root, isDirectory);
  if (ExcludedByDirPatterns(relativeDir, filters.exclude_dirs)) {
    decision.keep = false;
    decision.code = "excluded_dir";
    return decision;
  }
  if (filters.max_depth >= 0 &&
      ComputeRelativeDepth(source, root) > filters.max_depth) {
    decision.keep = false;
    decision.code = "depth_exceeded";
    return decision;
  }
  return decision;
}

FilterMatch MatchesFilters(const FsPath& source, const std::string& name,
                           bool isDirectory, const FileIdentity& identity,
                           const Filters& filters, const std::string& commonRoot,
                           std::string& errorCode, std::string& errorMessage,
                           std::string* skipCode = nullptr) {
  errorCode.clear();
  errorMessage.clear();
  if (skipCode != nullptr) {
    skipCode->clear();
  }
  const AdvancedFilterDecision advanced = EvaluateAdvancedFilters(
      PathToUtf8(source), isDirectory, commonRoot, filters);
  if (!advanced.keep) {
    if (skipCode != nullptr) {
      *skipCode = advanced.code != nullptr ? advanced.code : "filtered_out";
    }
    return FilterMatch::NotMatched;
  }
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

// ---------------------------------------------------------------------------
// SEL-007: protected system locations.
//
// Selecting paths under a drive root, the Windows directory, Program
// Files/ProgramData, the user profile root or AppData is allowed (the user
// may have an explicit reason) but the plan carries a non-blocking
// protected_path_warning so the UI can show a prominent notice. The OS temp
// directory (and anything below it) is deliberately excluded from the
// AppData/user-profile categories because it is scratch space used by tests
// and normal applications; Windows\Temp is still inside the Windows directory
// and therefore still warns.
// ---------------------------------------------------------------------------

struct ProtectedPaths {
  std::vector<std::string> tempKeys;
  // (normalized directory key, category label)
  std::vector<std::pair<std::string, std::string>> dirs;
  std::string usersRootKey;
};

const ProtectedPaths& GetProtectedPaths() {
  static const ProtectedPaths paths = [] {
    ProtectedPaths result;
    const auto addDir = [&result](const char* env_name, const char* fallback,
                                  const char* label) {
      std::string value = GetEnvUtf8(env_name);
      if (value.empty() && fallback != nullptr) {
        value = fallback;
      }
      if (value.empty()) {
        return;
      }
      const std::string key = NormalizePathKey(Utf8ToPath(value));
      if (key.empty()) {
        return;
      }
      for (const auto& entry : result.dirs) {
        if (entry.first == key) {
          return;
        }
      }
      result.dirs.emplace_back(key, label);
    };
    addDir("SystemRoot", "C:\\Windows", "Windows directory");
    addDir("windir", nullptr, "Windows directory");
    addDir("ProgramFiles", "C:\\Program Files", "Program Files");
    addDir("ProgramFiles(x86)", "C:\\Program Files (x86)",
           "Program Files (x86)");
    addDir("ProgramW6432", nullptr, "Program Files");
    addDir("ProgramData", "C:\\ProgramData", "ProgramData");
    const std::string profile = GetEnvUtf8("USERPROFILE");
    if (!profile.empty()) {
      const FsPath profilePath = Utf8ToPath(profile);
      result.usersRootKey = NormalizePathKey(profilePath.parent_path());
      addDir("APPDATA", nullptr, "user AppData configuration");
      addDir("LOCALAPPDATA", nullptr, "user AppData configuration");
      const std::string appData =
          PathToUtf8(profilePath / L"AppData");
      const std::string appDataKey =
          NormalizePathKey(Utf8ToPath(appData));
      bool known = false;
      for (const auto& entry : result.dirs) {
        if (entry.first == appDataKey) {
          known = true;
          break;
        }
      }
      if (!known && !appDataKey.empty()) {
        result.dirs.emplace_back(appDataKey, "user AppData configuration");
      }
    } else {
      result.usersRootKey = NormalizePathKey(Utf8ToPath("C:\\Users"));
      addDir("APPDATA", nullptr, "user AppData configuration");
      addDir("LOCALAPPDATA", nullptr, "user AppData configuration");
    }
    for (const char* name : {"TEMP", "TMP"}) {
      const std::string value = GetEnvUtf8(name);
      if (!value.empty()) {
        result.tempKeys.push_back(NormalizePathKey(Utf8ToPath(value)));
      }
    }
    // System volume / recovery locations.
    addDir("SystemDrive", nullptr, "drive root");
    for (const char* fixed : {"C:\\System Volume Information",
                              "C:\\$Recycle.Bin", "C:\\Recovery"}) {
      const std::string key = NormalizePathKey(Utf8ToPath(fixed));
      bool known = false;
      for (const auto& entry : result.dirs) {
        if (entry.first == key) {
          known = true;
          break;
        }
      }
      if (!known) {
        result.dirs.emplace_back(key, "system volume");
      }
    }
    return result;
  }();
  return paths;
}

// Returns the protected category label for a source path, or "" when the path
// is ordinary. `isTemp` is set when the path is inside %TEMP%/%TMP%.
std::string ClassifyProtectedPath(const std::string& source, bool& isTemp) {
  isTemp = false;
  if (source.empty() || !IsAbsoluteUtf8(source)) {
    return {};
  }
  const ProtectedPaths& paths = GetProtectedPaths();
  const FsPath sourcePath = Utf8ToPath(source);
  const std::string key = NormalizePathKey(sourcePath);
  if (key.empty()) {
    return {};
  }
  for (const std::string& temp : paths.tempKeys) {
    if (!temp.empty() &&
        IsInsideDirectory(sourcePath, Utf8ToPath(temp))) {
      isTemp = true;
      break;
    }
  }
  // Any drive root (C:\, D:\, ...).
  if (key.size() == 3 && key[1] == ':' && key[2] == '\\') {
    return "drive root";
  }
  for (const auto& [dirKey, label] : paths.dirs) {
    if (dirKey.empty() || label == "drive root") {
      continue;
    }
    if (label == "user AppData configuration" && isTemp) {
      continue;
    }
    if (IsInsideDirectory(sourcePath, Utf8ToPath(dirKey))) {
      return label;
    }
  }
  if (!isTemp && !paths.usersRootKey.empty()) {
    const std::string usersKey = paths.usersRootKey;
    if (key == usersKey) {
      return "user profiles root";
    }
    if (IsInsideDirectory(sourcePath, Utf8ToPath(usersKey))) {
      std::vector<std::string> components;
      if (RelativeComponents(key, usersKey, components) &&
          components.size() == 1 && IsDirectory(sourcePath)) {
        return "user profile directory";
      }
    }
  }
  return {};
}

void CollectProtectedWarnings(const std::vector<std::string>& sources,
                              Plan& plan) {
  struct Bucket {
    std::string label;
    std::vector<std::string> paths;
  };
  std::vector<Bucket> buckets;
  for (const std::string& source : sources) {
    bool isTemp = false;
    const std::string label = ClassifyProtectedPath(source, isTemp);
    if (label.empty()) {
      continue;
    }
    auto iterator = std::find_if(
        buckets.begin(), buckets.end(),
        [&label](const Bucket& bucket) { return bucket.label == label; });
    if (iterator == buckets.end()) {
      buckets.push_back(Bucket{label, {}});
      iterator = buckets.end() - 1;
    }
    if (iterator->paths.size() < 50 &&
        std::find(iterator->paths.begin(), iterator->paths.end(), source) ==
            iterator->paths.end()) {
      iterator->paths.push_back(source);
    }
  }
  for (Bucket& bucket : buckets) {
    PlanWarning warning;
    warning.code = "protected_path_warning";
    warning.message =
        "selected paths include a protected system location: " + bucket.label;
    warning.paths = std::move(bucket.paths);
    plan.warnings.push_back(std::move(warning));
  }
}

}  // namespace

int ComputeRelativeDepth(const std::string& path, const std::string& root) {
  if (path.empty() || root.empty() || !IsAbsoluteUtf8(path)) {
    return 0;
  }
  std::vector<std::string> components;
  if (!RelativeComponents(NormalizePathKey(Utf8ToPath(path)),
                          NormalizePathKey(Utf8ToPath(root)), components)) {
    return 0;
  }
  if (components.empty()) {
    return 0;
  }
  return static_cast<int>(components.size() - 1);
}

std::string RelativeDirectoryPath(const std::string& path,
                                  const std::string& root, bool is_directory) {
  if (path.empty() || root.empty() || !IsAbsoluteUtf8(path)) {
    return {};
  }
  std::vector<std::string> components;
  if (!RelativeComponents(NormalizePathKey(Utf8ToPath(path)),
                          NormalizePathKey(Utf8ToPath(root)), components)) {
    return {};
  }
  if (components.empty()) {
    return {};
  }
  std::size_t count = components.size();
  if (!is_directory) {
    --count;
  }
  std::string result;
  for (std::size_t index = 0; index < count; ++index) {
    if (index > 0) {
      result += '/';
    }
    result += components[index];
  }
  return result;
}

bool ExcludedByDirPatterns(const std::string& relative_dir,
                           const std::vector<std::string>& exclude_dirs) {
  if (relative_dir.empty() || exclude_dirs.empty()) {
    return false;
  }
  const std::vector<std::string> rawComponents =
      SplitRelativeComponents(relative_dir);
  if (rawComponents.empty()) {
    return false;
  }
  std::vector<std::string> components;
  components.reserve(rawComponents.size());
  for (const std::string& component : rawComponents) {
    components.push_back(FoldComponentKey(component));
  }
  for (const std::string& raw : exclude_dirs) {
    const std::string trimmed = TrimFilterPattern(raw);
    if (trimmed.empty()) {
      continue;
    }
    std::string pattern = FoldComponentKey(trimmed);
    const bool pathPattern = pattern.find('/') != std::string::npos ||
                             pattern.find('\\') != std::string::npos;
    if (pathPattern) {
      for (char& ch : pattern) {
        if (ch == '\\') {
          ch = '/';
        }
      }
      std::string prefix;
      for (std::size_t index = 0; index < components.size(); ++index) {
        if (index > 0) {
          prefix += '/';
        }
        prefix += components[index];
        if (GlobMatch(pattern, prefix)) {
          return true;
        }
      }
    } else {
      for (const std::string& component : components) {
        if (GlobMatch(pattern, component)) {
          return true;
        }
      }
    }
  }
  return false;
}

std::string DeriveFilterRoot(const std::vector<std::string>& sources) {
  std::string root;
  bool haveRoot = false;
  for (const std::string& source : sources) {
    if (source.empty() || !IsAbsoluteUtf8(source)) {
      continue;
    }
    FsPath parent = Utf8ToPath(source).parent_path();
    if (parent.empty()) {
      continue;
    }
    if (!haveRoot) {
      root = PathToUtf8(parent.lexically_normal());
      haveRoot = true;
      continue;
    }
    while (!root.empty() &&
           !IsInsideDirectory(parent, Utf8ToPath(root))) {
      const FsPath rootPath = Utf8ToPath(root);
      const FsPath parentRoot = rootPath.parent_path();
      if (parentRoot.empty() || parentRoot == rootPath) {
        return {};
      }
      root = PathToUtf8(parentRoot);
    }
    if (root.empty()) {
      return {};
    }
  }
  if (!haveRoot) {
    return {};
  }
  return PathToUtf8(Utf8ToPath(root).lexically_normal());
}

std::vector<bool> ApplyAdvancedFilters(const std::vector<std::string>& sources,
                                       const Filters& filters) {
  std::vector<bool> keep(sources.size(), true);
  if (filters.max_depth < 0 && filters.exclude_dirs.empty()) {
    return keep;
  }
  const std::string commonRoot =
      filters.base_dir.empty() ? DeriveFilterRoot(sources) : std::string();
  for (std::size_t index = 0; index < sources.size(); ++index) {
    if (sources[index].empty()) {
      continue;
    }
    const bool isDirectory = IsDirectory(Utf8ToPath(sources[index]));
    keep[index] =
        EvaluateAdvancedFilters(sources[index], isDirectory, commonRoot,
                                filters)
            .keep;
  }
  return keep;
}

bool ParseAdvancedFilters(const nlohmann::json& filters_json, Filters& filters,
                          std::string& message) {
  message.clear();
  if (!filters_json.is_object()) {
    message = "filters must be an object";
    return false;
  }
  if (filters_json.contains("max_depth") &&
      !filters_json["max_depth"].is_null()) {
    const auto& value = filters_json["max_depth"];
    if (!value.is_number_integer() && !value.is_number_unsigned()) {
      message = "max_depth must be an integer";
      return false;
    }
    const long long depth = value.get<long long>();
    if (depth < 0 || depth > kMaxFilterDepth) {
      message = "max_depth must be between 0 and 512";
      return false;
    }
    filters.max_depth = static_cast<int>(depth);
  }
  if (filters_json.contains("exclude_dirs") &&
      !filters_json["exclude_dirs"].is_null()) {
    std::vector<std::string> patterns;
    const auto append = [&patterns](const std::string& value) {
      std::size_t start = 0;
      for (std::size_t index = 0; index <= value.size(); ++index) {
        const bool separator =
            index == value.size() || value[index] == ';' || value[index] == ',' ||
            value[index] == '\n' || value[index] == '\r';
        if (!separator) {
          continue;
        }
        const std::string pattern =
            TrimFilterPattern(value.substr(start, index - start));
        if (!pattern.empty()) {
          patterns.push_back(pattern);
        }
        start = index + 1;
      }
    };
    const auto& value = filters_json["exclude_dirs"];
    if (value.is_string()) {
      append(value.get<std::string>());
    } else if (value.is_array()) {
      for (const auto& entry : value) {
        if (!entry.is_string()) {
          message = "exclude_dirs patterns must be strings";
          return false;
        }
        append(entry.get<std::string>());
      }
    } else {
      message = "exclude_dirs must be a string or an array of strings";
      return false;
    }
    if (patterns.size() > kMaxExcludeDirPatterns) {
      message = "exclude_dirs has too many patterns";
      return false;
    }
    for (const std::string& pattern : patterns) {
      if (pattern.size() > kMaxExcludeDirPatternLength) {
        message = "exclude_dirs pattern is too long";
        return false;
      }
    }
    filters.exclude_dirs = std::move(patterns);
  }
  if (filters_json.contains("base_dir") &&
      !filters_json["base_dir"].is_null()) {
    const auto& value = filters_json["base_dir"];
    if (!value.is_string()) {
      message = "base_dir must be a string";
      return false;
    }
    const std::string base = TrimFilterPattern(value.get<std::string>());
    if (!base.empty() && !IsAbsoluteUtf8(base)) {
      message = "base_dir must be an absolute path";
      return false;
    }
    filters.base_dir = base;
  }
  return true;
}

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
               const NameOverrides& overrides, std::size_t start_index) {
  Plan plan;
  plan.items.reserve(sources.size());
  // SEL-007: warn (never block) when any selected source sits in a protected
  // system location. Computed up front so it is independent of item states.
  CollectProtectedWarnings(sources, plan);
  // SEL-003: source root for max_depth/exclude_dirs. Explicit base_dir wins;
  // otherwise the deepest common ancestor of the sources' parent directories.
  const std::string filterRoot =
      filters.base_dir.empty() ? DeriveFilterRoot(sources) : std::string();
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
    item.index = start_index + index;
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
    std::string filterSkipCode;
    const FilterMatch filterMatch =
        MatchesFilters(sourcePath, item.old_name, isDirectory, *identity,
                       filters, filterRoot, filterCode, filterMessage,
                       &filterSkipCode);
    if (filterMatch == FilterMatch::Error) {
      item.state = PlanState::Error;
      item.code = filterCode.empty() ? "invalid_filters" : filterCode;
      item.message = filterMessage;
      plan.items.push_back(std::move(item));
      continue;
    }
    if (filterMatch == FilterMatch::NotMatched) {
      item.state = PlanState::Skipped;
      if (filterSkipCode == "excluded_dir") {
        item.code = "excluded_dir";
        item.message = "directory is excluded by exclude_dirs";
      } else if (filterSkipCode == "depth_exceeded") {
        item.code = "depth_exceeded";
        item.message = "path is deeper than max_depth";
      } else {
        item.code = "filtered_out";
        item.message = "file did not match the include/exclude filters";
      }
      item.new_name = item.old_name;
      plan.items.push_back(std::move(item));
      continue;
    }

    const NameOutcome outcome =
        ApplyRuleSet(sourcePath, rules, start_index + index);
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
