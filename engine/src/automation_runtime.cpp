#include "renamehub/automation_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#endif

#include "renamehub/automation.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

namespace rh {
namespace {

using json = nlohmann::json;

constexpr const char* kConfigFileName = "automation.json";
constexpr const char* kStateFileName = "automation-state.json";

json MakeOk(json data) {
  return json{{"ok", true}, {"data", std::move(data)}};
}

json MakeError(int& http_status, int status, const std::string& code,
               const std::string& message) {
  http_status = status;
  return json{{"ok", false}, {"code", code}, {"message", message}};
}

std::string IsoTime(TimePoint time) {
  const std::time_t seconds = SystemClock::to_time_t(time);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                    time.time_since_epoch())
                    .count() %
                1000;
  if (millis < 0) {
    millis += 1000;
  }
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec, static_cast<int>(millis));
  return buffer;
}

std::int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             SystemClock::now().time_since_epoch())
      .count();
}

std::string FnvHashHex(const std::string& text) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char byte : text) {
    hash ^= byte;
    hash *= 1099511628211ULL;
  }
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "%016llx",
                static_cast<unsigned long long>(hash));
  return buffer;
}

bool IsTerminalJobState(const std::string& state) {
  return state == "succeeded" || state == "partial" || state == "failed" ||
         state == "cancelled" || state == "undone" || state == "undo_partial";
}

bool ReadFileText(const std::filesystem::path& path, std::string& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size < 0) {
    return false;
  }
  out.resize(static_cast<std::size_t>(size));
  input.seekg(0, std::ios::beg);
  if (size > 0) {
    input.read(out.data(), size);
  }
  return input.good() || input.eof();
}

bool WriteFileAtomic(const std::filesystem::path& path,
                     const std::string& content, std::string& error) {
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      error = "cannot create data directory: " + ec.message();
      return false;
    }
  }
  std::filesystem::path temp = path;
  temp += L".tmp";
  {
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output) {
      error = "cannot open " + PathToUtf8(temp) + " for writing";
      return false;
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.flush();
    if (!output) {
      error = "cannot write " + PathToUtf8(temp);
      return false;
    }
  }
#ifdef _WIN32
  if (!MoveFileExW(temp.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    error = "cannot replace " + PathToUtf8(path);
    std::filesystem::remove(temp, ec);
    return false;
  }
#else
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    error = ec.message();
    std::filesystem::remove(temp, ec);
    return false;
  }
#endif
  return true;
}

bool GetStringField(const json& object, const char* key, std::string& out,
                    bool required, std::string& message) {
  if (!object.is_object() || !object.contains(key) || object[key].is_null()) {
    if (required) {
      message = std::string("field '") + key + "' is required";
      return false;
    }
    return true;
  }
  if (!object[key].is_string()) {
    message = std::string("field '") + key + "' must be a string";
    return false;
  }
  out = object[key].get<std::string>();
  return true;
}

bool GetBoolField(const json& object, const char* key, bool& out,
                  std::string& message) {
  if (!object.is_object() || !object.contains(key) || object[key].is_null()) {
    return true;
  }
  if (!object[key].is_boolean()) {
    message = std::string("field '") + key + "' must be a boolean";
    return false;
  }
  out = object[key].get<bool>();
  return true;
}

bool GetIntField(const json& object, const char* key, long long& out,
                 std::string& message) {
  if (!object.is_object() || !object.contains(key) || object[key].is_null()) {
    return true;
  }
  if (!object[key].is_number_integer() && !object[key].is_number_unsigned()) {
    message = std::string("field '") + key + "' must be an integer";
    return false;
  }
  if (object[key].is_number_unsigned()) {
    const unsigned long long raw = object[key].get<unsigned long long>();
    out = raw > 1000000000000ULL ? 1000000000000LL
                                 : static_cast<long long>(raw);
  } else {
    out = object[key].get<long long>();
  }
  return true;
}

bool GetStringArrayField(const json& object, const char* key,
                         std::vector<std::string>& out, bool& present,
                         std::string& message) {
  present = false;
  if (!object.is_object() || !object.contains(key) || object[key].is_null()) {
    return true;
  }
  if (!object[key].is_array()) {
    message = std::string("field '") + key + "' must be an array of strings";
    return false;
  }
  present = true;
  out.clear();
  for (const auto& entry : object[key]) {
    if (!entry.is_string()) {
      message = std::string("field '") + key + "' must be an array of strings";
      return false;
    }
    out.push_back(entry.get<std::string>());
  }
  return true;
}

std::string ScheduleFingerprint(const Schedule& schedule) {
  return FnvHashHex(ScheduleToJson(schedule).dump());
}

// Expands directory inputs into their files (recursively by default) using the
// same snapshot scanner as the watch engine, which skips hidden/system/temp
// files and reparse points. File inputs are kept as-is.
std::vector<std::string> ExpandTaskPaths(const std::vector<std::string>& paths,
                                         bool recursive) {
  std::vector<std::string> result;
  for (const std::string& path : paths) {
    const FsPath fsPath = Utf8ToPath(path);
    if (IsDirectory(fsPath)) {
      WatchSpec spec;
      spec.path = path;
      spec.recursive = recursive;
      spec.debounce_ms = 0;
      spec.enabled = true;
      Snapshot snapshot;
      std::string code;
      std::string message;
      if (TakeSnapshot(spec, snapshot, code, message)) {
        for (const auto& entry : snapshot) {
          result.push_back(entry.first);
        }
        continue;
      }
    }
    result.push_back(path);
  }
  return result;
}

// Computes the target paths a watch-triggered job would produce so those
// paths can be ignored by the watch engine (prevents self-trigger loops).
std::vector<std::string> PlannedTargets(const json& rulesJson,
                                        const json& outputJson,
                                        const json& conflictJson,
                                        const std::string& kind,
                                        const std::vector<std::string>& paths) {
  std::vector<std::string> targets;
  RuleSet rules;
  std::string code;
  std::string message;
  if (!ParseRuleSet(rulesJson, rules, code, message)) {
    return targets;
  }
  OutputOptions output;
  if (outputJson.is_object()) {
    output.mode = outputJson.value("mode", std::string("inplace"));
    output.dir = outputJson.value("dir", std::string());
    output.verify_hash = outputJson.value("verify_hash", false);
  }
  ConflictOptions conflict;
  if (conflictJson.is_object()) {
    conflict.policy = conflictJson.value("policy", std::string("fail"));
    conflict.backup_dir = conflictJson.value("backup_dir", std::string());
  }
  const bool allowDirectories = kind == "directory" || kind == "mixed";
  const bool allowFiles = kind != "directory";
  const Plan plan = BuildPlan(paths, rules, Filters{}, allowDirectories, output,
                              allowFiles, conflict, {});
  for (const PlanItem& item : plan.items) {
    if (!item.target.empty()) {
      targets.push_back(item.target);
    }
  }
  return targets;
}

bool WebhookMatches(const std::vector<std::string>& patterns,
                    const std::string& type) {
  if (patterns.empty()) {
    return true;
  }
  for (const std::string& pattern : patterns) {
    if (pattern == "*" || pattern == type) {
      return true;
    }
    if (pattern.size() > 2 && pattern.back() == '*' &&
        pattern[pattern.size() - 2] == '.' &&
        type.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) ==
            0) {
      return true;
    }
  }
  return false;
}

#ifdef _WIN32
struct HttpPostResult {
  bool ok = false;
  int status = 0;
  std::string error;
};

HttpPostResult HttpPostJson(
    const std::string& url, const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers,
    int timeout_ms) {
  HttpPostResult result;
  const std::wstring wideUrl = Utf8ToPath(url).wstring();
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  wchar_t host[512] = {0};
  wchar_t path[4096] = {0};
  wchar_t extra[2048] = {0};
  components.lpszHostName = host;
  components.dwHostNameLength = 511;
  components.lpszUrlPath = path;
  components.dwUrlPathLength = 4095;
  components.lpszExtraInfo = extra;
  components.dwExtraInfoLength = 2047;
  if (!WinHttpCrackUrl(wideUrl.c_str(), 0, 0, &components)) {
    result.error = "invalid webhook url";
    return result;
  }
  const bool secure = components.nScheme == INTERNET_SCHEME_HTTPS;
  HINTERNET session = WinHttpOpen(
      L"RenameHub-Automation/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (session == nullptr) {
    result.error = "winhttp open failed";
    return result;
  }
  HINTERNET connection =
      WinHttpConnect(session, host, components.nPort, 0);
  if (connection == nullptr) {
    WinHttpCloseHandle(session);
    result.error = "winhttp connect failed";
    return result;
  }
  std::wstring requestPath = path[0] == L'\0' ? L"/" : path;
  // WinHttpCrackUrl splits the query string into lpszExtraInfo; re-attach it
  // so webhook URLs with query parameters keep working.
  requestPath += extra;
  HINTERNET request = WinHttpOpenRequest(
      connection, L"POST", requestPath.c_str(), nullptr, WINHTTP_NO_REFERER,
      WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
  if (request == nullptr) {
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    result.error = "winhttp open request failed";
    return result;
  }
  WinHttpSetTimeouts(request, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
  std::wstring headerText;
  for (const auto& header : headers) {
    headerText += Utf8ToPath(header.first).wstring() + L": " +
                  Utf8ToPath(header.second).wstring() + L"\r\n";
  }
  const BOOL sent = WinHttpSendRequest(
      request, headerText.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS
                                  : headerText.c_str(),
      headerText.empty() ? 0 : static_cast<DWORD>(-1L),
      const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
      static_cast<DWORD>(body.size()), 0);
  if (!sent) {
    result.error = "winhttp send failed (" + std::to_string(GetLastError()) +
                   ")";
  } else if (!WinHttpReceiveResponse(request, nullptr)) {
    result.error = "winhttp receive failed (" +
                   std::to_string(GetLastError()) + ")";
  } else {
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (WinHttpQueryHeaders(
            request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
            WINHTTP_NO_HEADER_INDEX)) {
      result.status = static_cast<int>(status);
      result.ok = true;
    } else {
      result.error = "winhttp status query failed";
    }
    // Drain the response body so the server can finish cleanly.
    DWORD available = 0;
    while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
      std::vector<char> buffer(available < 4096 ? available : 4096);
      DWORD read = 0;
      if (!WinHttpReadData(request, buffer.data(),
                           static_cast<DWORD>(buffer.size()), &read) ||
          read == 0) {
        break;
      }
    }
  }
  WinHttpCloseHandle(request);
  WinHttpCloseHandle(connection);
  WinHttpCloseHandle(session);
  return result;
}

std::string HmacSha256Hex(const std::string& key, const std::string& data) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                  BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
    return {};
  }
  unsigned char hash[32] = {0};
  const NTSTATUS status =
      BCryptHash(algorithm, reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                 static_cast<ULONG>(key.size()),
                 reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                 static_cast<ULONG>(data.size()), hash,
                 static_cast<ULONG>(sizeof(hash)));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (status != 0) {
    return {};
  }
  static const char* kHex = "0123456789abcdef";
  std::string output;
  output.reserve(64);
  for (const unsigned char byte : hash) {
    output.push_back(kHex[byte >> 4]);
    output.push_back(kHex[byte & 0x0f]);
  }
  return output;
}
#else
struct HttpPostResult {
  bool ok = false;
  int status = 0;
  std::string error;
};

