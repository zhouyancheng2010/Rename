#include "renamehub/rules.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "renamehub/filesystem.hpp"
#include "renamehub/metadata.hpp"
#include "renamehub/sandbox.hpp"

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
constexpr std::size_t kMaxNameListLength = 4 * 1024 * 1024;
constexpr int kMaxNumberStart = 999999;
constexpr int kMaxNumberStep = 10000;
constexpr int kMaxNumberPadding = 12;
constexpr std::size_t kMaxSeedLength = 64;
constexpr int kMaxRandomLength = 64;
constexpr std::size_t kMaxDelimiterLength = 32;
constexpr std::size_t kMaxRegexFilterPatterns = 64;
constexpr std::size_t kMaxRegexFilterLength = 1024;
constexpr int kMaxSplitFieldIndex = 999;
constexpr int kMaxInsertPosition = 10000;
constexpr std::size_t kMaxScriptLength = 4096;

// RULE-003 regex safety limits.
constexpr std::size_t kMaxRegexPatternLength = 1024;
constexpr std::size_t kMaxRegexInputLength = 4096;
constexpr int kMaxRegexNesting = 8;
constexpr int kMaxRegexGroups = 32;
constexpr int kMaxRegexQuantifiers = 64;
constexpr int kMaxRegexAlternations = 32;
constexpr int kMaxRegexBackreferences = 8;
constexpr long long kMaxRegexRepeat = 1000;
constexpr int kDefaultRegexTimeoutMs = 250;
constexpr int kMaxRegexTimeoutMs = 10000;

std::atomic<int> g_regex_timeout_ms{kDefaultRegexTimeoutMs};

std::atomic<std::uint64_t> g_rule_set_generation{0};

struct PinyinEntry {
  std::uint32_t code;
  const char* value;
};

#include "pinyin_data.inc"

const char* LookupPinyin(std::uint32_t code) {
  std::size_t left = 0;
  std::size_t right = kPinyinTableSize;
  while (left < right) {
    const std::size_t middle = left + (right - left) / 2;
    if (kPinyinTable[middle].code == code) {
      return kPinyinTable[middle].value;
    }
    if (kPinyinTable[middle].code < code) {
      left = middle + 1;
    } else {
      right = middle;
    }
  }
  return nullptr;
}

std::vector<std::uint32_t> DecodeUtf8Codes(const std::string& text,
                                           std::vector<std::string>& raw) {
  std::vector<std::uint32_t> codes;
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
    codes.push_back(value);
    raw.push_back(text.substr(index, length));
    index += length;
  }
  return codes;
}

std::string ConvertPinyin(const std::string& input, const std::string& mode) {
  std::vector<std::string> raw;
  const std::vector<std::uint32_t> codes = DecodeUtf8Codes(input, raw);
  std::string output;
  output.reserve(input.size() * 3);
  for (std::size_t index = 0; index < codes.size(); ++index) {
    const char* pinyin = LookupPinyin(codes[index]);
    if (pinyin == nullptr) {
      output += raw[index];
      continue;
    }
    if (mode == "initials") {
      output.push_back(pinyin[0]);
    } else {
      output += pinyin;
    }
  }
  return output;
}

// ---------------------------------------------------------------------------
// RULE-003: regex complexity analysis
//
// std::regex (ECMAScript) has no cancellation hook, so the primary defence
// against catastrophic backtracking is a static analysis that rejects the
// common exponential shapes before compilation. A wall-clock budget on a
// dedicated worker is the second line of defence.
// ---------------------------------------------------------------------------

constexpr long long kRegexLenInf = 1000000;

struct RegexBranchInfo {
  std::string literal_prefix;
  bool fully_literal = true;
  std::string first_kind;
  long long min_len = 0;
  long long max_len = 0;
  bool contains_ambiguous_alt = false;
  bool contains_alt = false;
  bool has_quantifier = false;
};

struct RegexSeqInfo {
  std::string literal_prefix;
  bool fully_literal = true;
  std::string first_kind;
  long long min_len = 0;
  long long max_len = 0;
  bool has_quantifier = false;
  bool contains_alt = false;
  bool contains_ambiguous_alt = false;
  std::vector<RegexBranchInfo> branches;
};

RegexBranchInfo MakeBranch(const RegexSeqInfo& seq) {
  RegexBranchInfo branch;
  branch.literal_prefix = seq.literal_prefix;
  branch.fully_literal = seq.fully_literal;
  branch.first_kind = seq.first_kind;
  branch.min_len = seq.min_len;
  branch.max_len = seq.max_len;
  branch.contains_ambiguous_alt = seq.contains_ambiguous_alt;
  branch.contains_alt = seq.contains_alt;
  branch.has_quantifier = seq.has_quantifier;
  return branch;
}

bool IsAsciiDigitChar(char ch) { return ch >= '0' && ch <= '9'; }

bool IsLiteralWordChar(const std::string& literal) {
  if (literal.empty()) {
    return false;
  }
  const unsigned char ch = static_cast<unsigned char>(literal[0]);
  if (ch >= 0x80) {
    return true;
  }
  return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
         (ch >= 'a' && ch <= 'z') || ch == '_';
}

bool IsLiteralDigitChar(const std::string& literal) {
  return !literal.empty() && IsAsciiDigitChar(literal[0]);
}

bool IsLiteralSpaceChar(const std::string& literal) {
  if (literal.empty()) {
    return false;
  }
  const char ch = literal[0];
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' ||
         ch == '\v';
}

// Conservative overlap test between a literal first character and a character
// class kind: "D" = \d, "W" = \w, "S" = \s, "C" = custom [...], "N" = dot or
// negated class (matches anything).
bool LiteralOverlapsKind(const std::string& literal, const std::string& kind) {
  if (kind == "N" || kind == "C") {
    return true;
  }
  if (kind == "D") {
    return IsLiteralDigitChar(literal);
  }
  if (kind == "W") {
    return IsLiteralWordChar(literal);
  }
  if (kind == "S") {
    return IsLiteralSpaceChar(literal);
  }
  return true;
}

bool FirstKindsOverlap(const std::string& left, const std::string& right) {
  if (left.empty() || right.empty()) {
    return true;
  }
  if (left == "G" || right == "G" || left == "B" || right == "B") {
    return true;
  }
  if (left == "N" || right == "N" || left == "C" || right == "C") {
    return true;
  }
  const bool leftLiteral = left.rfind("L:", 0) == 0;
  const bool rightLiteral = right.rfind("L:", 0) == 0;
  if (leftLiteral && rightLiteral) {
    return left == right;
  }
  if (leftLiteral) {
    return LiteralOverlapsKind(left.substr(2), right);
  }
  if (rightLiteral) {
    return LiteralOverlapsKind(right.substr(2), left);
  }
  if (left == right) {
    return true;
  }
  // \d overlaps \w (digits are word characters); \s is disjoint from both.
  const bool leftWordish = left == "D" || left == "W";
  const bool rightWordish = right == "D" || right == "W";
  return leftWordish && rightWordish;
}

bool BranchesAmbiguous(const RegexBranchInfo& left,
                       const RegexBranchInfo& right) {
  if (left.min_len == 0 || right.min_len == 0) {
    return true;
  }
  if (!left.literal_prefix.empty() && !right.literal_prefix.empty()) {
    const std::size_t common = std::min(left.literal_prefix.size(),
                                        right.literal_prefix.size());
    std::size_t index = 0;
    while (index < common &&
           left.literal_prefix[index] == right.literal_prefix[index]) {
      ++index;
    }
    if (index < common) {
      // The branches diverge before either literal prefix ends.
      return false;
    }
    // One literal prefix is a prefix of the other (or they are equal).
    return true;
  }
  return FirstKindsOverlap(left.first_kind, right.first_kind);
}

bool AlternationIsAmbiguous(const std::vector<RegexBranchInfo>& branches) {
  if (branches.size() <= 1) {
    return false;
  }
  for (const RegexBranchInfo& branch : branches) {
    if (branch.min_len == 0) {
      return true;
    }
  }
  for (std::size_t i = 0; i < branches.size(); ++i) {
    for (std::size_t j = i + 1; j < branches.size(); ++j) {
      if (BranchesAmbiguous(branches[i], branches[j])) {
        return true;
      }
    }
  }
  return false;
}

class RegexAnalyzer {
 public:
  explicit RegexAnalyzer(const std::string& pattern) : pattern_(pattern) {
    capture_groups_.resize(1);
  }

  bool Analyze(std::string& reason) {
    RegexSeqInfo root;
    if (!ParseAlternation(root, 0)) {
      reason = error_.empty() ? "regular expression is too complex" : error_;
      return false;
    }
    return true;
  }

 private:
  const std::string& pattern_;
  std::size_t pos_ = 0;
  int capture_count_ = 0;
  int quantifier_count_ = 0;
  int alternation_count_ = 0;
  int backreference_count_ = 0;
  std::string error_;
  std::vector<RegexSeqInfo> capture_groups_;

  bool Fail(const std::string& reason) {
    if (error_.empty()) {
      error_ = reason;
    }
    return false;
  }

  bool TryParseBraceQuantifier(long long& minimum, long long& maximum,
                               bool& unbounded, std::size_t& end) {
    std::size_t index = pos_ + 1;
    if (index >= pattern_.size() || !IsAsciiDigitChar(pattern_[index])) {
      return false;
    }
    long long minValue = 0;
    while (index < pattern_.size() && IsAsciiDigitChar(pattern_[index])) {
      minValue = std::min(minValue * 10 + (pattern_[index] - '0'),
                          static_cast<long long>(1000000000));
      ++index;
    }
    if (index < pattern_.size() && pattern_[index] == '}') {
      minimum = minValue;
      maximum = minValue;
      unbounded = false;
      end = index + 1;
      return true;
    }
    if (index >= pattern_.size() || pattern_[index] != ',') {
      return false;
    }
    ++index;
    if (index < pattern_.size() && pattern_[index] == '}') {
      minimum = minValue;
      maximum = 0;
      unbounded = true;
      end = index + 1;
      return true;
    }
    if (index >= pattern_.size() || !IsAsciiDigitChar(pattern_[index])) {
      return false;
    }
    long long maxValue = 0;
    while (index < pattern_.size() && IsAsciiDigitChar(pattern_[index])) {
      maxValue = std::min(maxValue * 10 + (pattern_[index] - '0'),
                          static_cast<long long>(1000000000));
      ++index;
    }
    if (index < pattern_.size() && pattern_[index] == '}') {
      minimum = minValue;
      maximum = maxValue;
      unbounded = false;
      end = index + 1;
      return true;
    }
    return false;
  }

  bool ParseAlternation(RegexSeqInfo& out, int depth) {
    out = RegexSeqInfo{};
    std::vector<RegexSeqInfo> sequences;
    for (;;) {
      RegexSeqInfo sequence;
      if (!ParseSequence(sequence, depth)) {
        return false;
      }
      sequences.push_back(std::move(sequence));
      if (pos_ < pattern_.size() && pattern_[pos_] == '|') {
        ++pos_;
        ++alternation_count_;
        if (alternation_count_ > kMaxRegexAlternations) {
          return Fail("regular expression has too many alternations (max 32)");
        }
        continue;
      }
      break;
    }
    if (sequences.size() == 1) {
      out = std::move(sequences[0]);
      out.branches.clear();
      out.branches.push_back(MakeBranch(out));
      return true;
    }
    out.branches.reserve(sequences.size());
    out.min_len = kRegexLenInf;
    out.max_len = 0;
    out.fully_literal = false;
    out.literal_prefix.clear();
    out.first_kind = "G";
    for (const RegexSeqInfo& sequence : sequences) {
      out.branches.push_back(MakeBranch(sequence));
      out.min_len = std::min(out.min_len, sequence.min_len);
      out.max_len = std::max(out.max_len, sequence.max_len);
      out.has_quantifier = out.has_quantifier || sequence.has_quantifier;
      out.contains_ambiguous_alt =
          out.contains_ambiguous_alt || sequence.contains_ambiguous_alt;
      out.contains_alt = true;
    }
    if (AlternationIsAmbiguous(out.branches)) {
      out.contains_ambiguous_alt = true;
    }
    return true;
  }

