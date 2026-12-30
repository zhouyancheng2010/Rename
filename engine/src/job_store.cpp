#include "renamehub/job_store.hpp"

#include <algorithm>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

namespace rh {
namespace {

struct Statement {
  sqlite3_stmt* handle = nullptr;
  ~Statement() {
    if (handle != nullptr) {
      sqlite3_finalize(handle);
    }
  }
};

std::string ColumnText(sqlite3_stmt* statement, int column) {
  const unsigned char* text = sqlite3_column_text(statement, column);
  if (text == nullptr) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(text),
                     static_cast<std::size_t>(sqlite3_column_bytes(statement, column)));
}

bool Prepare(sqlite3* db, const char* sql, Statement& statement,
             std::string& code, std::string& message) {
  const int result = sqlite3_prepare_v2(db, sql, -1, &statement.handle, nullptr);
  if (result != SQLITE_OK) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

bool BindText(sqlite3_stmt* statement, int index, const std::string& value) {
  return sqlite3_bind_text(statement, index, value.c_str(),
                           static_cast<int>(value.size()), SQLITE_TRANSIENT) ==
         SQLITE_OK;
}

}  // namespace

JobStore::JobStore(std::filesystem::path db_path) : db_path_(std::move(db_path)) {}

JobStore::~JobStore() {
  if (db_ != nullptr) {
    sqlite3_close(static_cast<sqlite3*>(db_));
    db_ = nullptr;
  }
}

bool JobStore::Open(std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  return OpenLocked(code, message);
}

bool JobStore::OpenLocked(std::string& code, std::string& message) {
  code.clear();
  message.clear();
  if (db_ != nullptr) {
    return true;
  }
  std::error_code ec;
  if (!db_path_.parent_path().empty()) {
    std::filesystem::create_directories(db_path_.parent_path(), ec);
    if (ec) {
      code = "db_error";
      message = "cannot create data directory: " + ec.message();
      return false;
    }
  }
  sqlite3* db = nullptr;
  const int result =
      sqlite3_open16(db_path_.wstring().c_str(), &db);
  if (result != SQLITE_OK) {
    code = "db_error";
    message = db != nullptr ? sqlite3_errmsg(db) : "cannot open database";
    if (db != nullptr) {
      sqlite3_close(db);
    }
    return false;
  }
  db_ = db;
  sqlite3_busy_timeout(db, 5000);
  if (!ExecLocked("PRAGMA journal_mode=WAL;", code, message) ||
      !ExecLocked("PRAGMA synchronous=FULL;", code, message) ||
      !ExecLocked("PRAGMA foreign_keys=ON;", code, message)) {
    return false;
  }
  if (!ExecLocked(
          "CREATE TABLE IF NOT EXISTS jobs ("
          "id TEXT PRIMARY KEY,"
          "created_at TEXT NOT NULL,"
          "state TEXT NOT NULL,"
          "rules_json TEXT NOT NULL,"
          "item_count INTEGER NOT NULL,"
          "output_mode TEXT NOT NULL DEFAULT 'inplace',"
          "output_dir TEXT NOT NULL DEFAULT '',"
          "conflict_policy TEXT NOT NULL DEFAULT 'fail'"
          ");",
          code, message) ||
      !ExecLocked(
          "CREATE TABLE IF NOT EXISTS job_items ("
          "job_id TEXT NOT NULL,"
          "idx INTEGER NOT NULL,"
          "source TEXT NOT NULL,"
          "target TEXT NOT NULL,"
          "status TEXT NOT NULL,"
          "code TEXT NOT NULL DEFAULT '',"
          "message TEXT NOT NULL DEFAULT '',"
          "backup TEXT NOT NULL DEFAULT '',"
          "size INTEGER NOT NULL DEFAULT 0,"
          "mtime INTEGER NOT NULL DEFAULT 0,"
          "volume_serial INTEGER NOT NULL DEFAULT 0,"
          "file_index INTEGER NOT NULL DEFAULT 0,"
          "PRIMARY KEY(job_id, idx),"
          "FOREIGN KEY(job_id) REFERENCES jobs(id) ON DELETE CASCADE"
          ");",
          code, message) ||
      !ExecLocked(
          "CREATE INDEX IF NOT EXISTS idx_job_items_job_status "
          "ON job_items(job_id, status);",
          code, message)) {
    return false;
  }
  // Migrate databases created before output modes existed. A duplicate column
  // error is expected on already-migrated databases and is safe to ignore.
  {
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked("ALTER TABLE jobs ADD COLUMN output_mode TEXT NOT NULL DEFAULT 'inplace';",
               ignoredCode, ignoredMessage);
    ignoredCode.clear();
    ignoredMessage.clear();
    ExecLocked("ALTER TABLE jobs ADD COLUMN output_dir TEXT NOT NULL DEFAULT '';",
               ignoredCode, ignoredMessage);
    ignoredCode.clear();
    ignoredMessage.clear();
    ExecLocked("ALTER TABLE job_items ADD COLUMN backup TEXT NOT NULL DEFAULT '';",
               ignoredCode, ignoredMessage);
    ignoredCode.clear();
    ignoredMessage.clear();
    ExecLocked("ALTER TABLE jobs ADD COLUMN conflict_policy TEXT NOT NULL DEFAULT 'fail';",
               ignoredCode, ignoredMessage);
  }
  return true;
}

bool JobStore::ExecLocked(const char* sql, std::string& code,
                          std::string& message) {
  char* error = nullptr;
  const int result = sqlite3_exec(static_cast<sqlite3*>(db_), sql, nullptr,
                                  nullptr, &error);
  if (result != SQLITE_OK) {
    code = "db_error";
    message = error != nullptr ? error : "sqlite error";
    if (error != nullptr) {
      sqlite3_free(error);
    }
    return false;
  }
  return true;
}

bool JobStore::CreateJob(const JobRecord& job, std::string& code,
                         std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  if (!ExecLocked("BEGIN IMMEDIATE;", code, message)) {
    return false;
  }
  auto rollback = [&]() {
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked("ROLLBACK;", ignoredCode, ignoredMessage);
  };

  Statement insertJob;
  if (!Prepare(db,
               "INSERT INTO jobs(id, created_at, state, rules_json, item_count, "
               "output_mode, output_dir, conflict_policy) "
               "VALUES(?, ?, ?, ?, ?, ?, ?, ?);",
               insertJob, code, message)) {
    rollback();
    return false;
  }
  if (!BindText(insertJob.handle, 1, job.id) ||
      !BindText(insertJob.handle, 2, job.created_at) ||
      !BindText(insertJob.handle, 3, job.state) ||
      !BindText(insertJob.handle, 4, job.rules_json) ||
      sqlite3_bind_int(insertJob.handle, 5,
                       static_cast<int>(job.items.size())) != SQLITE_OK ||
      !BindText(insertJob.handle, 6, job.output_mode) ||
      !BindText(insertJob.handle, 7, job.output_dir) ||
      !BindText(insertJob.handle, 8, job.conflict_policy)) {
    code = "db_error";
    message = "cannot bind job";
    rollback();
    return false;
  }
  if (sqlite3_step(insertJob.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    rollback();
    return false;
  }

  for (const JobItemRecord& item : job.items) {
    Statement insertItem;
    if (!Prepare(db,
                 "INSERT INTO job_items(job_id, idx, source, target, status, "
                 "code, message, backup, size, mtime, volume_serial, "
                 "file_index) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                 insertItem, code, message)) {
      rollback();
      return false;
    }
    if (!BindText(insertItem.handle, 1, job.id) ||
        sqlite3_bind_int(insertItem.handle, 2, item.index) != SQLITE_OK ||
        !BindText(insertItem.handle, 3, item.source) ||
        !BindText(insertItem.handle, 4, item.target) ||
        !BindText(insertItem.handle, 5, item.status) ||
        !BindText(insertItem.handle, 6, item.code) ||
        !BindText(insertItem.handle, 7, item.message) ||
        !BindText(insertItem.handle, 8, item.backup) ||
        sqlite3_bind_int64(insertItem.handle, 9,
                           static_cast<sqlite3_int64>(item.size)) != SQLITE_OK ||
        sqlite3_bind_int64(insertItem.handle, 10,
                           static_cast<sqlite3_int64>(
                               item.last_write_filetime)) != SQLITE_OK ||
        sqlite3_bind_int64(insertItem.handle, 11,
                           static_cast<sqlite3_int64>(item.volume_serial)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(insertItem.handle, 12,
                           static_cast<sqlite3_int64>(item.file_index)) !=
            SQLITE_OK) {
      code = "db_error";
      message = "cannot bind job item";
      rollback();
      return false;
    }
    if (sqlite3_step(insertItem.handle) != SQLITE_DONE) {
      code = "db_error";
      message = sqlite3_errmsg(db);
      rollback();
      return false;
    }
  }
  if (!ExecLocked("COMMIT;", code, message)) {
    rollback();
    return false;
  }
  return true;
}

bool JobStore::SetItemStatus(const std::string& job_id, int index,
                             const std::string& status,
                             const std::string& item_code,
                             const std::string& item_message,
                             std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db,
               "UPDATE job_items SET status = ?, code = ?, message = ? "
               "WHERE job_id = ? AND idx = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, status) ||
      !BindText(statement.handle, 2, item_code) ||
      !BindText(statement.handle, 3, item_message) ||
      !BindText(statement.handle, 4, job_id) ||
      sqlite3_bind_int(statement.handle, 5, index) != SQLITE_OK) {
    code = "db_error";
    message = "cannot bind job item status";
    return false;
  }
  if (sqlite3_step(statement.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  if (sqlite3_changes(db) == 0) {
    code = "job_item_not_found";
    message = "job item not found";
    return false;
  }
  return true;
}

bool JobStore::SetItemBackup(const std::string& job_id, int index,
                             const std::string& backup, std::string& code,
                             std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db,
               "UPDATE job_items SET backup = ? WHERE job_id = ? AND idx = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, backup) ||
      !BindText(statement.handle, 2, job_id) ||
      sqlite3_bind_int(statement.handle, 3, index) != SQLITE_OK) {
    code = "db_error";
    message = "cannot bind job item backup";
    return false;
  }
  if (sqlite3_step(statement.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

bool JobStore::SetJobState(const std::string& job_id, const std::string& state,
                           std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db, "UPDATE jobs SET state = ? WHERE id = ?;", statement, code,
               message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, state) ||
      !BindText(statement.handle, 2, job_id)) {
    code = "db_error";
    message = "cannot bind job state";
    return false;
  }
  if (sqlite3_step(statement.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  if (sqlite3_changes(db) == 0) {
    code = "job_not_found";
    message = "job not found";
    return false;
  }
  return true;
}

bool JobStore::GetJob(const std::string& job_id, JobRecord& job,
                      std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  job = JobRecord{};
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement jobStatement;
  if (!Prepare(db,
               "SELECT id, created_at, state, rules_json, item_count, "
               "output_mode, output_dir, conflict_policy "
               "FROM jobs WHERE id = ?;",
               jobStatement, code, message)) {
    return false;
  }
  if (!BindText(jobStatement.handle, 1, job_id)) {
    code = "db_error";
    message = "cannot bind job id";
    return false;
  }
  const int jobResult = sqlite3_step(jobStatement.handle);
  if (jobResult == SQLITE_DONE) {
    code = "job_not_found";
    message = "job not found";
    return false;
  }
  if (jobResult != SQLITE_ROW) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  job.id = ColumnText(jobStatement.handle, 0);
  job.created_at = ColumnText(jobStatement.handle, 1);
  job.state = ColumnText(jobStatement.handle, 2);
  job.rules_json = ColumnText(jobStatement.handle, 3);
  job.item_count = sqlite3_column_int(jobStatement.handle, 4);
  job.output_mode = ColumnText(jobStatement.handle, 5);
  job.output_dir = ColumnText(jobStatement.handle, 6);
  job.conflict_policy = ColumnText(jobStatement.handle, 7);

  Statement itemStatement;
  if (!Prepare(db,
               "SELECT idx, source, target, status, code, message, backup, "
               "size, mtime, volume_serial, file_index FROM job_items "
               "WHERE job_id = ? ORDER BY idx ASC;",
               itemStatement, code, message)) {
    return false;
  }
  if (!BindText(itemStatement.handle, 1, job_id)) {
    code = "db_error";
    message = "cannot bind job id";
    return false;
  }
  while (true) {
    const int itemResult = sqlite3_step(itemStatement.handle);
    if (itemResult == SQLITE_DONE) {
      break;
    }
    if (itemResult != SQLITE_ROW) {
      code = "db_error";
      message = sqlite3_errmsg(db);
      return false;
    }
    JobItemRecord item;
    item.index = sqlite3_column_int(itemStatement.handle, 0);
    item.source = ColumnText(itemStatement.handle, 1);
    item.target = ColumnText(itemStatement.handle, 2);
    item.status = ColumnText(itemStatement.handle, 3);
    item.code = ColumnText(itemStatement.handle, 4);
    item.message = ColumnText(itemStatement.handle, 5);
    item.backup = ColumnText(itemStatement.handle, 6);
    item.size = static_cast<std::uint64_t>(
        sqlite3_column_int64(itemStatement.handle, 7));
    item.last_write_filetime =
        static_cast<std::int64_t>(sqlite3_column_int64(itemStatement.handle, 8));
    item.volume_serial = static_cast<std::uint32_t>(
        sqlite3_column_int64(itemStatement.handle, 9));
    item.file_index = static_cast<std::uint64_t>(
        sqlite3_column_int64(itemStatement.handle, 10));
    job.items.push_back(std::move(item));
  }
  return true;
}

bool JobStore::ListJobs(int limit, std::vector<JobSummary>& jobs,
                        std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  jobs.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  if (limit <= 0) {
    limit = 50;
  } else if (limit > 200) {
    limit = 200;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db,
               "SELECT j.id, j.created_at, j.state, j.item_count, "
               "COALESCE((SELECT i.source FROM job_items i "
               "WHERE i.job_id = j.id ORDER BY i.idx LIMIT 1), '') "
               "FROM jobs j ORDER BY j.created_at DESC, j.id DESC LIMIT ?;",
               statement, code, message)) {
    return false;
  }
  if (sqlite3_bind_int(statement.handle, 1, limit) != SQLITE_OK) {
    code = "db_error";
    message = "cannot bind job limit";
    return false;
  }
  while (true) {
    const int result = sqlite3_step(statement.handle);
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      code = "db_error";
      message = sqlite3_errmsg(db);
      return false;
    }
    JobSummary summary;
    summary.id = ColumnText(statement.handle, 0);
    summary.created_at = ColumnText(statement.handle, 1);
    summary.state = ColumnText(statement.handle, 2);
    summary.item_count = sqlite3_column_int(statement.handle, 3);
    summary.first_source = ColumnText(statement.handle, 4);
    jobs.push_back(std::move(summary));
  }
  return true;
}

bool JobStore::ClearJobs(int& deleted, std::string& code,
                         std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  deleted = 0;
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  if (!ExecLocked("BEGIN IMMEDIATE;", code, message)) {
    return false;
  }
  auto rollback = [&]() {
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked("ROLLBACK;", ignoredCode, ignoredMessage);
  };
  Statement countStatement;
  if (!Prepare(db, "SELECT COUNT(*) FROM jobs;", countStatement, code,
               message)) {
    rollback();
    return false;
  }
  if (sqlite3_step(countStatement.handle) == SQLITE_ROW) {
    deleted = sqlite3_column_int(countStatement.handle, 0);
  }
  if (!ExecLocked("DELETE FROM job_items;", code, message) ||
      !ExecLocked("DELETE FROM jobs;", code, message) ||
      !ExecLocked("COMMIT;", code, message)) {
    rollback();
    return false;
  }
  return true;
}

bool JobStore::RecoverInterruptedJobs(int& recovered, std::string& code,
                                      std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  recovered = 0;
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement countStatement;
  if (!Prepare(db, "SELECT COUNT(*) FROM jobs WHERE state = 'running';",
               countStatement, code, message)) {
    return false;
  }
  if (sqlite3_step(countStatement.handle) == SQLITE_ROW) {
    recovered = sqlite3_column_int(countStatement.handle, 0);
  }
  if (recovered == 0) {
    return true;
  }
  if (!ExecLocked("BEGIN IMMEDIATE;", code, message)) {
    return false;
  }
  auto rollback = [&]() {
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked("ROLLBACK;", ignoredCode, ignoredMessage);
  };
  if (!ExecLocked(
          "UPDATE job_items SET status = 'failed', code = 'interrupted', "
          "message = 'process exited before this item completed' "
          "WHERE status = 'pending' AND job_id IN "
          "(SELECT id FROM jobs WHERE state = 'running');",
          code, message)) {
    rollback();
    return false;
  }
  if (!ExecLocked(
          "UPDATE jobs SET state = CASE WHEN EXISTS (SELECT 1 FROM job_items "
          "WHERE job_items.job_id = jobs.id AND job_items.status = 'done') "
          "THEN 'partial' ELSE 'failed' END WHERE state = 'running';",
          code, message)) {
    rollback();
    return false;
  }
  if (!ExecLocked("COMMIT;", code, message)) {
    rollback();
    return false;
  }
  return true;
}

}  // namespace rh
