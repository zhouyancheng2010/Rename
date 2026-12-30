#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/automation.hpp"
#include "renamehub/filesystem.hpp"

namespace {

using json = nlohmann::json;
using namespace rh;
using namespace std::chrono_literals;

void ClearAttributes(const std::filesystem::path& root) {
  std::error_code ec;
  if (!std::filesystem::exists(root, ec)) {
    return;
  }
  SetFileAttributesW(root.c_str(), FILE_ATTRIBUTE_NORMAL);
  std::filesystem::recursive_directory_iterator iterator(
      root, std::filesystem::directory_options::skip_permission_denied, ec);
  const std::filesystem::recursive_directory_iterator end;
  for (; !ec && iterator != end; iterator.increment(ec)) {
    SetFileAttributesW(iterator->path().c_str(), FILE_ATTRIBUTE_NORMAL);
  }
}

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-automation-" + GenerateRandomHex(8));
    std::filesystem::create_directories(path);
  }

  ~TempDirectory() {
    ClearAttributes(path);
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

void WriteText(const std::filesystem::path& path, const std::string& content) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(content.data(), static_cast<std::streamsize>(content.size()));
  output.close();
}

// Normalised absolute UTF-8 key, matching the snapshot keys produced by the
// implementation under test.
std::string Key(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::path absolute = std::filesystem::absolute(path, ec);
  if (ec) {
    absolute = path;
  }
  std::filesystem::path normalized = absolute.lexically_normal();
  std::wstring text = normalized.wstring();
  for (wchar_t& ch : text) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) {
    text.pop_back();
  }
  return PathToUtf8(std::filesystem::path(text));
}

void SetHidden(const std::filesystem::path& path) {
  const DWORD current = GetFileAttributesW(path.c_str());
  REQUIRE(current != INVALID_FILE_ATTRIBUTES);
  REQUIRE(SetFileAttributesW(path.c_str(), current | FILE_ATTRIBUTE_HIDDEN) != 0);
}

void SetSystem(const std::filesystem::path& path) {
  const DWORD current = GetFileAttributesW(path.c_str());
  REQUIRE(current != INVALID_FILE_ATTRIBUTES);
  REQUIRE(SetFileAttributesW(path.c_str(), current | FILE_ATTRIBUTE_SYSTEM) != 0);
}

Schedule CronSchedule(const std::string& expression,
                      const std::string& timezone = "UTC") {
  Schedule schedule;
  schedule.kind = ScheduleKind::Cron;
  schedule.cron = expression;
  schedule.timezone = timezone;
  return schedule;
}

}  // namespace

// ===========================================================================
// Time helpers
// ===========================================================================

TEST_CASE("time helpers roundtrip epoch seconds and milliseconds") {
  CHECK(ToEpochSeconds(FromEpochSeconds(1767225600)) == 1767225600);
  CHECK(ToEpochSeconds(FromEpochSeconds(0)) == 0);
  CHECK(ToEpochMillis(FromEpochMillis(1767225600123LL)) == 1767225600123LL);
  CHECK(ToEpochMillis(FromEpochSeconds(5)) == 5000);
  CHECK(FromEpochSeconds(1767225600) == FromEpochMillis(1767225600000LL));
}

// ===========================================================================
// AUTO-002: scheduled tasks
// ===========================================================================

TEST_CASE("interval tasks initialise, fire and reschedule") {
  const TimePoint t0 = FromEpochSeconds(1000000);
  Task task;
  task.id = "every-minute";
  task.schedule.kind = ScheduleKind::Interval;
  task.schedule.interval_seconds = 60;

  AdvanceResult result = Advance(task, t0);
  REQUIRE(result.ok);
  CHECK(result.initialized);
  CHECK_FALSE(result.due);
  CHECK_FALSE(result.fired);
  REQUIRE(task.next_run.has_value());
  CHECK(ToEpochSeconds(*task.next_run) == 1000060);

  result = Advance(task, t0 + 59s);
  CHECK_FALSE(result.due);
  CHECK_FALSE(result.fired);
  CHECK(ToEpochSeconds(*task.next_run) == 1000060);

  result = Advance(task, t0 + 60s);
  CHECK(result.ok);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK_FALSE(result.missed);
  CHECK(result.skipped_occurrences == 0);
  REQUIRE(result.scheduled_for.has_value());
  CHECK(ToEpochSeconds(*result.scheduled_for) == 1000060);
  REQUIRE(task.last_run.has_value());
  CHECK(ToEpochSeconds(*task.last_run) == 1000060);
  CHECK(ToEpochSeconds(*task.next_run) == 1000120);

  // Calling Advance again with the same instant is idempotent.
  result = Advance(task, t0 + 60s);
  CHECK_FALSE(result.due);
  CHECK_FALSE(result.fired);
  CHECK(ToEpochSeconds(*task.next_run) == 1000120);

  // A slightly late tick keeps the original cadence instead of drifting.
  result = Advance(task, t0 + 130s);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK_FALSE(result.missed);
  CHECK(ToEpochSeconds(*task.last_run) == 1000130);
  CHECK(ToEpochSeconds(*task.next_run) == 1000180);
}

TEST_CASE("cron expressions compute the next run in the requested timezone") {
  constexpr std::int64_t kJan1 = 1767225600;  // 2026-01-01T00:00:00Z
  const Schedule daily = CronSchedule("0 2 * * *", "UTC");
  std::string error;

  auto next = NextRunAfter(daily, FromEpochSeconds(kJan1), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 2 * 3600);

  // Strictly after: at exactly 02:00 the next run is the following day.
  next = NextRunAfter(daily, FromEpochSeconds(kJan1 + 2 * 3600), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 86400 + 2 * 3600);

  // UTC+8: 02:00 local is 18:00 UTC the previous day.
  next = NextRunAfter(CronSchedule("0 2 * * *", "UTC+8"),
                      FromEpochSeconds(kJan1), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 18 * 3600);

  // UTC-5: 02:00 local is 07:00 UTC.
  next = NextRunAfter(CronSchedule("0 2 * * *", "UTC-5"),
                      FromEpochSeconds(kJan1), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 7 * 3600);

  // UTC+05:30: 02:00 local is 20:30 UTC the previous day.
  next = NextRunAfter(CronSchedule("0 2 * * *", "UTC+05:30"),
                      FromEpochSeconds(kJan1), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 20 * 3600 + 1800);
}

