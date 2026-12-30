#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#endif

#include "httplib/httplib.h"
#include "nlohmann/json.hpp"
#include "renamehub/automation_runtime.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"

namespace {

using json = nlohmann::json;
using namespace rh;

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-automation-" + GenerateRandomHex(8));
    std::filesystem::create_directories(path);
  }

  ~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

std::filesystem::path WriteFile(const std::filesystem::path& directory,
                                const std::wstring& name,
                                const std::string& content = "x") {
  std::filesystem::create_directories(directory);
  const std::filesystem::path path = directory / name;
  std::ofstream output(path, std::ios::binary);
  output << content;
  output.close();
  return path;
}

json ReadJsonFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return nullptr;
  }
  std::string text((std::istreambuf_iterator<char>(input)),
                   std::istreambuf_iterator<char>());
  return json::parse(text, nullptr, false);
}

bool WaitFor(const std::function<bool()>& predicate, int timeoutMs = 8000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return predicate();
}

bool HasEvent(const json& events, const std::string& type) {
  for (const auto& event : events) {
    if (event.value("type", std::string()) == type) {
      return true;
    }
  }
  return false;
}

json FindEvent(const json& events, const std::string& type) {
  for (const auto& event : events) {
    if (event.value("type", std::string()) == type) {
      return event;
    }
  }
  return nullptr;
}

// In-memory job backend: records submissions and can either complete them
// synchronously or keep them running until Finish() is called.
struct FakeBackend {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<AutomationJobRequest> requests;
  std::map<std::string, AutomationJobStatus> jobs;
  bool immediateTerminal = true;
  int counter = 0;

  AutomationJobBackend Make() {
    AutomationJobBackend backend;
    backend.submit = [this](const AutomationJobRequest& request) {
      std::lock_guard<std::mutex> lock(mutex);
      ++counter;
      AutomationJobHandle handle;
      handle.ok = true;
      handle.job_id = "job" + std::to_string(counter);
      handle.state = immediateTerminal ? "succeeded" : "running";
      handle.total = static_cast<int>(request.paths.size());
      handle.done = immediateTerminal ? handle.total : 0;
      requests.push_back(request);
      AutomationJobStatus status;
      status.ok = true;
      status.found = true;
      status.state = handle.state;
      status.total = handle.total;
      status.done = handle.done;
      jobs[handle.job_id] = status;
      cv.notify_all();
      return handle;
    };
    backend.poll = [this](const std::string& jobId) {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = jobs.find(jobId);
      if (it == jobs.end()) {
        AutomationJobStatus missing;
        missing.ok = true;
        missing.found = false;
        return missing;
      }
      return it->second;
    };
    return backend;
  }

  void Finish(const std::string& jobId) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = jobs.find(jobId);
    if (it != jobs.end()) {
      it->second.state = "succeeded";
      it->second.done = it->second.total;
      cv.notify_all();
    }
  }

  std::size_t RequestCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return requests.size();
  }
};

json BaseTask(const std::string& id, const std::string& path,
              const std::string& prefix = "pre-") {
  json task;
  task["id"] = id;
  task["name"] = id + "-name";
  task["paths"] = json::array({path});
  task["rules_json"] =
      json::array({json{{"type", "add_prefix"}, {"text", prefix}}});
  task["schedule"] = json{{"kind", "interval"}, {"interval_seconds", 3600}};
  task["enabled"] = true;
  return task;
}

#ifdef _WIN32
std::string HmacSha256Hex(const std::string& key, const std::string& data) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                  BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
    return {};
  }
  unsigned char hash[32] = {0};
  const NTSTATUS status = BCryptHash(
      algorithm,
      reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
      static_cast<ULONG>(key.size()),
      reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
      static_cast<ULONG>(data.size()), hash, static_cast<ULONG>(sizeof(hash)));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (status != 0) {
    return {};
  }
  static const char* kHex = "0123456789abcdef";
  std::string output;
  for (const unsigned char byte : hash) {
    output.push_back(kHex[byte >> 4]);
    output.push_back(kHex[byte & 0x0f]);
  }
  return output;
}
#endif

}  // namespace