  bool ParseSequence(RegexSeqInfo& out, int depth) {
    out = RegexSeqInfo{};
    bool prefix_open = true;
    bool first_set = false;
    std::string previous_quantified_atom;
    while (pos_ < pattern_.size()) {
      const char ch = pattern_[pos_];
      if (ch == ')' || ch == '|') {
        break;
      }
      const std::size_t atom_start = pos_;
      std::string atom_signature;
      std::string atom_literal_prefix;
      bool atom_fully_literal = false;
      bool atom_has_quantifier = false;
      bool atom_contains_ambiguous_alt = false;
      bool atom_contains_alt = false;
      std::string atom_first_kind;
      bool atom_is_anchor = false;
      bool atom_is_group = false;
      bool atom_is_broad = false;
      long long atom_min = 0;
      long long atom_max = 0;

      if (ch == '(') {
        ++pos_;
        ++depth;
        if (depth > kMaxRegexNesting) {
          return Fail("regular expression nesting is too deep (max 8 levels)");
        }
        bool capturing = true;
        int capture_index = 0;
        if (pos_ < pattern_.size() && pattern_[pos_] == '?') {
          ++pos_;
          if (pos_ < pattern_.size()) {
            const char kind = pattern_[pos_];
            if (kind == ':' || kind == '=' || kind == '!') {
              capturing = false;
              ++pos_;
            } else if (kind == '<') {
              capturing = false;
              ++pos_;
              if (pos_ < pattern_.size() &&
                  (pattern_[pos_] == '=' || pattern_[pos_] == '!')) {
                ++pos_;
              }
            } else {
              capturing = false;
            }
          }
        }
        if (capturing) {
          ++capture_count_;
          if (capture_count_ > kMaxRegexGroups) {
            return Fail("regular expression has too many groups (max 32)");
          }
          capture_index = capture_count_;
          capture_groups_.resize(static_cast<std::size_t>(capture_count_) + 1);
        }
        RegexSeqInfo body;
        if (!ParseAlternation(body, depth)) {
          return false;
        }
        if (pos_ < pattern_.size() && pattern_[pos_] == ')') {
          ++pos_;
        }
        --depth;
        if (capturing) {
          capture_groups_[static_cast<std::size_t>(capture_index)] = body;
        }
        atom_is_group = true;
        atom_signature = pattern_.substr(atom_start, pos_ - atom_start);
        atom_min = body.min_len;
        atom_max = body.max_len;
        atom_has_quantifier = body.has_quantifier;
        atom_contains_ambiguous_alt = body.contains_ambiguous_alt;
        atom_contains_alt = body.contains_alt;
        if (body.branches.size() == 1 && !body.has_quantifier) {
          atom_literal_prefix = body.literal_prefix;
          atom_fully_literal = body.fully_literal;
          atom_first_kind = body.first_kind;
        } else {
          atom_first_kind = "G";
        }
      } else if (ch == '[') {
        ++pos_;
        bool negated = false;
        if (pos_ < pattern_.size() && pattern_[pos_] == '^') {
          negated = true;
          ++pos_;
        }
        while (pos_ < pattern_.size()) {
          if (pattern_[pos_] == '\\' && pos_ + 1 < pattern_.size()) {
            pos_ += 2;
            continue;
          }
          if (pattern_[pos_] == ']') {
            ++pos_;
            break;
          }
          ++pos_;
        }
        atom_signature = pattern_.substr(atom_start, pos_ - atom_start);
        if (negated) {
          atom_first_kind = "N";
        } else if (atom_signature == "[0-9]" ||
                   atom_signature == "[\\d]") {
          atom_first_kind = "D";
        } else if (atom_signature == "[A-Za-z]" ||
                   atom_signature == "[a-zA-Z]" ||
                   atom_signature == "[A-Za-z0-9_]" ||
                   atom_signature == "[a-zA-Z0-9_]") {
          atom_first_kind = "W";
        } else {
          atom_first_kind = "C";
        }
        atom_is_broad = true;
        atom_min = 1;
        atom_max = 1;
      } else if (ch == '\\') {
        ++pos_;
        if (pos_ >= pattern_.size()) {
          atom_signature = "\\";
          break;
        }
        const char escape = pattern_[pos_++];
        atom_signature = pattern_.substr(atom_start, pos_ - atom_start);
        atom_min = 1;
        atom_max = 1;
        if (escape == 'd') {
          atom_first_kind = "D";
          atom_is_broad = true;
        } else if (escape == 'w') {
          atom_first_kind = "W";
          atom_is_broad = true;
        } else if (escape == 's') {
          atom_first_kind = "S";
          atom_is_broad = true;
        } else if (escape == 'D' || escape == 'W' || escape == 'S') {
          atom_first_kind = "N";
          atom_is_broad = true;
        } else if (escape == 'b' || escape == 'B') {
          atom_first_kind = "A";
          atom_is_anchor = true;
          atom_min = 0;
          atom_max = 0;
        } else if (escape >= '1' && escape <= '9') {
          ++backreference_count_;
          if (backreference_count_ > kMaxRegexBackreferences) {
            return Fail("regular expression has too many backreferences (max 8)");
          }
          atom_first_kind = "B";
          atom_is_broad = true;
          const int index = escape - '0';
          if (static_cast<std::size_t>(index) < capture_groups_.size()) {
            const RegexSeqInfo& group =
                capture_groups_[static_cast<std::size_t>(index)];
            atom_min = group.min_len;
            atom_max = group.max_len;
            atom_has_quantifier = group.has_quantifier;
          } else {
            atom_min = 0;
            atom_max = kRegexLenInf;
            atom_has_quantifier = true;
          }
        } else {
          std::string literal;
          if ((escape == 'x' || escape == 'u') && pos_ < pattern_.size()) {
            const std::size_t digits = escape == 'x' ? 2 : 4;
            bool valid = pos_ + digits <= pattern_.size();
            for (std::size_t i = 0; valid && i < digits; ++i) {
              const char c = pattern_[pos_ + i];
              const bool hex = (c >= '0' && c <= '9') ||
                               (c >= 'a' && c <= 'f') ||
                               (c >= 'A' && c <= 'F');
              if (!hex) {
                valid = false;
              }
            }
            if (valid) {
              pos_ += digits;
              literal = pattern_.substr(atom_start, pos_ - atom_start);
            } else {
              literal = std::string(1, escape);
            }
          } else if (escape == 'c' && pos_ < pattern_.size()) {
            ++pos_;
            literal = pattern_.substr(atom_start, pos_ - atom_start);
          } else if (escape == 'n') {
            literal = "\n";
          } else if (escape == 'r') {
            literal = "\r";
          } else if (escape == 't') {
            literal = "\t";
          } else if (escape == 'f') {
            literal = "\f";
          } else if (escape == 'v') {
            literal = "\v";
          } else if (escape == '0') {
            literal = std::string(1, '\0');
          } else {
            literal = std::string(1, escape);
          }
          atom_literal_prefix = literal;
          atom_fully_literal = true;
          atom_first_kind = "L:" + literal;
        }
      } else if (ch == '.') {
        ++pos_;
        atom_signature = ".";
        atom_first_kind = "N";
        atom_is_broad = true;
        atom_min = 1;
        atom_max = 1;
      } else if (ch == '^' || ch == '$') {
        ++pos_;
        atom_signature = std::string(1, ch);
        atom_first_kind = "A";
        atom_is_anchor = true;
        atom_min = 0;
        atom_max = 0;
      } else {
        std::size_t length = 1;
        const unsigned char lead = static_cast<unsigned char>(pattern_[pos_]);
        if ((lead & 0xE0) == 0xC0) {
          length = 2;
        } else if ((lead & 0xF0) == 0xE0) {
          length = 3;
        } else if ((lead & 0xF8) == 0xF0) {
          length = 4;
        }
        if (pos_ + length > pattern_.size()) {
          length = 1;
        }
        const std::string literal = pattern_.substr(pos_, length);
        pos_ += length;
        atom_signature = literal;
        atom_literal_prefix = literal;
        atom_fully_literal = true;
        atom_first_kind = "L:" + literal;
        atom_min = 1;
        atom_max = 1;
      }

      bool quantified = false;
      long long qmin = 1;
      long long qmax = 1;
      bool qunbounded = false;
      if (pos_ < pattern_.size()) {
        const char quantifier = pattern_[pos_];
        if (quantifier == '*') {
          quantified = true;
          qmin = 0;
          qmax = kRegexLenInf;
          qunbounded = true;
          ++pos_;
        } else if (quantifier == '+') {
          quantified = true;
          qmin = 1;
          qmax = kRegexLenInf;
          qunbounded = true;
          ++pos_;
        } else if (quantifier == '?') {
          quantified = true;
          qmin = 0;
          qmax = 1;
          ++pos_;
        } else if (quantifier == '{') {
          long long boundMin = 0;
          long long boundMax = 0;
          bool boundUnbounded = false;
          std::size_t end = pos_;
          if (TryParseBraceQuantifier(boundMin, boundMax, boundUnbounded,
                                      end)) {
            quantified = true;
            qmin = boundMin;
            qmax = boundUnbounded ? kRegexLenInf : boundMax;
            qunbounded = boundUnbounded;
            pos_ = end;
          }
        }
        if (quantified) {
          if (pos_ < pattern_.size() && pattern_[pos_] == '?') {
            ++pos_;  // lazy modifier
          }
          if (qmin > kMaxRegexRepeat ||
              (!qunbounded && qmax > kMaxRegexRepeat)) {
            return Fail(
                "regular expression repetition count is too large (max 1000)");
          }
          ++quantifier_count_;
          if (quantifier_count_ > kMaxRegexQuantifiers) {
            return Fail(
                "regular expression has too many quantifiers (max 64)");
          }
          const bool repeats = qunbounded || qmax > 1;
          if (atom_is_group && repeats) {
            if (atom_has_quantifier) {
              return Fail(
                  "regular expression has nested quantifiers that can cause "
                  "catastrophic backtracking");
            }
            if (atom_contains_ambiguous_alt) {
              return Fail(
                  "regular expression repeats an ambiguous alternation that "
                  "can cause catastrophic backtracking");
            }
            if (atom_min == 0) {
              return Fail(
                  "regular expression repeats a group that can match the "
                  "empty string");
            }
          }
          if (atom_first_kind == "B" && repeats) {
            if (atom_min != atom_max || atom_has_quantifier) {
              return Fail(
                  "regular expression quantifies a variable-length "
                  "backreference");
            }
          }
          if (qunbounded && !previous_quantified_atom.empty() &&
              previous_quantified_atom == atom_signature &&
              (atom_is_group || atom_is_broad)) {
            return Fail(
                "regular expression has adjacent unbounded quantifiers on the "
                "same atom");
          }
        }
      }

      long long item_min = atom_min;
      long long item_max = atom_max;
      if (quantified) {
        item_min = std::min(kRegexLenInf, atom_min * qmin);
        item_max = qunbounded
                       ? (atom_max == 0 ? 0 : kRegexLenInf)
                       : std::min(kRegexLenInf, atom_max * qmax);
      }
      out.min_len = std::min(kRegexLenInf, out.min_len + item_min);
      out.max_len = std::min(kRegexLenInf, out.max_len + item_max);
      out.has_quantifier =
          out.has_quantifier || atom_has_quantifier || quantified;
      out.contains_alt = out.contains_alt || atom_contains_alt;
      out.contains_ambiguous_alt =
          out.contains_ambiguous_alt || atom_contains_ambiguous_alt;
      if (!first_set && !atom_is_anchor) {
        out.first_kind = atom_first_kind;
        first_set = true;
      }
      if (prefix_open) {
        if (atom_is_anchor) {
          // Anchors do not break a literal prefix (^abc / abc$).
        } else if (atom_fully_literal && !quantified) {
          out.literal_prefix += atom_literal_prefix;
        } else {
          prefix_open = false;
          out.fully_literal = false;
        }
      }
      if (!atom_is_anchor && !(atom_fully_literal && !quantified)) {
        out.fully_literal = false;
      }
      if (quantified && qunbounded) {
        previous_quantified_atom = atom_signature;
      } else {
        previous_quantified_atom.clear();
      }
    }
    return true;
  }
};

bool AnalyzeRegexComplexity(const std::string& pattern, std::string& reason) {
  reason.clear();
  if (pattern.size() > kMaxRegexPatternLength) {
    reason = "regular expression is too long (max 1024 bytes)";
    return false;
  }
  RegexAnalyzer analyzer(pattern);
  return analyzer.Analyze(reason);
}

// ---------------------------------------------------------------------------
// RULE-003: bounded regex execution
//
// A persistent worker thread runs regex jobs so the common case costs no
// thread creation. If a job exceeds the wall-clock budget the caller returns
// regex_timeout immediately; the stuck worker is abandoned (std::regex cannot
// be cancelled) and a fresh worker is started for subsequent jobs.
// ---------------------------------------------------------------------------

struct RegexTask {
  std::function<void()> work;
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  bool abandoned = false;
};

class RegexExecutor {
 public:
  static RegexExecutor& Instance() {
    static RegexExecutor* instance = new RegexExecutor();
    return *instance;
  }

  bool Run(const std::shared_ptr<RegexTask>& task, int timeout_ms) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back(task);
      EnsureWorkerLocked();
    }
    cv_.notify_one();
    std::unique_lock<std::mutex> lock(task->mutex);
    if (task->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                          [&] { return task->done; })) {
      return true;
    }
    if (task->done) {
      return true;
    }
    task->abandoned = true;
    lock.unlock();
    {
      std::lock_guard<std::mutex> manager(mutex_);
      // The current worker is still stuck in the regex. Let it exit after it
      // eventually finishes and make sure queued jobs get a fresh worker.
      worker_running_ = false;
      EnsureWorkerLocked();
    }
    cv_.notify_one();
    return false;
  }

 private:
  void EnsureWorkerLocked() {
    if (!worker_running_ && !queue_.empty()) {
      worker_running_ = true;
      std::thread(&RegexExecutor::WorkerLoop, this).detach();
    }
  }

  void WorkerLoop() {
    for (;;) {
      std::shared_ptr<RegexTask> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return !queue_.empty(); });
        task = queue_.front();
        queue_.pop_front();
      }
      task->work();
      bool abandoned = false;
      {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->done = true;
        abandoned = task->abandoned;
        task->cv.notify_all();
      }
      if (abandoned) {
        // This worker is still inside a timed-out regex. Run() has already
        // cleared worker_running_ (and started a replacement when work was
        // queued), so exit here once the stuck match finally returns.
        return;
      }
      // Stay alive for the next job. Spawning a fresh thread for every item
      // dominated regex-rule batches and made the timeout budget sensitive to
      // thread scheduling under load; one persistent worker keeps the
      // per-item handoff to a queue push + condition-variable wakeup.
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<RegexTask>> queue_;
  bool worker_running_ = false;
};

// Compiled-regex cache shared by the search/replace entry points. A
// std::regex is immutable once constructed, so one shared_ptr can be matched
// concurrently by different worker generations. Rebuilding the automaton for
// every item was the dominant cost of a regex rule over large batches (for
// example a 10k-item preview with strip_prefix); the cache is bounded so a
// caller cycling through many distinct patterns cannot grow it without limit.
class RegexCache {
 public:
  static RegexCache& Instance() {
    static RegexCache* instance = new RegexCache();
    return *instance;
  }

  std::shared_ptr<const std::regex> Get(const std::string& pattern,
                                        std::string& error) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = cache_.find(pattern);
      if (found != cache_.end()) {
        return found->second;
      }
    }
    std::shared_ptr<const std::regex> compiled;
    try {
      compiled =
          std::make_shared<const std::regex>(pattern, std::regex::ECMAScript);
    } catch (const std::regex_error& compileError) {
      error = compileError.what();
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_.size() >= kMaxCachedPatterns) {
      cache_.clear();
    }
    return cache_.emplace(pattern, compiled).first->second;
  }

 private:
  static constexpr std::size_t kMaxCachedPatterns = 256;
  std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<const std::regex>> cache_;
};

struct RegexRunResult {
  bool failed = false;
  bool matched = false;
  std::size_t position = 0;
  std::size_t length = 0;
  std::string output;
  std::string error;
};

enum class RegexExecStatus {
  Ok,
  CompileError,
  Timeout,
  TooComplex,
  InputTooLong,
};

struct RegexExecOutcome {
  RegexExecStatus status = RegexExecStatus::Ok;
  bool matched = false;
  std::size_t position = 0;
  std::size_t length = 0;
  std::string output;
  // Stable error code for named-group syntax failures (RULE-003); empty for
  // every other status so RegexFailureCode remains the fallback.
  std::string code;
  std::string message;
};

