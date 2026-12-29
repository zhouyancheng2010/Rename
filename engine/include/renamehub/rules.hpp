#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace rh {

struct RuleOp {
  std::string type;
  std::string pattern;
  std::string replacement;
  std::string search;
  std::string replace;
  std::string match = "all";
  bool case_sensitive = true;
  std::string mode;
  std::string text;
  std::string format;
  int start = 1;
  int step = 1;
  int padding = 0;
  std::string separator = "-";
  std::string position = "prefix";
  std::vector<std::pair<std::string, std::string>> name_map;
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

// item_index is the zero-based position of the source in the current batch and
// is used by the numbering rule. The default keeps single-file callers simple.
NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, std::size_t item_index = 0);

}  // namespace rh
