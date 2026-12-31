#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/job_store.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

namespace rh {

class AutomationRuntime;

class LocalHub {
 public:
  explicit LocalHub(std::string data_dir);
  ~LocalHub();

  LocalHub(const LocalHub&) = delete;
  LocalHub& operator=(const LocalHub&) = delete;

  bool Init(std::string& code, std::string& message);
  const std::string& data_dir() const { return data_dir_; }

  nlohmann::json Health() const;
  nlohmann::json Drives();
  nlohmann::json ListDir(const std::string& path, int offset, int limit,
                         int& http_status, std::string& code,
                         std::string& message);
  nlohmann::json Stat(const std::string& path, int& http_status,
                      std::string& code, std::string& message);
  // SEL-003: exclude_dirs is a comma/semicolon/newline separated list of
  // directory names or glob patterns pruned from the walk (not returned and
  // not descended into); max_depth is relative to `path` (0 = only entries
  // directly inside path, 1 = also one level of subdirectories, -1 =
  // unlimited). Both default to the previous unfiltered behaviour.
  nlohmann::json Scan(const std::string& path, bool recursive,
                      bool include_files, bool include_directories, int limit,
                      int& http_status, std::string& code,
                      std::string& message,
                      const std::string& exclude_dirs = std::string(),
                      int max_depth = -1);
  nlohmann::json Collect(const nlohmann::json& request, bool apply,
                         int& http_status, std::string& code,
                         std::string& message);
  nlohmann::json Preview(const nlohmann::json& request, int& http_status,
                         std::string& code, std::string& message);
  // Synchronous apply (CLI and legacy callers): runs the job in the calling
  // thread and returns the finished job. When the request carries
  // "async": true it delegates to ApplyAsync().
  nlohmann::json Apply(const nlohmann::json& request, int& http_status,
                       std::string& code, std::string& message);
  // Queues a job on the background worker and returns immediately with the
  // job in state "running". The request accepts the same fields as Apply()
  // plus "priority", "max_attempts", "origin", "idempotency_key" and "async".
  nlohmann::json ApplyAsync(const nlohmann::json& request, int& http_status,
                            std::string& code, std::string& message);
  nlohmann::json Undo(const std::string& job_id, int& http_status,
                      std::string& code, std::string& message);
  nlohmann::json Jobs(int limit, int& http_status, std::string& code,
                      std::string& message);
  nlohmann::json Jobs(const JobListQuery& query, int& http_status,
                      std::string& code, std::string& message);
  nlohmann::json ClearJobs(int& deleted, int& http_status, std::string& code,
                           std::string& message);
  nlohmann::json Job(const std::string& job_id, int& http_status,
                     std::string& code, std::string& message);

  // Job control (SAFE-006) and queue management (ENT-012).
  nlohmann::json PauseJob(const std::string& job_id, int& http_status,
                          std::string& code, std::string& message);
  nlohmann::json ResumeJob(const std::string& job_id, int& http_status,
                           std::string& code, std::string& message);
  nlohmann::json CancelJob(const std::string& job_id, int& http_status,
                           std::string& code, std::string& message);
  nlohmann::json RetryJob(const std::string& job_id, int& http_status,
                          std::string& code, std::string& message);
  nlohmann::json SetJobPriority(const std::string& job_id, int priority,
                                int& http_status, std::string& code,
                                std::string& message);

  // Automation (AUTO-002/003/004/006).
  nlohmann::json AutomationStatus();
  nlohmann::json AutomationConfig();
  nlohmann::json AutomationSaveConfig(const nlohmann::json& config,
                                      int& http_status, std::string& code,
                                      std::string& message);
  nlohmann::json AutomationStart(int& http_status, std::string& code,
                                 std::string& message);
  nlohmann::json AutomationStop(int& http_status, std::string& code,
                                std::string& message);
  nlohmann::json AutomationRun(const nlohmann::json& request,
                               int& http_status, std::string& code,
                               std::string& message);
  nlohmann::json AutomationEvents(int limit, int& http_status,
                                  std::string& code, std::string& message);
  nlohmann::json AutomationClearEvents(int& http_status, std::string& code,
                                       std::string& message);
  nlohmann::json AutomationWatchControl(const std::string& watch_id,
                                        bool pause, int& http_status,
                                        std::string& code,
                                        std::string& message);