const char* RegexFailureCode(RegexExecStatus status) {
  switch (status) {
    case RegexExecStatus::CompileError:
      return "invalid_rule";
    case RegexExecStatus::Timeout:
      return "regex_timeout";
    case RegexExecStatus::TooComplex:
      return "regex_too_complex";
    case RegexExecStatus::InputTooLong:
      return "regex_input_too_long";
    case RegexExecStatus::Ok:
      break;
  }
  return "invalid_rule";
}

bool RunRegexJob(const std::shared_ptr<RegexTask>& task, int timeout_ms) {
  return RegexExecutor::Instance().Run(task, timeout_ms);
}

// ---------------------------------------------------------------------------
// RULE-003 named capture groups.
//
// std::regex implements the ECMAScript grammar, which has no named groups.
// Named groups are therefore rewritten to ordinary numbered groups before the
// complexity guard and compilation, and ${name} / $<name> references in the
// replacement are rewritten to $N. Numbering follows the ECMAScript rule: all
// capturing groups (named and unnamed) share one left-to-right sequence, and
// non-capturing groups/lookarounds do not consume a number.
// ---------------------------------------------------------------------------

bool IsRegexGroupNameStart(char ch) {
  return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
}

bool IsRegexGroupNameChar(char ch) {
  return IsRegexGroupNameStart(ch) || (ch >= '0' && ch <= '9');
}

struct NamedGroupTable {
  std::vector<std::pair<std::string, int>> groups;
  int capture_count = 0;
};

bool TranslateNamedGroups(const std::string& pattern, std::string& output,
                          NamedGroupTable& table, std::string& code,
                          std::string& message) {
  output.clear();
  output.reserve(pattern.size());
  table = NamedGroupTable{};
  code.clear();
  message.clear();
  std::size_t index = 0;
  bool in_class = false;
  int group_index = 0;
  while (index < pattern.size()) {
    const char ch = pattern[index];
    if (ch == '\\') {
      output.push_back(ch);
      ++index;
      if (index < pattern.size()) {
        output.push_back(pattern[index]);
        ++index;
      }
      continue;
    }
    if (in_class) {
      output.push_back(ch);
      if (ch == ']') {
        in_class = false;
      }
      ++index;
      continue;
    }
    if (ch == '[') {
      in_class = true;
      output.push_back(ch);
      ++index;
      continue;
    }
    if (ch != '(') {
      output.push_back(ch);
      ++index;
      continue;
    }
    if (index + 1 < pattern.size() && pattern[index + 1] == '?') {
      if (index + 2 < pattern.size() && pattern[index + 2] == '<' &&
          !(index + 3 < pattern.size() &&
            (pattern[index + 3] == '=' || pattern[index + 3] == '!'))) {
        // (?<name>...) named capturing group.
        std::size_t cursor = index + 3;
        const std::size_t name_start = cursor;
        if (cursor < pattern.size() && IsRegexGroupNameStart(pattern[cursor])) {
          ++cursor;
          while (cursor < pattern.size() &&
                 IsRegexGroupNameChar(pattern[cursor])) {
            ++cursor;
          }
        }
        if (cursor == name_start || cursor >= pattern.size() ||
            pattern[cursor] != '>') {
          code = "regex_group_name_invalid";
          message =
              "named capture group must look like (?<name>...) where name "
              "matches [A-Za-z_][A-Za-z0-9_]*";
          return false;
        }
        const std::string name = pattern.substr(name_start, cursor - name_start);
        if (name.size() > 32) {
          code = "regex_group_name_invalid";
          message = "named capture group name is too long (max 32 characters)";
          return false;
        }
        for (const auto& entry : table.groups) {
          if (entry.first == name) {
            code = "regex_group_name_duplicate";
            message = "duplicate named capture group: " + name;
            return false;
          }
        }
        ++group_index;
        table.groups.emplace_back(name, group_index);
        output.push_back('(');
        index = cursor + 1;
        continue;
      }
      if (index + 2 < pattern.size() &&
          (pattern[index + 2] == 'P' || pattern[index + 2] == '\'')) {
        code = "regex_named_group_unsupported";
        message =
            pattern[index + 2] == 'P'
                ? "Python-style (?P<name>...) named groups are not supported; "
                  "use (?<name>...)"
                : "(?'name'...) named groups are not supported; use "
                  "(?<name>...)";
        return false;
      }
      // Non-capturing groups and lookarounds keep their meaning; copy "(?"
      // and continue with the following characters.
      output.push_back('(');
      output.push_back('?');
      index += 2;
      continue;
    }
    // Plain capturing group.
    ++group_index;
    output.push_back('(');
    ++index;
  }
  table.capture_count = group_index;
  if (group_index > kMaxRegexGroups) {
    code = "regex_too_complex";
    message = "regex_too_complex: regular expression has too many capture "
              "groups (max " +
              std::to_string(kMaxRegexGroups) + ")";
    return false;
  }
  return true;
}

bool TranslateNamedReplacement(const std::string& replacement,
                               const NamedGroupTable& table,
                               std::string& output, std::string& code,
                               std::string& message) {
  output.clear();
  output.reserve(replacement.size());
  code.clear();
  message.clear();
  std::size_t index = 0;
  while (index < replacement.size()) {
    const char ch = replacement[index];
    if (ch != '$') {
      output.push_back(ch);
      ++index;
      continue;
    }
    if (index + 1 >= replacement.size()) {
      output.push_back('$');
      ++index;
      continue;
    }
    const char next = replacement[index + 1];
    if (next == '$') {
      output += "$$";
      index += 2;
      continue;
    }
    if (next == '{' || next == '<') {
      const char close = next == '{' ? '}' : '>';
      const std::size_t end = replacement.find(close, index + 2);
      if (end == std::string::npos) {
        code = "regex_group_name_invalid";
        message = std::string("unterminated named group reference in "
                              "replacement (expected '") +
                  close + "')";
        return false;
      }
      const std::string name = replacement.substr(index + 2, end - index - 2);
      bool valid = !name.empty() && IsRegexGroupNameStart(name[0]);
      for (std::size_t offset = 1; valid && offset < name.size(); ++offset) {
        valid = IsRegexGroupNameChar(name[offset]);
      }
      if (!valid) {
        code = "regex_group_name_invalid";
        message =
            "named group reference must match [A-Za-z_][A-Za-z0-9_]*: " +
            replacement.substr(index, end - index + 1);
        return false;
      }
      int group_number = -1;
      for (const auto& entry : table.groups) {
        if (entry.first == name) {
          group_number = entry.second;
          break;
        }
      }
      if (group_number < 0) {
        code = "regex_group_name_unknown";
        message = "replacement references an unknown named group: " + name;
        return false;
      }
      output += "$" + std::to_string(group_number);
      index = end + 1;
      continue;
    }
    // $1..$9, $&, $', $` keep their std::regex meaning.
    output.push_back('$');
    output.push_back(next);
    index += 2;
  }
  return true;
}

RegexExecOutcome CheckRegexPreconditions(const std::string& pattern,
                                         const std::string& input) {
  RegexExecOutcome outcome;
  std::string reason;
  if (!AnalyzeRegexComplexity(pattern, reason)) {
    outcome.status = RegexExecStatus::TooComplex;
    outcome.message = "regex_too_complex: " + reason;
    return outcome;
  }
  if (input.size() > kMaxRegexInputLength) {
    outcome.status = RegexExecStatus::InputTooLong;
    outcome.message = "regex_input_too_long: regex input is too long (max " +
                      std::to_string(kMaxRegexInputLength) + " bytes)";
    return outcome;
  }
  return outcome;
}

RegexExecOutcome ExecuteRegexSearch(const std::string& pattern,
                                    const std::string& input,
                                    bool continuous) {
  RegexExecOutcome outcome;
  std::string translated;
  NamedGroupTable table;
  std::string translateCode;
  std::string translateMessage;
  if (!TranslateNamedGroups(pattern, translated, table, translateCode,
                            translateMessage)) {
    outcome.status = RegexExecStatus::CompileError;
    outcome.code = translateCode;
    outcome.message = translateMessage;
    return outcome;
  }
  outcome = CheckRegexPreconditions(translated, input);
  if (outcome.status != RegexExecStatus::Ok) {
    return outcome;
  }
  const int timeout_ms = g_regex_timeout_ms.load();
  auto result = std::make_shared<RegexRunResult>();
  auto task = std::make_shared<RegexTask>();
  task->work = [translated, input, continuous, result] {
    std::string compileError;
    const std::shared_ptr<const std::regex> expression =
        RegexCache::Instance().Get(translated, compileError);
    if (!expression) {
      result->failed = true;
      result->error = compileError;
      return;
    }
    try {
      std::smatch match;
      const bool found =
          continuous
              ? std::regex_search(input, match, *expression,
                                  std::regex_constants::match_continuous)
              : std::regex_search(input, match, *expression);
      if (found) {
        result->matched = true;
        result->position = static_cast<std::size_t>(match.position());
        result->length = static_cast<std::size_t>(match.length());
      }
    } catch (const std::regex_error& error) {
      result->failed = true;
      result->error = error.what();
    }
  };
  if (!RunRegexJob(task, timeout_ms)) {
    outcome.status = RegexExecStatus::Timeout;
    outcome.message = "regex_timeout: regular expression exceeded the " +
                      std::to_string(timeout_ms) + " ms execution budget";
    return outcome;
  }
  if (result->failed) {
    outcome.status = RegexExecStatus::CompileError;
    outcome.message = "invalid regular expression: " + result->error;
    return outcome;
  }
  outcome.matched = result->matched;
  outcome.position = result->position;
  outcome.length = result->length;
  return outcome;
}

RegexExecOutcome ExecuteRegexReplace(const std::string& pattern,
                                     const std::string& input,
                                     const std::string& replacement,
                                     int timeout_override_ms = 0) {
  RegexExecOutcome outcome;
  std::string translatedPattern;
  NamedGroupTable table;
  std::string translateCode;
  std::string translateMessage;
  if (!TranslateNamedGroups(pattern, translatedPattern, table, translateCode,
                            translateMessage)) {
    outcome.status = RegexExecStatus::CompileError;
    outcome.code = translateCode;
    outcome.message = translateMessage;
    return outcome;
  }
  std::string translatedReplacement;
  if (!TranslateNamedReplacement(replacement, table, translatedReplacement,
                                 translateCode, translateMessage)) {
    outcome.status = RegexExecStatus::CompileError;
    outcome.code = translateCode;
    outcome.message = translateMessage;
    return outcome;
  }
  outcome = CheckRegexPreconditions(translatedPattern, input);
  if (outcome.status != RegexExecStatus::Ok) {
    return outcome;
  }
  const int timeout_ms =
      timeout_override_ms > 0 ? timeout_override_ms : g_regex_timeout_ms.load();
  auto result = std::make_shared<RegexRunResult>();
  auto task = std::make_shared<RegexTask>();
  task->work = [translatedPattern, input, translatedReplacement, result] {
    std::string compileError;
    const std::shared_ptr<const std::regex> expression =
        RegexCache::Instance().Get(translatedPattern, compileError);
    if (!expression) {
      result->failed = true;
      result->error = compileError;
      return;
    }
    try {
      result->output =
          std::regex_replace(input, *expression, translatedReplacement);
    } catch (const std::regex_error& error) {
      result->failed = true;
      result->error = error.what();
    }
  };
  if (!RunRegexJob(task, timeout_ms)) {
    outcome.status = RegexExecStatus::Timeout;
    outcome.message = "regex_timeout: regular expression exceeded the " +
                      std::to_string(timeout_ms) + " ms execution budget";
    return outcome;
  }
  if (result->failed) {
    outcome.status = RegexExecStatus::CompileError;
    outcome.message = "invalid regular expression: " + result->error;
    return outcome;
  }
  outcome.output = result->output;
  return outcome;
}

