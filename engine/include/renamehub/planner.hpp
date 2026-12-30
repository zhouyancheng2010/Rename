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

struct Plan {
  std::vector<PlanItem> items;
  PlanSummary summary;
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

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules,
               const Filters& filters = {}, bool allow_directories = false,
               const OutputOptions& output = {}, bool allow_files = true,
               const ConflictOptions& conflict = {},
               const NameOverrides& overrides = {});

}  // namespace rh
