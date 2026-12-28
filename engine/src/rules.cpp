#include "renamehub/rules.hpp"

#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr const char* kDefaultStripPattern = "^[0-9]+[-_ ]+";
constexpr const char* kDefaultStripSuffixPattern = "[-_ ][0-9]+$";
constexpr std::size_t kMaxRules = 64;
constexpr std::size_t kMaxPatternLength = 1024;
constexpr std::size_t kMaxTextLength = 512;
constexpr int kMaxNumberStart = 999999;
constexpr int kMaxNumberStep = 10000;
constexpr int kMaxNumberPadding = 12;

bool ValidateRegex(const std::string& pattern, std::string& message) {
  try {
    const std::regex compiled(pattern, std::regex::ECMAScript);
    (void)compiled;
    return true;
  } catch (const std::regex_error& error) {
    message = std::string("invalid regular expression: ") + error.what();
    return false;
  }
}

bool ReadStringField(const nlohmann::json& item, const char* key,
                     std::string& out, bool required, std::size_t max_length,
                     std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    if (required) {
      message = std::string("missing required field: ") + key;
      return false;
    }
    return true;
  }
  if (!item[key].is_string()) {
    message = std::string(key) + " must be a string";
    return false;
  }
  const std::string value = item[key].get<std::string>();
  if (required && value.empty()) {
    message = std::string(key) + " must not be empty";
    return false;
  }
  if (value.size() > max_length) {
    message = std::string(key) + " is too long";
    return false;
  }
  out = value;
  return true;
}

bool ReadEnumField(const nlohmann::json& item, const char* key,
                   const std::vector<std::string>& allowed,
                   const std::string& fallback, std::string& out,
                   std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_string()) {
    message = std::string(key) + " must be a string";
    return false;
  }
  const std::string value = item[key].get<std::string>();
  if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) {
    message = std::string(key) + " has unsupported value: " + value;
    return false;
  }
  out = value;
  return true;
}

bool ReadIntField(const nlohmann::json& item, const char* key, int minimum,
                  int maximum, int fallback, int& out, std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_number_integer() && !item[key].is_number_unsigned()) {
    message = std::string(key) + " must be an integer";
    return false;
  }
  const long long value = item[key].get<long long>();
  if (value < minimum || value > maximum) {
    message = std::string(key) + " is out of range";
    return false;
  }
  out = static_cast<int>(value);
  return true;
}

bool ReadBoolField(const nlohmann::json& item, const char* key, bool fallback,
                   bool& out, std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_boolean()) {
    message = std::string(key) + " must be a boolean";
    return false;
  }
  out = item[key].get<bool>();
  return true;
}

char LowerAscii(char value) {
  if (value >= 'A' && value <= 'Z') {
    return static_cast<char>(value - 'A' + 'a');
  }
  return value;
}

char UpperAscii(char value) {
  if (value >= 'a' && value <= 'z') {
    return static_cast<char>(value - 'a' + 'A');
  }
  return value;
}