bool ValidateRegex(const std::string& pattern, std::string& message,
                   std::string* code = nullptr) {
  if (code != nullptr) {
    code->clear();
  }
  if (pattern.size() > kMaxRegexPatternLength) {
    message = "regex_too_complex: regular expression is too long (max 1024 "
              "bytes)";
    if (code != nullptr) {
      *code = "regex_too_complex";
    }
    return false;
  }
  // RULE-003: rewrite named groups to numbered ones first. Syntax errors
  // (bad/duplicate names, unsupported named-group dialects) get their own
  // stable codes; complexity analysis and compilation then see a plain
  // ECMAScript pattern.
  std::string translated;
  NamedGroupTable table;
  std::string translateCode;
  std::string translateMessage;
  if (!TranslateNamedGroups(pattern, translated, table, translateCode,
                            translateMessage)) {
    message = translateMessage;
    if (code != nullptr) {
      *code = translateCode;
    }
    return false;
  }
  std::string reason;
  if (!AnalyzeRegexComplexity(translated, reason)) {
    message = "regex_too_complex: " + reason;
    if (code != nullptr) {
      *code = "regex_too_complex";
    }
    return false;
  }
  try {
    const std::regex compiled(translated, std::regex::ECMAScript);
    (void)compiled;
    return true;
  } catch (const std::regex_error& error) {
    message = std::string("invalid regular expression: ") + error.what();
    if (code != nullptr) {
      *code = "invalid_rule";
    }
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

bool ReadSeedField(const nlohmann::json& item, const char* key, std::string& out,
                   std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    return true;
  }
  std::string value;
  if (item[key].is_string()) {
    value = item[key].get<std::string>();
  } else if (item[key].is_number_unsigned()) {
    value = std::to_string(item[key].get<unsigned long long>());
  } else if (item[key].is_number_integer()) {
    value = std::to_string(item[key].get<long long>());
  } else {
    message = std::string(key) + " must be a string or an integer";
    return false;
  }
  if (value.size() > kMaxSeedLength) {
    message = std::string(key) + " is too long";
    return false;
  }
  out = value;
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

bool IsAsciiDigit(char value) { return value >= '0' && value <= '9'; }

std::string LowerAsciiString(const std::string& input) {
  std::string result = input;
  std::transform(result.begin(), result.end(), result.begin(), LowerAscii);
  return result;
}

std::string EncodeUtf8CodePoint(std::uint32_t code) {
  std::string output;
  if (code <= 0x7F) {
    output.push_back(static_cast<char>(code));
  } else if (code <= 0x7FF) {
    output.push_back(static_cast<char>(0xC0 | (code >> 6)));
    output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code <= 0xFFFF) {
    output.push_back(static_cast<char>(0xE0 | (code >> 12)));
    output.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    output.push_back(static_cast<char>(0xF0 | (code >> 18)));
    output.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
  return output;
}

// Latin-1 simple case mapping used as a portable fallback and as a fast path.
std::uint32_t Latin1Upper(std::uint32_t code) {
  if (code >= 'a' && code <= 'z') {
    return code - 'a' + 'A';
  }
  if (code >= 0xE0 && code <= 0xFE && code != 0xF7) {
    return code - 0x20;
  }
  return code;
}

std::uint32_t Latin1Lower(std::uint32_t code) {
  if (code >= 'A' && code <= 'Z') {
    return code - 'A' + 'a';
  }
  if (code >= 0xC0 && code <= 0xDE && code != 0xD7) {
    return code + 0x20;
  }
  return code;
}

std::wstring WideFromCodePoint(std::uint32_t code) {
  std::wstring wide;
  if (code <= 0xFFFF) {
    wide.push_back(static_cast<wchar_t>(code));
  } else {
    const std::uint32_t value = code - 0x10000;
    wide.push_back(static_cast<wchar_t>(0xD800 + (value >> 10)));
    wide.push_back(static_cast<wchar_t>(0xDC00 + (value & 0x3FF)));
  }
  return wide;
}

std::string WideToUtf8Local(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                       value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

enum class CaseMapMode {
  Lower,
  Upper,
  Title,
};

std::string MapCodePointCase(std::uint32_t code, CaseMapMode mode) {
  if (code < 0x80) {
    if (mode == CaseMapMode::Lower) {
      return std::string(1, LowerAscii(static_cast<char>(code)));
    }
    if (code >= 'a' && code <= 'z') {
      return std::string(1, UpperAscii(static_cast<char>(code)));
    }
    return std::string(1, static_cast<char>(code));
  }
  // German sharp s has no single uppercase form in the simple mapping; expand
  // it like JavaScript/Python do so "straße" -> "STRASSE" and "ßeta" ->
  // "Sseta" (title) / "SSeta" (capitalize).
  if (code == 0x00DF) {
    if (mode == CaseMapMode::Lower) {
      return "\xC3\x9F";  // ß
    }
    if (mode == CaseMapMode::Title) {
      return "Ss";
    }
    return "SS";
  }
#ifdef _WIN32
  const std::wstring wide = WideFromCodePoint(code);
  wchar_t buffer[16] = {};
  DWORD flags = LCMAP_LOWERCASE | LCMAP_LINGUISTIC_CASING;
  if (mode == CaseMapMode::Upper) {
    flags = LCMAP_UPPERCASE | LCMAP_LINGUISTIC_CASING;
  } else if (mode == CaseMapMode::Title) {
    flags = LCMAP_TITLECASE | LCMAP_LINGUISTIC_CASING;
  }
  const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, flags, wide.data(),
                                    static_cast<int>(wide.size()), buffer,
                                    static_cast<int>(std::size(buffer)),
                                    nullptr, nullptr, 0);
  if (written > 0) {
    const std::string mapped = WideToUtf8Local(
        std::wstring(buffer, static_cast<std::size_t>(written)));
    if (!mapped.empty()) {
      return mapped;
    }
  }
#endif
  // Portable fallback: Latin-1 simple mapping; other scripts stay unchanged.
  if (mode == CaseMapMode::Lower) {
    return EncodeUtf8CodePoint(Latin1Lower(code));
  }
  return EncodeUtf8CodePoint(Latin1Upper(code));
}

bool CodePointHasType(std::uint32_t code, WORD mask) {
  if (code < 0x80) {
    const bool letter = (code >= 'A' && code <= 'Z') ||
                        (code >= 'a' && code <= 'z');
    const bool digit = code >= '0' && code <= '9';
    if ((mask & C1_ALPHA) != 0 && letter) {
      return true;
    }
    if ((mask & C1_DIGIT) != 0 && digit) {
      return true;
    }
    return false;
  }
#ifdef _WIN32
  const std::wstring wide = WideFromCodePoint(code);
  // cchSrc can be 2 for a surrogate pair, so the output buffer must hold two
  // WORDs; passing a single WORD here would corrupt the stack for emoji.
  WORD types[2] = {};
  if (GetStringTypeW(CT_CTYPE1, wide.data(), static_cast<int>(wide.size()),
                     types)) {
    for (std::size_t index = 0; index < wide.size(); ++index) {
      if ((types[index] & mask) != 0) {
        return true;
      }
    }
    return false;
  }
#endif
  // Portable fallback: treat Latin-1 letters and non-Latin scripts as letters.
  if ((mask & C1_ALPHA) != 0) {
    if (code >= 0xC0 && code <= 0xFF && code != 0xD7 && code != 0xF7) {
      return true;
    }
    return code >= 0x100;
  }
  return false;
}

bool IsLetterCodePoint(std::uint32_t code) {
  return CodePointHasType(code, C1_ALPHA);
}

bool IsDigitCodePoint(std::uint32_t code) {
  return CodePointHasType(code, C1_DIGIT);
}

bool IsWordCodePoint(std::uint32_t code) {
  return IsLetterCodePoint(code) || IsDigitCodePoint(code);
}

// Maps a whole UTF-8 string with LCMapStringEx. Whole-string mapping matters
// for characters whose lowercase/uppercase form depends on context or is not
// handled by the single-character API (e.g. U+1E9E -> U+00DF, U+0130 -> i).
std::string MapStringCase(const std::string& input, CaseMapMode mode) {
  if (input.empty()) {
    return input;
  }
#ifdef _WIN32
  const int wideSize = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
      static_cast<int>(input.size()), nullptr, 0);
  if (wideSize > 0) {
    std::wstring wide(static_cast<std::size_t>(wideSize), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                        static_cast<int>(input.size()), wide.data(), wideSize);
    const DWORD flags =
        (mode == CaseMapMode::Upper ? LCMAP_UPPERCASE : LCMAP_LOWERCASE) |
        LCMAP_LINGUISTIC_CASING;
    const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, flags, wide.data(),
                                     static_cast<int>(wide.size()), nullptr, 0,
                                     nullptr, nullptr, 0);
    if (needed > 0) {
      std::wstring mapped(static_cast<std::size_t>(needed), L'\0');
      const int written = LCMapStringEx(
          LOCALE_NAME_INVARIANT, flags, wide.data(),
          static_cast<int>(wide.size()), mapped.data(), needed, nullptr,
          nullptr, 0);
      if (written > 0) {
        mapped.resize(static_cast<std::size_t>(written));
        std::string result = WideToUtf8Local(mapped);
        if (!result.empty()) {
          if (mode == CaseMapMode::Upper) {
            // Windows keeps U+00DF unchanged in simple uppercase mapping;
            // expand it to "SS" like JavaScript/Python do.
            const std::string sharpS = "\xC3\x9F";
            std::string expanded;
            expanded.reserve(result.size());
            std::size_t position = 0;
            while (position < result.size()) {
              const std::size_t found = result.find(sharpS, position);
              if (found == std::string::npos) {
                expanded.append(result, position, std::string::npos);
                break;
              }
              expanded.append(result, position, found - position);
              expanded += "SS";
              position = found + sharpS.size();
            }
            return expanded;
          }
          return result;
        }
      }
    }
  }
#endif
  // Portable fallback: map code point by code point.
  std::vector<std::string> raw;
  const std::vector<std::uint32_t> codes = DecodeUtf8Codes(input, raw);
  std::string result;
  result.reserve(input.size());
  for (std::size_t index = 0; index < codes.size(); ++index) {
    if (codes[index] < 0x80) {
      const char value = static_cast<char>(codes[index]);
      result.push_back(mode == CaseMapMode::Upper ? UpperAscii(value)
                                                  : LowerAscii(value));
    } else {
      result += MapCodePointCase(codes[index], mode);
    }
  }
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
  std::vector<std::string> raw;
  const std::vector<std::uint32_t> codes = DecodeUtf8Codes(input, raw);
  if (mode == "lower" || mode == "upper") {
    return MapStringCase(input, mode == "lower" ? CaseMapMode::Lower
                                                : CaseMapMode::Upper);
  }
  std::vector<std::size_t> offsets(codes.size() + 1, 0);
  for (std::size_t index = 0; index < codes.size(); ++index) {
    offsets[index + 1] = offsets[index] + raw[index].size();
  }
  if (mode == "capitalize") {
    // Uppercase the first letter; a leading digit stops capitalisation (keeps
    // the original ASCII behaviour), and the rest of the name is untouched.
    std::string result;
    result.reserve(input.size());
    for (std::size_t index = 0; index < codes.size(); ++index) {
      if (IsLetterCodePoint(codes[index])) {
        result += MapCodePointCase(codes[index], CaseMapMode::Upper);
        result.append(input, offsets[index + 1], std::string::npos);
        return result;
      }
      if (IsDigitCodePoint(codes[index])) {
        result.append(input, offsets[index], std::string::npos);
        return result;
      }
      result += raw[index];
    }
    return result;
  }
  // title: titlecase the first letter of every word, lowercase the rest.
  // Word boundaries follow Unicode letters/digits, so "élan" -> "Élan" and
  // "中文 report" -> "中文 Report" while Chinese characters stay unchanged.
  std::string result;
  result.reserve(input.size());
  std::size_t index = 0;
  while (index < codes.size()) {
    if (!IsWordCodePoint(codes[index])) {
      result += raw[index];
      ++index;
      continue;
    }
    std::size_t end = index + 1;
    while (end < codes.size() && IsWordCodePoint(codes[end])) {
      ++end;
    }
    const std::uint32_t first = codes[index];
    result += IsLetterCodePoint(first)
                  ? MapCodePointCase(first, CaseMapMode::Title)
                  : MapCodePointCase(first, CaseMapMode::Lower);
    if (end > index + 1) {
      const std::string rest =
          input.substr(offsets[index + 1], offsets[end] - offsets[index + 1]);
      result += MapStringCase(rest, CaseMapMode::Lower);
    }
    index = end;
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

std::string FormatMetaDate(const std::string& compact,
                           const std::string& format) {
  if (compact.size() < 8) {
    return compact;
  }
  std::tm time{};
  try {
    time.tm_year = std::stoi(compact.substr(0, 4)) - 1900;
    time.tm_mon = std::stoi(compact.substr(4, 2)) - 1;
    time.tm_mday = std::stoi(compact.substr(6, 2));
    if (compact.size() >= 14) {
      time.tm_hour = std::stoi(compact.substr(8, 2));
      time.tm_min = std::stoi(compact.substr(10, 2));
      time.tm_sec = std::stoi(compact.substr(12, 2));
    }
  } catch (...) {
    return compact;
  }
  return FormatDateTime(time, format.empty() ? "yyyyMMdd" : format);
}

std::string ResolveMetaField(const MetadataInfo& info, const std::string& field,
                             const std::string& format) {
  const auto formatDouble = [](double value, int decimals) {
    if (value <= 0.0) {
      return std::string();
    }
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    std::string output = buffer;
    while (!output.empty() && output.back() == '0') {
      output.pop_back();
    }
    if (!output.empty() && output.back() == '.') {
      output.pop_back();
    }
    return output;
  };
  if (field == "title") return info.title;
  if (field == "author") return info.author;
  if (field == "subject") return info.subject;
  if (field == "description") {
    return info.description.empty() ? info.subject : info.description;
  }
  if (field == "keywords") return info.keywords;
  if (field == "copyright") return info.copyright;
  if (field == "gps_city") return info.gps_city;
  if (field == "gps_region") return info.gps_region;
  if (field == "gps_country") return info.gps_country;
  if (field == "make") return info.make;
  if (field == "model") return info.model;
  if (field == "artist") return info.artist;
  if (field == "album") return info.album;
  if (field == "track") return info.track;
  if (field == "year") return info.year;
  if (field == "duration") return formatDouble(info.duration, 2);
  if (field == "codec") return info.codec;
  if (field == "frame_rate") return formatDouble(info.frame_rate, 3);
  if (field == "font_family") return info.font_family;
  if (field == "font_subfamily") return info.font_subfamily;
  if (field == "font_full_name") return info.font_full_name;
  if (field == "gps") return info.gps;
  if (field == "gps_latitude") {
    return info.has_gps ? formatDouble(info.gps_latitude, 6) : std::string();
  }
  if (field == "gps_longitude") {
    return info.has_gps ? formatDouble(info.gps_longitude, 6) : std::string();
  }
  if (field == "created") return FormatMetaDate(info.created, format);
  if (field == "modified") return FormatMetaDate(info.modified, format);
  if (field == "taken") return FormatMetaDate(info.taken, format);
  if (field == "width") {
    return info.width > 0 ? std::to_string(info.width) : std::string();
  }
  if (field == "height") {
    return info.height > 0 ? std::to_string(info.height) : std::string();
  }
  return {};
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

// RULE-010: created/accessed/modified timestamps. FileIdentity only carries
// the last-write time, so the full set is read directly with Win32 GetFileTime
// (the same API the Hub uses). FILE_FLAG_BACKUP_SEMANTICS lets directories be
// opened too. On non-Windows builds only the modified time is available;
// created/accessed stay 0 and the caller falls back to modified.
struct SourceTimeSet {
  std::int64_t modified = 0;
  std::int64_t created = 0;
  std::int64_t accessed = 0;
};

bool ReadSourceTimeSet(const std::filesystem::path& source,
                       SourceTimeSet& out) {
  out = SourceTimeSet{};
#ifdef _WIN32
  HANDLE handle = CreateFileW(
      source.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  FILETIME created{};
  FILETIME accessed{};
  FILETIME modified{};
  const BOOL ok = GetFileTime(handle, &created, &accessed, &modified);
  CloseHandle(handle);
  if (!ok) {
    return false;
  }
  const auto toInt = [](const FILETIME& value) {
    ULARGE_INTEGER parts;
    parts.LowPart = value.dwLowDateTime;
    parts.HighPart = value.dwHighDateTime;
    return static_cast<std::int64_t>(parts.QuadPart);
  };
  out.created = toInt(created);
  out.accessed = toInt(accessed);
  out.modified = toInt(modified);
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
  out.modified =
      (static_cast<std::int64_t>(seconds) + 11644473600LL) * 10000000LL;
  return true;
#endif
}

bool FileTimeToTm(std::int64_t filetime, bool utc, std::tm& out) {
  out = std::tm{};
  if (filetime <= 0) {
    return false;
  }
#ifdef _WIN32
  ULARGE_INTEGER value;
  value.QuadPart = static_cast<ULONGLONG>(filetime);
  FILETIME raw;
  raw.dwLowDateTime = value.LowPart;
  raw.dwHighDateTime = value.HighPart;
  FILETIME converted = raw;
  if (!utc) {
    if (!FileTimeToLocalFileTime(&raw, &converted)) {
      return false;
    }
  }
  SYSTEMTIME systemTime;
  if (!FileTimeToSystemTime(&converted, &systemTime)) {
    return false;
  }
  out.tm_year = static_cast<int>(systemTime.wYear) - 1900;
  out.tm_mon = static_cast<int>(systemTime.wMonth) - 1;
  out.tm_mday = static_cast<int>(systemTime.wDay);
  out.tm_hour = static_cast<int>(systemTime.wHour);
  out.tm_min = static_cast<int>(systemTime.wMinute);
  out.tm_sec = static_cast<int>(systemTime.wSecond);
  out.tm_isdst = utc ? 0 : -1;
  return true;
#else
  const std::time_t seconds =
      static_cast<std::time_t>(filetime / 10000000LL - 11644473600LL);
  std::tm converted{};
#ifdef _MSC_VER
  if (utc ? gmtime_s(&converted, &seconds) != 0
          : localtime_s(&converted, &seconds) != 0) {
    return false;
  }
#else
  if ((utc ? gmtime_r(&seconds, &converted)
           : localtime_r(&seconds, &converted)) == nullptr) {
    return false;
  }
#endif
  out = converted;
  return true;
#endif
}

// Resolves the requested timestamp for the date rule and {date:...} template
// variable. A missing/unreadable source timestamp falls back to the modified
// time (e.g. FAT volumes that report no accessed time); when the modified
// time is unavailable too the caller reports date_unavailable.
bool GetSourceTime(const std::filesystem::path& source,
                   const std::string& sourceKind, const std::string& timezone,
                   std::tm& out) {
  out = std::tm{};
  SourceTimeSet times;
  if (!ReadSourceTimeSet(source, times)) {
    return false;
  }
  std::int64_t value = times.modified;
  if (sourceKind == "created") {
    value = times.created;
  } else if (sourceKind == "accessed") {
    value = times.accessed;
  }
  if (value <= 0) {
    value = times.modified;
  }
  if (value <= 0) {
    return false;
  }
  return FileTimeToTm(value, timezone == "utc", out);
}

struct TemplateDateSpec {
  std::string source = "modified";
  std::string timezone = "local";
  std::string format;
};

// Parses the argument of {date:...}. Leading colon segments may name the
// timestamp source (modified/created/accessed) and the time zone (local/utc)
// in either order; everything after them is the date format, so literal
// formats such as HH:mm:ss keep working. Examples:
//   ""                       -> modified, local, yyyyMMdd
//   "yyyyMMdd"               -> modified, local, yyyyMMdd
//   "created"                -> created, local, yyyyMMdd
//   "created:yyyyMMdd"       -> created, local, yyyyMMdd
//   "utc:yyyy-MM-dd"         -> modified, utc, yyyy-MM-dd
//   "accessed:utc:HH:mm:ss"  -> accessed, utc, HH:mm:ss
bool ParseTemplateDateArgument(const std::string& argument,
                               TemplateDateSpec& spec, std::string& message) {
  spec = TemplateDateSpec{};
  std::string remaining = argument;
  bool sawSource = false;
  bool sawTimezone = false;
  for (int step = 0; step < 2; ++step) {
    const std::size_t colon = remaining.find(':');
    const std::string head =
        colon == std::string::npos ? remaining : remaining.substr(0, colon);
    const bool isSource =
        head == "modified" || head == "created" || head == "accessed";
    const bool isTimezone = head == "local" || head == "utc";
    if (isSource && !sawSource) {
      spec.source = head;
      sawSource = true;
    } else if (isTimezone && !sawTimezone) {
      spec.timezone = head;
      sawTimezone = true;
    } else {
      break;
    }
    if (colon == std::string::npos) {
      remaining.clear();
      break;
    }
    remaining = remaining.substr(colon + 1);
  }
  spec.format = remaining;
  if (!spec.format.empty()) {
    std::string dateMessage;
    if (!ValidateDateFormat(spec.format, dateMessage)) {
      message = dateMessage;
      return false;
    }
  }
  return true;
}

// RULE-016: strict UTF-8 check for imported name tables. Returns false and
// fills bad_offset on overlong sequences, surrogates, truncated sequences,
// code points above U+10FFFF and raw NUL bytes.
bool ValidateUtf8Bytes(const std::string& text, std::size_t& bad_offset) {
  bad_offset = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    if (lead == 0) {
      bad_offset = index;
      return false;
    }
    if (lead < 0x80) {
      ++index;
      continue;
    }
    std::size_t length = 0;
    std::uint32_t value = 0;
    std::uint32_t minimum = 0;
    if ((lead & 0xE0) == 0xC0) {
      length = 2;
      value = lead & 0x1F;
      minimum = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
      length = 3;
      value = lead & 0x0F;
      minimum = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
      length = 4;
      value = lead & 0x07;
      minimum = 0x10000;
    } else {
      bad_offset = index;
      return false;
    }
    if (index + length > text.size()) {
      bad_offset = index;
      return false;
    }
    for (std::size_t offset = 1; offset < length; ++offset) {
      const unsigned char continuation =
          static_cast<unsigned char>(text[index + offset]);
      if ((continuation & 0xC0) != 0x80) {
        bad_offset = index + offset;
        return false;
      }
      value = (value << 6) | (continuation & 0x3F);
    }
    if (value < minimum || value > 0x10FFFF ||
        (value >= 0xD800 && value <= 0xDFFF)) {
      bad_offset = index;
      return false;
    }
    index += length;
  }
  return true;
}

// Strips a leading UTF-8 BOM and validates the imported text. UTF-16/UTF-32
// BOMs and raw NUL bytes are rejected with a readable hint instead of being
// silently mangled.
bool ValidateImportText(const std::string& text, std::string& cleaned,
                        std::string& code, std::string& message) {
  cleaned = text;
  code.clear();
  message.clear();
  if (cleaned.size() >= 2 &&
      ((static_cast<unsigned char>(cleaned[0]) == 0xFF &&
        static_cast<unsigned char>(cleaned[1]) == 0xFE) ||
       (static_cast<unsigned char>(cleaned[0]) == 0xFE &&
        static_cast<unsigned char>(cleaned[1]) == 0xFF))) {
    code = "name_import_invalid_utf8";
    message =
        "imported text looks like UTF-16 (BOM detected); save it as UTF-8";
    return false;
  }
  if (cleaned.size() >= 3 &&
      static_cast<unsigned char>(cleaned[0]) == 0xEF &&
      static_cast<unsigned char>(cleaned[1]) == 0xBB &&
      static_cast<unsigned char>(cleaned[2]) == 0xBF) {
    cleaned.erase(0, 3);
  }
  std::size_t bad_offset = 0;
  if (!ValidateUtf8Bytes(cleaned, bad_offset)) {
    code = "name_import_invalid_utf8";
    message = "imported text is not valid UTF-8 (first invalid byte at offset " +
              std::to_string(bad_offset) +
              "); save the file as UTF-8 without NUL bytes";
    return false;
  }
  return true;
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  for (std::size_t index = 0; index <= text.size(); ++index) {
    if (index == text.size() || text[index] == '\n') {
      std::string line = text.substr(start, index - start);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      lines.push_back(std::move(line));
      start = index + 1;
    }
  }
  return lines;
}

std::string TrimSpaces(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && IsAsciiSpace(value[begin])) {
    ++begin;
  }
  while (end > begin && IsAsciiSpace(value[end - 1])) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string AlphaNumber(int number) {
  if (number <= 0) {
    number = 1;
  }
  std::string result;
  int value = number;
  while (value > 0) {
    const int remainder = (value - 1) % 26;
    result.insert(result.begin(), static_cast<char>('a' + remainder));
    value = (value - 1) / 26;
  }
  return result;
}

std::uint64_t SeedState(const std::string& seed, std::size_t item_index) {
  std::uint64_t state =
      0x9e3779b97f4a7c15ULL ^ (static_cast<std::uint64_t>(item_index) + 1) *
                                   0xbf58476d1ce4e5b9ULL;
  if (!seed.empty()) {
    // FNV-1a over the seed, then mix so nearby seeds diverge immediately.
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : seed) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    state ^= hash;
    state += 0x9e3779b97f4a7c15ULL;
    state = (state ^ (state >> 30)) * 0xbf58476d1ce4e5b9ULL;
    state = (state ^ (state >> 27)) * 0x94d049bb133111ebULL;
    state ^= state >> 31;
  }
  return state;
}

std::string RandomToken(std::size_t item_index, int length,
                        const std::string& seed) {
  if (length <= 0) {
    length = 6;
  }
  if (length > kMaxRandomLength) {
    length = kMaxRandomLength;
  }
  static const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  std::uint64_t state = SeedState(seed, item_index);
  std::string token;
  token.reserve(static_cast<std::size_t>(length));
  for (int index = 0; index < length; ++index) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    token.push_back(kAlphabet[state % (sizeof(kAlphabet) - 1)]);
  }
  return token;
}

std::string GenerateUuidV4(const std::string& seed, std::size_t item_index) {
  std::uint64_t state = SeedState(seed, item_index);
  const auto next = [&state]() {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t value = state;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
  };
  unsigned char bytes[16];
  for (int word = 0; word < 2; ++word) {
    const std::uint64_t value = next();
    for (int offset = 0; offset < 8; ++offset) {
      bytes[word * 8 + offset] =
          static_cast<unsigned char>((value >> (offset * 8)) & 0xFF);
    }
  }
  // RFC 4122 version 4 and variant 10xx.
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
  static const char kHex[] = "0123456789abcdef";
  std::string text;
  text.reserve(36);
  for (int index = 0; index < 16; ++index) {
    if (index == 4 || index == 6 || index == 8 || index == 10) {
      text.push_back('-');
    }
    text.push_back(kHex[bytes[index] >> 4]);
    text.push_back(kHex[bytes[index] & 0x0F]);
  }
  return text;
}

std::string CurrentLocalTimeText(const std::string& format) {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _MSC_VER
  if (localtime_s(&local, &now) != 0) {
    return {};
  }
#else
  if (localtime_r(&now, &local) == nullptr) {
    return {};
  }
#endif
  return FormatDateTime(local, format.empty() ? "yyyyMMddHHmmss" : format);
}

std::string MapChinese(const std::string& text, bool toSimplified) {
#ifdef _WIN32
  if (text.empty()) {
    return text;
  }
  const DWORD flags =
      toSimplified ? LCMAP_SIMPLIFIED_CHINESE : LCMAP_TRADITIONAL_CHINESE;
  const int wideLength =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                          nullptr, 0);
  if (wideLength <= 0) {
    return text;
  }
  std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      wide.data(), wideLength);
  std::wstring mapped(wide.size() * 2 + 8, L'\0');
  const int mappedLength = LCMapStringEx(
      LOCALE_NAME_INVARIANT, flags, wide.data(), wideLength, mapped.data(),
      static_cast<int>(mapped.size()), nullptr, nullptr, 0);
  if (mappedLength <= 0) {
    return text;
  }
  const int utf8Length =
      WideCharToMultiByte(CP_UTF8, 0, mapped.data(), mappedLength, nullptr, 0,
                          nullptr, nullptr);
  if (utf8Length <= 0) {
    return text;
  }
  std::string result(static_cast<std::size_t>(utf8Length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, mapped.data(), mappedLength, result.data(),
                      utf8Length, nullptr, nullptr);
  return result;
#else
  (void)toSimplified;
  return text;
#endif
}

std::string NormalizeExtension(const std::string& value) {
  std::string extension = TrimSpaces(value);
  while (!extension.empty() && extension.front() == '.') {
    extension.erase(extension.begin());
  }
  return extension;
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

struct CounterSpec {
  bool parent = false;
  int padding = 0;
};

bool ParsePaddingText(const std::string& text, int& padding, std::string& message,
                      const char* label) {
  if (text.empty()) {
    padding = 0;
    return true;
  }
  if (!IsDigits(text)) {
    message = std::string(label) + " must be a number";
    return false;
  }
  int value = 0;
  for (const char digit : text) {
    value = value * 10 + (digit - '0');
    if (value > 12) {
      break;
    }
  }
  if (value < 1 || value > 12) {
    message = std::string(label) + " must be between 1 and 12";
    return false;
  }
  padding = value;
  return true;
}

// {counter}, {counter:3}, {counter:parent}, {counter:parent:3} and the
// explicit {counter:global[:3]} spelling.
bool ParseCounterSpec(const std::string& argument, CounterSpec& spec,
                      std::string& message) {
  spec = CounterSpec{};
  if (argument.empty() || argument == "global") {
    return true;
  }
  if (argument == "parent") {
    spec.parent = true;
    return true;
  }
  std::string mode = "global";
  std::string paddingText = argument;
  const std::size_t colon = argument.find(':');
  if (colon != std::string::npos) {
    mode = argument.substr(0, colon);
    paddingText = argument.substr(colon + 1);
    if (mode != "global" && mode != "parent") {
      message = "counter scope must be global or parent";
      return false;
    }
    if (paddingText.empty()) {
      message = "counter padding must be a number";
      return false;
    }
  }
  spec.parent = mode == "parent";
  return ParsePaddingText(paddingText, spec.padding, message, "counter padding");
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
          token.name == "parent" || token.name == "size" ||
          token.name == "ancestor" || token.name == "depth" ||
          token.name == "relpath") {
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
        TemplateDateSpec spec;
        std::string dateMessage;
        if (!ParseTemplateDateArgument(token.argument, spec, dateMessage)) {
          message = dateMessage;
          return false;
        }
      } else if (token.name == "pinyin") {
        if (!token.argument.empty() && token.argument != "full" &&
            token.argument != "initials") {
          message = "pinyin argument must be full or initials";
          return false;
        }
      } else if (token.name == "counter") {
        CounterSpec spec;
        if (!ParseCounterSpec(token.argument, spec, message)) {
          return false;
        }
      } else if (token.name == "uuid") {
        if (token.argument.size() > kMaxSeedLength) {
          message = "uuid seed is too long";
          return false;
        }
      } else if (token.name == "meta") {
        const std::size_t metaColon = token.argument.find(':');
        const std::string head =
            metaColon == std::string::npos
                ? token.argument
                : token.argument.substr(0, metaColon);
        const std::size_t metaBar = head.find('|');
        const std::string field =
            metaBar == std::string::npos ? head : head.substr(0, metaBar);
        static const char* kMetaFields[] = {
            "title", "author", "subject", "created", "modified",
            "taken", "make",   "model",   "width",   "height",
            "artist", "album", "track",   "year",    "duration",
            "codec",  "frame_rate", "font_family", "font_subfamily",
            "font_full_name", "gps", "gps_latitude", "gps_longitude",
            "description", "keywords", "copyright",
            "gps_city", "gps_region", "gps_country"};
        bool known = false;
        for (const char* candidate : kMetaFields) {
          if (field == candidate) {
            known = true;
            break;
          }
        }
        if (!known) {
          message = "unknown metadata field: " + field;
          return false;
        }
        if (metaColon != std::string::npos) {
          std::string dateMessage;
          if (!ValidateDateFormat(token.argument.substr(metaColon + 1),
                                  dateMessage)) {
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

bool ValidateSplitTemplate(const std::string& text, std::string& message) {
  if (text.size() > kMaxTemplateLength) {
    message = "split template is too long";
    return false;
  }
  bool sawField = false;
  std::size_t index = 0;
  while (index < text.size()) {
    const char character = text[index];
    if (character == '{') {
      const std::size_t close = text.find('}', index + 1);
      if (close == std::string::npos) {
        message = "unclosed field variable";
        return false;
      }
      const std::string expression = text.substr(index + 1, close - index - 1);
      if (!IsDigits(expression)) {
        message = "split template fields must look like {0}, {1}, ...";
        return false;
      }
      int field = 0;
      for (const char digit : expression) {
        field = field * 10 + (digit - '0');
        if (field > kMaxSplitFieldIndex) {
          break;
        }
      }
      if (field > kMaxSplitFieldIndex) {
        message = "split template field index is too large";
        return false;
      }
      sawField = true;
      index = close + 1;
    } else if (character == '}') {
      message = "unexpected '}' in split template";
      return false;
    } else {
      ++index;
    }
  }
  if (!sawField) {
    message = "split template must reference at least one field";
    return false;
  }
  return true;
}

std::vector<std::string> SplitLiteral(const std::string& input,
                                      const std::string& delimiter) {
  std::vector<std::string> fields;
  if (delimiter.empty()) {
    fields.push_back(input);
    return fields;
  }
  std::size_t start = 0;
  while (true) {
    const std::size_t found = input.find(delimiter, start);
    if (found == std::string::npos) {
      fields.push_back(input.substr(start));
      break;
    }
    fields.push_back(input.substr(start, found - start));
    start = found + delimiter.size();
  }
  return fields;
}

std::vector<std::string> PathComponents(const std::filesystem::path& path) {
  // Split lexically instead of relying on std::filesystem::path iteration so
  // UNC share roots behave consistently across standard library versions.
  std::string text = PathToUtf8(path.lexically_normal());
  std::replace(text.begin(), text.end(), '\\', '/');
  // Strip extended-length prefixes: \\?\C:\... and \\?\UNC\server\share\...
  if (text.rfind("//?/", 0) == 0) {
    text.erase(0, 4);
    if (text.rfind("UNC/", 0) == 0 || text.rfind("unc/", 0) == 0) {
      text = "//" + text.substr(4);
    }
  }
  if (text.rfind("//", 0) == 0) {
    // UNC path: skip the server and share components.
    std::size_t position = 2;
    for (int skip = 0; skip < 2; ++skip) {
      const std::size_t separator = text.find('/', position);
      if (separator == std::string::npos) {
        position = text.size();
        break;
      }
      position = separator + 1;
    }
    text.erase(0, position);
  } else if (text.size() >= 2 && text[1] == ':') {
    text.erase(0, 2);
    while (!text.empty() && text.front() == '/') {
      text.erase(text.begin());
    }
  } else {
    while (!text.empty() && text.front() == '/') {
      text.erase(text.begin());
    }
  }
  std::vector<std::string> components;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t end = text.find('/', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    const std::string part = text.substr(start, end - start);
    if (!part.empty() && part != ".") {
      if (part == "..") {
        if (!components.empty()) {
          components.pop_back();
        }
      } else {
        components.push_back(part);
      }
    }
    if (end == text.size()) {
      break;
    }
    start = end + 1;
  }
  return components;
}

bool PathComponentEquals(const std::string& left, const std::string& right) {
#ifdef _WIN32
  return LowerAsciiString(left) == LowerAsciiString(right);
#else
  return left == right;
#endif
}

std::string SanitizePathComponent(const std::string& value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char character : value) {
    if (character < 32 || character == '<' || character == '>' ||
        character == ':' || character == '"' || character == '/' ||
        character == '\\' || character == '|' || character == '?' ||
        character == '*') {
      result.push_back('_');
    } else {
      result.push_back(static_cast<char>(character));
    }
  }
  return result;
}

struct RelativeDirInfo {
  std::string relpath;
  int depth = 0;
};

RelativeDirInfo ComputeRelativeDirInfo(const std::filesystem::path& source,
                                       const std::string& base_dir) {
  std::vector<std::string> parts = PathComponents(source.parent_path());
  if (!base_dir.empty()) {
    const std::vector<std::string> base_parts =
        PathComponents(Utf8ToPath(base_dir));
    if (!base_parts.empty() && base_parts.size() <= parts.size()) {
      bool matches = true;
      for (std::size_t index = 0; index < base_parts.size(); ++index) {
        if (!PathComponentEquals(base_parts[index], parts[index])) {
          matches = false;
          break;
        }
      }
      if (matches) {
        parts.erase(parts.begin(),
                    parts.begin() + static_cast<std::ptrdiff_t>(base_parts.size()));
      }
    }
  }
  RelativeDirInfo info;
  info.depth = static_cast<int>(parts.size());
  for (const std::string& part : parts) {
    const std::string safe = SanitizePathComponent(part);
    if (safe.empty()) {
      continue;
    }
    if (!info.relpath.empty()) {
      info.relpath.push_back('_');
    }
    info.relpath += safe;
  }
  return info;
}

std::string ParentCounterKey(const std::filesystem::path& source) {
  std::string key = PathToUtf8(source.parent_path().lexically_normal());
  while (key.size() > 3 && (key.back() == '\\' || key.back() == '/')) {
    key.pop_back();
  }
#ifdef _WIN32
  key = LowerAsciiString(key);
#endif
  return key;
}

struct ParentCounterState {
  bool active = false;
  const RuleSet* rules = nullptr;
  std::uint64_t generation = 0;
  std::size_t last_index = 0;
  std::unordered_map<std::string, std::size_t> counters;
};

thread_local ParentCounterState g_parent_counter_state;

bool TemplateUsesParentCounter(const std::string& text) {
  std::vector<TemplateToken> tokens;
  std::string parseMessage;
  if (!ParseTemplate(text, tokens, parseMessage)) {
    return false;
  }
  for (const TemplateToken& token : tokens) {
    if (!token.variable || token.name != "counter") {
      continue;
    }
    CounterSpec spec;
    std::string specMessage;
    if (ParseCounterSpec(token.argument, spec, specMessage) && spec.parent) {
      return true;
    }
  }
  return false;
}

bool RuleSetUsesParentCounters(const RuleSet& rules) {
  for (const RuleOp& op : rules.ops) {
    if (op.type == "numbering" && op.counter_scope == "parent" &&
        (op.mode.empty() || op.mode == "number" || op.mode == "alpha")) {
      return true;
    }
    if (op.type == "template" &&
        op.text.find("counter") != std::string::npos &&
        TemplateUsesParentCounter(op.text)) {
      return true;
    }
  }
  return false;
}

void PrepareParentCounterState(const RuleSet& rules, std::size_t item_index) {
  ParentCounterState& state = g_parent_counter_state;
  const bool same_rules =
      state.generation == rules.generation &&
      (rules.generation != 0 || state.rules == &rules);
  const bool new_batch = !state.active || !same_rules || item_index == 0 ||
                         item_index <= state.last_index;
  if (new_batch) {
    state.active = true;
    state.rules = &rules;
    state.generation = rules.generation;
    state.counters.clear();
  }
  state.last_index = item_index;
}

std::size_t NextParentCounter(std::size_t op_index, const char* kind,
                              const std::filesystem::path& source) {
  ParentCounterState& state = g_parent_counter_state;
  const std::string key = std::string(kind) + ":" + std::to_string(op_index) +
                          ":" + ParentCounterKey(source);
  return state.counters[key]++;
}

}  // namespace

// Stable RULE-003 error codes that ParseRuleSet must surface unchanged
// (syntax errors keep the historical invalid_rules code).
bool IsStableRegexErrorCode(const std::string& code) {
  return code == "regex_too_complex" || code == "regex_group_name_invalid" ||
         code == "regex_group_name_duplicate" ||
         code == "regex_group_name_unknown" ||
         code == "regex_named_group_unsupported";
}

bool ParseRuleSet(const nlohmann::json& rules, RuleSet& out,
                  std::string& code, std::string& message) {
  out.ops.clear();
  out.generation = ++g_rule_set_generation;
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
    std::string field_code;
    bool ok = true;
    if (op.type == "strip_prefix") {
      op.pattern = kDefaultStripPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripPattern;
      }
      if (ok) {
        std::string regexCode;
        ok = ValidateRegex(op.pattern, field_message, &regexCode);
        if (!ok && IsStableRegexErrorCode(regexCode)) {
          field_code = regexCode;
        }
      }
    } else if (op.type == "strip_suffix") {
      op.pattern = kDefaultStripSuffixPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripSuffixPattern;
      }
      if (ok) {
        std::string regexCode;
        ok = ValidateRegex(op.pattern, field_message, &regexCode);
        if (!ok && IsStableRegexErrorCode(regexCode)) {
          field_code = regexCode;
        }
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
        std::string regexCode;
        ok = ValidateRegex(op.pattern, field_message, &regexCode);
        if (!ok && IsStableRegexErrorCode(regexCode)) {
          field_code = regexCode;
        }
      }
      if (ok) {
        ok = ReadStringField(item, "replacement", op.replacement, false,
                             kMaxPatternLength, field_message);
      }
      if (ok) {
        // Validate ${name} / $<name> references against the named groups at
        // parse time so typos fail before any file is inspected.
        std::string translatedPattern;
        NamedGroupTable table;
        std::string namedCode;
        std::string namedMessage;
        if (!TranslateNamedGroups(op.pattern, translatedPattern, table,
                                  namedCode, namedMessage)) {
          ok = false;
          field_code = namedCode;
          field_message = namedMessage;
        } else if (!TranslateNamedReplacement(op.replacement, table,
                                              translatedPattern, namedCode,
                                              namedMessage)) {
          ok = false;
          field_code = namedCode;
          field_message = namedMessage;
        }
      }
    } else if (op.type == "case") {
      ok = ReadEnumField(item, "mode", {"lower", "upper", "title", "capitalize"},
                         "lower", op.mode, field_message);
    } else if (op.type == "add_prefix" || op.type == "add_suffix") {
      ok = ReadStringField(item, "text", op.text, true, 256, field_message);
    } else if (op.type == "insert_at") {
      // RULE-001: insert text at a code-point position. position is an
      // integer (0-based; negative counts from the end; out-of-range values
      // clamp to the start/end) or the string "start"/"end".
      ok = ReadStringField(item, "text", op.text, true, 256, field_message);
      if (ok) {
        ok = ReadEnumField(item, "target", {"stem", "full"}, "stem", op.target,
                           field_message);
      }
      if (ok && item.contains("position") && !item["position"].is_null() &&
          item["position"].is_string()) {
        const std::string positionText = item["position"].get<std::string>();
        if (positionText == "start") {
          op.insert_position = 0;
        } else if (positionText == "end") {
          op.insert_position = kMaxInsertPosition;
        } else {
          ok = false;
          field_message =
              "position must be an integer, \"start\" or \"end\"";
        }
      } else if (ok) {
        ok = ReadIntField(item, "position", -kMaxInsertPosition,
                          kMaxInsertPosition, 0, op.insert_position,
                          field_message);
      }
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
        ok = ReadEnumField(item, "position", {"prefix", "suffix", "only"},
                           "prefix", op.position, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "mode",
                           {"number", "alpha", "random", "time", "uuid"},
                           "number", op.mode, field_message);
      }
      if (ok) {
        op.format = "yyyyMMddHHmmss";
        ok = ReadStringField(item, "format", op.format, false,
                             kMaxDateFormatLength, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "counter_scope", {"global", "parent"},
                           "global", op.counter_scope, field_message);
      }
      if (ok) {
        ok = ReadSeedField(item, "seed", op.seed, field_message);
      }
      if (ok) {
        ok = ReadIntField(item, "random_length", 0, kMaxRandomLength, 0,
                          op.random_length, field_message);
      }
    } else if (op.type == "name_list") {
      ok = ReadStringField(item, "text", op.text, true, kMaxNameListLength,
                           field_message);
      if (ok) {
        std::string cleaned;
        std::string importCode;
        std::string importMessage;
        if (!ValidateImportText(op.text, cleaned, importCode, importMessage)) {
          ok = false;
          field_code = importCode;
          field_message = importMessage;
        } else {
          op.text = cleaned;
          const std::vector<std::string> lines = SplitLines(cleaned);
          bool any = false;
          for (std::size_t lineIndex = 0; lineIndex < lines.size();
               ++lineIndex) {
            const std::string trimmed = TrimSpaces(lines[lineIndex]);
            if (trimmed.empty()) {
              continue;
            }
            any = true;
            std::string reason;
            if (trimmed.size() > 512 ||
                !ValidateFileNameUtf8(trimmed, reason)) {
              ok = false;
              field_code = "name_list_invalid_name";
              field_message = "line " + std::to_string(lineIndex + 1) +
                              ": invalid imported name: " + trimmed +
                              (reason.empty() ? "" : " (" + reason + ")");
              break;
            }
          }
          if (ok && !any) {
            ok = false;
            field_code = "name_list_empty";
            field_message = "name list must contain at least one name";
          }
        }
      }
    } else if (op.type == "name_map") {
      ok = ReadStringField(item, "text", op.text, true, kMaxNameListLength,
                           field_message);
      if (ok) {
        std::string cleaned;
        std::string importCode;
        std::string importMessage;
        if (!ValidateImportText(op.text, cleaned, importCode, importMessage)) {
          ok = false;
          field_code = importCode;
          field_message = importMessage;
        } else {
          op.text = cleaned;
          const std::vector<std::string> lines = SplitLines(cleaned);
          std::unordered_map<std::string, std::size_t> firstLineByKey;
          for (std::size_t lineIndex = 0; lineIndex < lines.size();
               ++lineIndex) {
            const std::string trimmed = TrimSpaces(lines[lineIndex]);
            if (trimmed.empty()) {
              continue;
            }
            const std::string lineLabel =
                "line " + std::to_string(lineIndex + 1);
            std::size_t separator = trimmed.find("=>");
            std::size_t separatorLength = 2;
            bool tabSeparated = false;
            if (separator == std::string::npos) {
              separator = trimmed.find('\t');
              separatorLength = 1;
              tabSeparated = true;
            }
            if (separator == std::string::npos) {
              ok = false;
              field_code = "name_map_missing_column";
              field_message =
                  lineLabel +
                  ": mapping lines must use old=>new or a tab separator";
              break;
            }
            if (tabSeparated) {
              // CSV/TSV rows with more than two columns are ambiguous; the
              // frontend rejects them too with name_map_extra_columns.
              std::size_t tabCount = 0;
              for (const char character : trimmed) {
                if (character == '\t') {
                  ++tabCount;
                }
              }
              if (tabCount > 1) {
                ok = false;
                field_code = "name_map_extra_columns";
                field_message = lineLabel +
                                ": mapping row has more than two columns";
                break;
              }
            }
            const std::string oldName =
                TrimSpaces(trimmed.substr(0, separator));
            const std::string newName =
                TrimSpaces(trimmed.substr(separator + separatorLength));
            if (oldName.empty()) {
              ok = false;
              field_code = "name_map_missing_key";
              field_message =
                  lineLabel + ": mapping line is missing the old name (key)";
              break;
            }
            if (newName.empty()) {
              ok = false;
              field_code = "name_map_missing_value";
              field_message =
                  lineLabel + ": mapping line is missing the new name";
              break;
            }
            std::string reason;
            if (!ValidateFileNameUtf8(newName, reason)) {
              ok = false;
              field_code = "name_map_invalid_name";
              field_message = lineLabel + ": invalid mapped name: " + newName +
                              (reason.empty() ? "" : " (" + reason + ")");
              break;
            }
            const auto existing = firstLineByKey.find(oldName);
            if (existing != firstLineByKey.end()) {
              ok = false;
              field_code = "name_map_duplicate_key";
              field_message =
                  lineLabel + ": duplicate mapping key: " + oldName +
                  " (first defined on line " +
                  std::to_string(existing->second) + ")";
              break;
            }
            firstLineByKey.emplace(oldName, lineIndex + 1);
            op.name_map.emplace_back(oldName, newName);
          }
          if (ok && op.name_map.empty()) {
            ok = false;
            field_code = "name_map_empty";
            field_message = "name map must contain at least one mapping";
          }
          if (ok) {
            std::sort(op.name_map.begin(), op.name_map.end(),
                      [](const auto& left, const auto& right) {
                        return left.first < right.first;
                      });
          }
        }
      }
    } else if (op.type == "delete_position") {
      ok = ReadIntField(item, "start", 1, 10000, 1, op.start, field_message);
      if (ok) {
        ok = ReadIntField(item, "step", 1, 10000, 1, op.step, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix"}, "prefix",
                           op.position, field_message);
      }
    } else if (op.type == "chinese_convert") {
      ok = ReadEnumField(item, "mode", {"simplified", "traditional"},
                         "simplified", op.mode, field_message);
    } else if (op.type == "pinyin") {
      ok = ReadEnumField(item, "mode", {"full", "initials"}, "full", op.mode,
                         field_message);
    } else if (op.type == "extension") {
      ok = ReadEnumField(item, "mode", {"set", "replace"}, "set", op.mode,
                         field_message);
      if (ok) {
        ok = ReadStringField(item, "text", op.text, true, 32, field_message);
      }
      if (ok) {
        const std::string extension = NormalizeExtension(op.text);
        if (extension.empty()) {
          ok = false;
          field_message = "new extension must not be empty";
        } else {
          for (const char character : extension) {
            if (character == '\\' || character == '/' || character == ':' ||
                character == '*' || character == '?' || character == '"' ||
                character == '<' || character == '>' || character == '|') {
              ok = false;
              field_message = "new extension contains invalid characters";
              break;
            }
          }
        }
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
      if (ok) {
        ok = ReadEnumField(item, "source",
                           {"modified", "created", "accessed"}, "modified",
                           op.source, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "timezone", {"local", "utc"}, "local",
                           op.timezone, field_message);
      }
    } else if (op.type == "template") {
      ok = ReadStringField(item, "text", op.text, true, kMaxTemplateLength,
                           field_message);
      if (ok) {
        ok = ValidateTemplate(op.text, field_message);
      }
    } else if (op.type == "split_template") {
      ok = ReadStringField(item, "delimiter", op.delimiter, true,
                           kMaxDelimiterLength, field_message);
      if (ok) {
        ok = ReadStringField(item, "text", op.text, true, kMaxTemplateLength,
                             field_message);
      }
      if (ok) {
        ok = ValidateSplitTemplate(op.text, field_message);
      }
      if (ok) {
        ok = ReadBoolField(item, "trim_fields", false, op.trim_fields,
                           field_message);
      }
    } else if (op.type == "script") {
      // RULE-017: restricted sandbox script. The source is parsed and
      // statically validated here so forbidden identifiers (eval, require,
      // process, fetch, ...), unknown functions and unsupported syntax are
      // rejected when the rule set is parsed, before any file is inspected.
      ok = ReadStringField(item, "script", op.script, true, kMaxScriptLength,
                           field_message);
      if (ok) {
        std::string scriptCode;
        std::string scriptMessage;
        ok = ValidateScript(op.script, scriptCode, scriptMessage);
        if (!ok) {
          field_code = scriptCode.empty() ? "invalid_script" : scriptCode;
          field_message = scriptMessage;
        }
      }
    } else {
      ok = false;
      field_message = "unsupported rule type: " + op.type;
    }
    if (!ok) {
      code = field_code.empty() ? "invalid_rules" : field_code;
      message = "rule at index " + std::to_string(index) + ": " + field_message;
      return false;
    }
    out.ops.push_back(std::move(op));
  }
  return true;
}

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, const RuleContext& context) {
  if (!context.has_parent_index && RuleSetUsesParentCounters(rules)) {
    PrepareParentCounterState(rules, context.item_index);
  }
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
  const bool isDirectory = IsDirectory(source);
  // Folders are renamed as a whole name; they have no "extension" part.
  std::string stem = isDirectory ? oldName : PathToUtf8(filename.stem());
  std::string extension = isDirectory ? std::string() : PathToUtf8(filename.extension());
  for (std::size_t op_index = 0; op_index < rules.ops.size(); ++op_index) {
    const RuleOp& op = rules.ops[op_index];
    if (op.type == "strip_prefix") {
      const std::string pattern =
          op.pattern.empty() ? std::string(kDefaultStripPattern) : op.pattern;
      const RegexExecOutcome exec = ExecuteRegexSearch(pattern, stem, true);
      if (exec.status != RegexExecStatus::Ok) {
        outcome.code =
            exec.code.empty() ? RegexFailureCode(exec.status) : exec.code;
        outcome.message = exec.message;
        return outcome;
      }
      if (exec.matched) {
        stem.erase(0, std::min(exec.length, stem.size()));
      }
    } else if (op.type == "strip_suffix") {
      const std::string pattern = op.pattern.empty()
                                      ? std::string(kDefaultStripSuffixPattern)
                                      : op.pattern;
      const RegexExecOutcome exec = ExecuteRegexSearch(pattern, stem, false);
      if (exec.status != RegexExecStatus::Ok) {
        outcome.code =
            exec.code.empty() ? RegexFailureCode(exec.status) : exec.code;
        outcome.message = exec.message;
        return outcome;
      }
      if (exec.matched && exec.position + exec.length == stem.size()) {
        stem.erase(exec.position);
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
      const RegexExecOutcome exec =
          ExecuteRegexReplace(op.pattern, stem, op.replacement);
      if (exec.status != RegexExecStatus::Ok) {
        outcome.code =
            exec.code.empty() ? RegexFailureCode(exec.status) : exec.code;
        outcome.message = exec.message;
        return outcome;
      }
      stem = exec.output;
    } else if (op.type == "case") {
      stem = ConvertCase(stem, op.mode.empty() ? "lower" : op.mode);
    } else if (op.type == "add_prefix") {
      stem = op.text + stem;
    } else if (op.type == "add_suffix") {
      stem = stem + op.text;
    } else if (op.type == "insert_at") {
      // RULE-001: insert text at a Unicode code-point position. The position
      // is resolved against the target (stem or full name) and clamped to
      // its bounds; negative positions count from the end.
      const auto resolveIndex = [](int position, std::size_t length) {
        if (position >= 0) {
          const std::size_t positive = static_cast<std::size_t>(position);
          return positive < length ? positive : length;
        }
        const std::size_t fromEnd =
            static_cast<std::size_t>(-static_cast<long long>(position));
        if (fromEnd >= length) {
          return std::size_t{0};
        }
        return length - fromEnd;
      };
      const auto insertInto = [&](const std::string& target) {
        std::vector<std::string> raw;
        DecodeUtf8Codes(target, raw);
        const std::size_t index = resolveIndex(op.insert_position, raw.size());
        std::string result;
        result.reserve(target.size() + op.text.size());
        for (std::size_t i = 0; i < index; ++i) {
          result += raw[i];
        }
        result += op.text;
        for (std::size_t i = index; i < raw.size(); ++i) {
          result += raw[i];
        }
        return result;
      };
      if (op.target == "full" && !isDirectory) {
        // Insert into the complete name (extension included), then split the
        // result again so later rules keep their stem/extension semantics.
        const std::string inserted = insertInto(stem + extension);
        const FsPath insertedPath = Utf8ToPath(inserted);
        const std::string insertedExtension =
            PathToUtf8(insertedPath.extension());
        if (!insertedExtension.empty()) {
          stem = PathToUtf8(insertedPath.stem());
          extension = insertedExtension;
        } else {
          stem = inserted;
          extension.clear();
        }
      } else {
        stem = insertInto(stem);
      }
    } else if (op.type == "trim") {
      stem = TrimAscii(stem, op.mode.empty() ? "both" : op.mode);
    } else if (op.type == "numbering") {
      const bool scoped_parent =
          op.counter_scope == "parent" &&
          (op.mode.empty() || op.mode == "number" || op.mode == "alpha");
      std::size_t effective_index = context.item_index;
      if (scoped_parent) {
        effective_index = context.has_parent_index
                              ? context.parent_index
                              : NextParentCounter(op_index, "n", source);
      }
      const int number =
          op.start + op.step * static_cast<int>(effective_index);
      std::string token;
      if (op.mode == "alpha") {
        token = AlphaNumber(number);
      } else if (op.mode == "random") {
        const int length = op.random_length > 0
                               ? op.random_length
                               : (op.padding > 0 ? op.padding : 6);
        token = RandomToken(context.item_index, length, op.seed);
      } else if (op.mode == "uuid") {
        token = GenerateUuidV4(op.seed, context.item_index);
      } else if (op.mode == "time") {
        token = CurrentLocalTimeText(op.format);
      } else {
        token = FormatNumber(number, op.padding);
      }
      if (op.position == "only") {
        stem = token;
      } else if (op.position == "suffix") {
        stem = stem + op.separator + token;
      } else {
        stem = token + op.separator + stem;
      }
    } else if (op.type == "name_list") {
      const std::vector<std::string> lines = SplitLines(op.text);
      std::vector<std::string> names;
      names.reserve(lines.size());
      for (const std::string& line : lines) {
        const std::string trimmed = TrimSpaces(line);
        if (!trimmed.empty()) {
          names.push_back(trimmed);
        }
      }
      if (context.item_index >= names.size()) {
        outcome.code = "name_list_exhausted";
        outcome.message = "not enough names in the imported list";
        return outcome;
      }
      const std::string imported = names[context.item_index];
      const FsPath importedPath = Utf8ToPath(imported);
      const std::string importedExtension = PathToUtf8(importedPath.extension());
      if (!importedExtension.empty()) {
        stem = PathToUtf8(importedPath.stem());
        extension = importedExtension;
      } else {
        stem = imported;
      }
    } else if (op.type == "name_map") {
      const auto iterator = std::lower_bound(
          op.name_map.begin(), op.name_map.end(), oldName,
          [](const std::pair<std::string, std::string>& entry,
             const std::string& key) { return entry.first < key; });
      if (iterator != op.name_map.end() && iterator->first == oldName) {
        const std::string& mapped = iterator->second;
        if (!isDirectory) {
          const FsPath mappedPath = Utf8ToPath(mapped);
          const std::string mappedExtension =
              PathToUtf8(mappedPath.extension());
          if (!mappedExtension.empty()) {
            stem = PathToUtf8(mappedPath.stem());
            extension = mappedExtension;
          } else {
            stem = mapped;
          }
        } else {
          stem = mapped;
          extension.clear();
        }
      }
    } else if (op.type == "delete_position") {
      const std::size_t length = static_cast<std::size_t>(op.step);
      if (length > 0 && stem.size() > 0) {
        if (op.position == "suffix") {
          const std::size_t startFromEnd =
              static_cast<std::size_t>(op.start);
          if (stem.size() >= startFromEnd) {
            const std::size_t end = stem.size() - startFromEnd + 1;
            const std::size_t begin =
                end > length ? end - length : 0;
            stem.erase(begin, end - begin);
          }
        } else {
          const std::size_t begin =
              static_cast<std::size_t>(op.start) > 0
                  ? static_cast<std::size_t>(op.start) - 1
                  : 0;
          if (begin < stem.size()) {
            stem.erase(begin, std::min(length, stem.size() - begin));
          }
        }
      }
    } else if (op.type == "chinese_convert") {
      stem = MapChinese(stem, op.mode != "traditional");
    } else if (op.type == "pinyin") {
      stem = ConvertPinyin(stem, op.mode.empty() ? "full" : op.mode);
    } else if (op.type == "extension") {
      if (!isDirectory) {
        const std::string normalized = NormalizeExtension(op.text);
        extension = normalized.empty() ? std::string() : "." + normalized;
      }
    } else if (op.type == "date") {
      std::tm timestamp{};
      if (!GetSourceTime(source, op.source.empty() ? "modified" : op.source,
                         op.timezone.empty() ? "local" : op.timezone,
                         timestamp)) {
        outcome.code = "date_unavailable";
        outcome.message = "could not read source " +
                          (op.source.empty() ? std::string("modified")
                                             : op.source) +
                          " time";
        return outcome;
      }
      const std::string value = FormatDateTime(
          timestamp, op.format.empty() ? kDefaultDateFormat : op.format);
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
      MetadataInfo metadata;
      bool metadataLoaded = false;
      std::optional<RelativeDirInfo> relativeInfo;
      std::optional<std::size_t> parentCounterValue;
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
        } else if (token.name == "ancestor") {
          const std::filesystem::path grandparent =
              source.parent_path().parent_path().filename();
          if (grandparent.empty()) {
            outcome.code = "ancestor_unavailable";
            outcome.message = "source grandparent folder has no usable name";
            return outcome;
          }
          rendered += PathToUtf8(grandparent);
        } else if (token.name == "depth" || token.name == "relpath") {
          if (!relativeInfo.has_value()) {
            relativeInfo = ComputeRelativeDirInfo(source, context.base_dir);
          }
          if (token.name == "depth") {
            rendered += std::to_string(relativeInfo->depth);
          } else {
            rendered += relativeInfo->relpath;
          }
        } else if (token.name == "counter") {
          CounterSpec spec;
          std::string specMessage;
          if (!ParseCounterSpec(token.argument, spec, specMessage)) {
            outcome.code = "invalid_rule";
            outcome.message = specMessage;
            return outcome;
          }
          std::size_t ordinal = context.item_index;
          if (spec.parent) {
            if (context.has_parent_index) {
              ordinal = context.parent_index;
            } else {
              if (!parentCounterValue.has_value()) {
                parentCounterValue = NextParentCounter(op_index, "t", source);
              }
              ordinal = *parentCounterValue;
            }
          }
          rendered += FormatNumber(static_cast<int>(ordinal + 1), spec.padding);
        } else if (token.name == "uuid") {
          rendered += GenerateUuidV4(token.argument, context.item_index);
        } else if (token.name == "index") {
          int padding = 0;
          for (const char digit : token.argument) {
            padding = padding * 10 + (digit - '0');
          }
          rendered +=
              FormatNumber(static_cast<int>(context.item_index + 1), padding);
        } else if (token.name == "date") {
          TemplateDateSpec spec;
          std::string specMessage;
          if (!ParseTemplateDateArgument(token.argument, spec, specMessage)) {
            outcome.code = "invalid_rule";
            outcome.message = specMessage;
            return outcome;
          }
          std::tm timestamp{};
          if (!GetSourceTime(source, spec.source, spec.timezone, timestamp)) {
            outcome.code = "date_unavailable";
            outcome.message =
                "could not read source " + spec.source + " time";
            return outcome;
          }
          rendered += FormatDateTime(
              timestamp,
              spec.format.empty() ? std::string(kDefaultDateFormat)
                                  : spec.format);
        } else if (token.name == "size") {
          const std::optional<FileIdentity> identity =
              GetFileIdentity(source);
          if (!identity.has_value()) {
            outcome.code = "metadata_unavailable";
            outcome.message = "could not read source file metadata";
            return outcome;
          }
          rendered += std::to_string(identity->size);
        } else if (token.name == "pinyin") {
          rendered += ConvertPinyin(stem, token.argument == "initials"
                                              ? "initials"
                                              : "full");
        } else if (token.name == "meta") {
          std::string argument = token.argument;
          std::string format;
          const std::size_t colon = argument.find(':');
          if (colon != std::string::npos) {
            format = argument.substr(colon + 1);
            argument = argument.substr(0, colon);
          }
          std::string fallback;
          const std::size_t bar = argument.find('|');
          if (bar != std::string::npos) {
            fallback = argument.substr(bar + 1);
            argument = argument.substr(0, bar);
          }
          if (!metadataLoaded) {
            ReadMetadata(source, metadata);
            metadataLoaded = true;
          }
          std::string value = ResolveMetaField(metadata, argument, format);
          if (value.empty()) {
            value = fallback;
          }
          rendered += value;
        }
      }
      stem = rendered;
      extension.clear();
      if (stem.empty()) {
        outcome.code = "metadata_unavailable";
        outcome.message =
            "template produced an empty name; check template variables or add a fallback";
        return outcome;
      }
    } else if (op.type == "split_template") {
      const std::vector<std::string> fields = SplitLiteral(stem, op.delimiter);
      std::string rendered;
      rendered.reserve(op.text.size() + 32);
      bool sawField = false;
      std::size_t index = 0;
      while (index < op.text.size()) {
        const char character = op.text[index];
        if (character == '{') {
          const std::size_t close = op.text.find('}', index + 1);
          if (close == std::string::npos) {
            outcome.code = "invalid_rule";
            outcome.message = "unclosed field variable";
            return outcome;
          }
          const std::string expression =
              op.text.substr(index + 1, close - index - 1);
          if (!IsDigits(expression)) {
            outcome.code = "invalid_rule";
            outcome.message =
                "split template fields must look like {0}, {1}, ...";
            return outcome;
          }
          int field = 0;
          for (const char digit : expression) {
            field = field * 10 + (digit - '0');
            if (field > kMaxSplitFieldIndex) {
              break;
            }
          }
          if (field > kMaxSplitFieldIndex) {
            outcome.code = "invalid_rule";
            outcome.message = "split template field index is too large";
            return outcome;
          }
          if (field < static_cast<int>(fields.size())) {
            std::string value = fields[static_cast<std::size_t>(field)];
            if (op.trim_fields) {
              value = TrimSpaces(value);
            }
            rendered += value;
          }
          sawField = true;
          index = close + 1;
        } else if (character == '}') {
          outcome.code = "invalid_rule";
          outcome.message = "unexpected '}' in split template";
          return outcome;
        } else {
          rendered += character;
          ++index;
        }
      }
      if (!sawField) {
        outcome.code = "invalid_rule";
        outcome.message = "split template must reference at least one field";
        return outcome;
      }
      if (rendered.empty()) {
        outcome.code = "empty_result";
        outcome.message = "split template produced an empty name";
        return outcome;
      }
      stem = rendered;
    } else if (op.type == "script") {
      // RULE-017: the script returns the complete new file name. It runs in
      // the restricted sandbox (see renamehub/sandbox.hpp); the outcome code
      // is one of script_timeout / script_too_complex / script_error /
      // invalid_script and is propagated to the plan item unchanged.
      ScriptContext scriptContext;
      scriptContext.name = stem;
      scriptContext.ext = extension;
      scriptContext.full = oldName;
      scriptContext.parent = PathToUtf8(source.parent_path().filename());
      scriptContext.index = context.item_index;
      scriptContext.source = source;
      scriptContext.is_directory = isDirectory;
      const ScriptOutcome scriptOutcome =
          RunScript(op.script, scriptContext);
      if (!scriptOutcome.ok) {
        outcome.code =
            scriptOutcome.code.empty() ? "script_error" : scriptOutcome.code;
        outcome.message = scriptOutcome.message;
        return outcome;
      }
      const std::string newName = scriptOutcome.output;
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

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, std::size_t item_index) {
  RuleContext context;
  context.item_index = item_index;
  return ApplyRuleSet(source, rules, context);
}

std::vector<std::size_t> ComputeParentIndices(
    const std::vector<std::string>& sources) {
  std::vector<std::size_t> indices;
  indices.reserve(sources.size());
  std::unordered_map<std::string, std::size_t> counts;
  for (const std::string& source : sources) {
    const std::string key = ParentCounterKey(Utf8ToPath(source));
    indices.push_back(counts[key]++);
  }
  return indices;
}

std::vector<NameOutcome> ApplyRuleSetBatch(
    const std::vector<std::string>& sources, const RuleSet& rules,
    const std::string& base_dir) {
  const std::vector<std::size_t> parent_indices =
      ComputeParentIndices(sources);
  std::vector<NameOutcome> outcomes;
  outcomes.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) {
    RuleContext context;
    context.item_index = index;
    context.parent_index = parent_indices[index];
    context.has_parent_index = true;
    context.base_dir = base_dir;
    outcomes.push_back(ApplyRuleSet(Utf8ToPath(sources[index]), rules, context));
  }
  return outcomes;
}

