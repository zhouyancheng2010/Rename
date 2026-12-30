#include "renamehub/assistant.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "httplib.h"
#include "nlohmann/json.hpp"
#include "renamehub/rules.hpp"

namespace rh {
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxInstructionBytes = 512;
constexpr std::size_t kMaxRemoteRules = 16;
constexpr int kDefaultTimeoutMs = 8000;
constexpr int kMinTimeoutMs = 50;
constexpr int kMaxTimeoutMs = 60000;

const char* kSystemPrompt =
    "You convert Chinese or English file-rename instructions into RenameHub's "
    "controlled rule DSL. Reply with ONE JSON object only, no prose, no "
    "markdown: {\"rules\":[...],\"explanations\":[\"short reason\",...]}. "
    "Only use these rule types: strip_prefix, strip_suffix, trim, "
    "find_replace, regex_replace, add_prefix, add_suffix, case, numbering, "
    "date, template, parent_name, delete_position, chinese_convert, pinyin, "
    "extension, split_template. Never emit a script rule, never request file, "
    "network or process access, and never include file names, paths or file "
    "contents. Rules run in order and only transform the file name. "
    "Examples: {\"rules\":[{\"type\":\"strip_prefix\"},{\"type\":\"case\","
    "\"mode\":\"lower\"}]} for 'remove leading numbers and lowercase'; "
    "{\"rules\":[{\"type\":\"find_replace\",\"search\":\" \",\"replace\":"
    "\"_\",\"match\":\"all\"},{\"type\":\"case\",\"mode\":\"upper\"}]} for "
    "'replace spaces with underscores and uppercase'.";

std::string Trim(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && (value[begin] == ' ' || value[begin] == '\t' ||
                         value[begin] == '\r' || value[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' ||
                         value[end - 1] == '\r' || value[end - 1] == '\n')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string LowerAscii(std::string value) {
  for (char& ch : value) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return value;
}

std::string ReadEnv(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

bool EnvFlagEnabled(const std::string& value) {
  const std::string lowered = LowerAscii(Trim(value));
  return lowered == "1" || lowered == "true" || lowered == "yes" ||
         lowered == "on";
}

struct ParsedEndpoint {
  bool ok = false;
  std::string authority;
  std::string endpoint;
  std::string error;
};

ParsedEndpoint ParseBaseUrl(const std::string& base_url) {
  ParsedEndpoint parsed;
  const std::string url = Trim(base_url);
  if (url.empty()) {
    parsed.error = "RENAMEHUB_AI_BASE_URL is empty";
    return parsed;
  }
  const std::string lowered = LowerAscii(url);
  if (lowered.rfind("https://", 0) == 0) {
    parsed.error =
        "https endpoints are not supported by this build (no TLS); use an "
        "http:// OpenAI-compatible endpoint such as local Ollama";
    return parsed;
  }
  if (lowered.rfind("http://", 0) != 0) {
    parsed.error = "RENAMEHUB_AI_BASE_URL must start with http://";
    return parsed;
  }
  const std::string rest = url.substr(7);
  const std::size_t slash = rest.find('/');
  const std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  std::string path =
      slash == std::string::npos ? std::string() : rest.substr(slash);
  if (authority.empty()) {
    parsed.error = "RENAMEHUB_AI_BASE_URL has no host";
    return parsed;
  }
  while (!path.empty() && path.back() == '/') {
    path.pop_back();
  }
  const std::string suffix = "/chat/completions";
  if (path.empty()) {
    parsed.endpoint = "/v1" + suffix;
  } else if (path.size() >= suffix.size() &&
             path.compare(path.size() - suffix.size(), suffix.size(),
                          suffix) == 0) {
    parsed.endpoint = path;
  } else {
    parsed.endpoint = path + suffix;
  }
  parsed.ok = true;
  parsed.authority = authority;
  return parsed;
}

const std::vector<std::string>& AllowedTypes() {
  static const std::vector<std::string> kTypes = {
      "add_prefix",     "add_suffix",   "case",
      "chinese_convert", "date",        "delete_position",
      "extension",      "find_replace", "numbering",
      "parent_name",    "pinyin",       "regex_replace",
      "split_template", "strip_prefix", "strip_suffix",
      "template",       "trim"};
  return kTypes;
}

const std::vector<std::string>& AllowedKeysFor(const std::string& type) {
  static const std::vector<std::string> kEmpty;
  static const std::vector<std::string> kPattern = {"pattern"};
  static const std::vector<std::string> kFindReplace = {
      "search", "replace", "match", "case_sensitive"};
  static const std::vector<std::string> kRegex = {"pattern", "replacement"};
  static const std::vector<std::string> kMode = {"mode"};
  static const std::vector<std::string> kText = {"text"};
  static const std::vector<std::string> kNumbering = {
      "start",        "step",       "padding",  "separator", "position",
      "mode",         "format",     "counter_scope", "seed", "random_length"};
  static const std::vector<std::string> kDeletePosition = {"start", "step",
                                                           "position"};
  static const std::vector<std::string> kExtension = {"mode", "text"};
  static const std::vector<std::string> kDate = {"format", "position",
                                                 "separator"};
  static const std::vector<std::string> kSplitTemplate = {
      "delimiter", "text", "trim_fields"};
  if (type == "strip_prefix" || type == "strip_suffix") return kPattern;
  if (type == "find_replace") return kFindReplace;
  if (type == "regex_replace") return kRegex;
  if (type == "case" || type == "trim" || type == "chinese_convert" ||
      type == "pinyin") {
    return kMode;
  }
  if (type == "add_prefix" || type == "add_suffix" || type == "template") {
    return kText;
  }
  if (type == "numbering") return kNumbering;
  if (type == "delete_position") return kDeletePosition;
  if (type == "extension") return kExtension;
  if (type == "date") return kDate;
  if (type == "split_template") return kSplitTemplate;
  return kEmpty;
}

std::string ExtractJsonObject(const std::string& content) {
  const std::size_t first = content.find('{');
  const std::size_t last = content.rfind('}');
  if (first == std::string::npos || last == std::string::npos || last < first) {
    return std::string();
  }
  return content.substr(first, last - first + 1);
}

}  // namespace

AssistantRemoteConfig LoadAssistantRemoteConfigFromEnvironment() {
  AssistantRemoteConfig config;
  const std::string enabled = ReadEnv("RENAMEHUB_AI_ENABLED");
  config.enabled = EnvFlagEnabled(enabled);
  config.base_url = Trim(ReadEnv("RENAMEHUB_AI_BASE_URL"));
  config.model = Trim(ReadEnv("RENAMEHUB_AI_MODEL"));
  config.api_key = Trim(ReadEnv("RENAMEHUB_AI_API_KEY"));
  config.timeout_ms = kDefaultTimeoutMs;
  const std::string timeout_text = Trim(ReadEnv("RENAMEHUB_AI_TIMEOUT_MS"));
  if (!timeout_text.empty()) {
    try {
      const int parsed = std::stoi(timeout_text);
      config.timeout_ms = std::clamp(parsed, kMinTimeoutMs, kMaxTimeoutMs);
    } catch (...) {
      config.timeout_ms = kDefaultTimeoutMs;
    }
  }
  if (!config.enabled) {
    return config;
  }
  if (config.base_url.empty() || config.model.empty()) {
    config.config_error =
        "RENAMEHUB_AI_ENABLED=1 requires RENAMEHUB_AI_BASE_URL and "
        "RENAMEHUB_AI_MODEL (and optionally RENAMEHUB_AI_API_KEY)";
    return config;
  }
  const ParsedEndpoint endpoint = ParseBaseUrl(config.base_url);
  if (!endpoint.ok) {
    config.config_error = endpoint.error;
  }
  return config;
}

std::string SanitizeAssistantInstruction(const std::string& instruction) {
  std::string cleaned;
  cleaned.reserve(std::min<std::size_t>(instruction.size(), 2048));
  bool pending_space = false;
  for (const char raw : instruction) {
    const unsigned char ch = static_cast<unsigned char>(raw);
    if (ch < 0x20 || ch == 0x7F) {
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' ||
          ch == '\f' || ch == '\v') {
        pending_space = true;
      }
      continue;
    }
    if (ch == ' ') {
      pending_space = true;
      continue;
    }
    if (pending_space && !cleaned.empty()) {
      cleaned.push_back(' ');
    }
    pending_space = false;
    cleaned.push_back(static_cast<char>(ch));
  }
  while (!cleaned.empty() && cleaned.back() == ' ') {
    cleaned.pop_back();
  }
  if (cleaned.size() > kMaxInstructionBytes) {
    std::size_t cut = kMaxInstructionBytes;
    while (cut > 0 &&
           (static_cast<unsigned char>(cleaned[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    cleaned.resize(cut);
    while (!cleaned.empty() && cleaned.back() == ' ') {
      cleaned.pop_back();
    }
  }
  return cleaned;
}

std::vector<std::string> AssistantAllowedRuleTypes() { return AllowedTypes(); }

bool ValidateAssistantRulesJson(const json& rules, std::string& normalized,
                                std::string& code, std::string& message) {
  normalized.clear();
  code.clear();
  message.clear();
  if (!rules.is_array()) {
    code = "assistant_rejected_rules";
    message = "AI response 'rules' must be a JSON array";
    return false;
  }
  if (rules.empty()) {
    code = "assistant_rejected_rules";
    message = "AI response contained no rules";
    return false;
  }
  if (rules.size() > kMaxRemoteRules) {
    code = "assistant_rejected_rules";
    message = "AI response contains too many rules (max " +
              std::to_string(kMaxRemoteRules) + ")";
    return false;
  }
  json normalized_rules = json::array();
  for (std::size_t index = 0; index < rules.size(); ++index) {
    const json& rule = rules[index];
    const std::string prefix = "rule at index " + std::to_string(index) + ": ";
    if (!rule.is_object()) {
      code = "assistant_rejected_rules";
      message = prefix + "must be an object";
      return false;
    }
    if (!rule.contains("type") || !rule["type"].is_string()) {
      code = "assistant_rejected_rules";
      message = prefix + "missing string field 'type'";
      return false;
    }
    const std::string type = rule["type"].get<std::string>();
    if (std::find(AllowedTypes().begin(), AllowedTypes().end(), type) ==
        AllowedTypes().end()) {
      code = "assistant_rejected_rules";
      message = prefix + "rule type '" + type +
                "' is not allowed for AI-generated rules";
      return false;
    }
    json normalized_rule = json::object();
    normalized_rule["type"] = type;
    for (const std::string& key : AllowedKeysFor(type)) {
      if (rule.contains(key)) {
        normalized_rule[key] = rule[key];
      }
    }
    normalized_rules.push_back(std::move(normalized_rule));
  }
  RuleSet parsed;
  std::string parse_code;
  std::string parse_message;
  if (!ParseRuleSet(normalized_rules, parsed, parse_code, parse_message)) {
    code = "assistant_rejected_rules";
    message = "AI-generated rules failed DSL validation (" + parse_code +
              "): " + parse_message;
    return false;
  }
  normalized = normalized_rules.dump();
  return true;
}

AssistantRemoteResult RequestRemoteRuleSuggestion(
    const AssistantRemoteConfig& config, const std::string& instruction,
    int timeout_ms_override) {
  AssistantRemoteResult result;
  if (!config.enabled) {
    result.code = "assistant_disabled";
    result.message =
        "remote AI assistant is disabled; set RENAMEHUB_AI_ENABLED=1 and "
        "configure RENAMEHUB_AI_BASE_URL / RENAMEHUB_AI_MODEL to opt in (the "
        "default local parser sends nothing)";
    return result;
  }
  if (!config.config_error.empty()) {
    result.code = "assistant_config";
    result.message = config.config_error;
    return result;
  }
  const ParsedEndpoint endpoint = ParseBaseUrl(config.base_url);
  if (!endpoint.ok) {
    result.code = "assistant_config";
    result.message = endpoint.error;
    return result;
  }
  if (config.model.empty()) {
    result.code = "assistant_config";
    result.message = "RENAMEHUB_AI_MODEL is required";
    return result;
  }
  const std::string sanitized = SanitizeAssistantInstruction(instruction);
  if (sanitized.empty()) {
    result.code = "assistant_invalid_request";
    result.message = "instruction is empty after sanitization";
    return result;
  }
  int timeout_ms =
      timeout_ms_override > 0 ? timeout_ms_override : config.timeout_ms;
  timeout_ms = std::clamp(timeout_ms, kMinTimeoutMs, kMaxTimeoutMs);

  json request;
  request["model"] = config.model;
  request["temperature"] = 0;
  request["stream"] = false;
  request["messages"] = json::array(
      {json{{"role", "system"}, {"content", kSystemPrompt}},
       json{{"role", "user"}, {"content", sanitized}}});
  const std::string body = request.dump();

  httplib::Client client("http://" + endpoint.authority);
  client.set_connection_timeout(std::chrono::milliseconds(timeout_ms));
  client.set_read_timeout(std::chrono::milliseconds(timeout_ms));
  client.set_write_timeout(std::chrono::milliseconds(timeout_ms));
  httplib::Headers headers;
  headers.emplace("Accept", "application/json");
  if (!config.api_key.empty()) {
    headers.emplace("Authorization", "Bearer " + config.api_key);
  }

  auto response =
      client.Post(endpoint.endpoint, headers, body, "application/json");
  if (!response) {
    if (response.error() == httplib::Error::Timeout ||
        response.error() == httplib::Error::ConnectionTimeout) {
      result.code = "assistant_timeout";
      result.message = "remote AI request exceeded the " +
                       std::to_string(timeout_ms) + " ms timeout";
      return result;
    }
    result.code = "assistant_network_error";
    result.message =
        "remote AI request failed: " + httplib::to_string(response.error());
    return result;
  }
  const int status = response->status;
  if (status == 401 || status == 403) {
    result.code = "assistant_http_error";
    result.message = "remote AI endpoint rejected the request (HTTP " +
                     std::to_string(status) +
                     "); check RENAMEHUB_AI_API_KEY";
    return result;
  }
  if (status < 200 || status >= 300) {
    result.code = "assistant_http_error";
    result.message =
        "remote AI endpoint returned HTTP " + std::to_string(status);
    return result;
  }

  const json parsed_body = json::parse(response->body, nullptr, false);
  if (parsed_body.is_discarded() || !parsed_body.is_object()) {
    result.code = "assistant_invalid_response";
    result.message = "remote AI response is not a JSON object";
    return result;
  }
  std::string content;
  if (parsed_body.contains("choices") && parsed_body["choices"].is_array() &&
      !parsed_body["choices"].empty()) {
    const json& choice = parsed_body["choices"][0];
    if (choice.is_object() && choice.contains("message") &&
        choice["message"].is_object() && choice["message"].contains("content") &&
        choice["message"]["content"].is_string()) {
      content = choice["message"]["content"].get<std::string>();
    } else if (choice.is_object() && choice.contains("text") &&
               choice["text"].is_string()) {
      content = choice["text"].get<std::string>();
    }
  }
  if (content.empty()) {
    result.code = "assistant_invalid_response";
    result.message =
        "remote AI response has no choices[0].message.content text";
    return result;
  }
  const std::string json_text = ExtractJsonObject(content);
  if (json_text.empty()) {
    result.code = "assistant_invalid_response";
    result.message = "remote AI content does not contain a JSON object";
    return result;
  }
  const json payload = json::parse(json_text, nullptr, false);
  if (payload.is_discarded() || !payload.is_object() ||
      !payload.contains("rules")) {
    result.code = "assistant_invalid_response";
    result.message = "remote AI content is not a {\"rules\":[...]} object";
    return result;
  }
  std::string normalized;
  std::string validate_code;
  std::string validate_message;
  if (!ValidateAssistantRulesJson(payload["rules"], normalized,
                                  validate_code, validate_message)) {
    result.code = validate_code;
    result.message = validate_message;
    return result;
  }
  if (payload.contains("explanations") && payload["explanations"].is_array()) {
    for (const auto& entry : payload["explanations"]) {
      if (!entry.is_string()) {
        continue;
      }
      std::string explanation = entry.get<std::string>();
      if (explanation.size() > kMaxInstructionBytes) {
        explanation.resize(kMaxInstructionBytes);
      }
      result.explanations.push_back(std::move(explanation));
      if (result.explanations.size() >= kMaxRemoteRules) {
        break;
      }
    }
  }
  result.ok = true;
  result.rules_json = std::move(normalized);
  return result;
}

}  // namespace rh
