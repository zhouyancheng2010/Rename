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
};

// Where the renamed items should end up. "inplace" keeps the existing
// rename-in-place behaviour; "move" renames and moves into dir; "copy"
// leaves the source untouched and writes the renamed copy into dir.
struct OutputOptions {
  std::string mode = "inplace";
  std::string dir;
};

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules,
               const Filters& filters = {}, bool allow_directories = false,
               const OutputOptions& output = {}, bool allow_files = true);

}  // namespace rh