TEST_CASE("cron supports steps, lists, ranges and day-of-week semantics") {
  constexpr std::int64_t kJan1 = 1767225600;  // Thursday 2026-01-01
  std::string error;

  auto next = NextRunAfter(CronSchedule("*/15 * * * *"),
                           FromEpochSeconds(kJan1 + 7 * 60), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 15 * 60);

  // Weekdays 09:00-17:00 every two hours; 2026-01-02 is a Friday.
  next = NextRunAfter(
      CronSchedule("0 9-17/2 * * 1-5"),
      FromEpochSeconds(kJan1 + 86400 + 17 * 3600 + 30 * 60), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 4 * 86400 + 9 * 3600);  // Monday 09:00

  // Both day fields restricted: day-of-month 1 OR Monday; Monday Jan 5 wins.
  next = NextRunAfter(CronSchedule("0 0 1 * 1"), FromEpochSeconds(kJan1),
                      &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 4 * 86400);

  // 15th OR Monday; from Monday Jan 5 the following Monday wins over Feb 15.
  next = NextRunAfter(CronSchedule("0 0 15 * 1"),
                      FromEpochSeconds(kJan1 + 4 * 86400), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 11 * 86400);

  // Day-of-week 7 is Sunday: 2026-01-04 12:00 UTC.
  next = NextRunAfter(CronSchedule("0 12 * * 7"), FromEpochSeconds(kJan1),
                      &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 3 * 86400 + 12 * 3600);

  // Lists and ranges combine.
  next = NextRunAfter(CronSchedule("5,35 1-2 * * *"),
                      FromEpochSeconds(kJan1), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 3600 + 5 * 60);
  next = NextRunAfter(CronSchedule("5,35 1-2 * * *"),
                      FromEpochSeconds(kJan1 + 3600 + 5 * 60), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 3600 + 35 * 60);

  // Every minute: strictly after, not at, the supplied instant.
  next = NextRunAfter(CronSchedule("* * * * *"), FromEpochSeconds(kJan1 + 30),
                      &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 60);
  next = NextRunAfter(CronSchedule("* * * * *"), FromEpochSeconds(kJan1),
                      &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == kJan1 + 60);
}

TEST_CASE("cron honours local timezone") {
  std::tm target{};
  target.tm_year = 2026 - 1900;
  target.tm_mon = 0;
  target.tm_mday = 1;
  target.tm_hour = 2;
  target.tm_min = 0;
  target.tm_sec = 0;
  target.tm_isdst = -1;
  const std::time_t expected = std::mktime(&target);
  REQUIRE(expected != static_cast<std::time_t>(-1));

  std::tm before{};
  before.tm_year = 2026 - 1900;
  before.tm_mon = 0;
  before.tm_mday = 1;
  before.tm_hour = 0;
  before.tm_min = 30;
  before.tm_sec = 0;
  before.tm_isdst = -1;
  const std::time_t before_time = std::mktime(&before);
  REQUIRE(before_time != static_cast<std::time_t>(-1));

  std::string error;
  const auto next = NextRunAfter(CronSchedule("0 2 * * *", "local"),
                                 FromEpochSeconds(before_time), &error);
  REQUIRE(next.has_value());
  CHECK(ToEpochSeconds(*next) == static_cast<std::int64_t>(expected));
}

TEST_CASE("schedule validation rejects malformed definitions") {
  std::string code;
  std::string message;
  for (const char* expression :
       {"60 * * * *", "* 24 * * *", "* * 32 * *", "* * * 13 *", "* * * * 8",
        "*/0 * * * *", "0 2 * *", "0 2 * * * *", "abc * * * *", "5-1 * * * *",
        "*/x * * * *"}) {
    CHECK_FALSE(ValidateSchedule(CronSchedule(expression), code, message));
    CHECK(code == "invalid_cron");
    CHECK_FALSE(message.empty());
  }

  Schedule bad_timezone = CronSchedule("0 2 * * *", "Asia/Shanghai");
  CHECK_FALSE(ValidateSchedule(bad_timezone, code, message));
  CHECK(code == "invalid_timezone");

  Schedule bad_interval;
  bad_interval.kind = ScheduleKind::Interval;
  bad_interval.interval_seconds = 0;
  CHECK_FALSE(ValidateSchedule(bad_interval, code, message));
  CHECK(code == "invalid_interval");

  // Valid fields but an impossible date: never matches within the horizon.
  std::string error;
  CHECK_FALSE(NextRunAfter(CronSchedule("0 2 31 2 *"),
                           FromEpochSeconds(1767225600), &error)
                  .has_value());
  CHECK(error == "no_next_run");
}

TEST_CASE("interval tasks apply skip and misfire_once policies") {
  const TimePoint t0 = FromEpochSeconds(2000000);
  auto make_task = [&](MissedPolicy policy) {
    Task task;
    task.id = policy == MissedPolicy::Skip ? "skip" : "misfire";
    task.schedule.kind = ScheduleKind::Interval;
    task.schedule.interval_seconds = 60;
    task.next_run = t0;
    task.missed_policy = policy;
    task.misfire_grace_seconds = 60;
    return task;
  };
  const TimePoint late = t0 + 600s;  // ten intervals late, beyond grace

  Task skip = make_task(MissedPolicy::Skip);
  AdvanceResult result = Advance(skip, late);
  CHECK(result.ok);
  CHECK(result.due);
  CHECK_FALSE(result.fired);
  CHECK(result.missed);
  CHECK(result.skipped_occurrences == 11);  // t0 .. t0+600 inclusive
  CHECK_FALSE(skip.last_run.has_value());
  REQUIRE(skip.next_run.has_value());
  CHECK(ToEpochSeconds(*skip.next_run) == 2000660);
  REQUIRE(result.scheduled_for.has_value());
  CHECK(ToEpochSeconds(*result.scheduled_for) == 2000000);

  Task misfire = make_task(MissedPolicy::MisfireOnce);
  result = Advance(misfire, late);
  CHECK(result.ok);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK(result.missed);
  CHECK(result.skipped_occurrences == 10);  // one fired, ten skipped
  REQUIRE(misfire.last_run.has_value());
  CHECK(ToEpochSeconds(*misfire.last_run) == 2000600);
  CHECK(ToEpochSeconds(*misfire.next_run) == 2000660);

  // Within the grace window the occurrence fires normally and is not missed.
  Task on_time = make_task(MissedPolicy::Skip);
  result = Advance(on_time, t0 + 30s);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK_FALSE(result.missed);
  CHECK(result.skipped_occurrences == 0);
  CHECK(ToEpochSeconds(*on_time.last_run) == 2000030);
  CHECK(ToEpochSeconds(*on_time.next_run) == 2000060);

  // The skipped occurrence is not reported as due, the misfire is.
  CHECK(DueTasks({skip}, late).empty());
  CHECK(DueTasks({make_task(MissedPolicy::MisfireOnce)}, late).size() == 1);
}

