#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace rh {

// RULE-018 optional remote AI assistant (OpenAI-compatible chat completions).
//
// The default assistant is the deterministic local parser in the Web UI
// (apps/web/src/assistant.ts): it is offline and sends nothing. This module is
// the optional remote path and is DISABLED by default. It is a library-level
// building block: the local Hub does not expose an HTTP route for it yet, so
// the UI only uses the local parser.
//
// Configuration comes exclusively from environment variables; nothing is
// written to the database, job records, logs or error messages:
//   RENAMEHUB_AI_ENABLED=1        explicit opt-in (anything else keeps it off)
//   RENAMEHUB_AI_BASE_URL=...     e.g. http://127.0.0.1:11434/v1 (local Ollama)
//                                 or http://host:port/v1; https is rejected by
//                                 this build because it has no TLS support
//   RENAMEHUB_AI_MODEL=...        model name, e.g. qwen2.5:7b
//   RENAMEHUB_AI_API_KEY=...      optional Bearer token; never logged
//   RENAMEHUB_AI_TIMEOUT_MS=...   optional, default 8000, clamped 50..60000
//
// Privacy: only the sanitized user instruction text is sent (control
// characters removed, whitespace collapsed, at most 512 bytes). File names,
// paths, file contents, metadata and batch items are never read or sent.
//
// Safety: the remote response must be a JSON object
// {"rules":[...], "explanations":[...]}. Rules are validated against the
// controlled rule DSL: only the 17 non-script rule types are accepted, at most
// 16 rules, unknown keys are stripped, and the normalized array is parsed with
// ParseRuleSet so malformed patterns or out-of-range parameters are rejected.
// Suggestions are never executed; the caller must still preview and the user
// must still confirm. Script rules are never accepted from the remote model.

struct AssistantRemoteConfig {
  bool enabled = false;
  std::string base_url;
  std::string model;
  std::string api_key;
  int timeout_ms = 8000;
  // Set when the environment opts in but is incomplete/invalid. The message
  // never contains the API key.
  std::string config_error;
};

struct AssistantRemoteResult {
  bool ok = false;
  std::string rules_json;  // normalized JSON array of validated ApiRule objects
  std::vector<std::string> explanations;
  // assistant_disabled | assistant_config | assistant_timeout |
  // assistant_network_error | assistant_http_error |
  // assistant_invalid_request |
  // assistant_invalid_response | assistant_rejected_rules
  std::string code;
  std::string message;
};

// Reads the RENAMEHUB_AI_* environment variables. Never throws.
AssistantRemoteConfig LoadAssistantRemoteConfigFromEnvironment();

// Sanitizes an instruction for the remote request: strips control characters,
// collapses whitespace, trims, and truncates to 512 bytes without splitting a
// UTF-8 sequence.
std::string SanitizeAssistantInstruction(const std::string& instruction);

// Rule types an AI model is allowed to produce (sorted). Never includes
// "script", "name_list" or "name_map".
std::vector<std::string> AssistantAllowedRuleTypes();

// Validates and normalizes a JSON array of AI-proposed rules. On success
// `normalized` is a JSON array containing only whitelisted keys for each rule
// type, already accepted by ParseRuleSet. On failure `code` is
// assistant_rejected_rules and `message` explains the first problem.
bool ValidateAssistantRulesJson(const nlohmann::json& rules,
                                std::string& normalized, std::string& code,
                                std::string& message);

// Calls the configured OpenAI-compatible endpoint and validates its answer.
// Never throws; never logs; never includes the API key in `message`.
// `timeout_ms_override` > 0 overrides config.timeout_ms (clamped 50..60000).
AssistantRemoteResult RequestRemoteRuleSuggestion(
    const AssistantRemoteConfig& config, const std::string& instruction,
    int timeout_ms_override = 0);

}  // namespace rh