bool IsAsciiAlpha(char value) {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool IsAsciiDigit(char value) { return value >= '0' && value <= '9'; }

bool IsAsciiAlnum(char value) {
  return IsAsciiAlpha(value) || IsAsciiDigit(value);
}

std::string LowerAsciiString(const std::string& input) {
  std::string result = input;
  std::transform(result.begin(), result.end(), result.begin(), LowerAscii);
  return result;
}

std::string ReplaceText(const std::string& input, const std::string& search,
                        const std::string& replacement, bool replace_all,
                        bool case_sensitive) {
  if (search.empty()) {
    return input;
  }
  const std::string haystack =
      case_sensitive ? input : LowerAsciiString(input);
  const std::string needle =
      case_sensitive ? search : LowerAsciiString(search);
  std::string output;
  output.reserve(input.size());
  std::size_t position = 0;
  while (true) {
    const std::size_t found = haystack.find(needle, position);
    if (found == std::string::npos) {
      output.append(input, position, std::string::npos);
      break;
    }
    output.append(input, position, found - position);
    output.append(replacement);
    position = found + needle.size();
    if (!replace_all) {
      output.append(input, position, std::string::npos);
      break;
    }
  }
  return output;
}

std::string ConvertCase(const std::string& input, const std::string& mode) {
  if (mode == "lower") {
    return LowerAsciiString(input);
  }
  if (mode == "upper") {
    std::string result = input;
    std::transform(result.begin(), result.end(), result.begin(), UpperAscii);
    return result;
  }
  if (mode == "capitalize") {
    std::string result = input;
    for (char& value : result) {
      if (IsAsciiAlpha(value)) {
        value = UpperAscii(value);
        break;
      }
      if (IsAsciiAlnum(value)) {
        break;
      }
    }
    return result;
  }
  // title: uppercase the first alphanumeric of every word, lowercase the rest.
  std::string result = input;
  bool new_word = true;
  for (char& value : result) {
    if (IsAsciiAlnum(value)) {
      value = new_word ? UpperAscii(value) : LowerAscii(value);
      new_word = false;
    } else {
      new_word = true;
    }
  }
  return result;
}

bool IsAsciiSpace(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' ||
         value == '\f' || value == '\v';
}

std::string TrimAscii(const std::string& input, const std::string& mode) {
  std::size_t begin = 0;
  std::size_t end = input.size();
  if (mode == "both" || mode == "start") {
    while (begin < end && IsAsciiSpace(input[begin])) {
      ++begin;
    }
  }
  if (mode == "both" || mode == "end") {
    while (end > begin && IsAsciiSpace(input[end - 1])) {
      --end;
    }
  }
  return input.substr(begin, end - begin);
}

std::string FormatNumber(int value, int padding) {
  std::string digits = std::to_string(value);
  if (padding > 0 && digits.size() < static_cast<std::size_t>(padding)) {
    digits.insert(0, static_cast<std::size_t>(padding) - digits.size(), '0');
  }
  return digits;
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
    std::string field_message;
    bool ok = true;
    if (op.type == "strip_prefix") {
      op.pattern = kDefaultStripPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripPattern;
      }
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
    } else if (op.type == "strip_suffix") {
      op.pattern = kDefaultStripSuffixPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripSuffixPattern;
      }
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
    } else if (op.type == "parent_name") {
      // No parameters.
    } else if (op.type == "find_replace") {
      ok = ReadStringField(item, "search", op.search, true, kMaxTextLength,
                           field_message);
      if (ok) {
        ok = ReadStringField(item, "replace", op.replace, false, kMaxTextLength,
                             field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "match", {"all", "first"}, "all", op.match,
                           field_message);
      }
      if (ok) {
        ok = ReadBoolField(item, "case_sensitive", true, op.case_sensitive,
                           field_message);
      }
    } else if (op.type == "regex_replace") {
      ok = ReadStringField(item, "pattern", op.pattern, true, kMaxPatternLength,
                           field_message);
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "replacement", op.replacement, false,
                             kMaxPatternLength, field_message);
      }
    } else if (op.type == "case") {
      ok = ReadEnumField(item, "mode", {"lower", "upper", "title", "capitalize"},
                         "lower", op.mode, field_message);
    } else if (op.type == "add_prefix" || op.type == "add_suffix") {
      ok = ReadStringField(item, "text", op.text, true, 256, field_message);
    } else if (op.type == "trim") {
      ok = ReadEnumField(item, "mode", {"both", "start", "end"}, "both",
                         op.mode, field_message);
    } else if (op.type == "numbering") {
      ok = ReadIntField(item, "start", 0, kMaxNumberStart, 1, op.start,
                        field_message);
      if (ok) {
        ok = ReadIntField(item, "step", 1, kMaxNumberStep, 1, op.step,
                          field_message);
      }
      if (ok) {
        ok = ReadIntField(item, "padding", 0, kMaxNumberPadding, 0, op.padding,
                          field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "separator", op.separator, false, 16,
                             field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix"}, "prefix",
                           op.position, field_message);
      }
    } else {
      ok = false;
      field_message = "unsupported rule type: " + op.type;
    }
    if (!ok) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + ": " + field_message;
      return false;
    }
    out.ops.push_back(std::move(op));
  }
  return true;
}

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, std::size_t item_index) {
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
    } else if (op.type == "strip_suffix") {
      const std::string pattern = op.pattern.empty()
                                      ? std::string(kDefaultStripSuffixPattern)
                                      : op.pattern;
      try {
        const std::regex expression(pattern, std::regex::ECMAScript);
        std::smatch match;
        if (std::regex_search(stem, match, expression) &&
            static_cast<std::size_t>(match.position() + match.length()) ==
                stem.size()) {
          stem.erase(match.position());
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
    } else if (op.type == "find_replace") {
      stem = ReplaceText(stem, op.search, op.replace, op.match != "first",
                         op.case_sensitive);
    } else if (op.type == "regex_replace") {
      try {
        const std::regex expression(op.pattern, std::regex::ECMAScript);
        stem = std::regex_replace(stem, expression, op.replacement);
      } catch (const std::regex_error& error) {
        outcome.code = "invalid_rule";
        outcome.message = error.what();
        return outcome;
      }
    } else if (op.type == "case") {
      stem = ConvertCase(stem, op.mode.empty() ? "lower" : op.mode);
    } else if (op.type == "add_prefix") {
      stem = op.text + stem;
    } else if (op.type == "add_suffix") {
      stem = stem + op.text;
    } else if (op.type == "trim") {
      stem = TrimAscii(stem, op.mode.empty() ? "both" : op.mode);
    } else if (op.type == "numbering") {
      const int number = op.start + op.step * static_cast<int>(item_index);
      const std::string digits = FormatNumber(number, op.padding);
      if (op.position == "suffix") {
        stem = stem + op.separator + digits;
      } else {
        stem = digits + op.separator + stem;
      }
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