TEST_CASE("automation config validation rejects bad tasks, watches and webhooks") {
  TempDirectory temp;
  FakeBackend fake;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));

  // Not an object.
  CHECK_FALSE(runtime.SaveConfig(json::array(), code, message));
  CHECK(code == "invalid_config");

  // Task without paths.
  {
    json config = {{"enabled", false}, {"tasks", json::array()}};
    json task = BaseTask("t1", "C:\\data\\a.txt");
    task.erase("paths");
    config["tasks"].push_back(task);
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_task");
  }
  // Relative task path.
  {
    json config = {{"enabled", false},
                   {"tasks", json::array({BaseTask("t1", "relative\\a.txt")})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_task");
  }
  // Invalid cron schedule.
  {
    json task = BaseTask("t1", "C:\\data\\a.txt");
    task["schedule"] = json{{"kind", "cron"}, {"cron", "not a cron"}};
    json config = {{"enabled", false}, {"tasks", json::array({task})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_cron");
  }
  // Duplicate task ids.
  {
    json config = {
        {"enabled", false},
        {"tasks",
         json::array({BaseTask("dup", "C:\\data\\a.txt"),
                      BaseTask("dup", "C:\\data\\b.txt")})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "duplicate_task_id");
  }
  // Watch referencing an unknown task.
  {
    json watch = {{"id", "w1"},
                  {"path", "C:\\data\\inbox"},
                  {"task_id", "missing"},
                  {"debounce_ms", 100}};
    json config = {{"enabled", false}, {"watches", json::array({watch})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_watch");
  }
  // Relative watch path.
  {
    json watch = {{"id", "w1"}, {"path", "inbox"}, {"debounce_ms", 100}};
    json config = {{"enabled", false}, {"watches", json::array({watch})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_watch");
  }
  // Wrongly typed fields are rejected with validation errors instead of
  // throwing or being silently ignored.
  {
    json watch = {{"id", "w1"},
                  {"path", "C:\\data\\inbox"},
                  {"name", 42},
                  {"debounce_ms", 100}};
    json config = {{"enabled", false}, {"watches", json::array({watch})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_watch");
  }
  {
    json watch = {{"id", "w1"},
                  {"path", "C:\\data\\inbox"},
                  {"paths_mode", 7},
                  {"debounce_ms", 100}};
    json config = {{"enabled", false}, {"watches", json::array({watch})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_watch");
  }
  {
    json task = BaseTask("t1", "C:\\data\\a.txt");
    task["kind"] = 3;
    json config = {{"enabled", false}, {"tasks", json::array({task})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_task");
  }
  {
    json task = BaseTask("t1", "C:\\data\\a.txt");
    task["output"] = {{"mode", 5}};
    json config = {{"enabled", false}, {"tasks", json::array({task})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_task");
  }
  // Webhook with non-http URL and excessive retries.
  {
    json hook = {{"id", "h1"}, {"url", "ftp://example.test/hook"}};
    json config = {{"enabled", false}, {"webhooks", json::array({hook})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_webhook");
  }
  {
    json hook = {{"id", "h1"},
                 {"url", "http://127.0.0.1:9/hook"},
                 {"max_retries", 99}};
    json config = {{"enabled", false}, {"webhooks", json::array({hook})}};
    CHECK_FALSE(runtime.SaveConfig(config, code, message));
    CHECK(code == "invalid_webhook");
  }

  // A valid config is saved to disk and can be loaded by a fresh runtime.
  const std::filesystem::path inbox = temp.path / L"inbox";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-report.pdf");
  json valid;
  valid["enabled"] = false;
  valid["tick_interval_ms"] = 100;
  valid["tasks"] = json::array({BaseTask("t1", PathToUtf8(file), "done-")});
  valid["watches"] = json::array({json{
      {"id", "w1"},
      {"name", "入库监视"},
      {"path", PathToUtf8(inbox)},
      {"task_id", "t1"},
      {"debounce_ms", 0},
      {"event_kinds", json::array({"added"})},
      {"self_write_grace_ms", 2000}}});
  valid["webhooks"] = json::array({json{
      {"id", "h1"},
      {"url", "http://127.0.0.1:9/hook"},
      {"events", json::array({"task.fired"})},
      {"secret", "top-secret"},
      {"max_retries", 0}}});
  REQUIRE(runtime.SaveConfig(valid, code, message));
  CHECK(std::filesystem::exists(temp.path / L"data" / L"automation.json"));
  CHECK(runtime.Config()["tasks"].size() == 1);
  CHECK(runtime.Config()["webhooks"][0]["secret"] == "top-secret");
  // Status never exposes webhook secrets.
  const json status = runtime.Status();
  CHECK(status["webhooks"][0]["has_secret"].get<bool>());
  CHECK_FALSE(status["webhooks"][0].contains("secret"));
  CHECK(status["running"].get<bool>() == false);
  CHECK(status["tasks"][0]["id"] == "t1");

  // The saved file round-trips through a new runtime instance.
  AutomationRuntime reloaded(temp.path / L"data", fake.Make());
  REQUIRE(reloaded.Load(code, message));
  CHECK(reloaded.Config()["tasks"].size() == 1);
  CHECK(reloaded.Config()["watches"].size() == 1);
  CHECK(reloaded.Config()["webhooks"].size() == 1);
  CHECK(reloaded.Config()["tick_interval_ms"] == 100);
}

TEST_CASE("broken automation.json is reported and never overwritten by start") {
  TempDirectory temp;
  const std::filesystem::path dataDir = temp.path / L"data";
  std::filesystem::create_directories(dataDir);
  const std::filesystem::path configPath = dataDir / L"automation.json";
  const std::string broken =
      R"({"enabled":true,"tasks":[{"id":"t1","paths":["C:\\data\\a.txt"],"schedule":{"kind":"cron","cron":"bad cron"}}]})";
  {
    std::ofstream output(configPath, std::ios::binary);
    output << broken;
  }
  FakeBackend fake;
  AutomationRuntime runtime(dataDir, fake.Make());
  std::string code;
  std::string message;
  CHECK_FALSE(runtime.Load(code, message));
  CHECK(code == "invalid_cron");
  CHECK_FALSE(runtime.load_error().empty());
  CHECK_FALSE(runtime.config_loaded());
  const json status = runtime.Status();
  CHECK(status["running"].get<bool>() == false);
  CHECK_FALSE(status["last_error"].get<std::string>().empty());
  // Starting must refuse and must not clobber the broken config with an empty
  // one, so the user's file stays available for repair.
  CHECK_FALSE(runtime.Start(code, message));
  CHECK(code == "config_invalid");
  CHECK(runtime.running() == false);
  {
    std::ifstream input(configPath, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    CHECK(content == broken);
  }
  // A valid config replaces it and clears the load error.
  const std::filesystem::path inbox = temp.path / L"fixed";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-fixed.txt");
  json fixed;
  fixed["enabled"] = false;
  fixed["tasks"] = json::array({BaseTask("t1", PathToUtf8(file), "f-")});
  REQUIRE(runtime.SaveConfig(fixed, code, message));
  CHECK(runtime.load_error().empty());
  CHECK(runtime.config_loaded());
  REQUIRE(runtime.Start(code, message));
  CHECK(runtime.running());
  REQUIRE(runtime.Stop(code, message));
}

TEST_CASE("scheduled task fires on interval and honours missed policies") {
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"sched";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-sched.txt");

  FakeBackend fake;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  json config;
  config["enabled"] = false;
  config["tick_interval_ms"] = 50;
  json task = BaseTask("t1", PathToUtf8(file), "sched-");
  task["schedule"] = json{{"kind", "interval"}, {"interval_seconds", 60}};
  config["tasks"] = json::array({task});
  REQUIRE(runtime.SaveConfig(config, code, message));

  const TimePoint t0 = FromEpochSeconds(1700000000);
  // First tick only initializes next_run.
  runtime.TickOnce(t0);
  CHECK(fake.RequestCount() == 0);
  runtime.TickOnce(t0 + std::chrono::seconds(59));
  CHECK(fake.RequestCount() == 0);
  // Due at t0 + 60.
  runtime.TickOnce(t0 + std::chrono::seconds(60));
  REQUIRE(fake.RequestCount() == 1);
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    const AutomationJobRequest& request = fake.requests[0];
    CHECK(request.task_id == "t1");
    CHECK(request.trigger == "schedule");
    CHECK(request.origin == "task:t1");
    CHECK(request.paths.size() == 1);
    CHECK(request.paths[0] == PathToUtf8(file));
    CHECK(request.idempotency_key == "task:t1:1700000060");
    CHECK(request.rules[0]["type"] == "add_prefix");
  }
  // The same tick time must not fire twice.
  runtime.TickOnce(t0 + std::chrono::seconds(60));
  CHECK(fake.RequestCount() == 1);

  json events = runtime.Events(50);
  CHECK(HasEvent(events, "task.fired"));
  CHECK(HasEvent(events, "task.succeeded"));
  const json fired = FindEvent(events, "task.fired");
  REQUIRE(fired.is_object());
  CHECK(fired["task_id"] == "t1");
  CHECK(fired["job_id"] == "job1");
  CHECK(fired["data"]["trigger"] == "schedule");

  // Persisted next_run is visible in the config/status.
  const json configAfter = runtime.Config();
  CHECK(configAfter["tasks"][0].contains("next_run"));
  CHECK(configAfter["tasks"][0]["next_run"].get<std::int64_t>() ==
        1700000120);

  // Jump far past the next occurrence (t0 + 120) with skip policy.
  runtime.TickOnce(t0 + std::chrono::seconds(60 + 3600 + 10));
  CHECK(fake.RequestCount() == 1);
  events = runtime.Events(50);
  const json skipped = FindEvent(events, "task.skipped");
  REQUIRE(skipped.is_object());
  CHECK(skipped["data"]["skipped_occurrences"].get<int>() == 60);
  CHECK(runtime.Status()["stats"]["tasks_skipped"].get<int>() == 1);

  // Switch to misfire_once: the next missed occurrence fires exactly once.
  json updated = runtime.Config();
  updated["tasks"][0]["missed_policy"] = "misfire_once";
  REQUIRE(runtime.SaveConfig(updated, code, message));
  // next_run was preserved by the hot reload (t0 + 3720).
  CHECK(runtime.Config()["tasks"][0]["next_run"].get<std::int64_t>() ==
        1700003720);
  runtime.TickOnce(t0 + std::chrono::seconds(3720 + 1000));
  REQUIRE(fake.RequestCount() == 2);
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    CHECK(fake.requests[1].trigger == "missed");
    CHECK(fake.requests[1].idempotency_key == "task:t1:1700003720");
  }
  events = runtime.Events(50);
  CHECK(HasEvent(events, "task.missed"));
  CHECK(runtime.Status()["stats"]["tasks_missed"].get<int>() == 1);
}

TEST_CASE("directory watch triggers on added files and ignores its own writes") {
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"watch-inbox";
  std::filesystem::create_directories(inbox);

  FakeBackend fake;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  json config;
  config["enabled"] = false;
  config["tick_interval_ms"] = 50;
  config["watches"] = json::array({json{
      {"id", "w1"},
      {"name", "入库目录"},
      {"path", PathToUtf8(inbox)},
      {"debounce_ms", 0},
      {"recursive", false},
      {"event_kinds", json::array({"added", "modified"})},
      {"rules_json",
       json::array({json{{"type", "add_prefix"}, {"text", "pre-"}}})},
      {"self_write_grace_ms", 5000}}});
  REQUIRE(runtime.SaveConfig(config, code, message));

  const TimePoint t0 = FromEpochSeconds(1700001000);
  runtime.TickOnce(t0);  // baseline
  CHECK(fake.RequestCount() == 0);

  const auto added = WriteFile(inbox, L"a.txt", "A");
  runtime.TickOnce(t0 + std::chrono::milliseconds(100));
  REQUIRE(fake.RequestCount() == 1);
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    const AutomationJobRequest& request = fake.requests[0];
    CHECK(request.origin == "watch:w1");
    CHECK(request.watch_id == "w1");
    CHECK(request.trigger == "watch");
    CHECK(request.paths.size() == 1);
    CHECK(request.paths[0] == PathToUtf8(added));
    CHECK(request.rules[0]["type"] == "add_prefix");
    CHECK(request.idempotency_key.rfind("watch:w1:", 0) == 0);
  }
  json events = runtime.Events(50);
  CHECK(HasEvent(events, "watch.triggered"));
  CHECK(HasEvent(events, "job.succeeded"));

  // Simulate the rename performed by the triggered job: the target appears and
  // the source disappears. Both must be ignored (no self-trigger loop).
  std::filesystem::remove(added);
  const auto target = WriteFile(inbox, L"pre-a.txt", "A");
  runtime.TickOnce(t0 + std::chrono::milliseconds(300));
  CHECK(fake.RequestCount() == 1);
  // After the grace window the baseline already contains the target, so still
  // nothing fires.
  runtime.TickOnce(t0 + std::chrono::milliseconds(6000));
  CHECK(fake.RequestCount() == 1);
  CHECK(std::filesystem::exists(target));

  // A genuinely new file triggers again.
  WriteFile(inbox, L"b.txt", "B");
  runtime.TickOnce(t0 + std::chrono::milliseconds(6100));
  CHECK(fake.RequestCount() == 2);

  // Pause suppresses events; resume re-baselines silently.
  REQUIRE(runtime.PauseWatch("w1", code, message));
  CHECK(runtime.Status()["watches"][0]["paused"].get<bool>());
  WriteFile(inbox, L"c.txt", "C");
  runtime.TickOnce(t0 + std::chrono::milliseconds(6200));
  CHECK(fake.RequestCount() == 2);
  REQUIRE(runtime.ResumeWatch("w1", code, message));
  runtime.TickOnce(t0 + std::chrono::milliseconds(6300));
  CHECK(fake.RequestCount() == 2);
  WriteFile(inbox, L"d.txt", "D");
  runtime.TickOnce(t0 + std::chrono::milliseconds(6400));
  CHECK(fake.RequestCount() == 3);
  CHECK_FALSE(runtime.PauseWatch("missing-watch", code, message));
  CHECK(code == "watch_not_found");
}

TEST_CASE("watch linked to a task uses the task rules and event paths") {
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"linked-inbox";
  std::filesystem::create_directories(inbox);
  const auto existing = WriteFile(inbox, L"001-existing.txt", "E");

  FakeBackend fake;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  json config;
  config["enabled"] = false;
  config["tasks"] = json::array({json{
      {"id", "t1"},
      {"name", "去前缀"},
      {"paths", json::array({PathToUtf8(inbox)})},
      {"rules_json",
       json::array({json{{"type", "strip_prefix"},
                         {"pattern", "^[0-9]+[-_ ]+"}}})},
      {"schedule", json{{"kind", "interval"}, {"interval_seconds", 3600}}},
      {"enabled", true}}});
  config["watches"] = json::array({json{
      {"id", "w1"},
      {"path", PathToUtf8(inbox)},
      {"task_id", "t1"},
      {"debounce_ms", 0},
      {"event_kinds", json::array({"added"})}}});
  REQUIRE(runtime.SaveConfig(config, code, message));

  const TimePoint t0 = FromEpochSeconds(1700002000);
  runtime.TickOnce(t0);
  const auto added = WriteFile(inbox, L"002-new.txt", "N");
  runtime.TickOnce(t0 + std::chrono::milliseconds(100));
  REQUIRE(fake.RequestCount() == 1);
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    const AutomationJobRequest& request = fake.requests[0];
    CHECK(request.task_id == "t1");
    CHECK(request.watch_id == "w1");
    CHECK(request.paths.size() == 1);
    CHECK(request.paths[0] == PathToUtf8(added));
    CHECK(request.rules[0]["type"] == "strip_prefix");
  }
  // The existing file is not part of the event paths.
  CHECK(std::filesystem::exists(existing));
}

TEST_CASE("background thread runs due tasks and stops cleanly") {
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"thread-inbox";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-thread.txt");

  FakeBackend fake;
  fake.immediateTerminal = false;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  json config;
  config["enabled"] = true;
  config["tick_interval_ms"] = 50;
  config["tasks"] = json::array({json{
      {"id", "t1"},
      {"name", "每秒任务"},
      {"paths", json::array({PathToUtf8(file)})},
      {"rules_json", json::array({json{{"type", "add_prefix"}, {"text", "t-"}}})},
      {"schedule", json{{"kind", "interval"}, {"interval_seconds", 1}}},
      {"enabled", true}}});
  REQUIRE(runtime.SaveConfig(config, code, message));
  CHECK(runtime.running());
  CHECK(WaitFor([&] { return fake.RequestCount() >= 1; }, 6000));
  CHECK(runtime.Status()["running"].get<bool>());
  CHECK(runtime.Status()["tick_count"].get<int>() >= 1);

  // The job is still tracked until the backend reports a terminal state.
  CHECK(WaitFor(
      [&] {
        return runtime.Status()["tracked_jobs"].size() == 1;
      },
      3000));
  std::string jobId;
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    jobId = fake.requests[0].task_id.empty() ? std::string() : "job1";
  }
  fake.Finish(jobId);
  CHECK(WaitFor(
      [&] {
        return runtime.Status()["tracked_jobs"].empty() &&
               HasEvent(runtime.Events(50), "task.succeeded");
      },
      3000));

  REQUIRE(runtime.Stop(code, message));
  CHECK_FALSE(runtime.running());
  CHECK_FALSE(runtime.Status()["running"].get<bool>());
  const std::size_t countAfterStop = fake.RequestCount();
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  CHECK(fake.RequestCount() == countAfterStop);
  CHECK(runtime.Status()["stats"]["tasks_fired"].get<int>() >= 1);
  CHECK(HasEvent(runtime.Events(50), "runtime.started"));
  CHECK(HasEvent(runtime.Events(50), "runtime.stopped"));

  // Restarting continues from the persisted next_run.
  REQUIRE(runtime.Start(code, message));
  CHECK(runtime.running());
  CHECK(WaitFor([&] { return fake.RequestCount() > countAfterStop; }, 6000));
  REQUIRE(runtime.Stop(code, message));
}

TEST_CASE("webhook deliveries are signed and retried on failure") {
#ifdef _WIN32
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"hook-inbox";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-hook.txt");

  std::mutex serverMutex;
  std::condition_variable serverCv;
  std::vector<httplib::Request> received;
  int flakyCount = 0;
  httplib::Server server;
  server.Post("/hook", [&](const httplib::Request& request,
                           httplib::Response& response) {
    {
      std::lock_guard<std::mutex> lock(serverMutex);
      received.push_back(request);
    }
    serverCv.notify_all();
    response.set_content("{\"ok\":true}", "application/json");
  });
  server.Post("/flaky", [&](const httplib::Request& request,
                            httplib::Response& response) {
    {
      std::lock_guard<std::mutex> lock(serverMutex);
      received.push_back(request);
      ++flakyCount;
    }
    serverCv.notify_all();
    response.status = flakyCount == 1 ? 500 : 200;
    response.set_content("{}", "application/json");
  });
  const int port = server.bind_to_any_port("127.0.0.1");
  REQUIRE(port > 0);
  std::thread serverThread([&] { server.listen_after_bind(); });

  FakeBackend fake;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
  json config;
  config["enabled"] = false;
  config["tick_interval_ms"] = 50;
  config["tasks"] = json::array({BaseTask("t1", PathToUtf8(file), "hook-")});
  config["webhooks"] = json::array(
      {json{{"id", "h1"},
            {"url", baseUrl + "/hook"},
            {"events", json::array({"task.fired"})},
            {"secret", "s3cret"},
            {"timeout_ms", 3000},
            {"max_retries", 0}},
       json{{"id", "h2"},
            {"url", baseUrl + "/flaky"},
            {"events", json::array({"task.fired"})},
            {"timeout_ms", 3000},
            {"max_retries", 1},
            {"retry_delay_ms", 10}}});
  REQUIRE(runtime.SaveConfig(config, code, message));

  const TimePoint t0 = FromEpochSeconds(1700003000);
  runtime.TickOnce(t0);
  runtime.TickOnce(t0 + std::chrono::seconds(3600));
  REQUIRE(fake.RequestCount() == 1);

  CHECK(WaitFor(
      [&] {
        std::lock_guard<std::mutex> lock(serverMutex);
        return received.size() >= 3;
      },
      5000));
  // Give a possible extra delivery a moment to show up, then stop the server
  // and join before inspecting (so a failed REQUIRE cannot leave a joinable
  // thread behind).
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  server.stop();
  if (serverThread.joinable()) {
    serverThread.join();
  }
  {
    std::lock_guard<std::mutex> lock(serverMutex);
    CHECK(received.size() == 3);
    int hookHits = 0;
    int flakyHits = 0;
    for (const httplib::Request& request : received) {
      if (request.path == "/hook") {
        ++hookHits;
        CHECK(request.get_header_value("X-RH-Event") == "task.fired");
        CHECK(request.get_header_value("X-RH-Delivery").rfind("evt-", 0) == 0);
        const std::string timestamp =
            request.get_header_value("X-RH-Timestamp");
        CHECK_FALSE(timestamp.empty());
        const json payload = json::parse(request.body, nullptr, false);
        REQUIRE(payload.is_object());
        CHECK(payload["event"] == "task.fired");
        CHECK(payload["data"]["task_id"] == "t1");
        CHECK(payload["data"]["job_id"] == "job1");
        const std::string expected =
            "sha256=" + HmacSha256Hex("s3cret", timestamp + "." + request.body);
        CHECK(request.get_header_value("X-RH-Signature") == expected);
      } else if (request.path == "/flaky") {
        ++flakyHits;
        CHECK(request.get_header_value("X-RH-Event") == "task.fired");
        CHECK_FALSE(request.has_header("X-RH-Signature"));
      }
    }
    CHECK(hookHits == 1);
    CHECK(flakyHits == 2);
  }
  const json status = runtime.Status();
  CHECK(status["webhooks"][0]["sent"].get<int>() == 1);
  CHECK(status["webhooks"][0]["failed"].get<int>() == 0);
  CHECK(status["webhooks"][1]["sent"].get<int>() == 1);
  CHECK(status["webhooks"][1]["failed"].get<int>() == 0);
  CHECK(status["stats"]["webhook_sent"].get<int>() == 2);
  CHECK(status["stats"]["webhook_failed"].get<int>() == 0);
#endif
}

TEST_CASE("RunNow triggers a task immediately and reports the job") {
  TempDirectory temp;
  const std::filesystem::path inbox = temp.path / L"manual-inbox";
  std::filesystem::create_directories(inbox);
  const auto file = WriteFile(inbox, L"001-manual.txt");

  FakeBackend fake;
  fake.immediateTerminal = true;
  AutomationRuntime runtime(temp.path / L"data", fake.Make());
  std::string code;
  std::string message;
  REQUIRE(runtime.Load(code, message));
  json config;
  config["enabled"] = false;
  config["tasks"] = json::array({BaseTask("t1", PathToUtf8(file), "manual-")});
  REQUIRE(runtime.SaveConfig(config, code, message));

  int status = 200;
  const json result = runtime.RunNow("t1", 1000, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(result["ok"].get<bool>());
  CHECK(result["data"]["triggered"].get<bool>());
  CHECK(result["data"]["task_id"] == "t1");
  CHECK(result["data"]["job_id"] == "job1");
  CHECK(result["data"]["state"] == "succeeded");
  CHECK(result["data"]["completed"].get<bool>());
  CHECK(fake.RequestCount() == 1);
  {
    std::lock_guard<std::mutex> lock(fake.mutex);
    CHECK(fake.requests[0].trigger == "manual");
    CHECK(fake.requests[0].idempotency_key.rfind("manual:t1:", 0) == 0);
  }
  json events = runtime.Events(50);
  CHECK(HasEvent(events, "task.fired"));
  CHECK(HasEvent(events, "task.succeeded"));
  const json fired = FindEvent(events, "task.fired");
  REQUIRE(fired.is_object());
  CHECK(fired["data"]["trigger"] == "manual");

  const json missing = runtime.RunNow("missing", 100, status, code, message);
  CHECK(status == 404);
  CHECK(missing["code"] == "task_not_found");
  CHECK(code == "task_not_found");
}

TEST_CASE("automation runtime works end-to-end through the local hub") {
  TempDirectory temp;
  const std::filesystem::path dataDir = temp.path / L"data";
  const std::filesystem::path inbox = temp.path / L"e2e-inbox";
  const std::filesystem::path inbox2 = temp.path / L"e2e-inbox2";
  const std::filesystem::path manualDir = temp.path / L"e2e-manual";
  std::filesystem::create_directories(dataDir);
  std::filesystem::create_directories(inbox);
  std::filesystem::create_directories(inbox2);
  std::filesystem::create_directories(manualDir);
  const auto manualFile = WriteFile(manualDir, L"manual.txt", "M");

  json config;
  config["version"] = 1;
  config["enabled"] = true;
  config["tick_interval_ms"] = 100;
  config["tasks"] = json::array(
      {json{{"id", "t1"},
            {"name", "入库去前缀"},
            {"paths", json::array({PathToUtf8(inbox)})},
            {"rules_json",
             json::array({json{{"type", "strip_prefix"},
                               {"pattern", "^[0-9]+[-_ ]+"}}})},
            {"schedule", json{{"kind", "interval"}, {"interval_seconds", 3600}}},
            {"enabled", true}},
       json{{"id", "t2"},
            {"name", "手动任务"},
            {"paths", json::array({PathToUtf8(manualFile)})},
            {"rules_json",
             json::array({json{{"type", "add_prefix"}, {"text", "m-"}}})},
            {"schedule", json{{"kind", "interval"}, {"interval_seconds", 3600}}},
            {"enabled", true}}});
  config["watches"] = json::array({json{
      {"id", "w1"},
      {"name", "入库监视"},
      {"path", PathToUtf8(inbox)},
      {"task_id", "t1"},
      {"debounce_ms", 0},
      {"event_kinds", json::array({"added"})},
      {"self_write_grace_ms", 4000}}});
  {
    std::ofstream output(dataDir / L"automation.json", std::ios::binary);
    output << config.dump(2);
  }

  LocalHub hub(PathToUtf8(dataDir));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  // main.cpp-equivalent auto start: enabled=true in automation.json.
  const json initialStatus = hub.AutomationStatus();
  REQUIRE(initialStatus["ok"].get<bool>());
  CHECK(initialStatus["data"]["running"].get<bool>());
  CHECK(initialStatus["data"]["config_loaded"].get<bool>());
  CHECK(WaitFor(
      [&] {
        return hub.AutomationStatus()["data"]["tick_count"].get<int>() >= 1;
      },
      5000));

  // 1. Directory watch triggers the linked task: 001-report.txt -> report.txt.
  const auto incoming = WriteFile(inbox, L"001-report.txt", "R");
  CHECK(WaitFor(
      [&] { return std::filesystem::exists(inbox / L"report.txt"); }, 8000));
  CHECK_FALSE(std::filesystem::exists(incoming));
  CHECK(WaitFor(
      [&] {
        int listStatus = 200;
        std::string listCode;
        std::string listMessage;
        const json jobs = hub.Jobs(50, listStatus, listCode, listMessage);
        return listStatus == 200 && jobs["data"]["jobs"].size() >= 1;
      },
      4000));
  {
    int status = 200;
    const json jobs = hub.Jobs(50, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(jobs["data"]["jobs"].size() == 1);
    // A watch-triggered task job records the watch as its origin and the
    // linked task in task_id (visible in the automation events / job detail).
    CHECK(jobs["data"]["jobs"][0]["origin"] == "watch:w1");
    CHECK(jobs["data"]["jobs"][0]["state"] == "succeeded");
  }
  // No self-trigger loop: after the rename settles only one job exists.
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  {
    int status = 200;
    const json jobs = hub.Jobs(50, status, code, message);
    CHECK(jobs["data"]["jobs"].size() == 1);
  }
  CHECK(std::filesystem::exists(inbox / L"report.txt"));
  CHECK_FALSE(std::filesystem::exists(inbox / L"t1-report.txt"));

  // 2. Manual trigger through the Hub API (POST /automation/run equivalent).
  int status = 200;
  const json manual = hub.AutomationRun(json{{"task_id", "t2"}, {"wait_ms", 10000}},
                                        status, code, message);
  REQUIRE(status == 200);
  REQUIRE(manual["ok"].get<bool>());
  CHECK(manual["data"]["task_id"] == "t2");
  CHECK(manual["data"]["completed"].get<bool>());
  CHECK(manual["data"]["state"] == "succeeded");
  CHECK(std::filesystem::exists(manualDir / L"m-manual.txt"));
  CHECK_FALSE(std::filesystem::exists(manualFile));

  // 3. Hot reload: add a second watch while running.
  json updated = hub.AutomationConfig()["data"];
  updated["watches"].push_back(json{
      {"id", "w2"},
      {"name", "第二监视"},
      {"path", PathToUtf8(inbox2)},
      {"task_id", "t1"},
      {"debounce_ms", 0},
      {"event_kinds", json::array({"added"})},
      {"self_write_grace_ms", 4000}});
  const json saved =
      hub.AutomationSaveConfig(updated, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(saved["ok"].get<bool>());
  CHECK(saved["data"]["saved"].get<bool>());
  CHECK(saved["data"]["status"]["running"].get<bool>());
  CHECK(saved["data"]["status"]["watches"].size() == 2);
  // New watch starts with a baseline; wait for a tick, then drop a file.
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  WriteFile(inbox2, L"003-second.txt", "S");
  CHECK(WaitFor(
      [&] { return std::filesystem::exists(inbox2 / L"second.txt"); }, 8000));

  // Invalid config is rejected without disturbing the running runtime.
  json bad = updated;
  bad["tasks"][0]["schedule"] = json{{"kind", "cron"}, {"cron", "bad cron"}};
  const json rejected = hub.AutomationSaveConfig(bad, status, code, message);
  CHECK(status == 422);
  CHECK_FALSE(rejected["ok"].get<bool>());
  CHECK(hub.AutomationStatus()["data"]["running"].get<bool>());

  // 4. Watch pause: changes while paused do not trigger; resume catches new
  //    files after a silent re-baseline.
  const json paused = hub.AutomationWatchControl("w1", true, status, code, message);
  REQUIRE(status == 200);
  CHECK(paused["ok"].get<bool>());
  WriteFile(inbox, L"005-while-paused.txt", "P");
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  CHECK(std::filesystem::exists(inbox / L"005-while-paused.txt"));
  const json resumed = hub.AutomationWatchControl("w1", false, status, code, message);
  REQUIRE(status == 200);
  CHECK(resumed["ok"].get<bool>());
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  WriteFile(inbox, L"006-after-resume.txt", "Q");
  CHECK(WaitFor(
      [&] { return std::filesystem::exists(inbox / L"after-resume.txt"); },
      8000));

  // 5. Stop: files added while stopped are not processed until restart, then
  //    the watch catches up from its persisted baseline.
  const json stopped = hub.AutomationStop(status, code, message);
  REQUIRE(status == 200);
  CHECK(stopped["ok"].get<bool>());
  CHECK_FALSE(stopped["data"]["running"].get<bool>());
  WriteFile(inbox, L"007-while-stopped.txt", "W");
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  CHECK(std::filesystem::exists(inbox / L"007-while-stopped.txt"));
  const json restarted = hub.AutomationStart(status, code, message);
  REQUIRE(status == 200);
  CHECK(restarted["data"]["running"].get<bool>());
  CHECK(WaitFor(
      [&] { return std::filesystem::exists(inbox / L"while-stopped.txt"); },
      8000));

  // Events and persisted files are available.
  const json events = hub.AutomationEvents(50, status, code, message);
  REQUIRE(status == 200);
  CHECK(HasEvent(events["data"]["events"], "watch.triggered"));
  CHECK(HasEvent(events["data"]["events"], "task.fired"));
  CHECK(HasEvent(events["data"]["events"], "task.succeeded"));
  CHECK(HasEvent(events["data"]["events"], "watch.paused"));
  CHECK(HasEvent(events["data"]["events"], "watch.resumed"));
  CHECK(HasEvent(events["data"]["events"], "runtime.stopped"));
  CHECK(HasEvent(events["data"]["events"], "runtime.started"));
  CHECK(std::filesystem::exists(dataDir / L"automation-state.json"));
  const json persisted = ReadJsonFile(dataDir / L"automation.json");
  REQUIRE(persisted.is_object());
  CHECK(persisted["enabled"].get<bool>());
  CHECK(persisted["watches"].size() == 2);

  // Stop cleanly before the hub is destroyed.
  hub.AutomationStop(status, code, message);
  CHECK_FALSE(hub.AutomationStatus()["data"]["running"].get<bool>());
}