TEST_CASE("cron tasks apply skip and misfire_once after downtime") {
  constexpr std::int64_t kJan1 = 1767225600;
  const TimePoint now = FromEpochSeconds(kJan1 + 2 * 86400 + 9 * 3600);
  auto make_task = [&](MissedPolicy policy) {
    Task task;
    task.id = "nightly";
    task.schedule = CronSchedule("0 2 * * *", "UTC");
    task.next_run = FromEpochSeconds(kJan1 + 2 * 3600);  // Jan 1 02:00Z
    task.missed_policy = policy;
    task.misfire_grace_seconds = 60;
    return task;
  };
  constexpr std::int64_t kNext = kJan1 + 3 * 86400 + 2 * 3600;  // Jan 4 02:00Z

  Task skip = make_task(MissedPolicy::Skip);
  AdvanceResult result = Advance(skip, now);
  CHECK(result.ok);
  CHECK(result.due);
  CHECK_FALSE(result.fired);
  CHECK(result.missed);
  CHECK(result.skipped_occurrences == 3);  // Jan 1, 2 and 3 at 02:00Z
  CHECK_FALSE(skip.last_run.has_value());
  CHECK(ToEpochSeconds(*skip.next_run) == kNext);

  Task misfire = make_task(MissedPolicy::MisfireOnce);
  result = Advance(misfire, now);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK(result.missed);
  CHECK(result.skipped_occurrences == 2);
  REQUIRE(misfire.last_run.has_value());
  CHECK(ToEpochSeconds(*misfire.last_run) == ToEpochSeconds(now));
  CHECK(ToEpochSeconds(*misfire.next_run) == kNext);

  // Within grace: fire on time and move to the next day.
  Task on_time = make_task(MissedPolicy::Skip);
  result = Advance(on_time, FromEpochSeconds(kJan1 + 2 * 3600 + 30));
  CHECK(result.due);
  CHECK(result.fired);
  CHECK_FALSE(result.missed);
  CHECK(result.skipped_occurrences == 0);
  CHECK(ToEpochSeconds(*on_time.next_run) == kJan1 + 86400 + 2 * 3600);
}

TEST_CASE("DueTasks reports exactly the tasks that would fire") {
  const TimePoint t0 = FromEpochSeconds(3000000);
  auto interval_task = [&](const std::string& id, std::int64_t next_offset,
                           MissedPolicy policy, bool enabled = true) {
    Task task;
    task.id = id;
    task.schedule.kind = ScheduleKind::Interval;
    task.schedule.interval_seconds = 60;
    task.next_run = t0 + std::chrono::seconds(next_offset);
    task.missed_policy = policy;
    task.misfire_grace_seconds = 60;
    task.enabled = enabled;
    return task;
  };
  std::vector<Task> tasks;
  tasks.push_back(interval_task("due", 0, MissedPolicy::Skip));
  tasks.push_back(interval_task("future", 300, MissedPolicy::Skip));
  tasks.push_back(interval_task("disabled", 0, MissedPolicy::Skip, false));
  tasks.push_back(interval_task("misfire", -300, MissedPolicy::MisfireOnce));
  tasks.push_back(interval_task("skipped", -300, MissedPolicy::Skip));

  const auto due = DueTasks(tasks, t0 + 30s);
  REQUIRE(due.size() == 2);
  CHECK(due[0] == "due");
  CHECK(due[1] == "misfire");

  // DueTasks is read-only: the input tasks keep their original state.
  CHECK(ToEpochSeconds(*tasks[0].next_run) == 3000000);
  CHECK_FALSE(tasks[0].last_run.has_value());

  // Once the grace window has passed, skip tasks are no longer reported while
  // the misfire_once task still is.
  const auto late_due = DueTasks(tasks, t0 + 600s);
  REQUIRE(late_due.size() == 1);
  CHECK(late_due[0] == "misfire");
}

TEST_CASE("disabled tasks do not fire or advance") {
  Task task;
  task.id = "off";
  task.enabled = false;
  task.schedule.kind = ScheduleKind::Interval;
  task.schedule.interval_seconds = 60;
  task.next_run = FromEpochSeconds(4000000);

  const AdvanceResult result = Advance(task, FromEpochSeconds(4000100));
  CHECK(result.ok);
  CHECK_FALSE(result.due);
  CHECK_FALSE(result.fired);
  CHECK_FALSE(result.initialized);
  CHECK(ToEpochSeconds(*task.next_run) == 4000000);
  CHECK_FALSE(task.last_run.has_value());
  CHECK(DueTasks({task}, FromEpochSeconds(4000100)).empty());
}

TEST_CASE("repeated ticks fire once per occurrence without duplicates") {
  const TimePoint t0 = FromEpochSeconds(6000000);
  Task task;
  task.id = "ticker";
  task.schedule.kind = ScheduleKind::Interval;
  task.schedule.interval_seconds = 60;
  task.next_run = t0 + 60s;
  task.misfire_grace_seconds = 5;

  int fires = 0;
  std::int64_t last_scheduled = 0;
  for (int step = 0; step <= 300; ++step) {  // tick every second for 5 minutes
    const TimePoint now = t0 + std::chrono::seconds(step);
    const AdvanceResult result = Advance(task, now);
    REQUIRE(result.ok);
    if (result.fired) {
      ++fires;
      REQUIRE(result.scheduled_for.has_value());
      CHECK(ToEpochSeconds(*result.scheduled_for) > last_scheduled);
      last_scheduled = ToEpochSeconds(*result.scheduled_for);
    }
  }
  CHECK(fires == 5);  // t0+60 .. t0+300, exactly once each
  CHECK(last_scheduled == ToEpochSeconds(t0) + 300);
  CHECK(ToEpochSeconds(*task.next_run) == ToEpochSeconds(t0) + 360);
  CHECK(ToEpochSeconds(*task.last_run) == ToEpochSeconds(t0) + 300);
}

