#include "renamehub/job_store.hpp"

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>

#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr const char* kActiveStatesSql = "('running','paused','cancelling')";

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

std::vector<std::string> SplitStates(const std::string& state) {
  std::vector<std::string> states;
  std::string current;
  for (const char ch : state) {
    if (ch == ',') {
      if (!current.empty()) {
        states.push_back(current);
        current.clear();
      }
    } else if (ch != ' ' && ch != '\t') {
      current.push_back(ch);
    }
  }
  if (!current.empty()) {
    states.push_back(current);
  }
  return states;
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
          "conflict_policy TEXT NOT NULL DEFAULT 'fail',"
          "priority INTEGER NOT NULL DEFAULT 0,"
          "control TEXT NOT NULL DEFAULT '',"
          "attempt INTEGER NOT NULL DEFAULT 0,"
          "max_attempts INTEGER NOT NULL DEFAULT 1,"
          "updated_at TEXT NOT NULL DEFAULT '',"
          "error TEXT NOT NULL DEFAULT '',"
          "origin TEXT NOT NULL DEFAULT 'manual',"
          "idempotency_key TEXT NOT NULL DEFAULT '',"
          "verify_hash INTEGER NOT NULL DEFAULT 0,"
          "backup_dir TEXT NOT NULL DEFAULT ''"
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
  // Migrate databases created before output modes / queue metadata existed. A
  // duplicate column error is expected on already-migrated databases and is
  // safe to ignore.
  {
    const char* migrations[] = {
        "ALTER TABLE jobs ADD COLUMN output_mode TEXT NOT NULL DEFAULT 'inplace';",
        "ALTER TABLE jobs ADD COLUMN output_dir TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE job_items ADD COLUMN backup TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE jobs ADD COLUMN conflict_policy TEXT NOT NULL DEFAULT 'fail';",
        "ALTER TABLE jobs ADD COLUMN priority INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE jobs ADD COLUMN control TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE jobs ADD COLUMN attempt INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE jobs ADD COLUMN max_attempts INTEGER NOT NULL DEFAULT 1;",
        "ALTER TABLE jobs ADD COLUMN updated_at TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE jobs ADD COLUMN error TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE jobs ADD COLUMN origin TEXT NOT NULL DEFAULT 'manual';",
        "ALTER TABLE jobs ADD COLUMN idempotency_key TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE jobs ADD COLUMN verify_hash INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE jobs ADD COLUMN backup_dir TEXT NOT NULL DEFAULT '';",
    };
    for (const char* sql : migrations) {
      std::string ignoredCode;
      std::string ignoredMessage;
      ExecLocked(sql, ignoredCode, ignoredMessage);
    }
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_jobs_idempotency "
        "ON jobs(idempotency_key) WHERE idempotency_key <> '';",
        ignoredCode, ignoredMessage);
    ExecLocked(
        "CREATE INDEX IF NOT EXISTS idx_jobs_state_priority "
        "ON jobs(state, priority);",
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
  // Job-level transitions stay fully durable (WAL fsync). Per-item status
  // writes opt into synchronous=NORMAL below; a power loss can then roll back
  // the most recent item statuses, which RecoverInterruptedJobs reconciles
  // against the filesystem at startup.
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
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
               "output_mode, output_dir, conflict_policy, priority, control, "
               "attempt, max_attempts, updated_at, error, origin, "
               "idempotency_key, verify_hash, backup_dir) "
               "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
               insertJob, code, message)) {
    rollback();
    return false;
  }
  const std::string updatedAt =
      job.updated_at.empty() ? job.created_at : job.updated_at;
  if (!BindText(insertJob.handle, 1, job.id) ||
      !BindText(insertJob.handle, 2, job.created_at) ||
      !BindText(insertJob.handle, 3, job.state) ||
      !BindText(insertJob.handle, 4, job.rules_json) ||
      sqlite3_bind_int(insertJob.handle, 5,
                       static_cast<int>(job.items.size())) != SQLITE_OK ||
      !BindText(insertJob.handle, 6, job.output_mode) ||
      !BindText(insertJob.handle, 7, job.output_dir) ||
      !BindText(insertJob.handle, 8, job.conflict_policy) ||
      sqlite3_bind_int(insertJob.handle, 9, job.priority) != SQLITE_OK ||
      !BindText(insertJob.handle, 10, job.control) ||
      sqlite3_bind_int(insertJob.handle, 11, job.attempt) != SQLITE_OK ||
      sqlite3_bind_int(insertJob.handle, 12, job.max_attempts) != SQLITE_OK ||
      !BindText(insertJob.handle, 13, updatedAt) ||
      !BindText(insertJob.handle, 14, job.error) ||
      !BindText(insertJob.handle, 15, job.origin) ||
      !BindText(insertJob.handle, 16, job.idempotency_key) ||
      sqlite3_bind_int(insertJob.handle, 17, job.verify_hash ? 1 : 0) !=
          SQLITE_OK ||
      !BindText(insertJob.handle, 18, job.backup_dir)) {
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

  Statement insertItem;
  if (!Prepare(db,
               "INSERT INTO job_items(job_id, idx, source, target, status, "
               "code, message, backup, size, mtime, volume_serial, "
               "file_index) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
               insertItem, code, message)) {
    rollback();
    return false;
  }
  for (const JobItemRecord& item : job.items) {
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
    // Reuse the prepared statement for the next row; preparing once per job
    // instead of once per item matters for 10k+ item jobs.
    sqlite3_reset(insertItem.handle);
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
  // Item status is a progress journal, not a commit point: WAL + NORMAL is
  // crash-safe against process exits and only a power loss can roll back the
  // most recent statuses. RecoverInterruptedJobs reconciles those against the
  // filesystem using the stored identity, so a lost "done" row is restored
  // (and stays undoable) while copy/replace items are never guessed as done.
  // This removes one fsync per item, which dominated 10k apply/undo (~2.7 ms
  // per SetItemStatus with synchronous=FULL).
  if (!ExecLocked("PRAGMA synchronous=NORMAL;", code, message)) {
    return false;
  }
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db, "UPDATE jobs SET state = ?, updated_at = ? WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, state) ||
      !BindText(statement.handle, 2, UtcNowIso()) ||
      !BindText(statement.handle, 3, job_id)) {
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

bool JobStore::SetJobStateAndControl(const std::string& job_id,
                                     const std::string& state,
                                     const std::string& control,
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE jobs SET state = ?, control = ?, updated_at = ? "
               "WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, state) ||
      !BindText(statement.handle, 2, control) ||
      !BindText(statement.handle, 3, UtcNowIso()) ||
      !BindText(statement.handle, 4, job_id)) {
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

bool JobStore::SetJobControl(const std::string& job_id,
                             const std::string& control, std::string& code,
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE jobs SET control = ?, updated_at = ? WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, control) ||
      !BindText(statement.handle, 2, UtcNowIso()) ||
      !BindText(statement.handle, 3, job_id)) {
    code = "db_error";
    message = "cannot bind job control";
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

bool JobStore::SetJobAttempt(const std::string& job_id, int attempt,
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE jobs SET attempt = ?, updated_at = ? WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (sqlite3_bind_int(statement.handle, 1, attempt) != SQLITE_OK ||
      !BindText(statement.handle, 2, UtcNowIso()) ||
      !BindText(statement.handle, 3, job_id)) {
    code = "db_error";
    message = "cannot bind job attempt";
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

bool JobStore::SetJobPriority(const std::string& job_id, int priority,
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE jobs SET priority = ?, updated_at = ? WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (sqlite3_bind_int(statement.handle, 1, priority) != SQLITE_OK ||
      !BindText(statement.handle, 2, UtcNowIso()) ||
      !BindText(statement.handle, 3, job_id)) {
    code = "db_error";
    message = "cannot bind job priority";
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

bool JobStore::SetJobError(const std::string& job_id, const std::string& error,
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE jobs SET error = ?, updated_at = ? WHERE id = ?;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, error) ||
      !BindText(statement.handle, 2, UtcNowIso()) ||
      !BindText(statement.handle, 3, job_id)) {
    code = "db_error";
    message = "cannot bind job error";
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
               "output_mode, output_dir, conflict_policy, priority, control, "
               "attempt, max_attempts, updated_at, error, origin, "
               "idempotency_key, verify_hash, backup_dir "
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
  job.priority = sqlite3_column_int(jobStatement.handle, 8);
  job.control = ColumnText(jobStatement.handle, 9);
  job.attempt = sqlite3_column_int(jobStatement.handle, 10);
  job.max_attempts = sqlite3_column_int(jobStatement.handle, 11);
  job.updated_at = ColumnText(jobStatement.handle, 12);
  job.error = ColumnText(jobStatement.handle, 13);
  job.origin = ColumnText(jobStatement.handle, 14);
  job.idempotency_key = ColumnText(jobStatement.handle, 15);
  job.verify_hash = sqlite3_column_int(jobStatement.handle, 16) != 0;
  job.backup_dir = ColumnText(jobStatement.handle, 17);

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
  JobListQuery query;
  query.limit = limit;
  return ListJobs(query, jobs, code, message);
}

bool JobStore::ListJobs(const JobListQuery& query,
                        std::vector<JobSummary>& jobs, std::string& code,
                        std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  jobs.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  int limit = query.limit;
  if (limit <= 0) {
    limit = 50;
  } else if (limit > 500) {
    limit = 500;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);

  std::string sql =
      "SELECT j.id, j.created_at, j.state, j.item_count, "
      "COALESCE((SELECT i.source FROM job_items i "
      "WHERE i.job_id = j.id ORDER BY i.idx LIMIT 1), ''), "
      "j.priority, j.control, j.attempt, j.max_attempts, j.origin, "
      "j.updated_at, "
      "(SELECT COUNT(*) FROM job_items i WHERE i.job_id = j.id AND "
      "i.status = 'done'), "
      "(SELECT COUNT(*) FROM job_items i WHERE i.job_id = j.id AND "
      "i.status = 'failed') "
      "FROM jobs j";
  std::vector<std::string> clauses;
  struct BindSlot {
    bool isInt = false;
    std::string text;
    int number = 0;
  };
  std::vector<BindSlot> slots;
  if (!query.state.empty()) {
    if (query.state == "active") {
      clauses.push_back(std::string("j.state IN ") + kActiveStatesSql);
    } else {
      const std::vector<std::string> states = SplitStates(query.state);
      if (states.size() == 1) {
        clauses.push_back("j.state = ?");
        BindSlot slot;
        slot.text = states.front();
        slots.push_back(slot);
      } else if (states.size() > 1) {
        std::string placeholders;
        for (std::size_t index = 0; index < states.size(); ++index) {
          if (index > 0) {
            placeholders += ",";
          }
          placeholders += "?";
          BindSlot slot;
          slot.text = states[index];
          slots.push_back(slot);
        }
        clauses.push_back("j.state IN (" + placeholders + ")");
      }
    }
  }
  if (query.priority.has_value()) {
    clauses.push_back("j.priority = ?");
    BindSlot slot;
    slot.isInt = true;
    slot.number = *query.priority;
    slots.push_back(slot);
  }
  if (query.min_priority.has_value()) {
    clauses.push_back("j.priority >= ?");
    BindSlot slot;
    slot.isInt = true;
    slot.number = *query.min_priority;
    slots.push_back(slot);
  }
  if (!query.origin.empty()) {
    clauses.push_back("j.origin = ?");
    BindSlot slot;
    slot.text = query.origin;
    slots.push_back(slot);
  }
  for (std::size_t index = 0; index < clauses.size(); ++index) {
    sql += index == 0 ? " WHERE " : " AND ";
    sql += clauses[index];
  }
  if (query.order == "created_asc") {
    sql += " ORDER BY j.created_at ASC, j.id ASC";
  } else if (query.order == "priority") {
    sql += " ORDER BY j.priority DESC, j.created_at ASC, j.id ASC";
  } else {
    sql += " ORDER BY j.created_at DESC, j.id DESC";
  }
  sql += " LIMIT ?;";

  Statement statement;
  if (!Prepare(db, sql.c_str(), statement, code, message)) {
    return false;
  }
  int bindIndex = 1;
  for (const BindSlot& slot : slots) {
    if (slot.isInt) {
      if (sqlite3_bind_int(statement.handle, bindIndex, slot.number) !=
          SQLITE_OK) {
        code = "db_error";
        message = "cannot bind job filter";
        return false;
      }
    } else if (!BindText(statement.handle, bindIndex, slot.text)) {
      code = "db_error";
      message = "cannot bind job filter";
      return false;
    }
    ++bindIndex;
  }
  if (sqlite3_bind_int(statement.handle, bindIndex, limit) != SQLITE_OK) {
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
    summary.priority = sqlite3_column_int(statement.handle, 5);
    summary.control = ColumnText(statement.handle, 6);
    summary.attempt = sqlite3_column_int(statement.handle, 7);
    summary.max_attempts = sqlite3_column_int(statement.handle, 8);
    summary.origin = ColumnText(statement.handle, 9);
    summary.updated_at = ColumnText(statement.handle, 10);
    summary.done_count = sqlite3_column_int(statement.handle, 11);
    summary.failed_count = sqlite3_column_int(statement.handle, 12);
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  if (!ExecLocked("BEGIN IMMEDIATE;", code, message)) {
    return false;
  }
  auto rollback = [&]() {
    std::string ignoredCode;
    std::string ignoredMessage;
    ExecLocked("ROLLBACK;", ignoredCode, ignoredMessage);
  };
  Statement countStatement;
  const std::string countSql =
      std::string("SELECT COUNT(*) FROM jobs WHERE state NOT IN ") +
      kActiveStatesSql + ";";
  if (!Prepare(db, countSql.c_str(), countStatement, code, message)) {
    rollback();
    return false;
  }
  if (sqlite3_step(countStatement.handle) == SQLITE_ROW) {
    deleted = sqlite3_column_int(countStatement.handle, 0);
  }
  const std::string deleteSql =
      std::string("DELETE FROM jobs WHERE state NOT IN ") + kActiveStatesSql +
      ";";
  if (!ExecLocked(deleteSql.c_str(), code, message) ||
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
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement countStatement;
  if (!Prepare(db,
               "SELECT COUNT(*) FROM jobs WHERE state IN "
               "('running','paused','cancelling');",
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
  // Reconcile unfinished items with the filesystem before finalizing the job.
  // Per-item status writes use WAL synchronous=NORMAL (no fsync per item), so
  // after a power loss the database can lag the directory entries. A pending
  // item whose source is gone and whose target exists with the exact recorded
  // identity (size, mtime, volume serial, file index) is a completed rename
  // whose status row was lost; it becomes "done" so undo still works. Copy
  // items (source still present), cross-volume moves (target has a different
  // file index) and replace items without a durable backup record are NOT
  // guessed as done: they stay failed/interrupted and can be retried.
  struct ActiveJob {
    std::string id;
    std::string policy;
  };
  std::vector<ActiveJob> activeJobs;
  {
    Statement jobsStatement;
    if (!Prepare(db,
                 "SELECT id, conflict_policy FROM jobs WHERE state IN "
                 "('running','paused','cancelling');",
                 jobsStatement, code, message)) {
      rollback();
      return false;
    }
    while (true) {
      const int result = sqlite3_step(jobsStatement.handle);
      if (result == SQLITE_DONE) {
        break;
      }
      if (result != SQLITE_ROW) {
        code = "db_error";
        message = sqlite3_errmsg(db);
        rollback();
        return false;
      }
      activeJobs.push_back(
          {ColumnText(jobsStatement.handle, 0),
           ColumnText(jobsStatement.handle, 1)});
    }
  }
  Statement itemsStatement;
  if (!Prepare(db,
               "SELECT idx, source, target, status, backup, size, mtime, "
               "volume_serial, file_index FROM job_items WHERE job_id = ? "
               "ORDER BY idx ASC;",
               itemsStatement, code, message)) {
    rollback();
    return false;
  }
  Statement updateItem;
  if (!Prepare(db,
               "UPDATE job_items SET status = ?, code = ?, message = ? "
               "WHERE job_id = ? AND idx = ?;",
               updateItem, code, message)) {
    rollback();
    return false;
  }
  Statement updateJob;
  if (!Prepare(db,
               "UPDATE jobs SET state = ?, control = '', "
               "error = 'process exited before the job completed', "
               "updated_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') "
               "WHERE id = ?;",
               updateJob, code, message)) {
    rollback();
    return false;
  }
  const auto storedIdentity = [](sqlite3_stmt* statement, int offset) {
    FileIdentity identity;
    identity.valid = true;
    identity.size = static_cast<std::uint64_t>(
        sqlite3_column_int64(statement, offset));
    identity.last_write_filetime =
        static_cast<std::int64_t>(sqlite3_column_int64(statement, offset + 1));
    identity.volume_serial = static_cast<std::uint32_t>(
        sqlite3_column_int64(statement, offset + 2));
    identity.file_index = static_cast<std::uint64_t>(
        sqlite3_column_int64(statement, offset + 3));
    return identity;
  };
  for (const ActiveJob& active : activeJobs) {
    sqlite3_reset(itemsStatement.handle);
    sqlite3_clear_bindings(itemsStatement.handle);
    if (!BindText(itemsStatement.handle, 1, active.id)) {
      code = "db_error";
      message = "cannot bind job id";
      rollback();
      return false;
    }
    int doneCount = 0;
    while (true) {
      const int result = sqlite3_step(itemsStatement.handle);
      if (result == SQLITE_DONE) {
        break;
      }
      if (result != SQLITE_ROW) {
        code = "db_error";
        message = sqlite3_errmsg(db);
        rollback();
        return false;
      }
      const int idx = sqlite3_column_int(itemsStatement.handle, 0);
      const std::string source =
          ColumnText(itemsStatement.handle, 1);
      const std::string target =
          ColumnText(itemsStatement.handle, 2);
      const std::string status =
          ColumnText(itemsStatement.handle, 3);
      const std::string backup =
          ColumnText(itemsStatement.handle, 4);
      const FileIdentity stored =
          storedIdentity(itemsStatement.handle, 5);
      const FsPath sourcePath = Utf8ToPath(source);
      const FsPath targetPath = Utf8ToPath(target);
      std::string newStatus = status;
      std::string newCode;
      std::string newMessage;
      if (status == "pending") {
        const bool sourceExists =
            !source.empty() && PathExists(sourcePath);
        const bool targetExists =
            !target.empty() && PathExists(targetPath);
        bool completed = false;
        if (!sourceExists && targetExists && stored.file_index != 0) {
          const auto targetIdentity = GetFileIdentity(targetPath);
          const bool identityMatches =
              targetIdentity.has_value() &&
              SameIdentity(stored, *targetIdentity);
          // A replace job overwrote an existing target; only treat the rename
          // as complete when the backup record is durable and still present,
          // otherwise undo could not restore the replaced file.
          const bool backupOk =
              active.policy != "replace" ||
              (!backup.empty() && PathExists(Utf8ToPath(backup)));
          completed = identityMatches && backupOk;
        }
        if (completed) {
          newStatus = "done";
          newCode.clear();
          newMessage.clear();
        } else {
          newStatus = "failed";
          newCode = "interrupted";
          newMessage = "process exited before this item completed";
        }
      } else if (status == "done" && stored.file_index != 0) {
        // A durable "done" row whose rename was rolled back (power loss) would
        // otherwise make undo fail with undo_target_missing. Downgrade it so
        // retry can re-run the item instead.
        const bool sourceExists =
            !source.empty() && PathExists(sourcePath);
        const bool targetExists =
            !target.empty() && PathExists(targetPath);
        if (!targetExists && sourceExists) {
          const auto sourceIdentity = GetFileIdentity(sourcePath);
          if (sourceIdentity.has_value() &&
              SameIdentity(stored, *sourceIdentity)) {
            newStatus = "failed";
            newCode = "interrupted";
            newMessage =
                "rename was rolled back before the item was persisted";
          }
        }
      }
      if (newStatus != status) {
        sqlite3_reset(updateItem.handle);
        sqlite3_clear_bindings(updateItem.handle);
        if (!BindText(updateItem.handle, 1, newStatus) ||
            !BindText(updateItem.handle, 2, newCode) ||
            !BindText(updateItem.handle, 3, newMessage) ||
            !BindText(updateItem.handle, 4, active.id) ||
            sqlite3_bind_int(updateItem.handle, 5, idx) != SQLITE_OK ||
            sqlite3_step(updateItem.handle) != SQLITE_DONE) {
          code = "db_error";
          message = sqlite3_errmsg(db);
          rollback();
          return false;
        }
      }
      if (newStatus == "done") {
        ++doneCount;
      }
    }
    const std::string finalState = doneCount > 0 ? "partial" : "failed";
    sqlite3_reset(updateJob.handle);
    sqlite3_clear_bindings(updateJob.handle);
    if (!BindText(updateJob.handle, 1, finalState) ||
        !BindText(updateJob.handle, 2, active.id) ||
        sqlite3_step(updateJob.handle) != SQLITE_DONE) {
      code = "db_error";
      message = sqlite3_errmsg(db);
      rollback();
      return false;
    }
  }
  recovered = static_cast<int>(activeJobs.size());
  if (!ExecLocked("COMMIT;", code, message)) {
    rollback();
    return false;
  }
  return true;
}

bool JobStore::ResetItemsForRetry(const std::string& job_id, int& reset,
                                  std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  reset = 0;
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE job_items SET status = 'pending', code = '', "
               "message = '' WHERE job_id = ? AND status IN "
               "('failed','cancelled');",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, job_id)) {
    code = "db_error";
    message = "cannot bind job id";
    return false;
  }
  if (sqlite3_step(statement.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  reset = sqlite3_changes(db);
  return true;
}

bool JobStore::CancelPendingItems(const std::string& job_id, int& cancelled,
                                  std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  cancelled = 0;
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  if (!ExecLocked("PRAGMA synchronous=FULL;", code, message)) {
    return false;
  }
  Statement statement;
  if (!Prepare(db,
               "UPDATE job_items SET status = 'cancelled', "
               "code = 'job_cancelled', "
               "message = 'job was cancelled before this item ran' "
               "WHERE job_id = ? AND status = 'pending';",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, job_id)) {
    code = "db_error";
    message = "cannot bind job id";
    return false;
  }
  if (sqlite3_step(statement.handle) != SQLITE_DONE) {
    code = "db_error";
    message = sqlite3_errmsg(db);
    return false;
  }
  cancelled = sqlite3_changes(db);
  return true;
}

bool JobStore::FindJobIdByIdempotencyKey(const std::string& key,
                                         std::string& job_id,
                                         std::string& code,
                                         std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  job_id.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  if (key.empty()) {
    code = "not_found";
    message = "idempotency key is empty";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db,
               "SELECT id FROM jobs WHERE idempotency_key = ? LIMIT 1;",
               statement, code, message)) {
    return false;
  }
  if (!BindText(statement.handle, 1, key)) {
    code = "db_error";
    message = "cannot bind idempotency key";
    return false;
  }
  const int result = sqlite3_step(statement.handle);
  if (result == SQLITE_ROW) {
    job_id = ColumnText(statement.handle, 0);
    return true;
  }
  if (result == SQLITE_DONE) {
    code = "not_found";
    message = "no job with this idempotency key";
    return false;
  }
  code = "db_error";
  message = sqlite3_errmsg(db);
  return false;
}

bool JobStore::NextQueuedJob(std::string& job_id, std::string& code,
                             std::string& message) {
  std::lock_guard<std::mutex> lock(mutex_);
  code.clear();
  message.clear();
  job_id.clear();
  if (db_ == nullptr) {
    code = "db_error";
    message = "database is not open";
    return false;
  }
  sqlite3* db = static_cast<sqlite3*>(db_);
  Statement statement;
  if (!Prepare(db,
               "SELECT id FROM jobs WHERE state = 'running' AND control = '' "
               "ORDER BY priority DESC, created_at ASC, id ASC LIMIT 1;",
               statement, code, message)) {
    return false;
  }
  const int result = sqlite3_step(statement.handle);
  if (result == SQLITE_ROW) {
    job_id = ColumnText(statement.handle, 0);
    return true;
  }
  if (result == SQLITE_DONE) {
    code = "no_queued_job";
    message = "no queued job";
    return false;
  }
  code = "db_error";
  message = sqlite3_errmsg(db);
  return false;
}

}  // namespace rh
