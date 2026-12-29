#include "renamehub/local_hub.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>

#include "renamehub/filesystem.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/version.hpp"

namespace rh {
namespace {

bool DebugApplyEnabled() {
  static const bool enabled = []() {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t length = 0;
    const bool present =
        _dupenv_s(&value, &length, "RH_DEBUG_APPLY") == 0 && value != nullptr;
    const bool on = present && *value != '\0';
    std::free(value);
    return on;
#else
    const char* value = std::getenv("RH_DEBUG_APPLY");
    return value != nullptr && *value != '\0';
#endif
  }();
  return enabled;
}

void DebugApplyLog(const std::string& message) {
  if (!DebugApplyEnabled()) {
    return;
  }
  std::cerr << "[apply] " << message << std::endl;
}

nlohmann::json MakeError(int& http_status, int status,
                         const std::string& error_code,
                         const std::string& message,
                         nlohmann::json data = nullptr) {
  http_status = status;
  nlohmann::json result = {
      {"ok", false}, {"code", error_code}, {"message", message}};
  if (!data.is_null()) {
    result["data"] = std::move(data);
  }
  return result;
}

nlohmann::json MakeOk(nlohmann::json data) {
  return nlohmann::json{{"ok", true}, {"data", std::move(data)}};
}

FileIdentity IdentityFrom(const JobItemRecord& item) {
  FileIdentity identity;
  identity.valid = item.file_index != 0;
  identity.size = item.size;
  identity.last_write_filetime = item.last_write_filetime;
  identity.volume_serial = item.volume_serial;
  identity.file_index = item.file_index;
  return identity;
}

std::string TrimWhitespace(const std::string& value) {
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

void AppendPatterns(const std::string& value, std::vector<std::string>& out) {
  std::size_t start = 0;
  for (std::size_t index = 0; index <= value.size(); ++index) {
    const bool separator =
        index == value.size() || value[index] == ';' || value[index] == ',' ||
        value[index] == '\n' || value[index] == '\r';
    if (!separator) {
      continue;
    }
    const std::string pattern = TrimWhitespace(value.substr(start, index - start));
    if (!pattern.empty()) {
      out.push_back(pattern);
    }
    start = index + 1;
  }
}

bool ReadPatternList(const nlohmann::json& filters, const char* key,
                     std::vector<std::string>& out, std::string& message) {
  out.clear();
  if (!filters.contains(key) || filters[key].is_null()) {
    return true;
  }
  const auto& value = filters[key];
  if (value.is_string()) {
    AppendPatterns(value.get<std::string>(), out);
  } else if (value.is_array()) {
    for (const auto& entry : value) {
      if (!entry.is_string()) {
        message = std::string(key) + " patterns must be strings";
        return false;
      }
      AppendPatterns(entry.get<std::string>(), out);
    }
  } else {
    message = std::string(key) + " must be a string or an array of strings";
    return false;
  }
  if (out.size() > 64) {
    message = std::string(key) + " has too many patterns";
    return false;
  }
  for (const std::string& pattern : out) {
    if (pattern.size() > 256) {
      message = std::string(key) + " pattern is too long";
      return false;
    }
  }
  return true;
}

}  // namespace

LocalHub::LocalHub(std::string data_dir)
    : data_dir_(std::move(data_dir)),
      store_(Utf8ToPath(data_dir_) / L"jobs.db") {}

bool LocalHub::Init(std::string& code, std::string& message) {
  if (!store_.Open(code, message)) {
    return false;
  }
  started_at_ = std::chrono::steady_clock::now();
  initialized_ = true;
  return true;
}

nlohmann::json LocalHub::Health() const {
  const auto uptime =
      initialized_
          ? std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - started_at_)
                .count()
          : 0;
  nlohmann::json data = {
      {"status", initialized_ ? "ok" : "not_initialized"},
      {"component", "local-hub"},
      {"version", version::kVersion},
      {"git_commit", version::kGitCommit},
      {"db", initialized_ ? "ok" : "not_open"},
      {"uptime_s", uptime},
  };
  return MakeOk(std::move(data));
}

nlohmann::json LocalHub::Drives() {
  nlohmann::json drives = nlohmann::json::array();
  for (const DriveInfo& drive : ListDrives()) {
    drives.push_back({
        {"letter", drive.letter},
        {"root", drive.root},
        {"label", drive.label},
        {"filesystem", drive.filesystem},
        {"type", drive.type},
        {"total_bytes", drive.total_bytes},
        {"free_bytes", drive.free_bytes},
    });
  }
  return MakeOk(nlohmann::json{{"drives", std::move(drives)}});
}

nlohmann::json LocalHub::ListDir(const std::string& path, int offset,
                                 int limit, int& http_status,
                                 std::string& code, std::string& message) {
  if (path.empty()) {
    return MakeError(http_status, 422, "path_empty", "path is required");
  }
  if (!IsAbsoluteUtf8(path)) {
    return MakeError(http_status, 422, "path_not_absolute",
                     "path must be absolute");
  }
  const FsPath directory = Utf8ToPath(path);
  if (!PathExists(directory)) {
    return MakeError(http_status, 404, "not_found",
                     "directory does not exist");
  }
  if (!IsDirectory(directory)) {
    return MakeError(http_status, 422, "not_a_directory",
                     "path is not a directory");
  }
  DirectoryPage page;
  const auto result = ListDirectoryPage(directory, offset, limit, code, message);
  if (!result.has_value()) {
    return MakeError(http_status, 500, code, message);
  }
  page = *result;
  nlohmann::json entries = nlohmann::json::array();
  for (const DirectoryEntry& entry : page.entries) {
    entries.push_back({
        {"name", entry.name},
        {"path", entry.path},
        {"is_directory", entry.is_directory},
        {"size", entry.size},
        {"modified_filetime", entry.modified_filetime},
    });
  }
  int next_offset = offset + static_cast<int>(page.entries.size());
  return MakeOk(nlohmann::json{
      {"path", path},
      {"entries", std::move(entries)},
      {"has_more", page.has_more},
      {"next_offset", next_offset},
  });
}

bool LocalHub::ParseRequest(const nlohmann::json& request,
                            std::vector<std::string>& paths, RuleSet& rules,
                            Filters& filters, std::string& raw_rules,
                            std::string& code, std::string& message) const {
  paths.clear();
  filters = Filters{};
  raw_rules.clear();
  if (!request.is_object()) {
    code = "invalid_request";
    message = "request body must be a JSON object";
    return false;
  }
  if (!request.contains("paths") || !request["paths"].is_array()) {
    code = "invalid_request";
    message = "paths must be an array";
    return false;
  }
  const auto& pathArray = request["paths"];
  if (pathArray.size() > 100000) {
    code = "invalid_request";
    message = "too many paths";
    return false;
  }
  paths.reserve(pathArray.size());
  for (const auto& entry : pathArray) {
    if (!entry.is_string()) {
      code = "invalid_request";
      message = "every path must be a string";
      return false;
    }
    paths.push_back(entry.get<std::string>());
  }
  nlohmann::json rulesJson = nlohmann::json::array();
  if (request.contains("rules")) {
    rulesJson = request["rules"];
  }
  if (!ParseRuleSet(rulesJson, rules, code, message)) {
    return false;
  }
  if (request.contains("filters") && !request["filters"].is_null()) {
    if (!request["filters"].is_object()) {
      code = "invalid_filters";
      message = "filters must be an object";
      return false;
    }
    const auto& filtersJson = request["filters"];
    std::string filtersMessage;
    if (!ReadPatternList(filtersJson, "include", filters.include,
                         filtersMessage) ||
        !ReadPatternList(filtersJson, "exclude", filters.exclude,
                         filtersMessage)) {
      code = "invalid_filters";
      message = filtersMessage;
      return false;
    }
  }
  raw_rules = rulesJson.dump();
  return true;
}

nlohmann::json LocalHub::PlanToJson(const Plan& plan) const {
  nlohmann::json items = nlohmann::json::array();
  for (const PlanItem& item : plan.items) {
    items.push_back({
        {"index", item.index},
        {"source", item.source},
        {"target", item.target},
        {"old_name", item.old_name},
        {"new_name", item.new_name},
        {"status", PlanStateName(item.state)},
        {"code", item.code},
        {"message", item.message},
    });
  }
  nlohmann::json data = {
      {"items", std::move(items)},
      {"summary", {
          {"ready", plan.summary.ready},
          {"conflict", plan.summary.conflict},
          {"error", plan.summary.error},
          {"unchanged", plan.summary.unchanged},
          {"skipped", plan.summary.skipped},
      }},
  };
  return data;
}

nlohmann::json LocalHub::JobToJson(const JobRecord& job) const {
  nlohmann::json items = nlohmann::json::array();
  bool canUndo = false;
  int doneCount = 0;
  int failedCount = 0;
  int unchangedCount = 0;
  int undoneCount = 0;
  int undoFailedCount = 0;
  int pendingCount = 0;
  int skippedCount = 0;
  for (const JobItemRecord& item : job.items) {
    const FsPath sourcePath = Utf8ToPath(item.source);
    const FsPath targetPath = Utf8ToPath(item.target);
    items.push_back({
        {"index", item.index},
        {"source", item.source},
        {"target", item.target},
        {"old_name", PathToUtf8(sourcePath.filename())},
        {"new_name", PathToUtf8(targetPath.filename())},
        {"status", item.status},
        {"code", item.code},
        {"message", item.message},
    });
    if (item.status == "done" || item.status == "undo_failed") {
      canUndo = true;
    }
    if (item.status == "done") {
      ++doneCount;
    } else if (item.status == "failed") {
      ++failedCount;
    } else if (item.status == "unchanged") {
      ++unchangedCount;
    } else if (item.status == "undone") {
      ++undoneCount;
    } else if (item.status == "undo_failed") {
      ++undoFailedCount;
    } else if (item.status == "pending") {
      ++pendingCount;
    } else if (item.status == "skipped") {
      ++skippedCount;
    }
  }
  nlohmann::json rules = nlohmann::json::array();
  const auto parsed = nlohmann::json::parse(job.rules_json, nullptr, false);
  if (!parsed.is_discarded()) {
    rules = parsed;
  }
  std::string sourceDir;
  if (!job.items.empty()) {
    sourceDir = PathToUtf8(Utf8ToPath(job.items.front().source).parent_path());
  }
  return nlohmann::json{
      {"id", job.id},
      {"created_at", job.created_at},
      {"state", job.state},
      {"can_undo", canUndo},
      {"source_dir", sourceDir},
      {"rules", std::move(rules)},
      {"items", std::move(items)},
      {"summary", {
          {"done", doneCount},
          {"failed", failedCount},
          {"unchanged", unchangedCount},
          {"undone", undoneCount},
          {"undo_failed", undoFailedCount},
          {"pending", pendingCount},
          {"skipped", skippedCount},
      }},
  };
}

nlohmann::json LocalHub::Preview(const nlohmann::json& request,
                                 int& http_status, std::string& code,
                                 std::string& message) {
  std::vector<std::string> paths;
  RuleSet rules;
  Filters filters;
  std::string rawRules;
  if (!ParseRequest(request, paths, rules, filters, rawRules, code, message)) {
    return MakeError(http_status, 422, code, message);
  }
  const Plan plan = BuildPlan(paths, rules, filters);
  return MakeOk(PlanToJson(plan));
}

nlohmann::json LocalHub::Apply(const nlohmann::json& request,
                               int& http_status, std::string& code,
                               std::string& message) {
  std::vector<std::string> paths;
  RuleSet rules;
  Filters filters;
  std::string rawRules;
  if (!ParseRequest(request, paths, rules, filters, rawRules, code, message)) {
    return MakeError(http_status, 422, code, message);
  }
  if (paths.empty()) {
    return MakeError(http_status, 422, "no_items", "no paths were provided");
  }
  std::lock_guard<std::mutex> lock(job_mutex_);
  const Plan plan = BuildPlan(paths, rules, filters);
  if (plan.summary.conflict > 0 || plan.summary.error > 0) {
    return MakeError(http_status, 409, "plan_blocked",
                     "preview contains conflicts or errors", PlanToJson(plan));
  }

  JobRecord job;
  job.id = GenerateRandomHex(16);
  if (job.id.empty()) {
    return MakeError(http_status, 500, "random_failed",
                     "could not generate job id");
  }
  job.created_at = UtcNowIso();
  job.state = "running";
  job.rules_json = rawRules;
  job.item_count = static_cast<int>(plan.items.size());
  job.items.reserve(plan.items.size());
  for (const PlanItem& item : plan.items) {
    JobItemRecord record;
    record.index = static_cast<int>(item.index);
    record.source = item.source;
    record.target = item.target;
    if (item.state == PlanState::Unchanged) {
      record.status = "unchanged";
      record.code = "unchanged";
      record.message = "name would not change";
    } else if (item.state == PlanState::Skipped) {
      record.status = "skipped";
      record.code = "filtered_out";
      record.message = "file did not match the include/exclude filters";
    } else {
      record.status = "pending";
    }
    if (item.has_identity) {
      record.size = item.identity.size;
      record.last_write_filetime = item.identity.last_write_filetime;
      record.volume_serial = item.identity.volume_serial;
      record.file_index = item.identity.file_index;
    }
    job.items.push_back(std::move(record));
  }

  if (!store_.CreateJob(job, code, message)) {
    return MakeError(http_status, 500, code, message);
  }

  std::size_t doneCount = 0;
  std::size_t failedCount = 0;
  std::string storeErrorCode;
  std::string storeErrorMessage;

  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    const PlanItem& item = plan.items[index];
    if (item.state != PlanState::Ready) {
      continue;
    }
    DebugApplyLog("start index=" + std::to_string(index) + " source=" + item.source);
    JobItemRecord& record = job.items[index];
    std::string failureCode;
    std::string failureMessage;
    const FsPath sourcePath = Utf8ToPath(item.source);
    const FsPath targetPath = Utf8ToPath(item.target);

    if (!PathExists(sourcePath)) {
      failureCode = "source_not_found";
      failureMessage = "source no longer exists";
    } else {
      const auto currentIdentity = GetFileIdentity(sourcePath);
      if (!currentIdentity.has_value() ||
          !SameIdentity(item.identity, *currentIdentity)) {
        failureCode = "source_changed";
        failureMessage = "source changed since preview";
      } else if (PathExists(targetPath)) {
        failureCode = "target_exists";
        failureMessage = "target already exists";
      } else {
        std::string renameCode;
        std::string renameMessage;
        if (!RenameNoReplace(sourcePath, targetPath, renameCode,
                             renameMessage)) {
          failureCode = renameCode;
          failureMessage = renameMessage;
        }
      }
    }

    if (failureCode.empty()) {
      record.status = "done";
      record.code.clear();
      record.message.clear();
      ++doneCount;
    } else {
      record.status = "failed";
      record.code = failureCode;
      record.message = failureMessage;
      ++failedCount;
    }
    if (!store_.SetItemStatus(job.id, record.index, record.status, record.code,
                              record.message, storeErrorCode,
                              storeErrorMessage)) {
      DebugApplyLog("set status failed index=" + std::to_string(index) + " code=" + storeErrorCode);
      break;
    }
    DebugApplyLog("done index=" + std::to_string(index) + " status=" + record.status);
  }
  DebugApplyLog("loop finished");

