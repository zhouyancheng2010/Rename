#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace rh {

struct JobItemRecord {
  int index = 0;
  std::string source;
  std::string target;
  std::string status;
  std::string code;
  std::string message;
  std::string backup;
  std::uint64_t size = 0;
  std::int64_t last_write_filetime = 0;
  std::uint32_t volume_serial = 0;
  std::uint64_t file_index = 0;
};

struct JobRecord {
  std::string id;
  std::string created_at;
  std::string state;
  std::string rules_json;
  std::string output_mode = "inplace";
  std::string output_dir;
  std::string conflict_policy = "fail";
  int item_count = 0;
  std::vector<JobItemRecord> items;

  // Queue / control / retry metadata (round-1: SAFE-006, ENT-012).
  // priority: higher runs first (0 = normal). control: "", "pause" or "cancel"
  // requested through the Hub and observed by the execution loop at item
  // boundaries. attempt counts executions started so far; max_attempts > 1
  // enables bounded automatic retry of failed items.
  int priority = 0;
  std::string control;
  int attempt = 0;
  int max_attempts = 1;
  std::string updated_at;
  std::string error;
  std::string origin = "manual";
  std::string idempotency_key;
  bool verify_hash = false;
  std::string backup_dir;
};

struct JobSummary {
  std::string id;
  std::string created_at;
  std::string state;
  int item_count = 0;
  std::string first_source;
  int priority = 0;
  std::string control;
  int attempt = 0;
  int max_attempts = 1;
  std::string origin;
  std::string updated_at;
  int done_count = 0;
  int failed_count = 0;
};

struct JobListQuery {
  int limit = 50;
  // Exact state name, or a comma separated list (e.g. "running,paused").
  // The special value "active" matches running, paused and cancelling.
  std::string state;
  std::optional<int> priority;      // exact priority match
  std::optional<int> min_priority;  // priority >= value
  std::string origin;               // exact origin match
  // "created_desc" (default), "created_asc" or "priority".
  std::string order = "created_desc";
};

class JobStore {
 public:
  explicit JobStore(std::filesystem::path db_path);
  ~JobStore();

  JobStore(const JobStore&) = delete;
  JobStore& operator=(const JobStore&) = delete;

  bool Open(std::string& code, std::string& message);
  bool CreateJob(const JobRecord& job, std::string& code, std::string& message);
  bool SetItemStatus(const std::string& job_id, int index,
                     const std::string& status, const std::string& item_code,
                     const std::string& item_message,
                     std::string& code, std::string& message);
  bool SetItemBackup(const std::string& job_id, int index,
                     const std::string& backup, std::string& code,
                     std::string& message);
  bool SetJobState(const std::string& job_id, const std::string& state,
                   std::string& code, std::string& message);
  bool GetJob(const std::string& job_id, JobRecord& job,
              std::string& code, std::string& message);
  bool ListJobs(int limit, std::vector<JobSummary>& jobs,
                std::string& code, std::string& message);
  bool ListJobs(const JobListQuery& query, std::vector<JobSummary>& jobs,
                std::string& code, std::string& message);
  bool ClearJobs(int& deleted, std::string& code, std::string& message);
  bool RecoverInterruptedJobs(int& recovered, std::string& code,
                              std::string& message);

  // Queue / control / retry helpers.
  bool SetJobStateAndControl(const std::string& job_id,
                             const std::string& state,
                             const std::string& control, std::string& code,
                             std::string& message);
  bool SetJobControl(const std::string& job_id, const std::string& control,
                     std::string& code, std::string& message);
  bool SetJobAttempt(const std::string& job_id, int attempt,
                     std::string& code, std::string& message);
  bool SetJobPriority(const std::string& job_id, int priority,
                      std::string& code, std::string& message);
  bool SetJobError(const std::string& job_id, const std::string& error,
                   std::string& code, std::string& message);
  // Resets failed/cancelled items back to pending so a retry re-attempts only
  // the items that did not complete. Returns how many items were reset.
  bool ResetItemsForRetry(const std::string& job_id, int& reset,
                          std::string& code, std::string& message);
  // Marks every still-pending item as cancelled (job cancelled by the user).
  bool CancelPendingItems(const std::string& job_id, int& cancelled,
                          std::string& code, std::string& message);
  bool FindJobIdByIdempotencyKey(const std::string& key, std::string& job_id,
                                 std::string& code, std::string& message);
  // Highest-priority job waiting to run: state='running' and control=''.
  bool NextQueuedJob(std::string& job_id, std::string& code,
                     std::string& message);

 private:
  bool ExecLocked(const char* sql, std::string& code, std::string& message);
  bool OpenLocked(std::string& code, std::string& message);

  std::filesystem::path db_path_;
  void* db_ = nullptr;
  std::mutex mutex_;
};

}  // namespace rh
