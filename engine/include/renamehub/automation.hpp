#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace rh {

// ===========================================================================
// Automation kernel (AUTO-002 scheduled tasks, AUTO-003 directory watch).
//
// This module is a deterministic, thread-free library: it never starts
// background threads, never executes a rename/move/copy/delete, and only
// reads the file system (snapshots). Callers drive it by calling
// Advance()/DueTasks() and WatchEngine::Tick() with an injectable `now`, so
// tests never sleep and persisted state can be replayed after a restart.
// ===========================================================================

// Time is passed around as std::chrono::system_clock::time_point and stored
// in JSON as Unix epoch seconds (schedules) or milliseconds (watch/debounce).
using SystemClock = std::chrono::system_clock;
using TimePoint = SystemClock::time_point;

std::int64_t ToEpochSeconds(TimePoint time);
std::int64_t ToEpochMillis(TimePoint time);
TimePoint FromEpochSeconds(std::int64_t seconds);
TimePoint FromEpochMillis(std::int64_t millis);

// ---------------------------------------------------------------------------
// AUTO-002: scheduled tasks
// ---------------------------------------------------------------------------

enum class MissedPolicy {
  // Do not run an occurrence that was missed while the scheduler was not
  // ticking; jump straight to the next future occurrence.
  Skip,
  // Run the missed occurrence once (immediately at `now`), then continue with
  // the next future occurrence.
  MisfireOnce,
};

enum class ScheduleKind {
  Interval,
  Cron,
};

struct Schedule {
  ScheduleKind kind = ScheduleKind::Interval;

  // Interval schedules: seconds between runs, must be > 0.
  // JSON also accepts `interval_minutes` or `interval_count` + `interval_unit`
  // ("seconds"/"minutes") and stores the canonical `interval_seconds`.
  std::int64_t interval_seconds = 0;

  // Cron schedules: simplified five-field expression
  //   minute hour day-of-month month day-of-week
  // Supported per field: "*", "n", "a-b", "a,b,c", "*/step", "a-b/step",
  // "a/step". Ranges are inclusive. day-of-week is 0-7 where 0 and 7 are
  // Sunday. Numeric only (no month/weekday names, no "@daily" macros, no
  // seconds field, no L/W/# extensions).
  // When both day-of-month and day-of-week are restricted (i.e. neither is
  // exactly "*"), a day matches if either field matches (classic cron OR).
  std::string cron;

  // "local" (default, OS local time, DST handled by the C runtime),
  // "UTC", "UTC+8", "UTC-5", "UTC+05:30", "+08:00", "-05:00".
  // IANA names such as "Asia/Shanghai" are rejected (no tz database linked);
  // use "local" or a fixed UTC offset instead.
  std::string timezone = "local";
};

struct Task {
  std::string id;
  std::string name;
  std::vector<std::string> paths;  // input files/directories for the preset
  nlohmann::json rules = nlohmann::json::array();   // rules_json (array)
  nlohmann::json output = nlohmann::json::object(); // output options
  nlohmann::json conflict = nlohmann::json::object();  // conflict options
  Schedule schedule;
  MissedPolicy missed_policy = MissedPolicy::Skip;
  // An occurrence is on time when it is at most this many seconds late.
  // Later than that it is "missed" and `missed_policy` applies.
  std::int64_t misfire_grace_seconds = 60;
  bool enabled = true;
  std::optional<TimePoint> last_run;  // actual time of the last run
  std::optional<TimePoint> next_run;  // next scheduled occurrence
};

// Outcome of Advance(). `due` means next_run <= now (an occurrence was
// reached); `fired` means the caller should execute the task now.
struct AdvanceResult {
  bool ok = true;
  std::string code;
  std::string message;
  bool initialized = false;  // next_run was unset and has been computed
  bool due = false;          // an occurrence was reached at `now`
  bool fired = false;        // execute the task now
  bool missed = false;       // fired (or skipped) an occurrence beyond grace
  // Number of reached occurrences that were not executed: 0 within grace;
  // for Skip all missed occurrences; for MisfireOnce all but the one fired.
  std::int64_t skipped_occurrences = 0;
  std::optional<TimePoint> scheduled_for;  // first occurrence that was due
  std::optional<TimePoint> next_run;       // task.next_run after Advance()
};

// Validates interval/cron/timezone. Error codes: "invalid_schedule",
// "invalid_interval", "invalid_cron", "invalid_timezone".
bool ValidateSchedule(const Schedule& schedule, std::string& code,
                      std::string& message);

// Next occurrence of `schedule` strictly after `after`.
//  - Cron: earliest matching wall-clock time in the schedule's timezone.
//  - Interval: `after + interval_seconds` (a bare Schedule has no anchor;
//    use ComputeNextRun() for an anchored task).
// Returns nullopt on an invalid schedule or when a cron expression can never
// match (e.g. "0 2 31 2 *", error "no_next_run"; horizon is ~8 years).
std::optional<TimePoint> NextRunAfter(const Schedule& schedule,
                                      TimePoint after,
                                      std::string* error = nullptr);