  if (!storeErrorCode.empty()) {
    std::string ignoredCode;
    std::string ignoredMessage;
    store_.SetJobState(job.id, "partial", ignoredCode, ignoredMessage);
    return MakeError(http_status, 500, "db_error", storeErrorMessage);
  }

  const std::string finalState =
      failedCount == 0 ? "succeeded" : (doneCount > 0 ? "partial" : "failed");
  if (!store_.SetJobState(job.id, finalState, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  JobRecord finalJob;
  if (!store_.GetJob(job.id, finalJob, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(JobToJson(finalJob));
}

nlohmann::json LocalHub::Undo(const std::string& job_id, int& http_status,
                              std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(job_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  int attempted = 0;
  int failed = 0;
  std::string storeErrorCode;
  std::string storeErrorMessage;
  for (auto iterator = job.items.rbegin(); iterator != job.items.rend();
       ++iterator) {
    JobItemRecord& item = *iterator;
    if (item.status != "done" && item.status != "undo_failed") {
      continue;
    }
    ++attempted;
    std::string failureCode;
    std::string failureMessage;
    const FsPath sourcePath = Utf8ToPath(item.source);
    const FsPath targetPath = Utf8ToPath(item.target);
    if (!PathExists(targetPath)) {
      failureCode = "undo_target_missing";
      failureMessage = "renamed file no longer exists";
    } else {
      const auto currentIdentity = GetFileIdentity(targetPath);
      if (!currentIdentity.has_value() ||
          !SameIdentity(IdentityFrom(item), *currentIdentity)) {
        failureCode = "undo_target_changed";
        failureMessage = "renamed file changed after execution";
      } else if (PathExists(sourcePath)) {
        failureCode = "undo_source_exists";
        failureMessage = "original path is now occupied";
      } else {
        std::string renameCode;
        std::string renameMessage;
        if (!RenameNoReplace(targetPath, sourcePath, renameCode,
                             renameMessage)) {
          failureCode = renameCode;
          failureMessage = renameMessage;
        }
      }
    }
    if (failureCode.empty()) {
      item.status = "undone";
      item.code.clear();
      item.message.clear();
    } else {
      item.status = "undo_failed";
      item.code = failureCode;
      item.message = failureMessage;
      ++failed;
    }
    if (!store_.SetItemStatus(job.id, item.index, item.status, item.code,
                              item.message, storeErrorCode,
                              storeErrorMessage)) {
      break;
    }
  }
  if (!storeErrorCode.empty()) {
    return MakeError(http_status, 500, "db_error", storeErrorMessage);
  }
  if (attempted == 0) {
    return MakeError(http_status, 409, "nothing_to_undo",
                     "job has no executed items to undo");
  }
  const std::string finalState = failed == 0 ? "undone" : "undo_partial";
  if (!store_.SetJobState(job.id, finalState, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  JobRecord finalJob;
  if (!store_.GetJob(job.id, finalJob, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(JobToJson(finalJob));
}

nlohmann::json LocalHub::Jobs(int limit, int& http_status, std::string& code,
                              std::string& message) {
  std::vector<JobSummary> summaries;
  if (!store_.ListJobs(limit, summaries, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  nlohmann::json jobs = nlohmann::json::array();
  for (const JobSummary& summary : summaries) {
    std::string sourceDir;
    if (!summary.first_source.empty()) {
      sourceDir = PathToUtf8(Utf8ToPath(summary.first_source).parent_path());
    }
    jobs.push_back({
        {"id", summary.id},
        {"created_at", summary.created_at},
        {"state", summary.state},
        {"item_count", summary.item_count},
        {"source_dir", sourceDir},
    });
  }
  return MakeOk(nlohmann::json{{"jobs", std::move(jobs)}});
}

nlohmann::json LocalHub::Job(const std::string& job_id, int& http_status,
                             std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(job_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  return MakeOk(JobToJson(job));
}

nlohmann::json LocalHub::SetSelection(const std::vector<std::string>& paths) {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  selection_ = paths;
  return MakeOk(nlohmann::json{{"count", selection_.size()}});
}

nlohmann::json LocalHub::GetSelection() {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  return MakeOk(nlohmann::json{{"paths", selection_}});
}

nlohmann::json LocalHub::ClearSelection() {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  selection_.clear();
  return MakeOk(nlohmann::json{{"count", 0}});
}

}  // namespace rh
