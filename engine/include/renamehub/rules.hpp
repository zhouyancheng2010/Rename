#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace rh {

struct RuleOp {
  std::string type;
  std::string pattern;
};

struct RuleSet {
  std::vector<RuleOp> ops;
};

bool ParseRuleSet(const nlohmann::json& rules, RuleSet& out,
                  std::string& code, std::string& message);

struct NameOutcome {
  bool ok = false;
  bool changed = false;
  std::string new_name;
  std::string code;
  std::string message;
};

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules);

}  // namespace rh