// Wiring points for include_regex/exclude_regex (planner.hpp, planner.cpp and
// local_hub.cpp are outside the rules module and were intentionally not
// edited):
//   1. planner.hpp: add
//        std::vector<std::string> include_regex;
//        std::vector<std::string> exclude_regex;
//      to rh::Filters.
//   2. local_hub.cpp ParseRequest: after the ReadPatternList calls, invoke
//        ParseRegexFilters(filtersJson, filters.include_regex,
//                           filters.exclude_regex, filtersMessage)
//      and return invalid_filters on failure.
//   3. planner.cpp MatchesFilters: after the glob include/exclude checks,
//      invoke MatchesRegexFilters(name, filters.include_regex,
//      filters.exclude_regex, regexIncluded, message) and return false when
//      !regexIncluded. Glob include and regex include are both required when
//      present; either exclude group rejects the original file name.
bool ValidateRegexPattern(const std::string& pattern, std::string& message) {
  message.clear();
  return ValidateRegex(pattern, message);
}

void SetRegexTimeoutMilliseconds(int milliseconds) {
  if (milliseconds < 1) {
    milliseconds = 1;
  }
  if (milliseconds > kMaxRegexTimeoutMs) {
    milliseconds = kMaxRegexTimeoutMs;
  }
  g_regex_timeout_ms.store(milliseconds);
}

