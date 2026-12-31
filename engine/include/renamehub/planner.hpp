#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "renamehub/filesystem.hpp"
#include "renamehub/rules.hpp"

namespace rh {

enum class PlanState {
  Ready,
  Conflict,
  Error,
  Unchanged,
  Skipped,
};

const char* PlanStateName(PlanState state);

struct PlanItem {
  std::size_t index = 0;
  std::string source;
  std::string target;
  std::string old_name;
  std::string new_name;
  PlanState state = PlanState::Error;
  std::string code;
  std::string message;
  FileIdentity identity;
  bool has_identity = false;
  bool replace_existing = false;
};

struct PlanSummary {
  std::size_t ready = 0;
  std::size_t conflict = 0;
  std::size_t error = 0;
  std::size_t unchanged = 0;
  std::size_t skipped = 0;
};

// SEL-007: non-blocking warning attached to a plan (for example
// protected_path_warning when a source lies in a system, program or user
// configuration location). Warnings never change item states or block
// execution.
struct PlanWarning {
  std::string code;
  std::string message;
  std::vector<std::string> paths;
};

struct Plan {
  std::vector<PlanItem> items;
  PlanSummary summary;
  // SEL-007: non-blocking warnings. Callers that do not inspect them keep
  // their earlier behaviour.
  std::vector<PlanWarning> warnings;
};

struct Filters {
  std::vector<std::string> include;
  std::vector<std::string> exclude;
  std::vector<std::string> include_regex;
  std::vector<std::string> exclude_regex;
  std::vector<std::string> extensions;
  std::uint64_t min_size = 0;
  std::uint64_t max_size = 0;
  std::int64_t modified_after = 0;   // unix seconds, 0 = unset
  std::int64_t modified_before = 0;  // unix seconds, 0 = unset
  bool only_readonly = false;
  bool only_hidden = false;
  // SEL-003 depth / excluded-directory filters. Defaults keep every earlier
  // request unchanged.
  //
  // max_depth: maximum nesting depth relative to the source root. 0 means
  //   "only entries directly inside the root" (no subdirectories); 1 also
  //   includes the direct contents of subdirectories, and so on. -1 = unset.
  // exclude_dirs: directory names or glob patterns (case-insensitive, '*' and
  //   '?' supported). A pattern without a path separator matches any directory
  //   component below the root; a pattern containing '/' or '\' matches the
  //   relative directory path (and its prefixes) as well. Excluded directories
  //   and everything below them are filtered out, and recursive scans do not
  //   descend into them. The source root itself is never excluded.
  // base_dir: optional absolute source root for max_depth/exclude_dirs. When
  //   empty, the root is the deepest common ancestor of the sources' parent
  //   directories. Sources outside base_dir are not filtered.
  int max_depth = -1;
  std::vector<std::string> exclude_dirs;
  std::string base_dir;
};

// Where the renamed items should end up. "inplace" keeps the existing
// rename-in-place behaviour; "move" renames and moves into dir; "copy"
// leaves the source untouched and writes the renamed copy into dir.
struct OutputOptions {
  std::string mode = "inplace";
  std::string dir;
  bool verify_hash = false;
};

struct ConflictOptions {
  std::string policy = "fail";  // fail | skip | suffix | replace
  std::string backup_dir;
};

using NameOverrides = std::vector<std::pair<std::string, std::string>>;

// SEL-003 helpers shared by planner, Hub scan and Extract so preview, execute
// and extraction agree on depth/excluded-directory semantics.
//
// Paths are UTF-8. `root` is the source root (absolute). Relative directory
// paths use '/' separators.
// ComputeRelativeDepth: number of directory components below root; an entry
// directly inside the root has depth 0, the root itself 0, and a path outside
// root 0.
int ComputeRelativeDepth(const std::string& path, const std::string& root);
// Relative directory path of an entry below root: for files the directory
// containing them, for directories the directory itself. Empty when the entry
// is the root or outside root.
std::string RelativeDirectoryPath(const std::string& path,
                                  const std::string& root, bool is_directory);
// True when any directory component (or, for path patterns, a prefix) of
// relative_dir matches one of exclude_dirs.
bool ExcludedByDirPatterns(const std::string& relative_dir,
                           const std::vector<std::string>& exclude_dirs);
// Derives the source root used when Filters::base_dir is empty: the deepest
// common ancestor of the sources' parent directories. Returns "" when the
// sources share no common root (e.g. different drives).
std::string DeriveFilterRoot(const std::vector<std::string>& sources);
// Applies exclude_dirs/max_depth to a source list (used by /extract). Returns
// one keep flag per source. Directory sources are detected via IsDirectory.
std::vector<bool> ApplyAdvancedFilters(const std::vector<std::string>& sources,
                                       const Filters& filters);
// Parses max_depth, exclude_dirs and base_dir from a filters JSON object.
// Other keys are ignored, so this can be layered on top of the existing Hub
// filter parser. Returns false with a readable message on invalid values.
bool ParseAdvancedFilters(const nlohmann::json& filters_json, Filters& filters,
                          std::string& message);

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules,
               const Filters& filters = {}, bool allow_directories = false,
               const OutputOptions& output = {}, bool allow_files = true,
               const ConflictOptions& conflict = {},
               const NameOverrides& overrides = {},
               std::size_t start_index = 0);
// start_index offsets PlanItem::index and the rule item_index (numbering,
// random/UUID seeds, name-list and script context) so a paged preview window
// plans exactly like the same slice of a full-batch plan. The default 0 keeps
// every existing caller unchanged.

}  // namespace rh
