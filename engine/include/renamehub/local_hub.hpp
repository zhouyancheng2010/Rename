#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/job_store.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

namespace rh {

class LocalHub {
 public:
  explicit LocalHub(std::string data_dir);

  bool Init(std::string& code, std::string& message);
  const std::string& data_dir() const { return data_dir_; }

  nlohmann::json Health() const;
  nlohmann::json Drives();
  nlohmann::json ListDir(const std::string& path, int offset, int limit,
                         int& http_status, std::string& code,
                         std::string& message);
  nlohmann::json Stat(const std::string& path, int& http_status,
                      std::string& code, std::string& message);
  nlohmann::json Scan(const std::string& path, bool recursive,
                      bool include_files, bool include_directories, int limit,
                      int& http_status, std::string& code,
                      std::string& message);
  nlohmann::json Collect(const nlohmann::json& request, bool apply,
                         int& http_status, std::string& code,
                         std::string& message);
  nlohmann::json Preview(const nlohmann::json& request, int& http_status,
                         std::string& code, std::string& message);
  nlohmann::json Apply(const nlohmann::json& request, int& http_status,
                       std::string& code, std::string& message);
  nlohmann::json Undo(const std::string& job_id, int& http_status,
                      std::string& code, std::string& message);
  nlohmann::json Jobs(int limit, int& http_status, std::string& code,
                      std::string& message);
  nlohmann::json ClearJobs(int& deleted, int& http_status, std::string& code,
                           std::string& message);
  nlohmann::json Job(const std::string& job_id, int& http_status,
                     std::string& code, std::string& message);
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
  bool ParseRequest(const nlohmann::json& request,
                    std::vector<std::string>& paths, RuleSet& rules,
                    Filters& filters, std::string& raw_rules,
                    std::string& code, std::string& message,
                    bool& allow_directories, bool& allow_files,
                    OutputOptions& output, ConflictOptions& conflict,
                    NameOverrides& overrides) const;
  nlohmann::json PlanToJson(const Plan& plan) const;
  nlohmann::json JobToJson(const JobRecord& job) const;

  std::string data_dir_;
  JobStore store_;
  std::chrono::steady_clock::time_point started_at_;
  bool initialized_ = false;
  std::mutex job_mutex_;
  std::mutex selection_mutex_;
  std::vector<std::string> selection_;
};

}  // namespace rh
