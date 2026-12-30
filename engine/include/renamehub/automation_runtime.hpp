#pragma once

// Runtime host for scheduled tasks, directory watches, webhooks and in-app
// notification records (AUTO-002/003/004/006).
//
// The deterministic scheduling/watch kernel lives in automation.hpp. This
// module owns the background tick thread, loads its configuration from
// <data-dir>/automation.json, persists runtime state (task last/next run,
// watch baselines, tracked jobs, notification history) to
// <data-dir>/automation-state.json, and submits rename work through an
// injectable AutomationJobBackend so it can be tested with a fake backend or
// wired to the local job queue.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/automation.hpp"

namespace rh {

// A rename job requested by the automation runtime.
struct AutomationJobRequest {
  std::string origin;   // "task:<id>", "watch:<id>" or "manual"
  std::string trigger;  // "schedule" | "missed" | "watch" | "manual"
  std::string task_id;
  std::string watch_id;
  std::vector<std::string> paths;
  nlohmann::json rules = nlohmann::json::array();
  nlohmann::json output = nlohmann::json::object();
  nlohmann::json conflict = nlohmann::json::object();
  std::string kind = "file";  // file | directory | mixed
  int priority = 0;
  int max_attempts = 1;
  std::string idempotency_key;
};

struct AutomationJobHandle {
  bool ok = false;
  std::string code;
  std::string message;
  std::string job_id;
  std::string state;  // "running" for async queues, or a terminal state
  int total = 0;
  int done = 0;
  int failed = 0;
};

struct AutomationJobStatus {
  bool ok = false;
  bool found = false;
  std::string state;
  int total = 0;
  int done = 0;
  int failed = 0;
  int cancelled = 0;
  std::string code;
  std::string message;
};

// Bridge to the job executor. `submit` may return immediately with state
// "running" (asynchronous queue) or a terminal state (synchronous fake).
struct AutomationJobBackend {
  std::function<AutomationJobHandle(const AutomationJobRequest&)> submit;
  std::function<AutomationJobStatus(const std::string&)> poll;
};

class AutomationRuntime {
 public:
  static constexpr int kDefaultTickIntervalMs = 500;

  AutomationRuntime(std::filesystem::path data_dir, AutomationJobBackend backend);
  ~AutomationRuntime();

  AutomationRuntime(const AutomationRuntime&) = delete;
  AutomationRuntime& operator=(const AutomationRuntime&) = delete;

  // Loads automation.json and automation-state.json. Returns false with a
  // stable error code when automation.json exists but is invalid; the runtime
  // still comes up with an empty, stopped configuration.
  bool Load(std::string& code, std::string& message);
  const std::string& load_error() const;
  bool config_loaded() const;

  // Editable configuration (includes webhook secrets; never returned by
  // Status()).
  nlohmann::json Config() const;
  // Runtime status: running flag, task/watch/webhook views, stats, recent
  // events. Webhook secrets are redacted.
  nlohmann::json Status() const;
  // Notification records, newest first.
  nlohmann::json Events(int limit) const;
  bool ClearEvents(std::string& code, std::string& message);

  // Validates, persists and hot-reloads automation.json. `enabled` controls
  // whether the runtime should be running; a running runtime is stopped when
  // the new config disables it and started when it enables it.
  bool SaveConfig(const nlohmann::json& config, std::string& code,
                  std::string& message);

  bool Start(std::string& code, std::string& message);
  bool Stop(std::string& code, std::string& message);
  bool running() const;

  // AUTO-003 pause/resume for one watch (persisted across restarts).
  bool PauseWatch(const std::string& watch_id, std::string& code,
                  std::string& message);
  bool ResumeWatch(const std::string& watch_id, std::string& code,
                   std::string& message);

  // Immediately triggers a task. Waits up to wait_ms for the submitted job to
  // reach a terminal state; returns the trigger result either way.
  nlohmann::json RunNow(const std::string& task_id, int wait_ms,
                        int& http_status, std::string& code,
                        std::string& message);

  // Advances scheduling, watches and tracked-job polling once using `now`.
  // The background thread calls this every tick; tests may call it directly.
  void TickOnce(TimePoint now);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rh