int RegexTimeoutMilliseconds() {
  return g_regex_timeout_ms.load();
}

bool ParseRegexFilters(const nlohmann::json& filters,
                       std::vector<std::string>& include_regex,
                       std::vector<std::string>& exclude_regex,
                       std::string& message) {
  include_regex.clear();
  exclude_regex.clear();
  message.clear();
  if (!filters.is_object()) {
    message = "filters must be an object";
    return false;
  }
  const auto read = [&](const char* key, std::vector<std::string>& out) {
    if (!filters.contains(key) || filters[key].is_null()) {
      return true;
    }
    const auto& value = filters[key];
    if (value.is_string()) {
      out.push_back(value.get<std::string>());
    } else if (value.is_array()) {
      for (const auto& entry : value) {
        if (!entry.is_string()) {
          message = std::string(key) + " patterns must be strings";
          return false;
        }
        out.push_back(entry.get<std::string>());
      }
    } else {
      message = std::string(key) + " must be a string or an array of strings";
      return false;
    }
    if (out.size() > kMaxRegexFilterPatterns) {
      message = std::string(key) + " has too many patterns";
      return false;
    }
    for (const std::string& pattern : out) {
      if (pattern.empty()) {
        message = std::string(key) + " pattern must not be empty";
        return false;
      }
      if (pattern.size() > kMaxRegexFilterLength) {
        message = std::string(key) + " pattern is too long";
        return false;
      }
      std::string regex_message;
      if (!ValidateRegex(pattern, regex_message)) {
        message = std::string(key) + ": " + regex_message;
        return false;
      }
    }
    return true;
  };
  if (!read("include_regex", include_regex)) {
    return false;
  }
  if (!read("exclude_regex", exclude_regex)) {
    return false;
  }
  return true;
}

