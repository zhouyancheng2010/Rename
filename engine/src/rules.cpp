#include "renamehub/rules.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <optional>
#include <regex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr const char* kDefaultStripPattern = "^[0-9]+[-_ ]+";
constexpr const char* kDefaultStripSuffixPattern = "[-_ ][0-9]+$";
constexpr const char* kDefaultDateFormat = "yyyyMMdd";
constexpr std::size_t kMaxRules = 64;
constexpr std::size_t kMaxPatternLength = 1024;
constexpr std::size_t kMaxTextLength = 512;
constexpr std::size_t kMaxTemplateLength = 512;
constexpr std::size_t kMaxDateFormatLength = 64;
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

std::string TwoDigits(int value) {
  char buffer[8];
  std::snprintf(buffer, sizeof(buffer), "%02d", value);
  return std::string(buffer);
}

std::string FourDigits(int value) {
  char buffer[12];
  std::snprintf(buffer, sizeof(buffer), "%04d", value);
  return std::string(buffer);
}

std::string FormatDateTime(const std::tm& time, const std::string& format) {
  std::string output;
  output.reserve(format.size() + 8);
  for (std::size_t index = 0; index < format.size();) {
    if (format.compare(index, 4, "yyyy") == 0) {
      output += FourDigits(time.tm_year + 1900);
      index += 4;
    } else if (format.compare(index, 2, "yy") == 0) {
      output += TwoDigits((time.tm_year + 1900) % 100);
      index += 2;
    } else if (format.compare(index, 2, "MM") == 0) {
      output += TwoDigits(time.tm_mon + 1);
      index += 2;
    } else if (format.compare(index, 2, "dd") == 0) {
      output += TwoDigits(time.tm_mday);
      index += 2;
    } else if (format.compare(index, 2, "HH") == 0) {
      output += TwoDigits(time.tm_hour);
      index += 2;
    } else if (format.compare(index, 2, "mm") == 0) {
      output += TwoDigits(time.tm_min);
      index += 2;
    } else if (format.compare(index, 2, "ss") == 0) {
      output += TwoDigits(time.tm_sec);
      index += 2;
    } else {
      output += format[index];
      ++index;
    }
  }
  return output;
}

bool ValidateDateFormat(const std::string& format, std::string& message) {
  if (format.size() > kMaxDateFormatLength) {
    message = "date format is too long";
    return false;
  }
  if (format.find('{') != std::string::npos ||
      format.find('}') != std::string::npos) {
    message = "date format must not contain braces";
    return false;
  }
  return true;
}

bool GetModifiedLocalTime(const std::filesystem::path& source, std::tm& out) {
  out = std::tm{};
#ifdef _WIN32
  const std::optional<FileIdentity> identity = GetFileIdentity(source);
  if (!identity.has_value()) {
    return false;
  }
  ULARGE_INTEGER value;
  value.QuadPart =
      static_cast<ULONGLONG>(identity->last_write_filetime);
  FILETIME fileTime;
  fileTime.dwLowDateTime = value.LowPart;
  fileTime.dwHighDateTime = value.HighPart;
  FILETIME localTime;
  if (!FileTimeToLocalFileTime(&fileTime, &localTime)) {
    return false;
  }
  SYSTEMTIME systemTime;
  if (!FileTimeToSystemTime(&localTime, &systemTime)) {
    return false;
  }
  out.tm_year = static_cast<int>(systemTime.wYear) - 1900;
  out.tm_mon = static_cast<int>(systemTime.wMonth) - 1;
  out.tm_mday = static_cast<int>(systemTime.wDay);
  out.tm_hour = static_cast<int>(systemTime.wHour);
  out.tm_min = static_cast<int>(systemTime.wMinute);
  out.tm_sec = static_cast<int>(systemTime.wSecond);
  out.tm_isdst = -1;
  return true;
#else
  std::error_code error;
  const auto fileTime = std::filesystem::last_write_time(source, error);
  if (error) {
    return false;
  }
  const auto systemTime =
      std::chrono::time_point_cast<std::chrono::system_clock::duration>(
          fileTime - std::filesystem::file_time_type::clock::now() +
          std::chrono::system_clock::now());
  const std::time_t seconds = std::chrono::system_clock::to_time_t(systemTime);
  std::tm local{};
#ifdef _MSC_VER
  if (localtime_s(&local, &seconds) != 0) {
    return false;
  }
#else
  if (localtime_r(&seconds, &local) == nullptr) {
    return false;
  }
#endif
  out = local;
  return true;
#endif
}

struct TemplateToken {
  bool variable = false;
  std::string literal;
  std::string name;
  std::string argument;
};

bool IsDigits(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  for (const char character : value) {
    if (!IsAsciiDigit(character)) {
      return false;
    }
  }
  return true;
}