HttpPostResult HttpPostJson(
    const std::string&, const std::string&,
    const std::vector<std::pair<std::string, std::string>>&, int) {
  HttpPostResult result;
  result.error = "webhooks require Windows WinHTTP";
  return result;
}

std::string HmacSha256Hex(const std::string&, const std::string&) {
  return {};
}
#endif

bool ValidateRulesJson(const json& rulesJson, std::string& message) {
  RuleSet rules;
  std::string code;
  if (!ParseRuleSet(rulesJson, rules, code, message)) {
    if (message.empty()) {
      message = "invalid rules_json (" + code + ")";
    }
    return false;
  }
  return true;
}

bool ValidateOutputJson(const json& outputJson, std::string& message) {
  if (!outputJson.is_object()) {
    message = "field 'output' must be a JSON object";
    return false;
  }
  std::string mode = "inplace";
  if (outputJson.contains("mode") && !outputJson["mode"].is_null()) {
    if (!outputJson["mode"].is_string()) {
      message = "output.mode must be a string";
      return false;
    }
    mode = outputJson["mode"].get<std::string>();
  }
  if (mode != "inplace" && mode != "move" && mode != "copy") {
    message = "output.mode must be inplace, move or copy";
    return false;
  }
  std::string dir;
  if (outputJson.contains("dir") && !outputJson["dir"].is_null()) {
    if (!outputJson["dir"].is_string()) {
      message = "output.dir must be a string";
      return false;
    }
    dir = outputJson["dir"].get<std::string>();
  }
  if (mode != "inplace") {
    if (dir.empty() || !IsAbsoluteUtf8(dir)) {
      message = "output.dir must be an absolute path for move/copy";
      return false;
    }
  }
  if (outputJson.contains("verify_hash") &&
      !outputJson["verify_hash"].is_boolean()) {
    message = "output.verify_hash must be a boolean";
    return false;
  }
  return true;
}

bool ValidateConflictJson(const json& conflictJson, std::string& message) {
  if (!conflictJson.is_object()) {
    message = "field 'conflict' must be a JSON object";
    return false;
  }
  std::string policy = "fail";
  if (conflictJson.contains("policy") && !conflictJson["policy"].is_null()) {
    if (!conflictJson["policy"].is_string()) {
      message = "conflict.policy must be a string";
      return false;
    }
    policy = conflictJson["policy"].get<std::string>();
  }
  if (policy != "fail" && policy != "skip" && policy != "suffix" &&
      policy != "replace") {
    message = "conflict.policy must be fail, skip, suffix or replace";
    return false;
  }
  std::string backupDir;
  if (conflictJson.contains("backup_dir") &&
      !conflictJson["backup_dir"].is_null()) {
    if (!conflictJson["backup_dir"].is_string()) {
      message = "conflict.backup_dir must be a string";
      return false;
    }
    backupDir = conflictJson["backup_dir"].get<std::string>();
  }
  if (!backupDir.empty() && !IsAbsoluteUtf8(backupDir)) {
    message = "conflict.backup_dir must be an absolute path";
    return false;
  }
  return true;
}

std::string ValidKind(const json& object, const char* key, std::string& message,
                      bool& ok) {
  std::string kind = "file";
  if (object.contains(key) && !object[key].is_null()) {
    if (!object[key].is_string()) {
      message = std::string("field '") + key + "' must be a string";
      ok = false;
      return kind;
    }
    kind = object[key].get<std::string>();
  }
  if (kind != "file" && kind != "directory" && kind != "mixed") {
    message = std::string("field '") + key + "' must be file, directory or mixed";
    ok = false;
  }
  return kind;
}

}  // namespace

// ===========================================================================
// Impl
// ===========================================================================

struct AutomationRuntime::Impl {
  struct TaskEntry {
    Task task;
    json raw = json::object();
    std::string kind = "file";
    bool recursive = true;
    int priority = 0;
    int max_attempts = 1;
    std::string last_error;
    std::string last_job_id;
    std::int64_t last_fired_ms = 0;
    int fire_count = 0;
  };
  struct WatchEntry {
    json raw = json::object();
    WatchEngine engine;
    std::string task_id;
    json rules = json::array();
    json output = json::object();
    json conflict = json::object();
    std::string kind = "file";
    std::vector<std::string> event_kinds;
    std::string paths_mode = "events";
    std::int64_t self_write_grace_ms = 3000;
    int max_paths_per_trigger = 100;
    int priority = 0;
    int max_attempts = 1;
    std::optional<bool> paused_override;
    std::int64_t last_event_ms = 0;
    std::int64_t last_trigger_ms = 0;
    std::string last_job_id;
    std::string last_error;
    int trigger_count = 0;
  };
  struct WebhookEntry {
    std::string id;
    std::string url;
    std::string secret;
    bool enabled = true;
    std::vector<std::string> events;
    int timeout_ms = 3000;
    int max_retries = 1;
    int retry_delay_ms = 500;
    std::int64_t sent = 0;
    std::int64_t failed = 0;
    int last_status = 0;
    std::string last_error;
    std::int64_t last_delivery_ms = 0;
  };
  struct TrackedJob {
    std::string job_id;
    std::string origin;
    std::string task_id;
    std::string watch_id;
    std::string trigger;
    std::int64_t submitted_ms = 0;
    std::vector<std::string> ignore_paths;
  };
  struct ParsedConfig {
    bool enabled = true;
    int tick_interval_ms = AutomationRuntime::kDefaultTickIntervalMs;
    int max_events = 200;
    std::vector<TaskEntry> tasks;
    std::vector<WatchEntry> watches;
    std::vector<WebhookEntry> webhooks;
  };

  std::filesystem::path data_dir;
  std::filesystem::path config_path;
  std::filesystem::path state_path;
  AutomationJobBackend backend;

  mutable std::mutex mutex;
  std::condition_variable cv;
  std::thread thread;
  std::atomic<bool> running{false};
  std::atomic<bool> stop_requested{false};
  bool loaded = false;
  bool config_exists = false;
  std::string load_error;
  std::string runtime_error;

  bool enabled = false;
  int tick_interval_ms = AutomationRuntime::kDefaultTickIntervalMs;
  int max_events = 200;
  std::vector<TaskEntry> tasks;
  std::vector<WatchEntry> watches;
  std::vector<WebhookEntry> webhooks;
  std::map<std::string, TrackedJob> tracked;
  std::vector<json> events;
  std::int64_t next_event_id = 1;
  std::int64_t last_tick_ms = 0;
  std::int64_t started_at_ms = 0;
  std::int64_t tick_count = 0;
  std::int64_t config_updated_ms = 0;
  json stats = json::object();

  Impl(std::filesystem::path directory, AutomationJobBackend job_backend)
      : data_dir(std::move(directory)),
        config_path(data_dir / Utf8ToPath(kConfigFileName)),
        state_path(data_dir / Utf8ToPath(kStateFileName)),
        backend(std::move(job_backend)) {
    ResetStats();
  }

  void ResetStats() {
    stats = json{
        {"tasks_fired", 0},      {"tasks_skipped", 0},
        {"tasks_missed", 0},     {"task_errors", 0},
        {"watches_triggered", 0}, {"watch_errors", 0},
        {"jobs_submitted", 0},   {"jobs_succeeded", 0},
        {"jobs_failed", 0},      {"jobs_cancelled", 0},
        {"webhook_sent", 0},     {"webhook_failed", 0},
        {"manual_runs", 0},
    };
  }

  void IncrementStat(const char* name, int delta = 1) {
    const int current = stats.value(name, 0);
    stats[name] = current + delta;
  }

  // --- event helpers -------------------------------------------------------

  json MakeEventLocked(const std::string& type, const std::string& level,
                       const std::string& message, const std::string& task_id,
                       const std::string& watch_id,
                       const std::string& job_id, const json& data,
                       TimePoint now) {
    json event;
    const std::int64_t seq = next_event_id++;
    event["id"] = "evt-" + std::to_string(seq);
    event["seq"] = seq;
    event["type"] = type;
    event["level"] = level;
    event["time"] = IsoTime(now);
    event["timestamp_ms"] = ToEpochMillis(now);
    event["message"] = message;
    event["task_id"] = task_id;
    event["watch_id"] = watch_id;
    event["job_id"] = job_id;
    if (!data.is_null()) {
      event["data"] = data;
    }
    events.push_back(event);
    if (max_events > 0 &&
        static_cast<int>(events.size()) > max_events) {
      events.erase(events.begin(),
                   events.begin() +
                       (static_cast<int>(events.size()) - max_events));
    }
    return event;
  }

  std::string TaskName(const std::string& task_id) const {
    for (const auto& entry : tasks) {
      if (entry.task.id == task_id) {
        return entry.task.name.empty() ? entry.task.id : entry.task.name;
      }
    }
    return task_id;
  }

  // --- config parsing ------------------------------------------------------

