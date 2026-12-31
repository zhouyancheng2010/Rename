#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace rh {

// Rule parameters added for rules v2. Every field is optional, so rule JSON
// written for the original 18 rule types keeps working unchanged.
//
// numbering:
//   mode: number | alpha | random | time | uuid
//   seed: optional string or integer seed for random/uuid. Empty keeps the
//         built-in deterministic sequence, which is stable between preview and
//         execute for the same batch order; different seeds diverge.
//   random_length: 1..64 characters (0 = legacy padding, or 6 when padding=0).
//   counter_scope: global | parent. "parent" restarts number/alpha counters
//         from `start` in every parent directory.
//   Multiple numbering rules in one set act as independent counters.
//
// split_template:
//   delimiter: literal separator (1..32 bytes, e.g. "-" or "、").
//   text: rearrangement template using {0}, {1}, ... {N}.
//   trim_fields: trim ASCII whitespace around each field (default false).
//   Consecutive/leading/trailing delimiters keep empty fields; field indices
//   beyond the available fields render as empty strings. The original file
//   extension is preserved.
//
// template variables (in addition to name/ext/parent/index/date/size/pinyin/
// meta):
//   {ancestor}: grandparent directory name; fails with ancestor_unavailable
//               when there is no usable grandparent name.
//   {depth}: number of directory components relative to RuleContext.base_dir
//            (default: filesystem root). C:\work\project\a.pdf -> 2.
//   {relpath}: relative directory path from base_dir, sanitized for filename
//              use (path separators and illegal characters become '_');
//              empty when the source sits directly in base_dir.
//   {counter}: 1-based global batch counter; {counter:3} pads to 3 digits;
//              {counter:parent} restarts per parent directory and
//              {counter:parent:2} pads the parent-local counter.
//   {uuid}: UUID v4 derived from seed + item_index, matching numbering mode
//           "uuid"; {uuid:<seed>} overrides the seed for that reference.
//
// RULE-001 insert_at (new rule type, inserted at a code-point position):
//   {"type":"insert_at","position":<int>,"text":"...","target":"stem|full"}
//   position: zero-based Unicode code-point index. Negative values count from
//             the end (-1 inserts before the last code point). Positions
//             outside the target are clamped to its start/end, so an
//             oversized position appends and -100000 prepends. The accepted
//             JSON range is -10000..10000. The string aliases "start" (0) and
//             "end" (append) are also accepted.
//   text:     inserted text (1..256 bytes, required and non-empty).
//   target:   "stem" (default) inserts into the file stem and keeps the
//             original extension; "full" inserts into the complete name
//             (including the extension) and re-splits the result into
//             stem/extension so later rules behave consistently. Folders are
//             always treated as a single name (no extension).
//
// RULE-003 named capture groups:
//   regex_replace (and strip_prefix/strip_suffix, which only search) accept
//   (?<name>...) named groups. The replacement string accepts ${name} and
//   $<name> in addition to the existing $1..$9 / $& / $' / $` / $$ syntax.
//   Names must match [A-Za-z_][A-Za-z0-9_]* (max 32 characters) and be
//   unique. Named groups share the left-to-right numbering of unnamed
//   capturing groups. Unsupported syntax is reported with a stable code:
//     regex_group_name_invalid      malformed name or unterminated reference
//     regex_group_name_duplicate    the same name is declared twice
//     regex_group_name_unknown      replacement references an undeclared name
//     regex_named_group_unsupported (?P<name>...) or (?'name'...) syntax
//   The existing regex complexity guard, input-length limit and timeout
//   worker run on the translated pattern exactly as before.
//
// RULE-010 date sources and time zones:
//   date rule: {"type":"date","source":"modified|created|accessed",
//               "timezone":"local|utc","format":"yyyyMMdd",...}
//   source defaults to "modified"; timezone defaults to "local" (the
//   behaviour of earlier versions). "utc" formats the raw UTC timestamp.
//   When the requested timestamp is missing (0) or cannot be read, the rule
//   falls back to the modified time; when that is unavailable too the item
//   fails with date_unavailable.
//   template: {date} and {date:<format>} keep working; the new forms are
//   {date:<source>}, {date:<source>:<format>}, {date:utc:<format>},
//   {date:local:<format>} and {date:<source>:<utc|local>:<format>}. The
//   source/timezone keywords are only recognised as the leading colon
//   segments, so a literal format such as HH:mm:ss keeps working. Unknown
//   format tokens are emitted literally; empty format falls back to
//   yyyyMMdd; formats containing braces or longer than 64 bytes are rejected
//   when the rule is parsed.
//
// RULE-016 name import (name_list / name_map) error codes:
//   The imported text is validated when the rule set is parsed. A UTF-8 BOM
//   at the start is stripped, CRLF/LF and blank lines are ignored. Stable
//   codes (message includes the 1-based line number):
//     name_import_invalid_utf8   text is not valid UTF-8 or contains NUL
//     name_list_empty            no usable names
//     name_map_empty             no usable mappings
//     name_map_missing_column    a mapping line has no => / tab separator
//     name_map_missing_key       mapping line has an empty old name
//     name_map_missing_value     mapping line has an empty new name
//     name_map_duplicate_key     the same old name is mapped twice
//     name_map_extra_columns     a tab-separated mapping row has >2 columns
//     name_list_invalid_name     imported name is not a valid Windows name
//     name_map_invalid_name      mapped new name is not a valid Windows name
//   Blank lines are skipped; a list shorter than the batch still reports
//   name_list_exhausted at apply time (unchanged).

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

  // numbering: counter scope. "global" counts across the whole batch;
  // "parent" restarts from `start` in every parent directory. Only numeric
  // and alphabetic counters use the scope; random/uuid/time ignore it.
  std::string counter_scope = "global";
  // numbering random/uuid (and template {uuid:<seed>}): optional reproducible
  // seed. Empty means the built-in deterministic sequence, which is stable
  // between preview and execute for the same batch order.
  std::string seed;
  // numbering random: explicit token length (1..64). 0 keeps the legacy
  // behaviour of using `padding` (or 6 when padding is 0).
  int random_length = 0;
  // split_template: literal field delimiter and whether to trim each field.
  // The rearrangement template lives in `text` and uses {0}, {1}, ... {N}.
  std::string delimiter;
  bool trim_fields = false;
  // RULE-001 insert_at: zero-based code-point insertion position (negative
  // counts from the end) and whether to insert into the stem or full name.
  int insert_position = 0;
  std::string target = "stem";
  // RULE-010 date rule: timestamp source and time zone ("local" or "utc").
  std::string source = "modified";
  std::string timezone = "local";
  // script (RULE-017): source of a restricted sandbox script. The script
  // receives the current name through whitelisted functions (name(), ext(),
  // full(), parent(), index(), ...) and must return the complete new file
  // name as a string. See renamehub/sandbox.hpp for the supported subset and
  // limits. Scripts never get file, network or process access.
  std::string script;
};