TEST_CASE("persisted task state continues after a restart") {
  constexpr std::int64_t kJan1 = 1767225600;
  Task task;
  task.id = "nightly";
  task.schedule = CronSchedule("0 2 * * *", "UTC");
  task.missed_policy = MissedPolicy::MisfireOnce;
  task.next_run = FromEpochSeconds(kJan1 + 2 * 3600);

  std::string code;
  std::string message;
  Task restored;
  REQUIRE(TaskFromJson(TaskToJson(task), restored, code, message));
  REQUIRE(restored.next_run.has_value());
  CHECK(ToEpochSeconds(*restored.next_run) == kJan1 + 2 * 3600);
  CHECK(restored.missed_policy == MissedPolicy::MisfireOnce);

  // The service was down when 02:00 was reached: the restored task applies its
  // missed policy, fires once, and schedules the next day.
  const TimePoint now = FromEpochSeconds(kJan1 + 3 * 3600);
  const AdvanceResult result = Advance(restored, now);
  CHECK(result.due);
  CHECK(result.fired);
  CHECK(result.missed);
  CHECK(ToEpochSeconds(*restored.last_run) == kJan1 + 3 * 3600);
  CHECK(ToEpochSeconds(*restored.next_run) == kJan1 + 86400 + 2 * 3600);

  // Persisting again keeps the advanced state, and the next tick is quiet.
  Task restored_again;
  REQUIRE(TaskFromJson(TaskToJson(restored), restored_again, code, message));
  REQUIRE(restored_again.last_run.has_value());
  REQUIRE(restored_again.next_run.has_value());
  CHECK(ToEpochSeconds(*restored_again.last_run) == kJan1 + 3 * 3600);
  CHECK(ToEpochSeconds(*restored_again.next_run) == kJan1 + 86400 + 2 * 3600);
  CHECK(restored_again.missed_policy == MissedPolicy::MisfireOnce);
  const AdvanceResult again = Advance(restored_again, now);
  CHECK_FALSE(again.due);
  CHECK_FALSE(again.fired);
}

TEST_CASE("task definitions survive JSON roundtrip") {
  Task task;
  task.id = "nightly";
  task.name = "Nightly rename";
  task.paths = {"C:\\data\\in", "C:\\data\\more"};
  task.rules = json::parse(R"([{"type":"strip_prefix","pattern":"^[0-9]+"}])");
  task.output = json::parse(R"({"directory":"C:\\data\\out"})");
  task.conflict = json::parse(R"({"strategy":"backup"})");
  task.schedule.kind = ScheduleKind::Cron;
  task.schedule.cron = "0 2 * * *";
  task.schedule.timezone = "UTC+8";
  task.missed_policy = MissedPolicy::MisfireOnce;
  task.misfire_grace_seconds = 120;
  task.enabled = true;
  task.last_run = FromEpochSeconds(1767232800);
  task.next_run = FromEpochSeconds(1767319200);

  const json encoded = TaskToJson(task);
  CHECK(encoded["rules_json"].is_array());
  CHECK(encoded["last_run"] == 1767232800);
  CHECK(encoded["next_run"] == 1767319200);

  Task decoded;
  std::string code;
  std::string message;
  REQUIRE(TaskFromJson(encoded, decoded, code, message));
  CHECK(decoded.id == task.id);
  CHECK(decoded.name == task.name);
  CHECK(decoded.paths == task.paths);
  CHECK(decoded.rules == task.rules);
  CHECK(decoded.output == task.output);
  CHECK(decoded.conflict == task.conflict);
  CHECK(decoded.schedule.kind == ScheduleKind::Cron);
  CHECK(decoded.schedule.cron == "0 2 * * *");
  CHECK(decoded.schedule.timezone == "UTC+8");
  CHECK(decoded.missed_policy == MissedPolicy::MisfireOnce);
  CHECK(decoded.misfire_grace_seconds == 120);
  CHECK(decoded.enabled);
  REQUIRE(decoded.last_run.has_value());
  REQUIRE(decoded.next_run.has_value());
  CHECK(ToEpochSeconds(*decoded.last_run) == 1767232800);
  CHECK(ToEpochSeconds(*decoded.next_run) == 1767319200);

  // Batch roundtrip, including an interval task without run history.
  Task second;
  second.id = "hourly";
  second.schedule.kind = ScheduleKind::Interval;
  second.schedule.interval_seconds = 3600;
  const json batch = TasksToJson({task, second});
  std::vector<Task> tasks;
  REQUIRE(TasksFromJson(batch, tasks, code, message));
  REQUIRE(tasks.size() == 2);
  CHECK(tasks[1].id == "hourly");
  CHECK(tasks[1].schedule.interval_seconds == 3600);
  CHECK_FALSE(tasks[1].next_run.has_value());
  CHECK_FALSE(TasksToJson({second}).contains("last_run"));

  // A bare array is accepted as well.
  std::vector<Task> bare;
  REQUIRE(TasksFromJson(json::parse(R"([{"id":"only","schedule":{"kind":"interval","interval_seconds":30}}])"),
                        bare, code, message));
  REQUIRE(bare.size() == 1);
  CHECK(bare[0].id == "only");
}

TEST_CASE("task JSON accepts interval and cron aliases") {
  std::string code;
  std::string message;
  auto parse_task = [&](const char* text, Task& task) {
    return TaskFromJson(json::parse(text), task, code, message);
  };

  Task minutes;
  REQUIRE(parse_task(
      R"({"id":"t1","path":"C:\\data","schedule":{"kind":"interval","interval_count":2,"interval_unit":"minutes"},"missed_policy":"misfire-once"})",
      minutes));
  CHECK(minutes.schedule.kind == ScheduleKind::Interval);
  CHECK(minutes.schedule.interval_seconds == 120);
  CHECK(minutes.missed_policy == MissedPolicy::MisfireOnce);
  REQUIRE(minutes.paths.size() == 1);
  CHECK(minutes.paths[0] == "C:\\data");
  CHECK(minutes.misfire_grace_seconds == 60);
  CHECK(minutes.enabled);

  Task minute_field;
  REQUIRE(parse_task(R"({"id":"t2","schedule":{"interval_minutes":3}})",
                     minute_field));
  CHECK(minute_field.schedule.interval_seconds == 180);

  Task cron_shorthand;
  REQUIRE(parse_task(R"({"id":"t3","schedule":{"cron":"*/5 * * * *"}})",
                     cron_shorthand));
  CHECK(cron_shorthand.schedule.kind == ScheduleKind::Cron);
  CHECK(cron_shorthand.schedule.cron == "*/5 * * * *");
  CHECK(cron_shorthand.schedule.timezone == "local");

  Task cron_string;
  REQUIRE(parse_task(R"({"id":"t4","schedule":"0 2 * * *"})", cron_string));
  CHECK(cron_string.schedule.kind == ScheduleKind::Cron);
  CHECK(cron_string.schedule.cron == "0 2 * * *");
}