bool ParseTemplate(const std::string& text,
                   std::vector<TemplateToken>& tokens,
                   std::string& message) {
  tokens.clear();
  std::string literal;
  std::size_t index = 0;
  while (index < text.size()) {
    const char character = text[index];
    if (character == '{') {
      if (!literal.empty()) {
        TemplateToken token;
        token.literal = literal;
        tokens.push_back(std::move(token));
        literal.clear();
      }
      const std::size_t close = text.find('}', index + 1);
      if (close == std::string::npos) {
        message = "unclosed template variable";
        return false;
      }
      const std::string expression = text.substr(index + 1, close - index - 1);
      if (expression.empty()) {
        message = "empty template variable";
        return false;
      }
      const std::size_t colon = expression.find(':');
      TemplateToken token;
      token.variable = true;
      token.name = expression.substr(0, colon);
      if (colon != std::string::npos) {
        token.argument = expression.substr(colon + 1);
      }
      if (token.name == "name" || token.name == "ext" ||
          token.name == "parent" || token.name == "size") {
        if (!token.argument.empty()) {
          message = "template variable " + token.name +
                    " does not take an argument";
          return false;
        }
      } else if (token.name == "index") {
        if (!token.argument.empty()) {
          if (!IsDigits(token.argument)) {
            message = "index padding must be a number";
            return false;
          }
          int padding = 0;
          for (const char digit : token.argument) {
            padding = padding * 10 + (digit - '0');
            if (padding > 12) {
              break;
            }
          }
          if (padding < 1 || padding > 12) {
            message = "index padding must be between 1 and 12";
            return false;
          }
        }
      } else if (token.name == "date") {
        if (!token.argument.empty()) {
          std::string dateMessage;
          if (!ValidateDateFormat(token.argument, dateMessage)) {
            message = dateMessage;
            return false;
          }
        }
      } else {
        message = "unknown template variable: {" + expression + "}";
        return false;
      }
      tokens.push_back(std::move(token));
      index = close + 1;
    } else if (character == '}') {
      message = "unexpected '}' in template";
      return false;
    } else {
      literal += character;
      ++index;
    }
  }
  if (!literal.empty()) {
    TemplateToken token;
    token.literal = literal;
    tokens.push_back(std::move(token));
  }
  return true;
}

bool ValidateTemplate(const std::string& text, std::string& message) {
  std::vector<TemplateToken> tokens;
  return ParseTemplate(text, tokens, message);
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
    } else if (op.type == "date") {
      op.format = kDefaultDateFormat;
      ok = ReadStringField(item, "format", op.format, false,
                           kMaxDateFormatLength, field_message);
      if (ok && op.format.empty()) {
        op.format = kDefaultDateFormat;
      }
      if (ok) {
        ok = ValidateDateFormat(op.format, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix"}, "prefix",
                           op.position, field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "separator", op.separator, false, 16,
                             field_message);
      }
    } else if (op.type == "template") {
      ok = ReadStringField(item, "text", op.text, true, kMaxTemplateLength,
                           field_message);
      if (ok) {
        ok = ValidateTemplate(op.text, field_message);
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
  std::string extension = PathToUtf8(filename.extension());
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
    } else if (op.type == "date") {
      std::tm modified{};
      if (!GetModifiedLocalTime(source, modified)) {
        outcome.code = "date_unavailable";
        outcome.message = "could not read source modified time";
        return outcome;
      }
      const std::string value = FormatDateTime(
          modified, op.format.empty() ? kDefaultDateFormat : op.format);
      if (op.position == "suffix") {
        stem = stem + op.separator + value;
      } else {
        stem = value + op.separator + stem;
      }
    } else if (op.type == "template") {
      std::vector<TemplateToken> tokens;
      std::string templateMessage;
      if (!ParseTemplate(op.text, tokens, templateMessage)) {
        outcome.code = "invalid_rule";
        outcome.message = templateMessage;
        return outcome;
      }
      std::string rendered;
      rendered.reserve(op.text.size() + 32);
      for (const TemplateToken& token : tokens) {
        if (!token.variable) {
          rendered += token.literal;
          continue;
        }
        if (token.name == "name") {
          rendered += stem;
        } else if (token.name == "ext") {
          rendered += extension;
        } else if (token.name == "parent") {
          const std::filesystem::path parent = source.parent_path().filename();
          if (parent.empty()) {
            outcome.code = "parent_name_unavailable";
            outcome.message = "source parent folder has no usable name";
            return outcome;
          }
          rendered += PathToUtf8(parent);
        } else if (token.name == "index") {
          int padding = 0;
          for (const char digit : token.argument) {
            padding = padding * 10 + (digit - '0');
          }
          rendered += FormatNumber(static_cast<int>(item_index + 1), padding);
        } else if (token.name == "date") {
          std::tm modified{};
          if (!GetModifiedLocalTime(source, modified)) {
            outcome.code = "date_unavailable";
            outcome.message = "could not read source modified time";
            return outcome;
          }
          rendered += FormatDateTime(
              modified,
              token.argument.empty() ? kDefaultDateFormat : token.argument);
        } else if (token.name == "size") {
          const std::optional<FileIdentity> identity =
              GetFileIdentity(source);
          if (!identity.has_value()) {
            outcome.code = "metadata_unavailable";
            outcome.message = "could not read source file metadata";
            return outcome;
          }
          rendered += std::to_string(identity->size);
        }
      }
      stem = rendered;
      extension.clear();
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