struct RuleSet {
  std::vector<RuleOp> ops;
  // Incremented by every ParseRuleSet call. The legacy ApplyRuleSet(source,
  // rules, item_index) overload uses it to detect a new batch for per-parent
  // counters; callers that batch explicitly should use ApplyRuleSetBatch.
  std::uint64_t generation = 0;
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

// Explicit context for callers that already know the batch position. The
// legacy overload below keeps working for single-item callers and for
// planner.cpp; see the comments on ApplyRuleSetBatch for the recommended
// batch wiring.
struct RuleContext {
  std::size_t item_index = 0;
  // Zero-based position of the source within its parent directory. Only
  // consulted when has_parent_index is true; otherwise parent-scoped counters
  // fall back to a sequential per-RuleSet tracker (see ApplyRuleSet).
  std::size_t parent_index = 0;
  bool has_parent_index = false;
  // Optional base directory for {relpath} and {depth}. Empty means the
  // filesystem root (e.g. C:\ on Windows).
  std::string base_dir;
};

// item_index is the zero-based position of the source in the current batch and
// is used by the numbering rule. The default keeps single-file callers simple.
//
// For backward compatibility this overload also maintains per-parent counters
// for numbering rules with counter_scope="parent" (and for the template
// variable {counter:parent}). The tracker is reset whenever the parsed RuleSet
// changes, item_index restarts at 0, or the index stops advancing, so preview
// and execute of the same batch produce identical names. Callers that can
// provide the whole batch at once should prefer ApplyRuleSetBatch, which is
// completely stateless and computes each parent index up front.
NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, std::size_t item_index = 0);

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, const RuleContext& context);

