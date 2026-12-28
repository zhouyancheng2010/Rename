#include "renamehub/rules.hpp"

#include <regex>
#include <string>

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr const char* kDefaultStripPattern = "^[0-9]+[-_ ]+";
constexpr std::size_t kMaxRules = 64;
constexpr std::size_t kMaxPatternLength = 1024;

bool ValidateStripPattern(const std::string& pattern, std::string& message) {
  try {
    std::regex compiled(pattern);
    (void)compiled;
    return true;
  } catch (const std::regex_error& error) {
    message = std::string("invalid regular expression: ") + error.what();
    return false;
  }
}

}  // namespace

bool ParseRuleSet(const nlohmann::json& rules, RuleSet& out,
                  std::string& code, std::string& message) {
  out.ops.clear();
  code.clear();
  message.clear();
  if (!rules.is_array()) {
    code = "invalid_rules";
    message = "rules must be an array";
    return false;
  }
  if (rules.size() > kMaxRules) {
    code = "invalid_rules";
    message = "too many rules";
    return false;
  }
  for (std::size_t index = 0; index < rules.size(); ++index) {
    const auto& item = rules[index];
    if (!item.is_object()) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + " must be an object";
      return false;
    }
    if (!item.contains("type") || !item["type"].is_string()) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + " is missing type";
      return false;
    }
    RuleOp op;
    op.type = item["type"].get<std::string>();
    if (op.type == "strip_prefix") {
      if (item.contains("pattern")) {
        if (!item["pattern"].is_string()) {
          code = "invalid_rules";
          message = "strip_prefix.pattern must be a string";
          return false;
        }
        op.pattern = item["pattern"].get<std::string>();
      }
      if (op.pattern.empty()) {
        op.pattern = kDefaultStripPattern;
      }
      if (op.pattern.size() > kMaxPatternLength) {
        code = "invalid_rules";
        message = "strip_prefix.pattern is too long";
        return false;
      }
      if (!ValidateStripPattern(op.pattern, message)) {
        code = "invalid_rules";
        return false;
      }
    } else if (op.type == "parent_name") {
      op.pattern.clear();
    } else {
      code = "invalid_rules";
      message = "unsupported rule type: " + op.type;
      return false;
    }
    out.ops.push_back(std::move(op));
  }
  return true;
}

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules) {
  NameOutcome outcome;
  if (source.empty()) {
    outcome.code = "source_invalid";
    outcome.message = "source path is empty";
    return outcome;
  }
  const std::filesystem::path filename = source.filename();
  if (filename.empty()) {
    outcome.code = "source_invalid";
    outcome.message = "source has no file name";
    return outcome;
  }
  const std::string oldName = PathToUtf8(filename);
  std::string stem = PathToUtf8(filename.stem());
  const std::string extension = PathToUtf8(filename.extension());
  for (const RuleOp& op : rules.ops) {
    if (op.type == "strip_prefix") {
      const std::string pattern =
          op.pattern.empty() ? std::string(kDefaultStripPattern) : op.pattern;
      try {
        const std::regex expression(pattern, std::regex::ECMAScript);
        std::smatch match;
        if (std::regex_search(stem, match, expression,
                              std::regex_constants::match_continuous)) {
          stem.erase(0, match.length());
        }
      } catch (const std::regex_error& error) {
        outcome.code = "invalid_rule";
        outcome.message = error.what();
        return outcome;
      }
    } else if (op.type == "parent_name") {
      const std::filesystem::path parent = source.parent_path().filename();
      if (parent.empty()) {
        outcome.code = "parent_name_unavailable";
        outcome.message = "source parent folder has no usable name";
        return outcome;
      }
      stem = PathToUtf8(parent);
    } else {
      outcome.code = "unsupported_rule";
      outcome.message = "unsupported rule type: " + op.type;
      return outcome;
    }
  }
  const std::string newName = stem + extension;
  if (newName == oldName) {
    outcome.ok = true;
    outcome.new_name = newName;
    outcome.changed = false;
    return outcome;
  }
  std::string reason;
  if (!ValidateFileNameUtf8(newName, reason)) {
    outcome.code = "invalid_target_name";
    outcome.message = reason;
    return outcome;
  }
  outcome.ok = true;
  outcome.new_name = newName;
  outcome.changed = true;
  return outcome;
}

}  // namespace rh