// Next occurrence of `task` strictly after `after`, honouring the task's
// anchor: interval tasks stay on their fixed cadence anchored at the stored
// next_run (or last_run + interval), so a late tick does not drift the phase.
// When task.next_run is unset the first run is `floor(after) + interval` for
// interval schedules and the next cron occurrence for cron schedules.
std::optional<TimePoint> ComputeNextRun(const Task& task, TimePoint after,
                                        std::string* error = nullptr);

// Read-only query: ids of enabled tasks that would fire at `now`, in input
// order. Matches Advance(task, now).fired for every task (including the
// missed-policy decision: a Skip task whose occurrence is beyond grace is not
// reported as due, a MisfireOnce task is). Tasks with an unset next_run are
// not due; Advance() initialises them.
std::vector<std::string> DueTasks(const std::vector<Task>& tasks,
                                  TimePoint now);

// Advance one task to `now`, updating last_run/next_run. Idempotent: calling
// it twice with the same `now` fires at most once. Disabled tasks are left
// untouched. Invalid schedules return ok=false without mutating the task.
AdvanceResult Advance(Task& task, TimePoint now);

// JSON persistence. Canonical task object:
//   {"id","name","paths","rules_json","output","conflict","schedule",
//    "missed_policy","misfire_grace_seconds","enabled","last_run","next_run"}
// `last_run`/`next_run` are Unix epoch seconds and omitted while unset.
// TaskFromJson also accepts "path" (single string), "rules" (alias of
// "rules_json"), and the schedule interval aliases listed on Schedule.
nlohmann::json TaskToJson(const Task& task);
bool TaskFromJson(const nlohmann::json& value, Task& out, std::string& code,
                  std::string& message);
nlohmann::json TasksToJson(const std::vector<Task>& tasks);
// Accepts {"version":1,"tasks":[...]} or a bare array. Rejects duplicate ids.
bool TasksFromJson(const nlohmann::json& value, std::vector<Task>& out,
                   std::string& code, std::string& message);

nlohmann::json ScheduleToJson(const Schedule& schedule);
bool ScheduleFromJson(const nlohmann::json& value, Schedule& out,
                      std::string& code, std::string& message);

// ---------------------------------------------------------------------------
// AUTO-003: directory watch
// ---------------------------------------------------------------------------

enum class WatchEventKind {
  Added,
  Modified,
  Removed,
};

const char* WatchEventKindName(WatchEventKind kind);

struct FileStamp {
  std::uint64_t size = 0;
  std::int64_t mtime_ms = 0;  // Unix epoch milliseconds
  bool operator==(const FileStamp& other) const = default;
};

// Normalised absolute UTF-8 path -> size + mtime.
using Snapshot = std::map<std::string, FileStamp>;

struct WatchSpec {
  std::string id;
  std::string path;  // watched directory (absolute, or relative to cwd)
  bool recursive = false;
  // Trailing debounce window: a path is reported once it has been quiet for
  // this many milliseconds. 0 reports on the same Tick that observed it.
  std::int64_t debounce_ms = 500;
  bool enabled = true;

  // Exact paths, directory subtrees, or "*"/"?" globs (matched against the
  // full path and the file name) whose changes are always ignored. Relative
  // entries are resolved against `path`.
  std::vector<std::string> ignore_paths;
  // Directory subtrees excluded from scanning. Point this at the rename
  // output directory so RenameHub's own results cannot re-trigger the watch.
  // Relative entries are resolved against `path`.
  std::vector<std::string> exclude_dirs;
  // Extra file-name globs on top of the built-in temp-file list.
  std::vector<std::string> ignore_patterns;
  // Suppress every event while now <= ignore_until_ms (epoch ms). Use
  // WatchEngine::IgnoreAllUntil() for a self-write window.
  std::int64_t ignore_until_ms = 0;
};

// Self-write suppression for specific paths (files, subtrees or globs).
struct SelfWriteIgnore {
  std::string path;
  std::int64_t until_ms = 0;
};

struct WatchEvent {
  WatchEventKind kind = WatchEventKind::Modified;
  std::string path;
  bool had_before = false;
  FileStamp before;  // valid when had_before
  bool has_after = false;
  FileStamp after;   // valid when has_after
  TimePoint detected_at{};
};