TEST_CASE("task JSON rejects invalid definitions") {
  std::string code;
  std::string message;
  Task task;

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"bad","schedule":{"kind":"cron","cron":"60 * * * *"}})"),
      task, code, message));
  CHECK(code == "invalid_cron");

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"bad","schedule":{"kind":"interval","interval_seconds":0}})"),
      task, code, message));
  CHECK(code == "invalid_interval");

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"bad","schedule":{"kind":"cron","cron":"0 2 * * *","timezone":"Asia/Shanghai"}})"),
      task, code, message));
  CHECK(code == "invalid_timezone");

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"bad","schedule":{"kind":"interval","interval_seconds":60},"missed_policy":"explode"})"),
      task, code, message));
  CHECK(code == "invalid_task");

  CHECK_FALSE(TaskFromJson(json::parse(R"({"id":"bad"})"), task, code, message));
  CHECK(code == "invalid_task");

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"bad","schedule":{"kind":"interval","interval_seconds":60},"misfire_grace_seconds":-1})"),
      task, code, message));
  CHECK(code == "invalid_task");

  CHECK_FALSE(TaskFromJson(
      json::parse(R"({"id":"","schedule":{"kind":"interval","interval_seconds":60}})"),
      task, code, message));
  CHECK(code == "invalid_task");

  std::vector<Task> tasks;
  CHECK_FALSE(TasksFromJson(
      json::parse(R"({"tasks":[{"id":"dup","schedule":{"kind":"interval","interval_seconds":60}},{"id":"dup","schedule":{"kind":"interval","interval_seconds":60}}]})"),
      tasks, code, message));
  CHECK(code == "duplicate_task_id");
}

// ===========================================================================
// AUTO-003: directory watch
// ===========================================================================

TEST_CASE("glob and temp-file helpers cover the built-in ignore rules") {
  CHECK(IsTempFileName("~$report.docx"));
  CHECK(IsTempFileName("draft.TMP"));
  CHECK(IsTempFileName("archive.temp"));
  CHECK(IsTempFileName("movie.crdownload"));
  CHECK(IsTempFileName("movie.part"));
  CHECK(IsTempFileName("movie.partial"));
  CHECK(IsTempFileName("movie.download"));
  CHECK(IsTempFileName(".DS_Store"));
  CHECK(IsTempFileName("Thumbs.db"));
  CHECK(IsTempFileName("desktop.ini"));
  CHECK(IsTempFileName("notes.swp"));
  CHECK(IsTempFileName(".~lock.report.docx#"));
  CHECK_FALSE(IsTempFileName("report.docx"));
  CHECK_FALSE(IsTempFileName("backup.zip"));
  CHECK_FALSE(IsTempFileName("template.txt"));

  CHECK(MatchGlob("*.tmp", "A.TMP"));
  CHECK(MatchGlob("file_?.txt", "file_1.txt"));
  CHECK_FALSE(MatchGlob("file_?.txt", "file_10.txt"));
  CHECK_FALSE(MatchGlob("*.tmp", "a.tmp.bak"));
  CHECK(MatchGlob("~$*", "~$anything"));
  CHECK(BuiltinTempPatterns().size() >= 12);
}

TEST_CASE("snapshot ignores temp, hidden, system, excluded and ignored files") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root / L"sub" / L"deep");
  std::filesystem::create_directories(root / L"out");
  std::filesystem::create_directories(root / L"ignored_dir");
  std::filesystem::create_directories(root / L"hidden_dir");

  WriteText(root / L"a.txt", "hello");
  WriteText(root / L"sub" / L"b.txt", "world");
  WriteText(root / L"sub" / L"deep" / L"c.txt", "deep");
  WriteText(root / L"ignored_dir" / L"d.txt", "ignored");
  WriteText(root / L"out" / L"result.txt", "out");
  WriteText(root / L"~$doc.docx", "temp");
  WriteText(root / L"x.tmp", "temp");
  WriteText(root / L"y.crdownload", "temp");
  WriteText(root / L".DS_Store", "temp");
  WriteText(root / L"extra.log", "log");
  WriteText(root / L"hidden.txt", "hidden");
  SetHidden(root / L"hidden.txt");
  WriteText(root / L"system.txt", "system");
  SetSystem(root / L"system.txt");
  WriteText(root / L"hidden_dir" / L"inner.txt", "hidden");
  SetHidden(root / L"hidden_dir");

  WatchSpec spec;
  spec.id = "watch-1";
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.exclude_dirs = {"out"};
  spec.ignore_paths = {PathToUtf8(root / L"ignored_dir"), "sub/deep"};
  spec.ignore_patterns = {"*.log"};

  Snapshot snapshot;
  std::string code;
  std::string message;
  REQUIRE(TakeSnapshot(spec, snapshot, code, message));
  CHECK(snapshot.size() == 2);
  CHECK(snapshot.count(Key(root / L"a.txt")) == 1);
  CHECK(snapshot.count(Key(root / L"sub" / L"b.txt")) == 1);
  CHECK(snapshot.count(Key(root / L"hidden.txt")) == 0);
  CHECK(snapshot.count(Key(root / L"system.txt")) == 0);
  CHECK(snapshot.count(Key(root / L"out" / L"result.txt")) == 0);
  CHECK(snapshot.count(Key(root / L"ignored_dir" / L"d.txt")) == 0);
  CHECK(snapshot.count(Key(root / L"sub" / L"deep" / L"c.txt")) == 0);
  CHECK(snapshot.count(Key(root / L"x.tmp")) == 0);
  CHECK(snapshot.count(Key(root / L"extra.log")) == 0);
  CHECK(snapshot.count(Key(root / L"hidden_dir" / L"inner.txt")) == 0);

  // Non-recursive scan only sees files directly in the root.
  WatchSpec flat = spec;
  flat.recursive = false;
  Snapshot flat_snapshot;
  REQUIRE(TakeSnapshot(flat, flat_snapshot, code, message));
  CHECK(flat_snapshot.size() == 1);
  CHECK(flat_snapshot.count(Key(root / L"a.txt")) == 1);

  CHECK(IsHiddenOrSystemPath(PathToUtf8(root / L"hidden.txt")));
  CHECK(IsHiddenOrSystemPath(PathToUtf8(root / L"system.txt")));
  CHECK_FALSE(IsHiddenOrSystemPath(PathToUtf8(root / L"a.txt")));
  CHECK(IsPathIgnored(spec, Key(root / L"out" / L"new.txt")));
  CHECK(IsPathIgnored(spec, Key(root / L"ignored_dir" / L"new.txt")));
  CHECK(IsPathIgnored(spec, Key(root / L"new.log")));
  CHECK(IsPathIgnored(spec, Key(root / L"sub" / L"deep" / L"new.txt")));
  CHECK_FALSE(IsPathIgnored(spec, Key(root / L"new.txt")));
}