bool MatchesRegexFilters(const std::string& file_name,
                         const std::vector<std::string>& include_regex,
                         const std::vector<std::string>& exclude_regex,
                         bool& included, std::string& message,
                         std::string* code) {
  included = true;
  message.clear();
  if (code != nullptr) {
    code->clear();
  }
  const auto runPattern = [&](const std::string& pattern, bool& matched) {
    const RegexExecOutcome exec = ExecuteRegexSearch(pattern, file_name, false);
      if (exec.status != RegexExecStatus::Ok) {
        included = false;
        message = exec.message;
        if (code != nullptr) {
          if (!exec.code.empty()) {
            *code = exec.code;
          } else {
            *code = exec.status == RegexExecStatus::CompileError
                        ? "invalid_filters"
                        : RegexFailureCode(exec.status);
          }
        }
        return false;
      }
    matched = exec.matched;
    return true;
  };
  if (!include_regex.empty()) {
    bool matched = false;
    for (const std::string& pattern : include_regex) {
      bool patternMatched = false;
      if (!runPattern(pattern, patternMatched)) {
        return false;
      }
      if (patternMatched) {
        matched = true;
        break;
      }
    }
    if (!matched) {
      included = false;
      return true;
    }
  }
  for (const std::string& pattern : exclude_regex) {
    bool patternMatched = false;
    if (!runPattern(pattern, patternMatched)) {
      return false;
    }
    if (patternMatched) {
      included = false;
      return true;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// RULE-017 script sandbox helpers. These keep script functions consistent
// with the built-in rules: the same regex guard/worker, date formatter,
// Unicode case mapping and pinyin table are reused instead of reimplemented.
// ---------------------------------------------------------------------------

bool ScriptRegexReplace(const std::string& input, const std::string& pattern,
                        const std::string& replacement, int timeout_ms,
                        std::string& output, std::string& code,
                        std::string& message) {
  output.clear();
  code.clear();
  message.clear();
  int budget = timeout_ms;
  if (budget < 1) {
    budget = 1;
  }
  if (budget > kMaxRegexTimeoutMs) {
    budget = kMaxRegexTimeoutMs;
  }
  const RegexExecOutcome exec =
      ExecuteRegexReplace(pattern, input, replacement, budget);
  if (exec.status != RegexExecStatus::Ok) {
    code = exec.code.empty() ? RegexFailureCode(exec.status) : exec.code;
    message = exec.message;
    return false;
  }
  output = exec.output;
  return true;
}

bool ScriptFormatDate(const std::filesystem::path& source,
                      const std::string& format, std::string& output,
                      std::string& message) {
  output.clear();
  message.clear();
  std::string formatMessage;
  if (!ValidateDateFormat(format, formatMessage)) {
    message = formatMessage;
    return false;
  }
  std::tm modified{};
  if (!GetModifiedLocalTime(source, modified)) {
    message = "could not read source modified time";
    return false;
  }
  output = FormatDateTime(
      modified, format.empty() ? std::string(kDefaultDateFormat) : format);
  return true;
}

std::string ScriptCase(const std::string& input, const std::string& mode) {
  if (mode == "upper" || mode == "title" || mode == "capitalize") {
    return ConvertCase(input, mode);
  }
  return ConvertCase(input, "lower");
}

std::string ScriptPinyin(const std::string& input, const std::string& mode) {
  return ConvertPinyin(input, mode == "initials" ? "initials" : "full");
}

}  // namespace rh