// Built-in ignored temp/transient file-name globs (case-insensitive):
// "~$*", "*.tmp", "*.temp", "*.crdownload", "*.part", "*.partial",
// "*.download", ".DS_Store", "Thumbs.db", "desktop.ini", "*.swp", "*.swo",
// ".~lock.*".
const std::vector<std::string>& BuiltinTempPatterns();
bool IsTempFileName(const std::string& name);
bool MatchGlob(const std::string& pattern, const std::string& text);
// True when the path carries FILE_ATTRIBUTE_HIDDEN or FILE_ATTRIBUTE_SYSTEM
// (Win32). Missing/inaccessible paths return false.
bool IsHiddenOrSystemPath(const std::string& path);
// Static ignore rules of `spec` (ignore_paths, exclude_dirs, temp/custom name
// globs); does not consider ignore_until_ms or self-write windows.
bool IsPathIgnored(const WatchSpec& spec, const std::string& path);

// Read-only recursive (or flat) scan of spec.path. Applies hidden/system,
// temp-name, ignore_paths and exclude_dirs filters and skips reparse points.
// Returns false with code "watch_path_unavailable" when the root directory is
// missing or not a directory (e.g. a disconnected network share); callers
// should keep their previous baseline instead of emitting removals.
// Returns an empty snapshot when the root itself is excluded.
bool TakeSnapshot(const WatchSpec& spec, Snapshot& out, std::string& code,
                  std::string& message);

// Pure snapshot diff: Added/Modified/Removed, ordered by path.
std::vector<WatchEvent> Diff(const Snapshot& prev, const Snapshot& current,
                             TimePoint now);

// Filtered diff: additionally drops events during an ignore window, events
// for self-write paths, and paths/names excluded by `spec`.
std::vector<WatchEvent> Diff(const WatchSpec& spec, const Snapshot& prev,
                             const Snapshot& current, TimePoint now,
                             const std::vector<SelfWriteIgnore>& self_writes = {});

// JSON persistence for snapshots:
//   {"version":1,"entries":{"<path>":{"size":N,"mtime_ms":M}}}
// SnapshotFromJson also accepts the bare entries map.
nlohmann::json SnapshotToJson(const Snapshot& snapshot);
bool SnapshotFromJson(const nlohmann::json& value, Snapshot& out,
                      std::string& code, std::string& message);

nlohmann::json WatchSpecToJson(const WatchSpec& spec);
bool WatchSpecFromJson(const nlohmann::json& value, WatchSpec& out,
                       std::string& code, std::string& message);

// Stateful, tick-driven watch engine. Typical loop:
//   WatchEngine engine(spec);            // first Tick() only records a baseline
//   auto events = engine.Tick(now);      // debounced, filtered events
//   engine.IgnoreSelfWrite(paths, now + 2s);  // before RenameHub's own writes
// Persist with ToJson()/FromJson() so debounce state and the baseline survive
// a service restart.
class WatchEngine {
 public:
  WatchEngine() = default;
  explicit WatchEngine(WatchSpec spec);

  const WatchSpec& spec() const { return spec_; }
  WatchSpec& spec() { return spec_; }
  const Snapshot& snapshot() const { return baseline_; }
  const std::string& last_error() const { return last_error_; }
  bool paused() const { return paused_; }

  // Pause stops emitting events; the next Tick after Resume() silently
  // re-baselines so changes made while paused are not replayed.
  void Pause();
  void Resume();

  // Suppress changes to `path` (exact, subtree or glob) until `until`
  // (inclusive). Pending debounce entries for matching paths are dropped.
  void IgnoreSelfWrite(const std::string& path, TimePoint until);
  void IgnoreSelfWrite(const std::vector<std::string>& paths, TimePoint until);
  // Suppress every event until `until` (inclusive) and drop pending entries.
  void IgnoreAllUntil(TimePoint until);

  // Scan, merge into the debounce buffer, emit events whose quiet window
  // elapsed. Never throws; scan failures are reported via last_error() and
  // keep the baseline so a recovered share diffs against the pre-outage state.
  std::vector<WatchEvent> Tick(TimePoint now);

  // True when `path` is currently suppressed by an ignore window, self-write
  // entry, or static ignore rule.
  bool IsIgnored(const std::string& path, TimePoint now) const;

  // Persisted state: {"version":1,"spec":{...},"initialized":bool,
  //   "baseline":{...snapshot...},"pending":[...],"self_writes":[...],
  //   "paused":bool,"last_tick_ms":N}
  nlohmann::json ToJson() const;
  bool FromJson(const nlohmann::json& value, std::string& code,
                std::string& message);

 private:
  struct PendingChange {
    std::string path;
    bool had_before = false;
    FileStamp before;
    bool has_after = false;
    FileStamp after;
    std::int64_t first_seen_ms = 0;
    std::int64_t last_seen_ms = 0;
  };

  WatchSpec spec_;
  Snapshot baseline_;
  std::map<std::string, PendingChange> pending_;
  std::vector<SelfWriteIgnore> self_writes_;
  bool paused_ = false;
  bool needs_rebaseline_ = true;
  std::optional<TimePoint> last_tick_;
  std::string last_error_;
};

}  // namespace rh
