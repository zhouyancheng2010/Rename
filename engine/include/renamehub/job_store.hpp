#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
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
};

struct JobSummary {
  std::string id;
  std::string created_at;
  std::string state;
  int item_count = 0;
  std::string first_source;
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
  bool ClearJobs(int& deleted, std::string& code, std::string& message);
  bool RecoverInterruptedJobs(int& recovered, std::string& code,
                              std::string& message);

 private:
  bool ExecLocked(const char* sql, std::string& code, std::string& message);
  bool OpenLocked(std::string& code, std::string& message);

  std::filesystem::path db_path_;
  void* db_ = nullptr;
  std::mutex mutex_;
};

}  // namespace rh
