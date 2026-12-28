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
};

struct Plan {
  std::vector<PlanItem> items;
  PlanSummary summary;
};

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules);

}  // namespace rh
