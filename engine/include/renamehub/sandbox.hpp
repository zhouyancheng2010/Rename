#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace rh {

// RULE-017: restricted script sandbox used by the `script` rule type.
//
// The sandbox is a deliberately small, self-contained JavaScript-like
// interpreter. It is NOT a JavaScript engine and must not be described as
// one: there is no eval, Function, module loader, host object, prototype
// chain, dynamic property access, network, file system or process API. The
// only host data a script can read is the current item metadata exposed by
// the whitelisted functions below, and the only effect a script can have is
// the string it returns.
//
// Language subset (see ScriptSubsetSummary() for the printable form):
//   statements : let / const / var, if / else, while, for (init; cond; update),
//                break, continue, return, blocks, expression statements
//   expressions: number / string / boolean / null literals, template literals
//                with ${...}, array literals, identifiers, + - * / %, !,
//                && ||, == != === !== < <= > >=, ?:, = += -=, ++ --, calls to
//                whitelisted functions, `.length`, [index]
//   not supported: function declarations/expressions/arrows, classes, object
//                literals, new, this, try/catch, regex literals, spread,
//                destructuring, async/await, import/export, property assignment
//
// Whitelisted host functions:
//   name(), ext(), full(), parent(), index(), isDir()
//   lower(s), upper(s), title(s), capitalize(s)
//   trim(s), trimStart(s), trimEnd(s)
//   replace(s, from, to), replaceFirst(s, from, to)
//   regex(s, pattern, replacement)
//   split(s, sep), join(array, sep), slice(value, start[, end])
//   pad(value, width[, fill]), padStart(s, width[, fill]),
//   padEnd(s, width[, fill]), repeat(s, count)
//   contains(s, needle), startsWith(s, prefix), endsWith(s, suffix)
//   date([format]), pinyin(s[, mode])
//
// Return value contract: the script must finish with `return <string>;` and
// the string is the complete new file name (extension included). Use
// `ext()` to keep the original extension, e.g.
//   return lower(name()) + ext();
//
// Limits (defaults; SetScriptLimits exists for tests and policy overrides):
//   timeout_ms = 50, max_steps = 10000, max_source_length = 4096,
//   max_input_length = 1024, max_output_length = 1024,
//   max_string_length = 4096, max_array_length = 256, max_depth = 32.
//
// Error codes:
//   invalid_script     syntax error, forbidden identifier, unknown function,
//                      too many nodes / variables / nesting, source too long
//   script_timeout     wall-clock execution budget exceeded
//   script_too_complex step budget exceeded, or string / array / output /
//                      input size budget exceeded
//   script_error       runtime error (wrong argument type, invalid regex,
//                      empty result, missing return, division by zero, ...)

struct ScriptLimits {
  int timeout_ms = 50;
  int max_steps = 10000;
  std::size_t max_source_length = 4096;
  std::size_t max_input_length = 1024;
  std::size_t max_output_length = 1024;
  std::size_t max_string_length = 4096;
  std::size_t max_array_length = 256;
  std::size_t max_depth = 32;
};

// Inputs exposed to a script for one item. `name` is the stem (file name
// without extension; full name for directories), `ext` is the extension
// including its leading dot (empty for directories and extension-less files),
// `full` is the original file name, `parent` is the containing folder name
// (empty when unavailable) and `index` is the zero-based position in the
// batch. `source` is used only by date(); the script cannot read its content.
struct ScriptContext {
  std::string name;
  std::string ext;
  std::string full;
  std::string parent;
  std::size_t index = 0;
  std::filesystem::path source;
  bool is_directory = false;
};

struct ScriptOutcome {
  bool ok = false;
  std::string output;
  std::string code;
  std::string message;
};

const ScriptLimits& DefaultScriptLimits();
ScriptLimits CurrentScriptLimits();
// Clamps each value to a safe range before storing it.
void SetScriptLimits(const ScriptLimits& limits);
void ResetScriptLimits();

// Parses and statically validates a script without executing it. Rejects
// syntax errors, forbidden identifiers, unknown functions/identifiers,
// unsupported property access and constructs outside the subset. On failure
// `code` is `invalid_script` (or `script_too_complex` when a static budget is
// exceeded) and `message` explains the problem with line/column information.
bool ValidateScript(const std::string& source, std::string& code,
                    std::string& message);

// Parses, validates and executes a script with an explicit or current limit
// set. Never throws; all failures are reported through ScriptOutcome.
ScriptOutcome RunScript(const std::string& source, const ScriptContext& context,
                        const ScriptLimits& limits);
ScriptOutcome RunScript(const std::string& source,
                        const ScriptContext& context);

// Names of the whitelisted host functions, sorted alphabetically.
std::vector<std::string> ScriptFunctionNames();

// Human-readable summary of the supported subset and limits (English; the
// Web UI carries its own localized copy).
std::string ScriptSubsetSummary();

}  // namespace rh