TEST_CASE("snapshot diff reports added, modified and removed files") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root);
  WriteText(root / L"a.txt", "one");
  WriteText(root / L"b.txt", "two");
  WriteText(root / L"c.txt", "three");

  WatchSpec spec;
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 0;
  std::string code;
  std::string message;
  Snapshot prev;
  REQUIRE(TakeSnapshot(spec, prev, code, message));
  REQUIRE(prev.size() == 3);

  WriteText(root / L"a.txt", "one-changed");  // Modified (size 3 -> 11)
  std::filesystem::remove(root / L"b.txt");    // Removed
  WriteText(root / L"d.txt", "four");          // Added
  WriteText(root / L"noise.tmp", "temp");      // Ignored by built-in rules
  Snapshot current;
  REQUIRE(TakeSnapshot(spec, current, code, message));
  CHECK(current.size() == 3);

  const TimePoint now = FromEpochSeconds(5000);
  const auto events = Diff(prev, current, now);
  REQUIRE(events.size() == 3);

  CHECK(events[0].kind == WatchEventKind::Modified);
  CHECK(events[0].path == Key(root / L"a.txt"));
  CHECK(events[0].had_before);
  CHECK(events[0].has_after);
  CHECK(events[0].before.size == 3);
  CHECK(events[0].after.size == 11);
  CHECK(ToEpochSeconds(events[0].detected_at) == 5000);

  CHECK(events[1].kind == WatchEventKind::Removed);
  CHECK(events[1].path == Key(root / L"b.txt"));
  CHECK(events[1].had_before);
  CHECK_FALSE(events[1].has_after);
  CHECK(events[1].before.size == 3);

  CHECK(events[2].kind == WatchEventKind::Added);
  CHECK(events[2].path == Key(root / L"d.txt"));
  CHECK_FALSE(events[2].had_before);
  CHECK(events[2].has_after);
  CHECK(events[2].after.size == 4);

  CHECK(Diff(prev, prev, now).empty());
  CHECK(std::string(WatchEventKindName(WatchEventKind::Added)) == "added");
  CHECK(std::string(WatchEventKindName(WatchEventKind::Modified)) == "modified");
  CHECK(std::string(WatchEventKindName(WatchEventKind::Removed)) == "removed");

  // Missing watched directory: error, no snapshot, no bogus removals.
  WatchSpec missing = spec;
  missing.path = PathToUtf8(root / L"does-not-exist");
  Snapshot none;
  CHECK_FALSE(TakeSnapshot(missing, none, code, message));
  CHECK(code == "watch_path_unavailable");
  CHECK(none.empty());
}

TEST_CASE("filtered diff honours ignore windows, self-writes and exclusions") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root / L"out");
  std::filesystem::create_directories(root / L"ignored");

  auto add = [](Snapshot& snapshot, const std::string& path,
                std::uint64_t size, std::int64_t mtime_ms) {
    snapshot[path] = FileStamp{size, mtime_ms};
  };
  Snapshot prev;
  Snapshot current;
  add(prev, Key(root / L"keep.txt"), 1, 100);
  add(current, Key(root / L"keep.txt"), 2, 200);
  add(current, Key(root / L"new.txt"), 5, 300);  // Added, kept
  add(prev, Key(root / L"temp.tmp"), 1, 100);
  add(current, Key(root / L"temp.tmp"), 2, 200);  // built-in temp name
  add(prev, Key(root / L"out" / L"x.txt"), 1, 100);
  add(current, Key(root / L"out" / L"x.txt"), 2, 200);  // excluded dir
  add(prev, Key(root / L"ignored" / L"y.txt"), 1, 100);
  add(current, Key(root / L"ignored" / L"y.txt"), 2, 200);  // ignore_paths
  add(prev, Key(root / L"self.txt"), 1, 100);
  add(current, Key(root / L"self.txt"), 2, 200);  // self-write candidate
  add(prev, Key(root / L"notes.bak"), 1, 100);
  add(current, Key(root / L"notes.bak"), 2, 200);  // custom ignore pattern
  add(prev, Key(root / L"gone.log"), 1, 100);      // removed + custom pattern

  WatchSpec spec;
  spec.path = PathToUtf8(root);
  spec.exclude_dirs = {"out"};
  spec.ignore_paths = {"ignored"};
  spec.ignore_patterns = {"*.bak", "*.log"};

  const TimePoint now = FromEpochSeconds(1000000);
  const std::int64_t now_ms = ToEpochMillis(now);

  CHECK(Diff(prev, current, now).size() == 8);

  const auto filtered = Diff(spec, prev, current, now);
  REQUIRE(filtered.size() == 3);
  CHECK(filtered[0].path == Key(root / L"keep.txt"));
  CHECK(filtered[0].kind == WatchEventKind::Modified);
  CHECK(filtered[1].path == Key(root / L"new.txt"));
  CHECK(filtered[1].kind == WatchEventKind::Added);
  CHECK(filtered[2].path == Key(root / L"self.txt"));

  const std::vector<SelfWriteIgnore> active = {
      SelfWriteIgnore{Key(root / L"self.txt"), now_ms + 1000}};
  const auto self_filtered = Diff(spec, prev, current, now, active);
  REQUIRE(self_filtered.size() == 2);
  CHECK(self_filtered[0].path == Key(root / L"keep.txt"));
  CHECK(self_filtered[1].path == Key(root / L"new.txt"));

  const std::vector<SelfWriteIgnore> expired = {
      SelfWriteIgnore{Key(root / L"self.txt"), now_ms - 1}};
  CHECK(Diff(spec, prev, current, now, expired).size() == 3);

  WatchSpec windowed = spec;
  windowed.ignore_until_ms = now_ms + 1000;
  CHECK(Diff(windowed, prev, current, now).empty());
  CHECK(Diff(windowed, prev, current, FromEpochMillis(now_ms + 1000)).empty());
  CHECK(Diff(windowed, prev, current, FromEpochMillis(now_ms + 1001)).size() ==
        3);
}