  bool ParseConfig(const json& config, ParsedConfig& out, std::string& code,
                   std::string& message) {
    code = "invalid_config";
    if (!config.is_object()) {
      message = "automation config must be a JSON object";
      return false;
    }
    out = ParsedConfig{};
    if (!GetBoolField(config, "enabled", out.enabled, message)) {
      return false;
    }
    long long tick = out.tick_interval_ms;
    if (!GetIntField(config, "tick_interval_ms", tick, message)) {
      return false;
    }
    if (tick < 50 || tick > 60000) {
      message = "tick_interval_ms must be between 50 and 60000";
      return false;
    }
    out.tick_interval_ms = static_cast<int>(tick);
    if (config.contains("notifications") && !config["notifications"].is_null()) {
      if (!config["notifications"].is_object()) {
        message = "field 'notifications' must be an object";
        return false;
      }
      long long maxEntries = out.max_events;
      if (!GetIntField(config["notifications"], "max_entries", maxEntries,
                       message)) {
        return false;
      }
      if (maxEntries < 1 || maxEntries > 1000) {
        message = "notifications.max_entries must be between 1 and 1000";
        return false;
      }
      out.max_events = static_cast<int>(maxEntries);
    }

    // --- tasks ---
    if (config.contains("tasks") && !config["tasks"].is_null()) {
      if (!config["tasks"].is_array()) {
        message = "field 'tasks' must be an array";
        return false;
      }
      std::vector<std::string> ids;
      for (std::size_t index = 0; index < config["tasks"].size(); ++index) {
        const json& raw = config["tasks"][index];
        const std::string prefix =
            "task[" + std::to_string(index) + "]: ";
        if (!raw.is_object()) {
          message = prefix + "task must be an object";
          return false;
        }
        TaskEntry entry;
        entry.raw = raw;
        std::string taskCode;
        std::string taskMessage;
        if (!TaskFromJson(raw, entry.task, taskCode, taskMessage)) {
          code = taskCode.empty() ? "invalid_task" : taskCode;
          message = prefix + taskMessage;
          return false;
        }
        if (entry.task.paths.empty()) {
          code = "invalid_task";
          message = prefix + "task '" + entry.task.id +
                    "' must define at least one path";
          return false;
        }
        for (const std::string& path : entry.task.paths) {
          if (!IsAbsoluteUtf8(path)) {
            code = "invalid_task";
            message = prefix + "task paths must be absolute: " + path;
            return false;
          }
        }
        if (std::find(ids.begin(), ids.end(), entry.task.id) != ids.end()) {
          code = "duplicate_task_id";
          message = prefix + "duplicate task id '" + entry.task.id + "'";
          return false;
        }
        ids.push_back(entry.task.id);
        if (!ValidateRulesJson(entry.task.rules, taskMessage)) {
          code = "invalid_task";
          message = prefix + "task '" + entry.task.id + "': " + taskMessage;
          return false;
        }
        if (!ValidateOutputJson(entry.task.output, taskMessage)) {
          code = "invalid_task";
          message = prefix + "task '" + entry.task.id + "': " + taskMessage;
          return false;
        }
        if (!ValidateConflictJson(entry.task.conflict, taskMessage)) {
          code = "invalid_task";
          message = prefix + "task '" + entry.task.id + "': " + taskMessage;
          return false;
        }
        bool ok = true;
        entry.kind = ValidKind(raw, "kind", taskMessage, ok);
        if (!ok) {
          code = "invalid_task";
          message = prefix + taskMessage;
          return false;
        }
        if (!GetBoolField(raw, "recursive", entry.recursive, taskMessage)) {
          code = "invalid_task";
          message = prefix + taskMessage;
          return false;
        }
        long long priority = entry.priority;
        if (!GetIntField(raw, "priority", priority, taskMessage)) {
          code = "invalid_task";
          message = prefix + taskMessage;
          return false;
        }
        if (priority < -100000 || priority > 100000) {
          code = "invalid_task";
          message = prefix + "priority must be between -100000 and 100000";
          return false;
        }
        entry.priority = static_cast<int>(priority);
        long long maxAttempts = entry.max_attempts;
        if (!GetIntField(raw, "max_attempts", maxAttempts, taskMessage)) {
          code = "invalid_task";
          message = prefix + taskMessage;
          return false;
        }
        if (maxAttempts < 1 || maxAttempts > 10) {
          code = "invalid_task";
          message = prefix + "max_attempts must be between 1 and 10";
          return false;
        }
        entry.max_attempts = static_cast<int>(maxAttempts);
        out.tasks.push_back(std::move(entry));
      }
    }

    // --- watches ---
    if (config.contains("watches") && !config["watches"].is_null()) {
      if (!config["watches"].is_array()) {
        message = "field 'watches' must be an array";
        return false;
      }
      std::vector<std::string> ids;
      for (std::size_t index = 0; index < config["watches"].size(); ++index) {
        const json& raw = config["watches"][index];
        const std::string prefix =
            "watch[" + std::to_string(index) + "]: ";
        if (!raw.is_object()) {
          message = prefix + "watch must be an object";
          return false;
        }
        WatchEntry entry;
        entry.raw = raw;
        WatchSpec spec;
        std::string watchCode;
        std::string watchMessage;
        if (!WatchSpecFromJson(raw, spec, watchCode, watchMessage)) {
          code = watchCode.empty() ? "invalid_watch" : watchCode;
          message = prefix + watchMessage;
          return false;
        }
        std::string id;
        if (!GetStringField(raw, "id", id, true, watchMessage) ||
            id.empty()) {
          code = "invalid_watch";
          message = prefix + "watch id is required";
          return false;
        }
        spec.id = id;
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) {
          code = "duplicate_watch_id";
          message = prefix + "duplicate watch id '" + id + "'";
          return false;
        }
        ids.push_back(id);
        if (!IsAbsoluteUtf8(spec.path)) {
          code = "invalid_watch";
          message = prefix + "watch path must be absolute: " + spec.path;
          return false;
        }
        std::string watchName;
        if (!GetStringField(raw, "name", watchName, false, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (spec.debounce_ms > 600000) {
          code = "invalid_watch";
          message = prefix + "debounce_ms must be at most 600000";
          return false;
        }
        if (!GetStringField(raw, "task_id", entry.task_id, false,
                            watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (!entry.task_id.empty() &&
            std::find_if(out.tasks.begin(), out.tasks.end(),
                         [&](const TaskEntry& task) {
                           return task.task.id == entry.task_id;
                         }) == out.tasks.end()) {
          code = "invalid_watch";
          message = prefix + "watch references unknown task_id '" +
                    entry.task_id + "'";
          return false;
        }
        const json* rulesPtr = nullptr;
        if (raw.contains("rules_json") && !raw["rules_json"].is_null()) {
          rulesPtr = &raw["rules_json"];
        } else if (raw.contains("rules") && !raw["rules"].is_null()) {
          rulesPtr = &raw["rules"];
        }
        if (rulesPtr != nullptr) {
          if (!rulesPtr->is_array()) {
            code = "invalid_watch";
            message = prefix + "field 'rules_json' must be a JSON array";
            return false;
          }
          entry.rules = *rulesPtr;
        }
        if (!ValidateRulesJson(entry.rules, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (raw.contains("output") && !raw["output"].is_null()) {
          entry.output = raw["output"];
        }
        if (raw.contains("conflict") && !raw["conflict"].is_null()) {
          entry.conflict = raw["conflict"];
        }
        if (!ValidateOutputJson(entry.output, watchMessage) ||
            !ValidateConflictJson(entry.conflict, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        bool kindOk = true;
        entry.kind = ValidKind(raw, "kind", watchMessage, kindOk);
        if (!kindOk) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        bool present = false;
        if (!GetStringArrayField(raw, "event_kinds", entry.event_kinds,
                                 present, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (!present) {
          entry.event_kinds = {"added", "modified"};
        }
        for (const std::string& kind : entry.event_kinds) {
          if (kind != "added" && kind != "modified" && kind != "removed") {
            code = "invalid_watch";
            message = prefix + "event_kinds entries must be added, modified or removed";
            return false;
          }
        }
        if (!GetStringField(raw, "paths_mode", entry.paths_mode, false,
                            watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (entry.paths_mode.empty()) {
          entry.paths_mode = "events";
        }
        if (entry.paths_mode != "events" && entry.paths_mode != "task") {
          code = "invalid_watch";
          message = prefix + "paths_mode must be events or task";
          return false;
        }
        long long grace = entry.self_write_grace_ms;
        if (!GetIntField(raw, "self_write_grace_ms", grace, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (grace < 0 || grace > 600000) {
          code = "invalid_watch";
          message = prefix + "self_write_grace_ms must be between 0 and 600000";
          return false;
        }
        entry.self_write_grace_ms = grace;
        long long maxPaths = entry.max_paths_per_trigger;
        if (!GetIntField(raw, "max_paths_per_trigger", maxPaths, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        if (maxPaths < 1 || maxPaths > 1000) {
          code = "invalid_watch";
          message = prefix + "max_paths_per_trigger must be between 1 and 1000";
          return false;
        }
        entry.max_paths_per_trigger = static_cast<int>(maxPaths);
        long long priority = entry.priority;
        if (!GetIntField(raw, "priority", priority, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        entry.priority = static_cast<int>(std::clamp<long long>(
            priority, -100000, 100000));
        long long maxAttempts = entry.max_attempts;
        if (!GetIntField(raw, "max_attempts", maxAttempts, watchMessage)) {
          code = "invalid_watch";
          message = prefix + watchMessage;
          return false;
        }
        entry.max_attempts = static_cast<int>(
            std::clamp<long long>(maxAttempts, 1, 10));
        if (raw.contains("paused") && raw["paused"].is_boolean()) {
          entry.paused_override = raw["paused"].get<bool>();
        }
        entry.engine = WatchEngine(spec);
        if (entry.paused_override.value_or(false)) {
          entry.engine.Pause();
        }
        out.watches.push_back(std::move(entry));
      }
    }

    // --- webhooks ---
    if (config.contains("webhooks") && !config["webhooks"].is_null()) {
      if (!config["webhooks"].is_array()) {
        message = "field 'webhooks' must be an array";
        return false;
      }
      std::vector<std::string> ids;
      for (std::size_t index = 0; index < config["webhooks"].size(); ++index) {
        const json& raw = config["webhooks"][index];
        const std::string prefix =
            "webhook[" + std::to_string(index) + "]: ";
        if (!raw.is_object()) {
          message = prefix + "webhook must be an object";
          return false;
        }
        WebhookEntry entry;
        std::string webhookMessage;
        if (!GetStringField(raw, "id", entry.id, true, webhookMessage) ||
            entry.id.empty()) {
          code = "invalid_webhook";
          message = prefix + "webhook id is required";
          return false;
        }
        if (std::find(ids.begin(), ids.end(), entry.id) != ids.end()) {
          code = "duplicate_webhook_id";
          message = prefix + "duplicate webhook id '" + entry.id + "'";
          return false;
        }
        ids.push_back(entry.id);
        if (!GetStringField(raw, "url", entry.url, true, webhookMessage)) {
          code = "invalid_webhook";
          message = prefix + webhookMessage;
          return false;
        }
        const bool isHttp = entry.url.rfind("http://", 0) == 0;
        const bool isHttps = entry.url.rfind("https://", 0) == 0;
        if ((!isHttp && !isHttps) || entry.url.size() > 2048 ||
            entry.url.size() <= (isHttps ? 8u : 7u)) {
          code = "invalid_webhook";
          message = prefix + "url must be an http:// or https:// URL";
          return false;
        }
        if (!GetBoolField(raw, "enabled", entry.enabled, webhookMessage)) {
          code = "invalid_webhook";
          message = prefix + webhookMessage;
          return false;
        }
        bool present = false;
        if (!GetStringArrayField(raw, "events", entry.events, present,
                                 webhookMessage)) {
          code = "invalid_webhook";
          message = prefix + webhookMessage;
          return false;
        }
        if (!present || entry.events.empty()) {
          entry.events = {"*"};
        }
        for (const std::string& event : entry.events) {
          if (event.empty() || event.size() > 64) {
            code = "invalid_webhook";
            message = prefix + "event names must be 1..64 characters";
            return false;
          }
        }
        if (!GetStringField(raw, "secret", entry.secret, false,
                            webhookMessage)) {
          code = "invalid_webhook";
          message = prefix + webhookMessage;
          return false;
        }
        if (entry.secret.size() > 256) {
          code = "invalid_webhook";
          message = prefix + "secret must be at most 256 characters";
          return false;
        }
        long long timeout = entry.timeout_ms;
        if (!GetIntField(raw, "timeout_ms", timeout, webhookMessage) ||
            timeout < 100 || timeout > 30000) {
          code = "invalid_webhook";
          message = prefix + "timeout_ms must be between 100 and 30000";
          return false;
        }
        entry.timeout_ms = static_cast<int>(timeout);
        long long maxRetries = entry.max_retries;
        if (!GetIntField(raw, "max_retries", maxRetries, webhookMessage) ||
            maxRetries < 0 || maxRetries > 5) {
          code = "invalid_webhook";
          message = prefix + "max_retries must be between 0 and 5";
          return false;
        }
        entry.max_retries = static_cast<int>(maxRetries);
        long long retryDelay = entry.retry_delay_ms;
        if (!GetIntField(raw, "retry_delay_ms", retryDelay, webhookMessage) ||
            retryDelay < 0 || retryDelay > 10000) {
          code = "invalid_webhook";
          message = prefix + "retry_delay_ms must be between 0 and 10000";
          return false;
        }
        entry.retry_delay_ms = static_cast<int>(retryDelay);
        out.webhooks.push_back(std::move(entry));
      }
    }
    code.clear();
    message.clear();
    return true;
  }

  void ApplyParsedConfigLocked(ParsedConfig&& parsed, bool preserve_runtime) {
    enabled = parsed.enabled;
    tick_interval_ms = parsed.tick_interval_ms;
    max_events = parsed.max_events;
    // Tasks: preserve runtime schedule/stat fields for unchanged tasks.
    std::vector<TaskEntry> newTasks;
    newTasks.reserve(parsed.tasks.size());
    for (TaskEntry& incoming : parsed.tasks) {
      if (preserve_runtime) {
        for (const TaskEntry& existing : tasks) {
          if (existing.task.id != incoming.task.id) {
            continue;
          }
          const bool sameSchedule =
              ScheduleFingerprint(existing.task.schedule) ==
              ScheduleFingerprint(incoming.task.schedule);
          if (sameSchedule) {
            incoming.task.last_run = existing.task.last_run;
            incoming.task.next_run = existing.task.next_run;
          } else {
            if (!incoming.task.last_run.has_value()) {
              incoming.task.last_run = existing.task.last_run;
            }
            // A changed schedule invalidates the stored next occurrence; the
            // scheduler recomputes it on the next tick. (Config round-trips
            // always carry the old next_run in the raw JSON, so it must not be
            // trusted after a schedule edit.)
            incoming.task.next_run.reset();
          }
          incoming.last_error = existing.last_error;
          incoming.last_job_id = existing.last_job_id;
          incoming.last_fired_ms = existing.last_fired_ms;
          incoming.fire_count = existing.fire_count;
          break;
        }
      }
      newTasks.push_back(std::move(incoming));
    }
    tasks = std::move(newTasks);
    // Watches: preserve engine baseline/pending/paused for the same id+path.
    std::vector<WatchEntry> newWatches;
    newWatches.reserve(parsed.watches.size());
    for (WatchEntry& incoming : parsed.watches) {
      if (preserve_runtime) {
        for (const WatchEntry& existing : watches) {
          if (existing.engine.spec().id != incoming.engine.spec().id) {
            continue;
          }
          if (existing.engine.spec().path == incoming.engine.spec().path) {
            const WatchSpec spec = incoming.engine.spec();
            incoming.engine = existing.engine;
            incoming.engine.spec() = spec;
            if (incoming.paused_override.has_value()) {
              if (*incoming.paused_override) {
                incoming.engine.Pause();
              } else {
                incoming.engine.Resume();
              }
            }
            incoming.last_event_ms = existing.last_event_ms;
            incoming.last_trigger_ms = existing.last_trigger_ms;
            incoming.last_job_id = existing.last_job_id;
            incoming.last_error = existing.last_error;
            incoming.trigger_count = existing.trigger_count;
          }
          break;
        }
      }
      newWatches.push_back(std::move(incoming));
    }
    watches = std::move(newWatches);
    // Webhooks: preserve delivery stats for the same id+url.
    std::vector<WebhookEntry> newWebhooks;
    newWebhooks.reserve(parsed.webhooks.size());
    for (WebhookEntry& incoming : parsed.webhooks) {
      if (preserve_runtime) {
        for (const WebhookEntry& existing : webhooks) {
          if (existing.id == incoming.id && existing.url == incoming.url) {
            incoming.sent = existing.sent;
            incoming.failed = existing.failed;
            incoming.last_status = existing.last_status;
            incoming.last_error = existing.last_error;
            incoming.last_delivery_ms = existing.last_delivery_ms;
            break;
          }
        }
      }
      newWebhooks.push_back(std::move(incoming));
    }
    webhooks = std::move(newWebhooks);
  }

  // --- persistence ---------------------------------------------------------

  json TaskConfigJsonLocked(const TaskEntry& entry) const {
    json value = entry.raw.is_object() ? entry.raw : json::object();
    // Runtime fields come from the live task, never from the stale raw copy.
    value.erase("last_run");
    value.erase("next_run");
    const json canonical = TaskToJson(entry.task);
    for (auto it = canonical.begin(); it != canonical.end(); ++it) {
      value[it.key()] = it.value();
    }
    value["kind"] = entry.kind;
    value["recursive"] = entry.recursive;
    value["priority"] = entry.priority;
    value["max_attempts"] = entry.max_attempts;
    return value;
  }

  json WatchConfigJsonLocked(const WatchEntry& entry) const {
    json value = entry.raw.is_object() ? entry.raw : json::object();
    const WatchSpec& spec = entry.engine.spec();
    value["id"] = spec.id;
    value["path"] = spec.path;
    value["recursive"] = spec.recursive;
    value["debounce_ms"] = spec.debounce_ms;
    value["enabled"] = spec.enabled;
    value["ignore_paths"] = spec.ignore_paths;
    value["exclude_dirs"] = spec.exclude_dirs;
    value["ignore_patterns"] = spec.ignore_patterns;
    value["ignore_until_ms"] = 0;
    if (!entry.task_id.empty()) {
      value["task_id"] = entry.task_id;
    } else if (value.contains("task_id")) {
      value["task_id"] = "";
    }
    value["rules_json"] = entry.rules;
    value["output"] = entry.output;
    value["conflict"] = entry.conflict;
    value["kind"] = entry.kind;
    value["event_kinds"] = entry.event_kinds;
    value["paths_mode"] = entry.paths_mode;
    value["self_write_grace_ms"] = entry.self_write_grace_ms;
    value["max_paths_per_trigger"] = entry.max_paths_per_trigger;
    value["priority"] = entry.priority;
    value["max_attempts"] = entry.max_attempts;
    value["paused"] = entry.engine.paused();
    return value;
  }

  json WebhookConfigJsonLocked(const WebhookEntry& entry) const {
    json value;
    value["id"] = entry.id;
    value["url"] = entry.url;
    value["enabled"] = entry.enabled;
    value["events"] = entry.events;
    if (!entry.secret.empty()) {
      value["secret"] = entry.secret;
    }
    value["timeout_ms"] = entry.timeout_ms;
    value["max_retries"] = entry.max_retries;
    value["retry_delay_ms"] = entry.retry_delay_ms;
    return value;
  }

  json ConfigJsonLocked() const {
    json tasksJson = json::array();
    for (const TaskEntry& entry : tasks) {
      tasksJson.push_back(TaskConfigJsonLocked(entry));
    }
    json watchesJson = json::array();
    for (const WatchEntry& entry : watches) {
      watchesJson.push_back(WatchConfigJsonLocked(entry));
    }
    json webhooksJson = json::array();
    for (const WebhookEntry& entry : webhooks) {
      webhooksJson.push_back(WebhookConfigJsonLocked(entry));
    }
    return json{
        {"version", 1},
        {"enabled", enabled},
        {"tick_interval_ms", tick_interval_ms},
        {"notifications", {{"max_entries", max_events}}},
        {"tasks", std::move(tasksJson)},
        {"watches", std::move(watchesJson)},
        {"webhooks", std::move(webhooksJson)},
    };
  }

  bool PersistConfigLocked(std::string& code, std::string& message) {
    std::string error;
    if (!WriteFileAtomic(config_path, ConfigJsonLocked().dump(2), error)) {
      code = "config_write_failed";
      message = error;
      runtime_error = "cannot write automation.json: " + error;
      return false;
    }
    config_exists = true;
    return true;
  }

  json BuildStateJsonLocked() const {
    json state;
    state["version"] = 1;
    state["saved_at_ms"] = NowMs();
    state["next_event_id"] = next_event_id;
    state["tick_count"] = tick_count;
    state["last_tick_ms"] = last_tick_ms;
    state["started_at_ms"] = started_at_ms;
    state["stats"] = stats;
    state["events"] = events;
    json tasksJson = json::array();
    for (const TaskEntry& entry : tasks) {
      json item;
      item["id"] = entry.task.id;
      item["schedule"] = ScheduleFingerprint(entry.task.schedule);
      if (entry.task.last_run.has_value()) {
        item["last_run"] = ToEpochSeconds(*entry.task.last_run);
      }
      if (entry.task.next_run.has_value()) {
        item["next_run"] = ToEpochSeconds(*entry.task.next_run);
      }
      item["last_error"] = entry.last_error;
      item["last_job_id"] = entry.last_job_id;
      item["last_fired_ms"] = entry.last_fired_ms;
      item["fire_count"] = entry.fire_count;
      tasksJson.push_back(std::move(item));
    }
    state["tasks"] = std::move(tasksJson);
    json watchesJson = json::array();
    for (const WatchEntry& entry : watches) {
      json item;
      item["id"] = entry.engine.spec().id;
      item["state"] = entry.engine.ToJson();
      item["last_event_ms"] = entry.last_event_ms;
      item["last_trigger_ms"] = entry.last_trigger_ms;
      item["last_job_id"] = entry.last_job_id;
      item["last_error"] = entry.last_error;
      item["trigger_count"] = entry.trigger_count;
      watchesJson.push_back(std::move(item));
    }
    state["watches"] = std::move(watchesJson);
    json webhooksJson = json::array();
    for (const WebhookEntry& entry : webhooks) {
      webhooksJson.push_back(json{
          {"id", entry.id},
          {"url", entry.url},
          {"sent", entry.sent},
          {"failed", entry.failed},
          {"last_status", entry.last_status},
          {"last_error", entry.last_error},
          {"last_delivery_ms", entry.last_delivery_ms},
      });
    }
    state["webhooks"] = std::move(webhooksJson);
    json trackedJson = json::array();
    for (const auto& item : tracked) {
      trackedJson.push_back(json{
          {"job_id", item.second.job_id},
          {"origin", item.second.origin},
          {"task_id", item.second.task_id},
          {"watch_id", item.second.watch_id},
          {"trigger", item.second.trigger},
          {"submitted_ms", item.second.submitted_ms},
          {"ignore_paths", item.second.ignore_paths},
      });
    }
    state["tracked_jobs"] = std::move(trackedJson);
    return state;
  }

  void PersistStateLocked() {
    std::string error;
    if (!WriteFileAtomic(state_path, BuildStateJsonLocked().dump(), error)) {
      runtime_error = "cannot write automation-state.json: " + error;
    }
  }

  void LoadStateLocked() {
    if (!std::filesystem::exists(state_path)) {
      return;
    }
    std::string text;
    if (!ReadFileText(state_path, text)) {
      return;
    }
    const json state = json::parse(text, nullptr, false);
    if (state.is_discarded() || !state.is_object()) {
      runtime_error = "automation-state.json is invalid; starting from config";
      return;
    }
    if (state.contains("next_event_id") &&
        state["next_event_id"].is_number_integer()) {
      next_event_id = std::max<std::int64_t>(
          1, state["next_event_id"].get<std::int64_t>());
    }
    tick_count = state.value("tick_count", tick_count);
    last_tick_ms = state.value("last_tick_ms", last_tick_ms);
    started_at_ms = state.value("started_at_ms", started_at_ms);
    if (state.contains("stats") && state["stats"].is_object()) {
      for (auto it = state["stats"].begin(); it != state["stats"].end();
           ++it) {
        stats[it.key()] = it.value();
      }
    }
    if (state.contains("events") && state["events"].is_array()) {
      events.clear();
      for (const auto& event : state["events"]) {
        if (event.is_object()) {
          events.push_back(event);
        }
      }
      while (max_events > 0 &&
             static_cast<int>(events.size()) > max_events) {
        events.erase(events.begin());
      }
    }
    if (state.contains("tasks") && state["tasks"].is_array()) {
      for (const auto& item : state["tasks"]) {
        if (!item.is_object()) {
          continue;
        }
        const std::string id = item.value("id", std::string());
        for (TaskEntry& entry : tasks) {
          if (entry.task.id != id) {
            continue;
          }
          const bool sameSchedule =
              item.value("schedule", std::string()) ==
              ScheduleFingerprint(entry.task.schedule);
          if (sameSchedule) {
            if (item.contains("last_run") &&
                item["last_run"].is_number_integer()) {
              entry.task.last_run =
                  FromEpochSeconds(item["last_run"].get<std::int64_t>());
            }
            if (item.contains("next_run") &&
                item["next_run"].is_number_integer()) {
              entry.task.next_run =
                  FromEpochSeconds(item["next_run"].get<std::int64_t>());
            }
          } else if (item.contains("last_run") &&
                     item["last_run"].is_number_integer()) {
            entry.task.last_run =
                FromEpochSeconds(item["last_run"].get<std::int64_t>());
          }
          entry.last_error = item.value("last_error", std::string());
          entry.last_job_id = item.value("last_job_id", std::string());
          entry.last_fired_ms = item.value("last_fired_ms", std::int64_t{0});
          entry.fire_count = item.value("fire_count", 0);
          break;
        }
      }
    }
    if (state.contains("watches") && state["watches"].is_array()) {
      for (const auto& item : state["watches"]) {
        if (!item.is_object()) {
          continue;
        }
        const std::string id = item.value("id", std::string());
        for (WatchEntry& entry : watches) {
          if (entry.engine.spec().id != id) {
            continue;
          }
          if (item.contains("state") && item["state"].is_object()) {
            WatchEngine restored;
            std::string restoreCode;
            std::string restoreMessage;
            if (restored.FromJson(item["state"], restoreCode, restoreMessage) &&
                restored.spec().path == entry.engine.spec().path) {
              const WatchSpec spec = entry.engine.spec();
              const bool freshPaused = entry.engine.paused();
              entry.engine = std::move(restored);
              entry.engine.spec() = spec;
              if (entry.paused_override.has_value()) {
                if (*entry.paused_override) {
                  entry.engine.Pause();
                } else {
                  entry.engine.Resume();
                }
              } else if (freshPaused) {
                entry.engine.Pause();
              }
            }
          }
          entry.last_event_ms = item.value("last_event_ms", std::int64_t{0});
          entry.last_trigger_ms =
              item.value("last_trigger_ms", std::int64_t{0});
          entry.last_job_id = item.value("last_job_id", std::string());
          entry.last_error = item.value("last_error", std::string());
          entry.trigger_count = item.value("trigger_count", 0);
          break;
        }
      }
    }
    if (state.contains("webhooks") && state["webhooks"].is_array()) {
      for (const auto& item : state["webhooks"]) {
        if (!item.is_object()) {
          continue;
        }
        const std::string id = item.value("id", std::string());
        const std::string url = item.value("url", std::string());
        for (WebhookEntry& entry : webhooks) {
          if (entry.id == id && entry.url == url) {
            entry.sent = item.value("sent", std::int64_t{0});
            entry.failed = item.value("failed", std::int64_t{0});
            entry.last_status = item.value("last_status", 0);
            entry.last_error = item.value("last_error", std::string());
            entry.last_delivery_ms =
                item.value("last_delivery_ms", std::int64_t{0});
            break;
          }
        }
      }
    }
    if (state.contains("tracked_jobs") && state["tracked_jobs"].is_array()) {
      tracked.clear();
      for (const auto& item : state["tracked_jobs"]) {
        if (!item.is_object()) {
          continue;
        }
        TrackedJob entry;
        entry.job_id = item.value("job_id", std::string());
        if (entry.job_id.empty()) {
          continue;
        }
        entry.origin = item.value("origin", std::string());
        entry.task_id = item.value("task_id", std::string());
        entry.watch_id = item.value("watch_id", std::string());
        entry.trigger = item.value("trigger", std::string());
        entry.submitted_ms = item.value("submitted_ms", std::int64_t{0});
        if (item.contains("ignore_paths") && item["ignore_paths"].is_array()) {
          for (const auto& path : item["ignore_paths"]) {
            if (path.is_string()) {
              entry.ignore_paths.push_back(path.get<std::string>());
            }
          }
        }
        tracked[entry.job_id] = std::move(entry);
      }
    }
  }

  // --- job submission + completion -----------------------------------------

  TrackedJob MakeTracked(const AutomationJobRequest& request,
                         const std::string& job_id, TimePoint now) const {
    TrackedJob trackedJob;
    trackedJob.job_id = job_id;
    trackedJob.origin = request.origin;
    trackedJob.task_id = request.task_id;
    trackedJob.watch_id = request.watch_id;
    trackedJob.trigger = request.trigger;
    trackedJob.submitted_ms = ToEpochMillis(now);
    return trackedJob;
  }

  void CompleteJobLocked(const TrackedJob& trackedJob,
                         const AutomationJobStatus& status, TimePoint now,
                         std::vector<json>& out) {
    const std::string& state = status.state;
    const bool success = state == "succeeded";
    const bool cancelled = state == "cancelled";
    const bool partial = state == "partial";
    std::string eventType;
    if (!trackedJob.task_id.empty()) {
      eventType = success ? "task.succeeded"
                          : (cancelled ? "task.cancelled" : "task.failed");
    } else {
      eventType = success ? "job.succeeded"
                          : (cancelled ? "job.cancelled" : "job.failed");
    }
    const std::string level =
        success ? "info" : (cancelled ? "warning" : "error");
    json data = {
        {"job_id", trackedJob.job_id},
        {"origin", trackedJob.origin},
        {"trigger", trackedJob.trigger},
        {"state", state},
        {"total", status.total},
        {"done", status.done},
        {"failed", status.failed},
        {"cancelled", status.cancelled},
        {"partial", partial},
    };
    if (!status.code.empty()) {
      data["code"] = status.code;
    }
    if (!status.message.empty()) {
      data["detail"] = status.message;
    }
    std::string label;
    if (!trackedJob.task_id.empty()) {
      label = "任务「" + TaskName(trackedJob.task_id) + "」";
    } else if (!trackedJob.watch_id.empty()) {
      label = "监视「" + trackedJob.watch_id + "」触发的任务";
    } else {
      label = "任务 " + trackedJob.job_id;
    }
    std::string outcomeText = success ? "执行成功"
                                      : (cancelled ? "已取消" : "执行失败");
    if (partial) {
      outcomeText = "部分成功";
    }
    const std::string message =
        label + outcomeText + "：成功 " + std::to_string(status.done) +
        " 项，失败 " + std::to_string(status.failed) + " 项" +
        (status.cancelled > 0
             ? "，取消 " + std::to_string(status.cancelled) + " 项"
             : "");
    out.push_back(MakeEventLocked(eventType, level, message,
                                  trackedJob.task_id, trackedJob.watch_id,
                                  trackedJob.job_id, data, now));
    if (success) {
      IncrementStat("jobs_succeeded");
    } else if (cancelled) {
      IncrementStat("jobs_cancelled");
    } else {
      IncrementStat("jobs_failed");
    }
    for (TaskEntry& entry : tasks) {
      if (entry.task.id != trackedJob.task_id) {
        continue;
      }
      if (success) {
        entry.last_error.clear();
      } else {
        entry.last_error =
            status.code.empty() ? ("job " + state) : status.code;
      }
    }
    if (!trackedJob.watch_id.empty()) {
      for (WatchEntry& watch : watches) {
        if (watch.engine.spec().id != trackedJob.watch_id) {
          continue;
        }
        if (success) {
          watch.last_error.clear();
        } else {
          watch.last_error =
              status.code.empty() ? ("job " + state) : status.code;
        }
        if (!trackedJob.ignore_paths.empty()) {
          watch.engine.IgnoreSelfWrite(
              trackedJob.ignore_paths,
              now + std::chrono::milliseconds(watch.self_write_grace_ms));
        }
      }
    }
  }

  // Submits a job. Non-terminal jobs are added to `tracked`; terminal handles
  // (synchronous backends) are returned so the caller can emit the fired event
  // first and then call CompleteJobLocked.
  AutomationJobHandle SubmitJobLocked(const AutomationJobRequest& request,
                                      TimePoint now,
                                      std::vector<json>& out) {
    IncrementStat("jobs_submitted");
    AutomationJobHandle handle;
    if (!backend.submit) {
      handle.code = "backend_missing";
      handle.message = "automation job backend is not configured";
      return handle;
    }
    handle = backend.submit(request);
    if (!handle.ok || handle.job_id.empty()) {
      if (handle.code.empty()) {
        handle.code = "submit_failed";
      }
      if (handle.message.empty()) {
        handle.message = "job submission failed";
      }
      return handle;
    }
    if (!IsTerminalJobState(handle.state)) {
      tracked[handle.job_id] = MakeTracked(request, handle.job_id, now);
    }
    return handle;
  }

  AutomationJobStatus StatusFromHandle(const AutomationJobHandle& handle) const {
    AutomationJobStatus status;
    status.ok = true;
    status.found = true;
    status.state = handle.state;
    status.total = handle.total;
    status.done = handle.done;
    status.failed = handle.failed;
    status.cancelled = 0;
    return status;
  }

  void CompleteIfTerminalLocked(const AutomationJobRequest& request,
                                const AutomationJobHandle& handle,
                                TimePoint now, std::vector<json>& out) {
    if (!IsTerminalJobState(handle.state)) {
      return;
    }
    TrackedJob trackedJob = MakeTracked(request, handle.job_id, now);
    auto it = tracked.find(handle.job_id);
    if (it != tracked.end()) {
      trackedJob = it->second;
      tracked.erase(it);
    }
    CompleteJobLocked(trackedJob, StatusFromHandle(handle), now, out);
  }

  // --- task / watch submission ---------------------------------------------

  void SubmitTaskLocked(TaskEntry& entry, TimePoint now,
                        const std::string& trigger,
                        std::optional<TimePoint> scheduledFor,
                        std::vector<json>& out) {
    std::vector<std::string> paths =
        ExpandTaskPaths(entry.task.paths, entry.recursive);
    if (paths.empty()) {
      out.push_back(MakeEventLocked(
          "task.skipped", "warning",
          "任务「" + (entry.task.name.empty() ? entry.task.id : entry.task.name) +
              "」没有可处理的文件（路径不存在或目录为空）",
          entry.task.id, "", "",
          json{{"code", "no_items"}, {"trigger", trigger}}, now));
      return;
    }
    AutomationJobRequest request;
    request.origin = "task:" + entry.task.id;
    request.trigger = trigger;
    request.task_id = entry.task.id;
    request.paths = paths;
    request.rules = entry.task.rules;
    request.output = entry.task.output;
    request.conflict = entry.task.conflict;
    request.kind = entry.kind;
    request.priority = entry.priority;
    request.max_attempts = entry.max_attempts;
    request.idempotency_key =
        "task:" + entry.task.id + ":" +
        std::to_string(scheduledFor.has_value()
                           ? ToEpochSeconds(*scheduledFor)
                           : ToEpochSeconds(now));
    const AutomationJobHandle handle = SubmitJobLocked(request, now, out);
    if (!handle.ok || handle.job_id.empty()) {
      entry.last_error = handle.message;
      IncrementStat("task_errors");
      out.push_back(MakeEventLocked(
          "task.error", "error",
          "任务「" + (entry.task.name.empty() ? entry.task.id : entry.task.name) +
              "」提交失败：" + handle.message,
          entry.task.id, "", "",
          json{{"code", handle.code}, {"trigger", trigger}}, now));
      return;
    }
    entry.last_error.clear();
    entry.last_job_id = handle.job_id;
    entry.last_fired_ms = ToEpochMillis(now);
    ++entry.fire_count;
    IncrementStat("tasks_fired");
    json data = {
        {"job_id", handle.job_id},
        {"trigger", trigger},
        {"paths", request.paths.size()},
        {"missed", trigger == "missed"},
    };
    if (scheduledFor.has_value()) {
      data["scheduled_for_ms"] = ToEpochMillis(*scheduledFor);
    }
    out.push_back(MakeEventLocked(
        "task.fired", "info",
        "任务「" + (entry.task.name.empty() ? entry.task.id : entry.task.name) +
            "」已触发（" + (trigger == "missed" ? "补跑" : "定时") + "）",
        entry.task.id, "", handle.job_id, data, now));
    CompleteIfTerminalLocked(request, handle, now, out);
  }

  void SubmitWatchLocked(WatchEntry& watch,
                         const std::vector<WatchEvent>& rawEvents,
                         TimePoint now, std::vector<json>& out) {
    std::vector<const WatchEvent*> selected;
    for (const WatchEvent& event : rawEvents) {
      if (!event.has_after) {
        continue;
      }
      const std::string kind = WatchEventKindName(event.kind);
      if (std::find(watch.event_kinds.begin(), watch.event_kinds.end(),
                    kind) == watch.event_kinds.end()) {
        continue;
      }
      selected.push_back(&event);
    }
    if (selected.empty()) {
      return;
    }
    std::vector<std::string> paths;
    std::vector<std::string> fingerprints;
    for (const WatchEvent* event : selected) {
      if (static_cast<int>(paths.size()) >= watch.max_paths_per_trigger) {
        break;
      }
      if (std::find(paths.begin(), paths.end(), event->path) != paths.end()) {
        continue;
      }
      paths.push_back(event->path);
      fingerprints.push_back(event->path + "|" +
                             std::to_string(event->after.mtime_ms) + "|" +
                             std::to_string(event->after.size));
    }
    const std::string watchId = watch.engine.spec().id;
    const std::string watchName = watch.raw.value("name", watchId);
    std::string taskId = watch.task_id;
    json rules = watch.rules;
    json output = watch.output;
    json conflict = watch.conflict;
    std::string kind = watch.kind;
    std::vector<std::string> triggerPaths = paths;
    if (!taskId.empty()) {
      TaskEntry* linked = nullptr;
      for (TaskEntry& entry : tasks) {
        if (entry.task.id == taskId) {
          linked = &entry;
          break;
        }
      }
      if (linked == nullptr) {
        watch.last_error = "task '" + taskId + "' was not found";
        IncrementStat("watch_errors");
        out.push_back(MakeEventLocked(
            "watch.error", "error",
            "监视「" + watchName + "」引用的任务不存在：" + taskId, taskId,
            watchId, "", json{{"code", "task_not_found"}}, now));
        return;
      }
      rules = linked->task.rules;
      output = linked->task.output;
      conflict = linked->task.conflict;
      kind = linked->kind;
      if (watch.paths_mode == "task") {
        triggerPaths = ExpandTaskPaths(linked->task.paths, linked->recursive);
      }
    }
    if (triggerPaths.empty()) {
      watch.last_error = "no paths to process";
      out.push_back(MakeEventLocked(
          "watch.skipped", "warning",
          "监视「" + watchName + "」没有可处理的文件", taskId, watchId, "",
          json{{"code", "no_items"}}, now));
      return;
    }
    std::vector<std::string> ignorePaths = paths;
    const std::vector<std::string> planned =
        PlannedTargets(rules, output, conflict, kind, triggerPaths);
    ignorePaths.insert(ignorePaths.end(), planned.begin(), planned.end());
    std::string joined;
    for (const std::string& fingerprint : fingerprints) {
      joined += fingerprint;
      joined += ";";
    }
    AutomationJobRequest request;
    request.origin = "watch:" + watchId;
    request.trigger = "watch";
    request.task_id = taskId;
    request.watch_id = watchId;
    request.paths = triggerPaths;
    request.rules = rules;
    request.output = output;
    request.conflict = conflict;
    request.kind = kind;
    request.priority = watch.priority;
    request.max_attempts = watch.max_attempts;
    request.idempotency_key = "watch:" + watchId + ":" + FnvHashHex(joined);
    const AutomationJobHandle handle = SubmitJobLocked(request, now, out);
    if (!handle.ok || handle.job_id.empty()) {
      watch.last_error = handle.message;
      IncrementStat("watch_errors");
      out.push_back(MakeEventLocked(
          "watch.error", "error",
          "监视「" + watchName + "」触发任务失败：" + handle.message, taskId,
          watchId, "", json{{"code", handle.code}}, now));
      return;
    }
    watch.last_error.clear();
    watch.last_job_id = handle.job_id;
    watch.last_trigger_ms = ToEpochMillis(now);
    ++watch.trigger_count;
    IncrementStat("watches_triggered");
    json data = {
        {"job_id", handle.job_id},
        {"task_id", taskId},
        {"paths", triggerPaths},
        {"events", selected.size()},
    };
    out.push_back(MakeEventLocked(
        "watch.triggered", "info",
        "监视「" + watchName + "」检测到 " + std::to_string(paths.size()) +
            " 个文件变化并触发任务",
        taskId, watchId, handle.job_id, data, now));
    if (!ignorePaths.empty()) {
      watch.engine.IgnoreSelfWrite(
          ignorePaths,
          now + std::chrono::milliseconds(watch.self_write_grace_ms));
    }
    auto it = tracked.find(handle.job_id);
    if (it != tracked.end()) {
      it->second.ignore_paths = ignorePaths;
    }
    CompleteIfTerminalLocked(request, handle, now, out);
  }

  // --- webhook dispatch ----------------------------------------------------

  void DispatchWebhooks(const std::vector<json>& eventList, TimePoint now) {
    if (eventList.empty()) {
      return;
    }
    std::vector<WebhookEntry> hooks;
    {
      std::lock_guard<std::mutex> lock(mutex);
      hooks = webhooks;
    }
    if (hooks.empty()) {
      return;
    }
    for (const json& event : eventList) {
      const std::string type = event.value("type", std::string());
      const std::string eventId = event.value("id", std::string());
      for (const WebhookEntry& hook : hooks) {
        if (!hook.enabled || !WebhookMatches(hook.events, type)) {
          continue;
        }
        json payload = {
            {"id", eventId},
            {"event", type},
            {"time", event.value("time", std::string())},
            {"timestamp_ms", event.value("timestamp_ms", std::int64_t{0})},
            {"data", event},
        };
        const std::string body = payload.dump();
        const std::string timestamp =
            std::to_string(ToEpochSeconds(now));
        std::vector<std::pair<std::string, std::string>> headers = {
            {"Content-Type", "application/json"},
            {"User-Agent", "RenameHub-Automation/1.0"},
            {"X-RH-Event", type},
            {"X-RH-Delivery", eventId},
            {"X-RH-Timestamp", timestamp},
        };
        if (!hook.secret.empty()) {
          headers.emplace_back(
              "X-RH-Signature",
              "sha256=" + HmacSha256Hex(hook.secret, timestamp + "." + body));
        }
        bool delivered = false;
        int status = 0;
        std::string error;
        for (int attempt = 0; attempt <= hook.max_retries; ++attempt) {
          if (attempt > 0) {
            if (stop_requested.load()) {
              break;
            }
            std::this_thread::sleep_for(
                std::chrono::milliseconds(hook.retry_delay_ms));
          }
          const HttpPostResult result =
              HttpPostJson(hook.url, body, headers, hook.timeout_ms);
          status = result.status;
          error = result.error;
          if (result.ok && status >= 200 && status < 300) {
            delivered = true;
            break;
          }
          if (result.ok && error.empty()) {
            error = "HTTP " + std::to_string(status);
          }
        }
        {
          std::lock_guard<std::mutex> lock(mutex);
          for (WebhookEntry& entry : webhooks) {
            if (entry.id != hook.id || entry.url != hook.url) {
              continue;
            }
            entry.last_status = status;
            entry.last_delivery_ms = ToEpochMillis(now);
            if (delivered) {
              ++entry.sent;
              entry.last_error.clear();
              IncrementStat("webhook_sent");
            } else {
              ++entry.failed;
              entry.last_error = error.empty() ? "delivery failed" : error;
              IncrementStat("webhook_failed");
            }
            break;
          }
          PersistStateLocked();
        }
      }
    }
  }

  // --- tick ----------------------------------------------------------------

  void TickOnce(TimePoint now) {
    std::vector<json> pendingEvents;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++tick_count;
      last_tick_ms = ToEpochMillis(now);
      // 1. Poll tracked jobs for completion.
      std::vector<TrackedJob> trackedCopy;
      trackedCopy.reserve(tracked.size());
      for (const auto& entry : tracked) {
        trackedCopy.push_back(entry.second);
      }
      for (const TrackedJob& trackedJob : trackedCopy) {
        if (!backend.poll) {
          continue;
        }
        const AutomationJobStatus status = backend.poll(trackedJob.job_id);
        if (!status.ok || !status.found) {
          if (status.ok && !status.found) {
            auto it = tracked.find(trackedJob.job_id);
            if (it != tracked.end()) {
              tracked.erase(it);
              AutomationJobStatus missing;
              missing.state = "failed";
              missing.code = "job_missing";
              missing.message = "job record is no longer available";
              CompleteJobLocked(trackedJob, missing, now, pendingEvents);
            }
          }
          continue;
        }
        if (IsTerminalJobState(status.state)) {
          auto it = tracked.find(trackedJob.job_id);
          if (it != tracked.end()) {
            tracked.erase(it);
            CompleteJobLocked(trackedJob, status, now, pendingEvents);
          }
        }
      }
      // 2. Scheduled tasks.
      for (TaskEntry& entry : tasks) {
        const AdvanceResult advance = Advance(entry.task, now);
        if (!advance.ok) {
          if (entry.last_error != advance.message) {
            entry.last_error = advance.message;
            IncrementStat("task_errors");
            pendingEvents.push_back(MakeEventLocked(
                "task.error", "error",
                "任务「" +
                    (entry.task.name.empty() ? entry.task.id : entry.task.name) +
                    "」调度无效：" + advance.message,
                entry.task.id, "", "",
                json{{"code", advance.code}}, now));
          }
          continue;
        }
        entry.last_error.clear();
        if (advance.due && !advance.fired) {
          IncrementStat("tasks_skipped");
          pendingEvents.push_back(MakeEventLocked(
              "task.skipped", "warning",
              "任务「" +
                  (entry.task.name.empty() ? entry.task.id : entry.task.name) +
                  "」错过 " + std::to_string(advance.skipped_occurrences) +
                  " 次调度，按策略跳过",
              entry.task.id, "", "",
              json{{"skipped_occurrences", advance.skipped_occurrences},
                   {"missed_policy", "skip"}},
              now));
        }
        if (advance.fired) {
          if (advance.missed) {
            IncrementStat("tasks_missed");
            pendingEvents.push_back(MakeEventLocked(
                "task.missed", "warning",
                "任务「" +
                    (entry.task.name.empty() ? entry.task.id : entry.task.name) +
                    "」错过调度窗口，按策略补跑一次",
                entry.task.id, "", "",
                json{{"skipped_occurrences", advance.skipped_occurrences},
                     {"missed_policy", "misfire_once"}},
                now));
          }
          SubmitTaskLocked(entry, now, advance.missed ? "missed" : "schedule",
                           advance.scheduled_for, pendingEvents);
        }
      }
      // 3. Directory watches.
      for (WatchEntry& watch : watches) {
        const std::vector<WatchEvent> raw = watch.engine.Tick(now);
        const std::string& engineError = watch.engine.last_error();
        if (!engineError.empty()) {
          if (watch.last_error != engineError) {
            watch.last_error = engineError;
            IncrementStat("watch_errors");
            pendingEvents.push_back(MakeEventLocked(
                "watch.error", "error",
                "监视「" + watch.raw.value("name", watch.engine.spec().id) +
                    "」扫描失败：" + engineError,
                "", watch.engine.spec().id, "",
                json{{"code", "watch_path_unavailable"}}, now));
          }
        }
        if (raw.empty()) {
          continue;
        }
        watch.last_event_ms = ToEpochMillis(now);
        SubmitWatchLocked(watch, raw, now, pendingEvents);
      }
      PersistStateLocked();
    }
    if (!pendingEvents.empty()) {
      DispatchWebhooks(pendingEvents, now);
    }
  }

  void ThreadLoop() {
    for (;;) {
      if (stop_requested.load()) {
        break;
      }
      try {
        TickOnce(SystemClock::now());
      } catch (const std::exception& error) {
        std::lock_guard<std::mutex> lock(mutex);
        runtime_error = std::string("tick failed: ") + error.what();
      } catch (...) {
        std::lock_guard<std::mutex> lock(mutex);
        runtime_error = "tick failed with an unknown error";
      }
      std::unique_lock<std::mutex> lock(mutex);
      if (stop_requested.load()) {
        break;
      }
      const int interval = tick_interval_ms;
      cv.wait_for(lock, std::chrono::milliseconds(interval),
                  [&] { return stop_requested.load(); });
    }
  }

  // --- status --------------------------------------------------------------

  json StatusLocked() const {
    json taskList = json::array();
    for (const TaskEntry& entry : tasks) {
      json value = TaskConfigJsonLocked(entry);
      value["last_error"] = entry.last_error;
      value["last_job_id"] = entry.last_job_id;
      value["last_fired_ms"] = entry.last_fired_ms;
      value["fire_count"] = entry.fire_count;
      value["next_run_ms"] =
          entry.task.next_run.has_value()
              ? ToEpochMillis(*entry.task.next_run)
              : 0;
      value["last_run_ms"] =
          entry.task.last_run.has_value()
              ? ToEpochMillis(*entry.task.last_run)
              : 0;
      taskList.push_back(std::move(value));
    }
    json watchList = json::array();
    for (const WatchEntry& entry : watches) {
      json value = WatchConfigJsonLocked(entry);
      value["paused"] = entry.engine.paused();
      value["last_error"] = entry.last_error;
      value["last_event_ms"] = entry.last_event_ms;
      value["last_trigger_ms"] = entry.last_trigger_ms;
      value["last_job_id"] = entry.last_job_id;
      value["trigger_count"] = entry.trigger_count;
      value["pending_events"] = entry.engine.ToJson().value(
          "pending", json::array()).size();
      watchList.push_back(std::move(value));
    }
    json webhookList = json::array();
    for (const WebhookEntry& entry : webhooks) {
      webhookList.push_back(json{
          {"id", entry.id},
          {"url", entry.url},
          {"enabled", entry.enabled},
          {"events", entry.events},
          {"has_secret", !entry.secret.empty()},
          {"timeout_ms", entry.timeout_ms},
          {"max_retries", entry.max_retries},
          {"retry_delay_ms", entry.retry_delay_ms},
          {"sent", entry.sent},
          {"failed", entry.failed},
          {"last_status", entry.last_status},
          {"last_error", entry.last_error},
          {"last_delivery_ms", entry.last_delivery_ms},
      });
    }
    json trackedList = json::array();
    for (const auto& item : tracked) {
      trackedList.push_back(json{
          {"job_id", item.second.job_id},
          {"origin", item.second.origin},
          {"task_id", item.second.task_id},
          {"watch_id", item.second.watch_id},
          {"trigger", item.second.trigger},
          {"submitted_ms", item.second.submitted_ms},
      });
    }
    json recent = json::array();
    const int recentCount =
        static_cast<int>(events.size()) < 20 ? static_cast<int>(events.size()) : 20;
    for (int index = 0; index < recentCount; ++index) {
      recent.push_back(events[events.size() - 1 - static_cast<std::size_t>(index)]);
    }
    return json{
        {"running", running.load()},
        {"enabled", enabled},
        {"config_exists", config_exists},
        {"config_loaded", loaded && load_error.empty() && config_exists},
        {"config_path", PathToUtf8(config_path)},
        {"state_path", PathToUtf8(state_path)},
        {"tick_interval_ms", tick_interval_ms},
        {"started_at_ms", started_at_ms},
        {"last_tick_ms", last_tick_ms},
        {"tick_count", tick_count},
        {"config_updated_ms", config_updated_ms},
        {"last_error", load_error.empty() ? runtime_error : load_error},
        {"runtime_error", runtime_error},
        {"tasks", std::move(taskList)},
        {"watches", std::move(watchList)},
        {"webhooks", std::move(webhookList)},
        {"tracked_jobs", std::move(trackedList)},
        {"stats", stats},
        {"recent_events", std::move(recent)},
        {"events_total", events.size()},
        {"next_event_id", next_event_id},
    };
  }

  // --- public operations ---------------------------------------------------

  bool Load(std::string& code, std::string& message) {
    std::lock_guard<std::mutex> lock(mutex);
    loaded = false;
    config_exists = false;
    load_error.clear();
    runtime_error.clear();
    enabled = false;
    tick_interval_ms = AutomationRuntime::kDefaultTickIntervalMs;
    max_events = 200;
    tasks.clear();
    watches.clear();
    webhooks.clear();
    tracked.clear();
    events.clear();
    next_event_id = 1;
    tick_count = 0;
    last_tick_ms = 0;
    started_at_ms = 0;
    config_updated_ms = 0;
    ResetStats();
    if (!std::filesystem::exists(config_path)) {
      loaded = true;
      code.clear();
      message.clear();
      return true;
    }
    config_exists = true;
    std::string text;
    if (!ReadFileText(config_path, text)) {
      code = "config_read_failed";
      message = "cannot read " + PathToUtf8(config_path);
      load_error = code + ": " + message;
      loaded = true;
      return false;
    }
    const json parsedJson = json::parse(text, nullptr, false);
    if (parsedJson.is_discarded()) {
      code = "invalid_config";
      message = "automation.json is not valid JSON";
      load_error = code + ": " + message;
      loaded = true;
      return false;
    }
    ParsedConfig parsed;
    if (!ParseConfig(parsedJson, parsed, code, message)) {
      load_error = code + ": " + message;
      loaded = true;
      return false;
    }
    ApplyParsedConfigLocked(std::move(parsed), false);
    LoadStateLocked();
    loaded = true;
    code.clear();
    message.clear();
    return true;
  }

  bool SaveConfig(const json& config, std::string& code, std::string& message) {
    ParsedConfig parsed;
    if (!ParseConfig(config, parsed, code, message)) {
      return false;
    }
    const bool shouldRun = parsed.enabled;
    const bool wasRunning = running.load();
    if (wasRunning && !shouldRun) {
      std::string ignoredCode;
      std::string ignoredMessage;
      Stop(ignoredCode, ignoredMessage);
    }
    std::vector<json> newEvents;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ApplyParsedConfigLocked(std::move(parsed), true);
      loaded = true;
      config_exists = true;
      load_error.clear();
      config_updated_ms = ToEpochMillis(SystemClock::now());
      newEvents.push_back(MakeEventLocked(
          "config.updated", "info", "自动化配置已更新", "", "", "",
          json{{"tasks", tasks.size()},
               {"watches", watches.size()},
               {"webhooks", webhooks.size()}},
          SystemClock::now()));
      if (!PersistConfigLocked(code, message)) {
        return false;
      }
      PersistStateLocked();
    }
    DispatchWebhooks(newEvents, SystemClock::now());
    if (shouldRun && !running.load()) {
      return Start(code, message);
    }
    return true;
  }

  bool Start(std::string& code, std::string& message) {
    std::unique_lock<std::mutex> lock(mutex);
    if (running.load()) {
      enabled = true;
      return true;
    }
    if (!loaded) {
      code = "not_loaded";
      message = "automation configuration is not loaded";
      return false;
    }
    if (!load_error.empty()) {
      // Never overwrite a broken automation.json with an empty config: the
      // user must fix it (PUT /automation/config or edit the file) first.
      code = "config_invalid";
      message = load_error;
      return false;
    }
    enabled = true;
    stop_requested.store(false);
    started_at_ms = ToEpochMillis(SystemClock::now());
    running.store(true);
    std::vector<json> newEvents;
    newEvents.push_back(MakeEventLocked(
        "runtime.started", "info", "自动化运行时已启动", "", "", "",
        json{{"tasks", tasks.size()},
             {"watches", watches.size()},
             {"webhooks", webhooks.size()}},
        SystemClock::now()));
    PersistConfigLocked(code, message);
    PersistStateLocked();
    thread = std::thread([this] { ThreadLoop(); });
    lock.unlock();
    DispatchWebhooks(newEvents, SystemClock::now());
    return true;
  }

  bool Stop(std::string& code, std::string& message) {
    (void)code;
    (void)message;
    const bool wasRunning = running.exchange(false);
    stop_requested.store(true);
    {
      std::lock_guard<std::mutex> lock(mutex);
      cv.notify_all();
    }
    if (thread.joinable()) {
      thread.join();
    }
    std::vector<json> newEvents;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop_requested.store(false);
      enabled = false;
      if (wasRunning) {
        newEvents.push_back(MakeEventLocked(
            "runtime.stopped", "info", "自动化运行时已停止", "", "", "", nullptr,
            SystemClock::now()));
      }
      // Do not create automation files for a runtime that was never
      // configured or started (e.g. a plain CLI/test data directory).
      if (config_exists || wasRunning) {
        PersistConfigLocked(code, message);
        PersistStateLocked();
      }
    }
    if (!newEvents.empty()) {
      DispatchWebhooks(newEvents, SystemClock::now());
    }
    return true;
  }

  bool PauseWatch(const std::string& watchId, std::string& code,
                  std::string& message) {
    std::unique_lock<std::mutex> lock(mutex);
    for (WatchEntry& watch : watches) {
      if (watch.engine.spec().id != watchId) {
        continue;
      }
      watch.engine.Pause();
      std::vector<json> newEvents;
      newEvents.push_back(MakeEventLocked(
          "watch.paused", "info",
          "监视「" + watch.raw.value("name", watchId) + "」已暂停", "",
          watchId, "", nullptr, SystemClock::now()));
      PersistStateLocked();
      lock.unlock();
      DispatchWebhooks(newEvents, SystemClock::now());
      return true;
    }
    code = "watch_not_found";
    message = "watch not found: " + watchId;
    return false;
  }

  bool ResumeWatch(const std::string& watchId, std::string& code,
                   std::string& message) {
    std::unique_lock<std::mutex> lock(mutex);
    for (WatchEntry& watch : watches) {
      if (watch.engine.spec().id != watchId) {
        continue;
      }
      watch.engine.Resume();
      std::vector<json> newEvents;
      newEvents.push_back(MakeEventLocked(
          "watch.resumed", "info",
          "监视「" + watch.raw.value("name", watchId) + "」已恢复", "",
          watchId, "", nullptr, SystemClock::now()));
      PersistStateLocked();
      lock.unlock();
      DispatchWebhooks(newEvents, SystemClock::now());
      return true;
    }
    code = "watch_not_found";
    message = "watch not found: " + watchId;
    return false;
  }

  json RunNow(const std::string& taskId, int waitMs, int& http_status,
              std::string& code, std::string& message) {
    http_status = 200;
    std::string jobId;
    std::string initialState = "running";
    bool immediateTerminal = false;
    std::vector<json> pendingEvents;
    {
      std::lock_guard<std::mutex> lock(mutex);
      TaskEntry* target = nullptr;
      for (TaskEntry& entry : tasks) {
        if (entry.task.id == taskId) {
          target = &entry;
          break;
        }
      }
      if (target == nullptr) {
        code = "task_not_found";
        message = "task not found: " + taskId;
        return MakeError(http_status, 404, code, message);
      }
      const TimePoint now = SystemClock::now();
      std::vector<std::string> paths =
          ExpandTaskPaths(target->task.paths, target->recursive);
      if (paths.empty()) {
        code = "no_items";
        message = "task has no existing input paths";
        return MakeError(http_status, 422, code, message);
      }
      AutomationJobRequest request;
      request.origin = "task:" + target->task.id;
      request.trigger = "manual";
      request.task_id = target->task.id;
      request.paths = paths;
      request.rules = target->task.rules;
      request.output = target->task.output;
      request.conflict = target->task.conflict;
      request.kind = target->kind;
      request.priority = target->priority;
      request.max_attempts = target->max_attempts;
      request.idempotency_key =
          "manual:" + target->task.id + ":" + std::to_string(ToEpochMillis(now)) +
          ":" + std::to_string(next_event_id);
      const AutomationJobHandle handle = SubmitJobLocked(request, now, pendingEvents);
      if (!handle.ok || handle.job_id.empty()) {
        IncrementStat("task_errors");
        code = handle.code.empty() ? "submit_failed" : handle.code;
        message =
            handle.message.empty() ? "job submission failed" : handle.message;
        return MakeError(http_status, 500, code, message);
      }
      jobId = handle.job_id;
      initialState = handle.state;
      target->last_job_id = jobId;
      target->last_fired_ms = ToEpochMillis(now);
      ++target->fire_count;
      IncrementStat("manual_runs");
      pendingEvents.push_back(MakeEventLocked(
          "task.fired", "info",
          "任务「" +
              (target->task.name.empty() ? target->task.id : target->task.name) +
              "」已手动触发",
          target->task.id, "", jobId,
          json{{"trigger", "manual"}, {"paths", request.paths.size()},
               {"job_id", jobId}},
          now));
      if (IsTerminalJobState(handle.state)) {
        CompleteIfTerminalLocked(request, handle, now, pendingEvents);
        immediateTerminal = true;
      }
      PersistStateLocked();
    }
    DispatchWebhooks(pendingEvents, SystemClock::now());

    bool terminal = immediateTerminal;
    if (!terminal && waitMs > 0 && backend.poll) {
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
      while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const AutomationJobStatus status = backend.poll(jobId);
        if (status.ok && status.found && IsTerminalJobState(status.state)) {
          std::vector<json> completionEvents;
          {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = tracked.find(jobId);
            if (it != tracked.end()) {
              const TrackedJob trackedJob = it->second;
              tracked.erase(it);
              CompleteJobLocked(trackedJob, status, SystemClock::now(),
                                completionEvents);
              PersistStateLocked();
            }
          }
          DispatchWebhooks(completionEvents, SystemClock::now());
          terminal = true;
          break;
        }
      }
    }

    AutomationJobStatus finalStatus;
    if (backend.poll) {
      finalStatus = backend.poll(jobId);
    }
    const bool found = finalStatus.ok && finalStatus.found;
    json data = {
        {"triggered", true},
        {"task_id", taskId},
        {"job_id", jobId},
        {"state", found ? finalStatus.state : initialState},
        {"total", found ? finalStatus.total : 0},
        {"done", found ? finalStatus.done : 0},
        {"failed", found ? finalStatus.failed : 0},
        {"cancelled", found ? finalStatus.cancelled : 0},
        {"completed", terminal ||
                          (found && IsTerminalJobState(finalStatus.state))},
    };
    return MakeOk(std::move(data));
  }
};

// ===========================================================================
// AutomationRuntime public facade
// ===========================================================================

AutomationRuntime::AutomationRuntime(std::filesystem::path data_dir,
                                     AutomationJobBackend backend)
    : impl_(std::make_unique<Impl>(std::move(data_dir), std::move(backend))) {}

AutomationRuntime::~AutomationRuntime() {
  if (impl_) {
    std::string ignoredCode;
    std::string ignoredMessage;
    impl_->Stop(ignoredCode, ignoredMessage);
  }
}

bool AutomationRuntime::Load(std::string& code, std::string& message) {
  return impl_->Load(code, message);
}

const std::string& AutomationRuntime::load_error() const {
  return impl_->load_error;
}

bool AutomationRuntime::config_loaded() const {
  return impl_->loaded && impl_->load_error.empty() && impl_->config_exists;
}

nlohmann::json AutomationRuntime::Config() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->ConfigJsonLocked();
}

nlohmann::json AutomationRuntime::Status() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->StatusLocked();
}

nlohmann::json AutomationRuntime::Events(int limit) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (limit <= 0) {
    limit = 50;
  } else if (limit > 500) {
    limit = 500;
  }
  nlohmann::json list = nlohmann::json::array();
  for (auto it = impl_->events.rbegin();
       it != impl_->events.rend() && static_cast<int>(list.size()) < limit;
       ++it) {
    list.push_back(*it);
  }
  return list;
}

bool AutomationRuntime::ClearEvents(std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->events.clear();
  impl_->PersistStateLocked();
  code.clear();
  message.clear();
  return true;
}

bool AutomationRuntime::SaveConfig(const nlohmann::json& config,
                                   std::string& code, std::string& message) {
  return impl_->SaveConfig(config, code, message);
}

bool AutomationRuntime::Start(std::string& code, std::string& message) {
  return impl_->Start(code, message);
}

bool AutomationRuntime::Stop(std::string& code, std::string& message) {
  return impl_->Stop(code, message);
}

bool AutomationRuntime::running() const {
  return impl_->running.load();
}

bool AutomationRuntime::PauseWatch(const std::string& watch_id,
                                   std::string& code, std::string& message) {
  return impl_->PauseWatch(watch_id, code, message);
}

bool AutomationRuntime::ResumeWatch(const std::string& watch_id,
                                    std::string& code, std::string& message) {
  return impl_->ResumeWatch(watch_id, code, message);
}

nlohmann::json AutomationRuntime::RunNow(const std::string& task_id,
                                         int wait_ms, int& http_status,
                                         std::string& code,
                                         std::string& message) {
  return impl_->RunNow(task_id, wait_ms, http_status, code, message);
}

void AutomationRuntime::TickOnce(TimePoint now) { impl_->TickOnce(now); }

}  // namespace rh