// Computes the zero-based ordinal of each source within its parent directory,
// preserving the order of `sources`. Sources are UTF-8 absolute paths. Callers
// that filter sources should pass only the items that will be processed so
// parent-local counters stay contiguous.
std::vector<std::size_t> ComputeParentIndices(
    const std::vector<std::string>& sources);

// Applies the rule set to every source in order. Numbering rules with
// counter_scope="parent" and {counter:parent} restart in each parent
// directory. base_dir optionally anchors {relpath} and {depth}.
std::vector<NameOutcome> ApplyRuleSetBatch(
    const std::vector<std::string>& sources, const RuleSet& rules,
    const std::string& base_dir = {});

// Regex filename filters (RULE-004). These helpers implement the rules-layer
// part of include_regex/exclude_regex; planner.hpp/local_hub.cpp still need to
// store the patterns and call MatchesRegexFilters (see the implementation
// notes in rules.cpp).
//
// Composition contract: include_regex requires at least one regex match when
// non-empty; exclude_regex rejects the name when any regex matches. Regex
// matching is case-sensitive and always runs against the original file name.
//
// RULE-003 / RULE-019 regex safety:
//   * Patterns are limited to 1024 bytes, nesting to 8 levels, and common
//     catastrophic-backtracking shapes (nested quantifiers, ambiguous
//     quantified alternations, huge repetition counts, quantified
//     variable-length backreferences, adjacent unbounded quantifiers on the
//     same atom) are rejected before compilation with regex_too_complex.
//   * Regex input is limited to 4096 bytes (regex_input_too_long).
//   * Matching runs on a dedicated worker with a wall-clock budget (default
//     250 ms); exceeding it returns regex_timeout instead of blocking the
//     caller. std::regex cannot be cancelled safely, so a timed-out worker is
//     abandoned (detached) and a fresh worker serves later calls; the static
//     complexity guard exists to keep that path rare.
bool ValidateRegexPattern(const std::string& pattern, std::string& message);
void SetRegexTimeoutMilliseconds(int milliseconds);
int RegexTimeoutMilliseconds();

// Parses the optional "include_regex"/"exclude_regex" keys from a filters JSON
// object. Each key may be a single regex string or an array of regex strings
// (unlike glob filters, patterns are NOT split on commas/semicolons so
// quantifiers such as {1,3} survive).
bool ParseRegexFilters(const nlohmann::json& filters,
                       std::vector<std::string>& include_regex,
                       std::vector<std::string>& exclude_regex,
                       std::string& message);

// Applies include_regex/exclude_regex to one original file name. `included` is
// set to true when the name passes both groups. Returns false only when a
// pattern fails to compile (message is filled in).
bool MatchesRegexFilters(const std::string& file_name,
                         const std::vector<std::string>& include_regex,
                         const std::vector<std::string>& exclude_regex,
                         bool& included, std::string& message,
                         std::string* code = nullptr);

// RULE-017 script sandbox helpers. The sandbox module (sandbox.cpp) does not
// reach into the rules internals; these helpers reuse the vetted regex
// guard/worker, date formatter, case conversion and pinyin tables so script
// functions behave exactly like the equivalent built-in rules.
//
// ScriptRegexReplace runs the ECMAScript replacement with the same complexity
// guard and input-length limit as regex_replace, using timeout_ms as the
// wall-clock budget. On failure it returns false and fills code with the same
// error codes as ApplyRuleSet (invalid_rule, regex_too_complex,
// regex_input_too_long, regex_timeout).
bool ScriptRegexReplace(const std::string& input, const std::string& pattern,
                        const std::string& replacement, int timeout_ms,
                        std::string& output, std::string& code,
                        std::string& message);

// ScriptFormatDate formats the source modified time using the same
// yyyy/yy/MM/dd/HH/mm/ss tokens as the date rule.
bool ScriptFormatDate(const std::filesystem::path& source,
                      const std::string& format, std::string& output,
                      std::string& message);

// ScriptCase applies the same Unicode-aware case conversion as the case rule
// (mode: lower | upper | title | capitalize).
std::string ScriptCase(const std::string& input, const std::string& mode);

// ScriptPinyin applies the same pinyin conversion as the pinyin rule
// (mode: full | initials).
std::string ScriptPinyin(const std::string& input, const std::string& mode);

}  // namespace rh