  nlohmann::json SetSelection(const std::vector<std::string>& paths);
  nlohmann::json GetSelection();
  nlohmann::json ClearSelection();
  nlohmann::json TimeAttributes(const nlohmann::json& request, int& http_status,
                                std::string& code, std::string& message);
  nlohmann::json Extract(const nlohmann::json& request, int& http_status,
                         std::string& code, std::string& message);
  nlohmann::json MakeFolders(const nlohmann::json& request, int& http_status,
                             std::string& code, std::string& message);

 private:
  struct ExecutionControl {
    std::atomic<bool> pause{false};
    std::atomic<bool> cancel{false};
    std::atomic<bool> stop{false};
  };
  struct JobExecutionResult {
    std::string state;
    int done = 0;
    int failed = 0;
    int cancelled = 0;
    bool paused = false;
    bool cancelled_by_user = false;
    bool interrupted = false;
    bool store_error = false;
    std::string error_code;
    std::string error_message;
  };

  bool ParseRequest(const nlohmann::json& request,
                    std::vector<std::string>& paths, RuleSet& rules,
                    Filters& filters, std::string& raw_rules,
                    std::string& code, std::string& message,
                    bool& allow_directories, bool& allow_files,
                    OutputOptions& output, ConflictOptions& conflict,
                    NameOverrides& overrides) const;
  nlohmann::json PlanToJson(const Plan& plan) const;
  nlohmann::json JobToJson(const JobRecord& job) const;

  // Builds the persisted job record (items + queue metadata) from a request.
  // On failure `error` holds the MakeError() response to return.
  bool PrepareJobRecord(const nlohmann::json& request, bool async,
                        JobRecord& job, nlohmann::json& error,
                        int& http_status, std::string& code,
                        std::string& message);
  // Executes pending items of `job` in the calling thread, honouring pause /
  // cancel / stop flags at item boundaries, with bounded auto-retry.
  JobExecutionResult RunJobItems(JobRecord& job,
                                 const std::shared_ptr<ExecutionControl>& control,
                                 bool from_worker);
  void ExecuteJob(const std::string& job_id,
                  const std::shared_ptr<ExecutionControl>& control);
  void WorkerLoop();
  void NotifyWorker();
  void ReleaseActive(const std::string& job_id, bool remove_control);
  nlohmann::json ControlError(int& http_status, int status,
                              const std::string& error_code,
                              const std::string& message,
                              const JobRecord* job = nullptr) const;
  nlohmann::json JobResult(const std::string& job_id, int& http_status,
                           std::string& code, std::string& message);

  std::string data_dir_;
  JobStore store_;
  std::chrono::steady_clock::time_point started_at_;
  bool initialized_ = false;
  std::mutex job_mutex_;
  std::mutex selection_mutex_;
  std::vector<std::string> selection_;

  // Background queue worker + job control.
  std::thread worker_;
  std::mutex control_mutex_;
  std::condition_variable worker_cv_;
  std::condition_variable control_cv_;
  std::unordered_map<std::string, std::shared_ptr<ExecutionControl>> controls_;
  std::string active_job_id_;
  // Job executed synchronously by Apply()/CLI (distinct from the background
  // worker's active job so both can be tracked independently).
  std::string sync_job_id_;
  bool worker_wake_ = false;
  bool stop_worker_ = false;

  std::unique_ptr<AutomationRuntime> automation_;
  std::string automation_load_error_;
};

}  // namespace rh