TEST_CASE("watch engine reports changes immediately when debounce is zero") {
  TempDirectory temp;
  const auto root = temp.path / L"empty";
  std::filesystem::create_directories(root);
  WatchSpec spec;
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 0;
  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);

  CHECK(engine.Tick(t0).empty());  // baseline of an empty directory
  CHECK(engine.last_error().empty());
  WriteText(root / L"first.txt", "1");
  const auto events = engine.Tick(t0 + 1s);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"first.txt"));
  CHECK(events[0].after.size == 1);
  CHECK_FALSE(events[0].had_before);
  CHECK(ToEpochSeconds(events[0].detected_at) == ToEpochSeconds(t0 + 1s));
  CHECK(engine.snapshot().count(Key(root / L"first.txt")) == 1);
}

TEST_CASE("watch engine debounces and merges changes per path") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root);
  WriteText(root / L"existing.txt", "v0");

  WatchSpec spec;
  spec.id = "debounce";
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 500;
  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);

  CHECK(engine.Tick(t0).empty());  // baseline includes existing.txt

  // Added: reported only after the path has been quiet for debounce_ms.
  WriteText(root / L"new.txt", "v1");
  CHECK(engine.Tick(t0 + 1s).empty());
  CHECK(engine.Tick(t0 + 1s + 499ms).empty());
  auto events = engine.Tick(t0 + 1s + 500ms);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"new.txt"));
  CHECK_FALSE(events[0].had_before);
  CHECK(events[0].has_after);
  CHECK(events[0].after.size == 2);  // "v1"

  // Two modifications within the window merge into one Modified event.
  WriteText(root / L"new.txt", "v2-long");
  CHECK(engine.Tick(t0 + 2s).empty());
  WriteText(root / L"new.txt", "v3-longer");
  CHECK(engine.Tick(t0 + 2s + 200ms).empty());
  CHECK(engine.Tick(t0 + 2s + 699ms).empty());
  events = engine.Tick(t0 + 2s + 700ms);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Modified);
  CHECK(events[0].path == Key(root / L"new.txt"));
  CHECK(events[0].had_before);
  CHECK(events[0].has_after);
  CHECK(events[0].before.size == 2);  // before the first pending change
  CHECK(events[0].after.size == 9);   // latest content "v3-longer"

  // A file that appears and disappears inside the window is transient: no event.
  WriteText(root / L"transient.txt", "x");
  CHECK(engine.Tick(t0 + 3s).empty());
  std::filesystem::remove(root / L"transient.txt");
  CHECK(engine.Tick(t0 + 3s + 100ms).empty());
  CHECK(engine.Tick(t0 + 4s).empty());

  // Removed: reported after the quiet window with the last known stamp.
  std::filesystem::remove(root / L"existing.txt");
  CHECK(engine.Tick(t0 + 5s).empty());
  CHECK(engine.Tick(t0 + 5s + 499ms).empty());
  events = engine.Tick(t0 + 5s + 500ms);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Removed);
  CHECK(events[0].path == Key(root / L"existing.txt"));
  CHECK(events[0].had_before);
  CHECK_FALSE(events[0].has_after);
  CHECK(events[0].before.size == 2);  // "v0"
}

TEST_CASE("watch engine ignores own writes, output dir and can pause") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root / L"out");
  WriteText(root / L"a.txt", "a");

  WatchSpec spec;
  spec.id = "self-write";
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 0;
  spec.exclude_dirs = {"out"};
  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);

  CHECK(engine.Tick(t0).empty());  // baseline

  // Changes inside the excluded output directory never trigger the watch.
  WriteText(root / L"out" / L"result.txt", "r");
  CHECK(engine.Tick(t0 + 1s).empty());

  // Simulate RenameHub renaming a.txt into the output directory: the source
  // removal is suppressed by the self-write window and absorbed by the baseline.
  const auto source = root / L"a.txt";
  const auto target = root / L"out" / L"a.txt";
  engine.IgnoreSelfWrite(PathToUtf8(source), t0 + 10s);
  std::filesystem::rename(source, target);
  CHECK(engine.Tick(t0 + 2s).empty());
  CHECK(engine.Tick(t0 + 11s).empty());  // window expired, change already absorbed

  // Per-path self-write: own.txt is suppressed, user.txt is still reported.
  engine.IgnoreSelfWrite(PathToUtf8(root / L"own.txt"), t0 + 20s);
  CHECK(engine.IsIgnored(Key(root / L"own.txt"), t0 + 12s));
  CHECK_FALSE(engine.IsIgnored(Key(root / L"own.txt"), t0 + 21s));
  CHECK(engine.IsIgnored(Key(root / L"noise.tmp"), t0 + 12s));
  WriteText(root / L"own.txt", "own");
  WriteText(root / L"user.txt", "user");
  auto events = engine.Tick(t0 + 12s);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"user.txt"));
  CHECK(engine.Tick(t0 + 21s).empty());

  // Ignore-all window absorbs every change until it expires (inclusive).
  engine.IgnoreAllUntil(t0 + 30s);
  WriteText(root / L"during.txt", "x");
  CHECK(engine.Tick(t0 + 22s).empty());
  CHECK(engine.Tick(t0 + 30s).empty());
  CHECK(engine.Tick(t0 + 31s).empty());

  // Pause: silent while paused, then a silent re-baseline on resume.
  engine.Pause();
  WriteText(root / L"paused.txt", "p");
  CHECK(engine.Tick(t0 + 40s).empty());
  engine.Resume();
  CHECK(engine.Tick(t0 + 41s).empty());
  WriteText(root / L"after_resume.txt", "a");
  events = engine.Tick(t0 + 42s);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"after_resume.txt"));
}

TEST_CASE("disabled watch stays silent and re-baselines when enabled") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root);
  WriteText(root / L"a.txt", "a");

  WatchSpec spec;
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 0;
  spec.enabled = false;
  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);

  CHECK(engine.Tick(t0).empty());
  WriteText(root / L"while_disabled.txt", "x");
  CHECK(engine.Tick(t0 + 1s).empty());

  engine.spec().enabled = true;
  CHECK(engine.Tick(t0 + 2s).empty());  // silent re-baseline
  WriteText(root / L"after_enable.txt", "y");
  const auto events = engine.Tick(t0 + 3s);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"after_enable.txt"));
}

TEST_CASE("watch engine keeps baseline when the directory is unavailable") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  const auto offline = temp.path / L"watch-offline";
  std::filesystem::create_directories(root);
  WriteText(root / L"a.txt", "a");

  WatchSpec spec;
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 0;
  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);
  CHECK(engine.Tick(t0).empty());  // baseline

  // Simulate a disconnected share: no removals are emitted and the baseline is
  // kept, so changes made while offline are found once the path returns.
  std::filesystem::rename(root, offline);
  CHECK(engine.Tick(t0 + 1s).empty());
  CHECK_FALSE(engine.last_error().empty());

  WriteText(offline / L"b.txt", "b");
  std::filesystem::rename(offline, root);
  const auto events = engine.Tick(t0 + 2s);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"b.txt"));
  CHECK(engine.last_error().empty());
}

TEST_CASE("watch snapshot and engine state survive JSON roundtrip") {
  TempDirectory temp;
  const auto root = temp.path / L"watch";
  std::filesystem::create_directories(root);
  WriteText(root / L"a.txt", "a");

  WatchSpec spec;
  spec.id = "watch-json";
  spec.path = PathToUtf8(root);
  spec.recursive = true;
  spec.debounce_ms = 500;
  spec.exclude_dirs = {"out"};
  spec.ignore_paths = {"skip", "*.bak"};
  spec.ignore_patterns = {"*.log"};
  spec.ignore_until_ms = 123456;

  std::string code;
  std::string message;
  WatchSpec decoded_spec;
  REQUIRE(WatchSpecFromJson(WatchSpecToJson(spec), decoded_spec, code, message));
  CHECK(decoded_spec.id == spec.id);
  CHECK(decoded_spec.path == spec.path);
  CHECK(decoded_spec.recursive == spec.recursive);
  CHECK(decoded_spec.debounce_ms == spec.debounce_ms);
  CHECK(decoded_spec.enabled == spec.enabled);
  CHECK(decoded_spec.exclude_dirs == spec.exclude_dirs);
  CHECK(decoded_spec.ignore_paths == spec.ignore_paths);
  CHECK(decoded_spec.ignore_patterns == spec.ignore_patterns);
  CHECK(decoded_spec.ignore_until_ms == spec.ignore_until_ms);

  spec.ignore_until_ms = 0;

  Snapshot snapshot;
  REQUIRE(TakeSnapshot(spec, snapshot, code, message));
  Snapshot decoded_snapshot;
  REQUIRE(SnapshotFromJson(SnapshotToJson(snapshot), decoded_snapshot, code,
                           message));
  CHECK(decoded_snapshot == snapshot);

  WatchEngine engine(spec);
  const TimePoint t0 = FromEpochSeconds(1700000000);
  REQUIRE(engine.Tick(t0).empty());  // baseline
  WriteText(root / L"pending.txt", "pending");
  REQUIRE(engine.Tick(t0 + 1s).empty());  // observed, debounce still pending

  const json state = engine.ToJson();
  CHECK(state["initialized"] == true);
  CHECK(state["pending"].size() == 1);

  WatchEngine restored;
  REQUIRE(restored.FromJson(state, code, message));
  CHECK(restored.spec().id == spec.id);
  CHECK(restored.spec().debounce_ms == 500);
  CHECK(restored.snapshot() == engine.snapshot());
  CHECK_FALSE(restored.paused());

  // The restored engine finishes the pending debounce window and reports the
  // event with the original before/after stamps.
  const auto events = restored.Tick(t0 + 1s + 500ms);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == WatchEventKind::Added);
  CHECK(events[0].path == Key(root / L"pending.txt"));
  CHECK(events[0].after.size == 7);  // "pending"
  CHECK_FALSE(events[0].had_before);

  // State serialised before the first Tick re-baselines silently on restore.
  WatchSpec fresh_spec = spec;
  fresh_spec.debounce_ms = 0;
  WatchEngine fresh(fresh_spec);
  const json fresh_state = fresh.ToJson();
  CHECK(fresh_state["initialized"] == false);
  WatchEngine restored_fresh;
  REQUIRE(restored_fresh.FromJson(fresh_state, code, message));
  CHECK(restored_fresh.Tick(t0).empty());
  WriteText(root / L"after_restore.txt", "x");
  const auto later = restored_fresh.Tick(t0 + 1s);
  REQUIRE(later.size() == 1);
  CHECK(later[0].path == Key(root / L"after_restore.txt"));

  // Invalid states are rejected without disturbing a working engine.
  WatchEngine broken;
  CHECK_FALSE(broken.FromJson(json::parse(R"({"version":1})"), code, message));
  CHECK(code == "invalid_watch_state");
  CHECK_FALSE(broken.FromJson(json::parse(R"({"spec":{"path":""}})"), code,
                              message));
  CHECK(code == "invalid_watch_spec");

  // SnapshotFromJson also accepts the bare entries map.
  Snapshot bare;
  REQUIRE(SnapshotFromJson(
      json::parse(R"({"C:\\x\\a.txt":{"size":3,"mtime_ms":42}})"), bare, code,
      message));
  REQUIRE(bare.size() == 1);
  CHECK(bare.begin()->second.size == 3);
  CHECK(bare.begin()->second.mtime_ms == 42);
}
