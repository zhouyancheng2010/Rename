// Round-3 safety / filesystem / OPS edge-case regression suite.
//
// Covers:
//   SAFE-002  swap-name and chained renames under fail/skip/suffix/replace
//   SAFE-003  backup failure, rollback, undo backup-missing / target-occupied
//   SAFE-004  external rename / delete / modify / lock / occupancy before undo
//   SAFE-007  real SMB/UNC share (env RH_TEST_SMB_UNC), Unicode, long paths,
//             case-only renames and conflict policies over SMB
//   SAFE-008  concurrent apply from two hubs / two processes and preview
//             during an in-flight delayed job
//   OPS-002   nested folder + child execution order, case-only folder rename
//   OPS-003   cross-volume move C: <-> D: (copy-then-remove, replace backup,
//             read-only source, denied target, rollback, undo)
//   OPS-004   copy verify_hash mismatch injection (RH_TEST_COPY_CORRUPT)
//
// Test-only hooks used here (all default off, documented for operators):
//   RH_TEST_ITEM_DELAY_MS      existing pacing hook (local_hub.cpp)
//   RH_TEST_COPY_CORRUPT=1     corrupt the freshly copied file before hashing
//   RH_TEST_UNDO_OCCUPY_TARGET=1  occupy the target path while a replace
//                              backup is being restored during undo
//   RH_TEST_SMB_UNC            UNC root of a temporary local SMB share set up
//                              by scripts/test-safety-v3-smb.ps1
//
// All filesystem work happens under the system temp directory or a second
// fixed volume discovered at runtime; the H: benchmark volume is never
// touched. No production data directory is used.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

namespace {

using json = nlohmann::json;
using namespace rh;

// ---------------------------------------------------------------------------
// Low-level helpers (mirroring test_safety.cpp conventions)
// ---------------------------------------------------------------------------

bool CreateDirectoryAt(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  if (CreateDirectoryW(extended.c_str(), nullptr)) {
    return true;
  }
  return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool EnsureDirectory(const FsPath& path) {
  if (IsDirectory(path)) {
    return true;
  }
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  return IsDirectory(path);
}

bool WriteFileAt(const FsPath& path, const std::string& content) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle = CreateFileW(extended.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD written = 0;
  const bool ok =
      content.empty() ||
      (WriteFile(handle, content.data(), static_cast<DWORD>(content.size()),
                 &written, nullptr) &&
       written == content.size());
  CloseHandle(handle);
  return ok;
}

std::string ReadFileAt(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle = CreateFileW(extended.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return {};
  }
  std::string content;
  char buffer[4096];
  DWORD read = 0;
  while (ReadFile(handle, buffer, static_cast<DWORD>(sizeof(buffer)), &read,
                  nullptr) &&
         read > 0) {
    content.append(buffer, read);
  }
  CloseHandle(handle);
  return content;
}

std::wstring ActualName(const FsPath& path) {
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(ToExtendedPath(path).native().c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    return {};
  }
  FindClose(find);
  return std::wstring(data.cFileName);
}

DWORD AttributesOf(const FsPath& path) {
  return GetFileAttributesW(ToExtendedPath(path).native().c_str());
}

bool SetAttributesOf(const FsPath& path, DWORD attributes) {
  return SetFileAttributesW(ToExtendedPath(path).native().c_str(),
                            attributes) != 0;
}

bool ParseRules(const char* text, RuleSet& rules) {
  std::string code;
  std::string message;
  return ParseRuleSet(json::parse(text), rules, code, message);
}

int CountFilesUnder(const FsPath& root) {
  int count = 0;
  std::error_code ec;
  if (!std::filesystem::exists(root, ec)) {
    return 0;
  }
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(root, ec)) {
    if (ec) {
      break;
    }
    if (entry.is_regular_file(ec)) {
      ++count;
    }
  }
  return count;
}

// Temp directory under the system temp directory or a caller-chosen root.
struct TempDirectory {
  FsPath path;

  explicit TempDirectory(const FsPath& parent = FsPath()) {
    const FsPath base =
        parent.empty() ? std::filesystem::temp_directory_path() : parent;
    path = base / Utf8ToPath("renamehub-v3-" + GenerateRandomHex(8));
    EnsureDirectory(path);
  }

  ~TempDirectory() {
    std::string code;
    std::string message;
    if (!RemovePath(path, code, message)) {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  }
};

// Removes a directory tree (best effort) even when an assertion throws.
struct ScopedRemove {
  FsPath path;
  explicit ScopedRemove(const FsPath& value) : path(value) {}
  ~ScopedRemove() {
    std::string code;
    std::string message;
    if (!RemovePath(path, code, message)) {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  }
};

// Test-only environment variable with automatic restore.
struct ScopedEnv {
  std::wstring name;
  bool had_previous = false;
  std::wstring previous;

  ScopedEnv(const wchar_t* variable, const wchar_t* value) : name(variable) {
    wchar_t buffer[4096] = {};
    const DWORD length =
        GetEnvironmentVariableW(variable, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length > 0 && length < std::size(buffer)) {
      had_previous = true;
      previous.assign(buffer, length);
    }
    _wputenv_s(variable, value);
  }

  ~ScopedEnv() {
    _wputenv_s(name.c_str(), had_previous ? previous.c_str() : L"");
  }
};

// Holds an open handle without FILE_SHARE_DELETE so rename/delete of the file
// fails with a sharing violation, like a file open in another application.
struct LockedFile {
  HANDLE handle = INVALID_HANDLE_VALUE;

  explicit LockedFile(const FsPath& path) {
    handle = CreateFileW(ToExtendedPath(path).native().c_str(), GENERIC_READ,
                         FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  }

  ~LockedFile() {
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }

  bool ok() const { return handle != INVALID_HANDLE_VALUE; }
};

// icacls-based deny ACE injection (equivalent to `icacls <path> /deny ...`).
// The ACE is granted to Everyone (*S-1-1-0) and removed by ~AclDenyGuard.
bool DenyAcl(const FsPath& path, const wchar_t* rights) {
  const std::wstring command = L"icacls \"" + ToExtendedPath(path).native() +
                               L"\" /deny *S-1-1-0:(" + rights +
                               L") >nul 2>&1";
  return _wsystem(command.c_str()) == 0;
}

bool RemoveDenyAcl(const FsPath& path) {
  const std::wstring command = L"icacls \"" + ToExtendedPath(path).native() +
                               L"\" /remove:d *S-1-1-0 >nul 2>&1";
  return _wsystem(command.c_str()) == 0;
}

struct AclDenyGuard {
  FsPath path;
  bool active = false;

  AclDenyGuard(const FsPath& target, const wchar_t* rights) : path(target) {
    active = DenyAcl(path, rights);
  }

  ~AclDenyGuard() {
    if (active) {
      RemoveDenyAcl(path);
    }
  }

  bool ok() const { return active; }
};

// ---------------------------------------------------------------------------
// Job / request helpers
// ---------------------------------------------------------------------------

json MakeRequest(const std::vector<std::string>& paths, const char* rulesJson,
                 const char* kind = "file") {
  json request;
  request["paths"] = paths;
  request["rules"] = json::parse(rulesJson);
  request["kind"] = kind;
  return request;
}

std::string Field(const json& object, const char* key) {
  if (!object.is_object() || !object.contains(key)) {
    return {};
  }
  const auto& value = object[key];
  return value.is_string() ? value.get<std::string>() : std::string();
}

// Finds a plan/job item by its source path (order independent).
json FindItem(const json& response, const std::string& source) {
  if (!response.is_object() || !response.contains("data")) {
    return {};
  }
  const auto& data = response["data"];
  if (!data.is_object() || !data.contains("items") ||
      !data["items"].is_array()) {
    return {};
  }
  for (const auto& item : data["items"]) {
    if (item.is_object() && Field(item, "source") == source) {
      return item;
    }
  }
  return {};
}

// Position of an item (by source) inside data.items; -1 when absent.
int ItemPosition(const json& response, const std::string& source) {
  if (!response.is_object() || !response.contains("data")) {
    return -1;
  }
  const auto& data = response["data"];
  if (!data.is_object() || !data.contains("items") ||
      !data["items"].is_array()) {
    return -1;
  }
  int position = 0;
  for (const auto& item : data["items"]) {
    if (item.is_object() && Field(item, "source") == source) {
      return position;
    }
    ++position;
  }
  return -1;
}

json WaitForJob(LocalHub& hub, const std::string& job_id,
                int timeout_ms = 30000) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  json last;
  while (std::chrono::steady_clock::now() < deadline) {
    int status = 200;
    std::string code;
    std::string message;
    last = hub.Job(job_id, status, code, message);
    if (last.is_object() && last.value("ok", false) &&
        last.contains("data") && last["data"].is_object()) {
      const std::string state = Field(last["data"], "state");
      if (state != "running" && state != "paused" && state != "cancelling") {
        return last;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }
  return last;
}

bool ParseJsonFromOutput(const std::string& text, json& out) {
  auto parsed = json::parse(text, nullptr, false);
  if (!parsed.is_discarded() && parsed.is_object()) {
    out = std::move(parsed);
    return true;
  }
  const std::size_t start = text.find('{');
  if (start == std::string::npos) {
    return false;
  }
  const std::size_t end = text.rfind('}');
  if (end == std::string::npos || end <= start) {
    return false;
  }
  parsed = json::parse(text.substr(start, end - start + 1), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  out = std::move(parsed);
  return true;
}

std::wstring QuoteArg(const std::wstring& value) {
  if (value.find_first_of(L" \t\"") == std::wstring::npos) {
    return value;
  }
  std::wstring quoted = L"\"";
  for (const wchar_t ch : value) {
    if (ch == L'"') {
      quoted += L"\\\"";
    } else {
      quoted += ch;
    }
  }
  quoted += L"\"";
  return quoted;
}

struct ProcessHandle {
  PROCESS_INFORMATION info{};
  bool launched = false;
  FsPath output_path;
};

// Launches a child process with stdout+stderr redirected to output_path.
bool SpawnProcess(const FsPath& exe, const std::wstring& args,
                  const FsPath& output_path, ProcessHandle& out) {
  out = ProcessHandle{};
  out.output_path = output_path;
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  HANDLE output = CreateFileW(
      ToExtendedPath(output_path).native().c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (output == INVALID_HANDLE_VALUE) {
    return false;
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = output;
  startup.hStdError = output;
  startup.hStdInput = nullptr;
  const std::wstring command = L"\"" + exe.native() + L"\" " + args;
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  const BOOL ok = CreateProcessW(exe.native().c_str(), mutable_command.data(),
                                 nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                 nullptr, nullptr, &startup, &out.info);
  CloseHandle(output);
  out.launched = ok != FALSE;
  return out.launched;
}

struct ProcessResult {
  bool launched = false;
  DWORD exit_code = 0xFFFFFFFF;
  std::string output;
};

ProcessResult WaitProcess(ProcessHandle& handle, int timeout_ms = 90000) {
  ProcessResult result;
  if (!handle.launched) {
    return result;
  }
  result.launched = true;
  WaitForSingleObject(handle.info.hProcess, static_cast<DWORD>(timeout_ms));
  GetExitCodeProcess(handle.info.hProcess, &result.exit_code);
  CloseHandle(handle.info.hThread);
  CloseHandle(handle.info.hProcess);
  handle.info = PROCESS_INFORMATION{};
  handle.launched = false;
  result.output = ReadFileAt(handle.output_path);
  return result;
}

ProcessResult RunProcess(const FsPath& exe, const std::wstring& args,
                         const FsPath& output_path, int timeout_ms = 90000) {
  ProcessHandle handle;
  if (!SpawnProcess(exe, args, output_path, handle)) {
    return ProcessResult{};
  }
  return WaitProcess(handle, timeout_ms);
}

FsPath HubExePath() {
  return Utf8ToPath(GetExecutableDirectory()) / L"rh-hub.exe";
}

std::wstring BuildCliApplyArgs(const FsPath& data_dir,
                               const FsPath& paths_file,
                               const FsPath& rules_file,
                               const std::wstring& kind,
                               const std::wstring& conflict,
                               const FsPath& backup_dir = FsPath()) {
  std::wstring args = L"--cli apply --data-dir " + QuoteArg(data_dir.native()) +
                      L" --paths-file " + QuoteArg(paths_file.native()) +
                      L" --rules-file " + QuoteArg(rules_file.native()) +
                      L" --kind " + kind;
  if (!conflict.empty()) {
    args += L" --conflict " + conflict;
  }
  if (!backup_dir.empty()) {
    args += L" --backup-dir " + QuoteArg(backup_dir.native());
  }
  return args;
}

std::wstring BuildCliUndoArgs(const FsPath& data_dir, const std::string& job_id) {
  return L"--cli undo --data-dir " + QuoteArg(data_dir.native()) +
         L" --job " + Utf8ToPath(job_id).native();
}

bool WritePathsFile(const FsPath& path,
                    const std::vector<std::string>& paths) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  for (const std::string& entry : paths) {
    output << entry << "\n";
  }
  return output.good();
}

// ---------------------------------------------------------------------------
// Cross-volume discovery (never hardcodes drive letters and never uses H:)
// ---------------------------------------------------------------------------

struct CrossVolumePair {
  bool ok = false;
  FsPath temp_root;
  FsPath other_root;
};

CrossVolumePair FindCrossVolumeRoots() {
  CrossVolumePair pair;
  std::error_code ec;
  const FsPath temp_root = std::filesystem::temp_directory_path(ec);
  if (ec || temp_root.empty()) {
    return pair;
  }
  pair.temp_root = temp_root;
  for (const DriveInfo& drive : ListDrives()) {
    if (drive.type != "fixed") {
      continue;
    }
    // Never touch the H: benchmark volume.
    if (drive.letter == "H") {
      continue;
    }
    if (drive.free_bytes < 512ULL * 1024ULL * 1024ULL) {
      continue;
    }
    const FsPath root = Utf8ToPath(drive.root);
    if (SameVolume(temp_root, root)) {
      continue;
    }
    pair.other_root = root;
    pair.ok = true;
    return pair;
  }
  return pair;
}

// ===========================================================================
// SAFE-002: swap names and chained renames
// ===========================================================================

TEST_CASE("SAFE-002 swap names are safe under fail, skip, suffix and replace") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  auto setup = [&](const wchar_t* name) {
    const FsPath dir = temp.path / name;
    REQUIRE(CreateDirectoryAt(dir));
    REQUIRE(WriteFileAt(dir / L"a.txt", "AAA"));
    REQUIRE(WriteFileAt(dir / L"b.txt", "BBB"));
    return dir;
  };
  auto swap_request = [&](const FsPath& dir, const char* policy) {
    json request;
    request["paths"] =
        json::array({PathToUtf8(dir / L"a.txt"), PathToUtf8(dir / L"b.txt")});
    request["rules"] = json::array();
    request["kind"] = "file";
    request["overrides"] = json::object();
    request["overrides"][PathToUtf8(dir / L"a.txt")] = "b.txt";
    request["overrides"][PathToUtf8(dir / L"b.txt")] = "a.txt";
    if (std::string(policy) != "fail") {
      request["conflict"] = {{"policy", policy}};
    }
    return request;
  };

  // --- fail: both targets are occupied by the other source -> blocked, no loss.
  {
    const FsPath dir = setup(L"swap-fail");
    json request = swap_request(dir, "fail");
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(preview["data"]["summary"]["conflict"] == 2);
    CHECK(preview["data"]["summary"]["ready"] == 0);
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"a.txt")), "code") ==
          "target_exists");
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"b.txt")), "code") ==
          "target_exists");
    const json blocked = hub.Apply(request, status, code, message);
    CHECK(status == 409);
    CHECK(blocked["ok"] == false);
    CHECK(Field(blocked, "code") == "plan_blocked");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
  }

  // --- skip: both items skipped, nothing changes.
  {
    const FsPath dir = setup(L"swap-skip");
    json request = swap_request(dir, "skip");
    status = 200;
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(preview["data"]["summary"]["skipped"] == 2);
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"a.txt")), "code") ==
          "target_exists_skipped");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(applied["data"]["summary"]["done"] == 0);
    CHECK(applied["data"]["summary"]["skipped"] == 2);
    CHECK(applied["data"]["can_undo"] == false);
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    CHECK(status == 409);
    CHECK(Field(undone, "code") == "nothing_to_undo");
  }

  // --- suffix: A -> "b (1).txt", B -> "a (1).txt"; both preserved and undoable.
  {
    const FsPath dir = setup(L"swap-suffix");
    json request = swap_request(dir, "suffix");
    status = 200;
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(preview["data"]["summary"]["ready"] == 2);
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"a.txt")), "new_name") ==
          "b (1).txt");
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"b.txt")), "new_name") ==
          "a (1).txt");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(applied["data"]["summary"]["done"] == 2);
    CHECK_FALSE(PathExists(dir / L"a.txt"));
    CHECK_FALSE(PathExists(dir / L"b.txt"));
    CHECK(ReadFileAt(dir / L"b (1).txt") == "AAA");
    CHECK(ReadFileAt(dir / L"a (1).txt") == "BBB");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"b (1).txt"));
    CHECK_FALSE(PathExists(dir / L"a (1).txt"));
  }

  // --- replace: first rename succeeds and backs up the old target, the second
  //     rename is rejected by the source identity re-check (source_changed);
  //     the displaced original is kept in the backup and undo restores both.
  {
    const FsPath dir = setup(L"swap-replace");
    json request = swap_request(dir, "replace");
    request["conflict"]["backup_dir"] = PathToUtf8(temp.path / L"swap-backups");
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(preview["data"]["summary"]["ready"] == 2);
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "partial");
    const json item_a = FindItem(applied, PathToUtf8(dir / L"a.txt"));
    const json item_b = FindItem(applied, PathToUtf8(dir / L"b.txt"));
    CHECK(Field(item_a, "status") == "done");
    CHECK(Field(item_b, "status") == "failed");
    CHECK(Field(item_b, "code") == "source_changed");
    CHECK(ReadFileAt(dir / L"b.txt") == "AAA");
    CHECK_FALSE(PathExists(dir / L"a.txt"));
    const std::string backup_path = Field(item_a, "backup");
    REQUIRE(backup_path.size() > 0);
    CHECK(ReadFileAt(Utf8ToPath(backup_path)) == "BBB");
    // No content was lost: AAA is at b.txt, BBB is in the backup.
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(Utf8ToPath(backup_path)));
  }
}

TEST_CASE("SAFE-002 chained renames A->B->C are safe under fail, skip, suffix and replace") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  auto setup = [&](const wchar_t* name) {
    const FsPath dir = temp.path / name;
    REQUIRE(CreateDirectoryAt(dir));
    REQUIRE(WriteFileAt(dir / L"a.txt", "AAA"));
    REQUIRE(WriteFileAt(dir / L"b.txt", "BBB"));
    return dir;
  };
  auto chain_request = [&](const FsPath& dir, const char* policy) {
    json request;
    request["paths"] =
        json::array({PathToUtf8(dir / L"a.txt"), PathToUtf8(dir / L"b.txt")});
    request["rules"] = json::array();
    request["kind"] = "file";
    request["overrides"] = json::object();
    request["overrides"][PathToUtf8(dir / L"a.txt")] = "b.txt";
    request["overrides"][PathToUtf8(dir / L"b.txt")] = "c.txt";
    if (std::string(policy) != "fail") {
      request["conflict"] = {{"policy", policy}};
    }
    return request;
  };

  // --- fail: a->b collides with existing b, so the whole plan is blocked.
  {
    const FsPath dir = setup(L"chain-fail");
    json request = chain_request(dir, "fail");
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"a.txt")), "code") ==
          "target_exists");
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"b.txt")), "code") == "");
    CHECK(preview["data"]["summary"]["ready"] == 1);
    const json blocked = hub.Apply(request, status, code, message);
    CHECK(status == 409);
    CHECK(Field(blocked, "code") == "plan_blocked");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"c.txt"));
  }

  // --- skip: a->b skipped, b->c executes; undo restores.
  {
    const FsPath dir = setup(L"chain-skip");
    json request = chain_request(dir, "skip");
    status = 200;
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(Field(FindItem(applied, PathToUtf8(dir / L"a.txt")), "status") ==
          "skipped");
    CHECK(Field(FindItem(applied, PathToUtf8(dir / L"b.txt")), "status") ==
          "done");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK_FALSE(PathExists(dir / L"b.txt"));
    CHECK(ReadFileAt(dir / L"c.txt") == "BBB");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"c.txt"));
  }

  // --- suffix: a -> "b (1).txt", b -> "c.txt"; both preserved and undoable.
  {
    const FsPath dir = setup(L"chain-suffix");
    json request = chain_request(dir, "suffix");
    status = 200;
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"a.txt")), "new_name") ==
          "b (1).txt");
    CHECK(Field(FindItem(preview, PathToUtf8(dir / L"b.txt")), "new_name") ==
          "c.txt");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(dir / L"b (1).txt") == "AAA");
    CHECK(ReadFileAt(dir / L"c.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"a.txt"));
    CHECK_FALSE(PathExists(dir / L"b.txt"));
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"b (1).txt"));
    CHECK_FALSE(PathExists(dir / L"c.txt"));
  }

  // --- replace: a->b succeeds (b backed up), b->c fails source_changed;
  //     undo restores both originals from the backup.
  {
    const FsPath dir = setup(L"chain-replace");
    json request = chain_request(dir, "replace");
    request["conflict"]["backup_dir"] =
        PathToUtf8(temp.path / L"chain-backups");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "partial");
    const json item_a = FindItem(applied, PathToUtf8(dir / L"a.txt"));
    const json item_b = FindItem(applied, PathToUtf8(dir / L"b.txt"));
    CHECK(Field(item_a, "status") == "done");
    CHECK(Field(item_b, "status") == "failed");
    CHECK(Field(item_b, "code") == "source_changed");
    CHECK(ReadFileAt(dir / L"b.txt") == "AAA");
    CHECK_FALSE(PathExists(dir / L"a.txt"));
    CHECK_FALSE(PathExists(dir / L"c.txt"));
    const std::string backup_path = Field(item_a, "backup");
    REQUIRE(backup_path.size() > 0);
    CHECK(ReadFileAt(Utf8ToPath(backup_path)) == "BBB");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(dir / L"a.txt") == "AAA");
    CHECK(ReadFileAt(dir / L"b.txt") == "BBB");
    CHECK_FALSE(PathExists(dir / L"c.txt"));
    CHECK_FALSE(PathExists(Utf8ToPath(backup_path)));
  }
}

// ===========================================================================
// SAFE-003: backup failures, rollback and backup restore failures on undo
// ===========================================================================

TEST_CASE("SAFE-003 replace backup fails cleanly when the backup location is occupied or unwritable") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  auto setup = [&](const wchar_t* name, FsPath& source, FsPath& target) {
    const FsPath dir = temp.path / name;
    REQUIRE(CreateDirectoryAt(dir));
    source = dir / L"a.txt";
    target = dir / L"new-a.txt";
    REQUIRE(WriteFileAt(source, "NEW"));
    REQUIRE(WriteFileAt(target, "OLD"));
  };
  auto replace_request = [&](const FsPath& source, const FsPath& backup_dir) {
    json request = MakeRequest({PathToUtf8(source)},
                               R"([{"type":"add_prefix","text":"new-"}])");
    request["conflict"] = {{"policy", "replace"},
                           {"backup_dir", PathToUtf8(backup_dir)}};
    return request;
  };

  // --- backup_dir points at an existing file: creating the job backup folder
  //     fails before the target is touched.
  {
    FsPath source;
    FsPath target;
    setup(L"backup-occupied", source, target);
    const FsPath backup_file = temp.path / L"backup-is-a-file.txt";
    REQUIRE(WriteFileAt(backup_file, "not-a-directory"));
    const json applied = hub.Apply(replace_request(source, backup_file),
                                   status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "backup_failed");
    CHECK(Field(item, "backup").empty());
    CHECK(ReadFileAt(target) == "OLD");
    CHECK(ReadFileAt(source) == "NEW");
    CHECK(ReadFileAt(backup_file) == "not-a-directory");
  }

  // --- backup_dir exists but denies creating the per-job folder.
  {
    FsPath source;
    FsPath target;
    setup(L"backup-denied", source, target);
    const FsPath denied = temp.path / L"backup-denied-root";
    REQUIRE(CreateDirectoryAt(denied));
    AclDenyGuard guard(denied, L"WD,AD");
    REQUIRE(guard.ok());
    const json applied =
        hub.Apply(replace_request(source, denied), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "backup_failed");
    CHECK(ReadFileAt(target) == "OLD");
    CHECK(ReadFileAt(source) == "NEW");
    CHECK(CountFilesUnder(denied) == 0);
  }
}

TEST_CASE("SAFE-003 replace rolls back the backup when the rename fails after backup") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath dir = temp.path / L"rollback";
  REQUIRE(CreateDirectoryAt(dir));
  const FsPath source = dir / L"a.txt";
  const FsPath target = dir / L"new-a.txt";
  REQUIRE(WriteFileAt(source, "NEW"));
  REQUIRE(WriteFileAt(target, "OLD"));
  const FsPath backup_dir = temp.path / L"rollback-backups";

  json request = MakeRequest({PathToUtf8(source)},
                             R"([{"type":"add_prefix","text":"new-"}])");
  request["conflict"] = {{"policy", "replace"},
                         {"backup_dir", PathToUtf8(backup_dir)}};

  LockedFile lock(source);
  REQUIRE(lock.ok());
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(applied["data"], "state") == "failed");
  const json item = FindItem(applied, PathToUtf8(source));
  CHECK(Field(item, "status") == "failed");
  CHECK(Field(item, "code") == "file_in_use");
  // The target was backed up, the rename failed, and the backup was moved
  // back so nothing is lost and no backup debris remains.
  CHECK(Field(item, "backup").empty());
  CHECK(ReadFileAt(target) == "OLD");
  CHECK(ReadFileAt(source) == "NEW");
  CHECK(CountFilesUnder(backup_dir) == 0);
}

TEST_CASE("SAFE-003 replace target that disappears before execution proceeds without a backup") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath dir = temp.path / L"vanish";
  REQUIRE(CreateDirectoryAt(dir));
  const FsPath source = dir / L"a.txt";
  const FsPath target = dir / L"new-a.txt";
  REQUIRE(WriteFileAt(source, "NEW"));
  REQUIRE(WriteFileAt(target, "OLD"));
  const FsPath backup_dir = temp.path / L"vanish-backups";

  ScopedEnv delay(L"RH_TEST_ITEM_DELAY_MS", L"600");
  json request = MakeRequest({PathToUtf8(source)},
                             R"([{"type":"add_prefix","text":"new-"}])");
  request["conflict"] = {{"policy", "replace"},
                         {"backup_dir", PathToUtf8(backup_dir)}};
  request["async"] = true;
  const json queued = hub.ApplyAsync(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(queued["ok"].get<bool>());
  const std::string job_id = Field(queued["data"], "id");
  REQUIRE(job_id.size() > 0);
  // The target disappears between planning and execution: replace must not
  // create an empty backup or fail; the rename simply lands on the free path.
  REQUIRE(std::filesystem::remove(target));
  const json finished = WaitForJob(hub, job_id);
  REQUIRE(finished.is_object());
  CHECK(Field(finished["data"], "state") == "succeeded");
  const json item = FindItem(finished, PathToUtf8(source));
  CHECK(Field(item, "status") == "done");
  CHECK(Field(item, "backup").empty());
  CHECK(ReadFileAt(target) == "NEW");
  CHECK_FALSE(PathExists(source));
  CHECK(CountFilesUnder(backup_dir) == 0);
}

TEST_CASE("SAFE-003 undo reports undo_backup_missing before moving anything and stays recoverable") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath dir = temp.path / L"backup-missing";
  REQUIRE(CreateDirectoryAt(dir));
  const FsPath source = dir / L"a.txt";
  const FsPath target = dir / L"new-a.txt";
  REQUIRE(WriteFileAt(source, "NEW"));
  REQUIRE(WriteFileAt(target, "OLD"));
  const FsPath backup_dir = temp.path / L"backup-missing-root";

  json request = MakeRequest({PathToUtf8(source)},
                             R"([{"type":"add_prefix","text":"new-"}])");
  request["conflict"] = {{"policy", "replace"},
                         {"backup_dir", PathToUtf8(backup_dir)}};
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(Field(applied["data"], "state") == "succeeded");
  const std::string job_id = Field(applied["data"], "id");
  const std::string backup_path =
      Field(FindItem(applied, PathToUtf8(source)), "backup");
  REQUIRE(backup_path.size() > 0);
  REQUIRE(ReadFileAt(Utf8ToPath(backup_path)) == "OLD");

  // The backup is deleted externally; undo must report undo_backup_missing and
  // must not move the renamed file back (per-item undo stays atomic).
  REQUIRE(std::filesystem::remove(Utf8ToPath(backup_path)));
  const json undone = hub.Undo(job_id, status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undo_partial");
  const json item = FindItem(undone, PathToUtf8(source));
  CHECK(Field(item, "status") == "undo_failed");
  CHECK(Field(item, "code") == "undo_backup_missing");
  CHECK(ReadFileAt(target) == "NEW");
  CHECK_FALSE(PathExists(source));

  // Once the backup is restored, a second undo completes the item.
  REQUIRE(WriteFileAt(Utf8ToPath(backup_path), "OLD"));
  const json retried = hub.Undo(job_id, status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(retried["data"], "state") == "undone");
  CHECK(ReadFileAt(source) == "NEW");
  CHECK(ReadFileAt(target) == "OLD");
  CHECK_FALSE(PathExists(Utf8ToPath(backup_path)));
}

TEST_CASE("SAFE-003 undo reports undo_backup_target_exists when the target is occupied during restore") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath dir = temp.path / L"backup-occupied-target";
  REQUIRE(CreateDirectoryAt(dir));
  const FsPath source = dir / L"a.txt";
  const FsPath target = dir / L"new-a.txt";
  REQUIRE(WriteFileAt(source, "NEW"));
  REQUIRE(WriteFileAt(target, "OLD"));
  const FsPath backup_dir = temp.path / L"backup-occupied-root";

  json request = MakeRequest({PathToUtf8(source)},
                             R"([{"type":"add_prefix","text":"new-"}])");
  request["conflict"] = {{"policy", "replace"},
                         {"backup_dir", PathToUtf8(backup_dir)}};
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(Field(applied["data"], "state") == "succeeded");
  const std::string job_id = Field(applied["data"], "id");
  const std::string backup_path =
      Field(FindItem(applied, PathToUtf8(source)), "backup");
  REQUIRE(backup_path.size() > 0);

  // Test-only injection: occupy the target path right before the backup is
  // restored (this is otherwise only reachable through a concurrent race).
  {
    ScopedEnv occupy(L"RH_TEST_UNDO_OCCUPY_TARGET", L"1");
    const json undone = hub.Undo(job_id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    const json item = FindItem(undone, PathToUtf8(source));
    CHECK(Field(item, "status") == "undo_failed");
    CHECK(Field(item, "code") == "undo_backup_target_exists");
    // The backup is kept and the occupying file is not deleted.
    CHECK(PathExists(Utf8ToPath(backup_path)));
    CHECK(ReadFileAt(Utf8ToPath(backup_path)) == "OLD");
    CHECK(ReadFileAt(target) == "OCCUPIER");
    CHECK(ReadFileAt(source) == "NEW");
  }
}

// ===========================================================================
// SAFE-004: external changes and locks before undo
// ===========================================================================

TEST_CASE("SAFE-004 undo reports external rename, delete, modify, lock and occupancy per item") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  struct AppliedJob {
    FsPath dir;
    FsPath source;
    FsPath target;
    std::string id;
  };
  auto make_job = [&](const wchar_t* name, const std::string& content) {
    AppliedJob job;
    job.dir = temp.path / name;
    REQUIRE(CreateDirectoryAt(job.dir));
    job.source = job.dir / L"001-alpha.txt";
    job.target = job.dir / L"alpha.txt";
    REQUIRE(WriteFileAt(job.source, content));
    json request = MakeRequest(
        {PathToUtf8(job.source)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    const json applied = hub.Apply(request, status, code, message);
    INFO("make_job apply: " << applied.dump());
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    job.id = Field(applied["data"], "id");
    REQUIRE(job.id.size() > 0);
    return job;
  };

  // (a) Target renamed externally -> undo_target_missing; retry after restoring
  //     the name completes the undo.
  {
    AppliedJob job = make_job(L"ext-rename", "RENAMED");
    const FsPath away = job.dir / L"moved-away.txt";
    REQUIRE(RenameNoReplace(job.target, away, code, message));
    const json undone = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    const json item = FindItem(undone, PathToUtf8(job.source));
    CHECK(Field(item, "status") == "undo_failed");
    CHECK(Field(item, "code") == "undo_target_missing");
    CHECK(ReadFileAt(away) == "RENAMED");
    CHECK_FALSE(PathExists(job.source));
    CHECK_FALSE(PathExists(job.target));
    REQUIRE(RenameNoReplace(away, job.target, code, message));
    const json retried = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(retried["data"], "state") == "undone");
    CHECK(ReadFileAt(job.source) == "RENAMED");
    CHECK_FALSE(PathExists(job.target));
  }

  // (b) Target deleted externally -> undo_target_missing, nothing recreated.
  {
    AppliedJob job = make_job(L"ext-delete", "DELETED");
    REQUIRE(std::filesystem::remove(job.target));
    const json undone = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    CHECK(Field(FindItem(undone, PathToUtf8(job.source)), "code") ==
          "undo_target_missing");
    CHECK_FALSE(PathExists(job.source));
    CHECK_FALSE(PathExists(job.target));
  }

  // (c) Target modified externally -> undo_target_changed; modified file kept.
  {
    AppliedJob job = make_job(L"ext-modify", "ORIGINAL");
    REQUIRE(WriteFileAt(job.target, "MODIFIED-CONTENT"));
    const json undone = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    const json item = FindItem(undone, PathToUtf8(job.source));
    CHECK(Field(item, "status") == "undo_failed");
    CHECK(Field(item, "code") == "undo_target_changed");
    CHECK(ReadFileAt(job.target) == "MODIFIED-CONTENT");
    CHECK_FALSE(PathExists(job.source));
  }

  // (d) Target moved away and a different file placed at the target path:
  //     undo_target_changed and the intruder is not deleted or moved.
  {
    AppliedJob job = make_job(L"ext-intruder", "ORIGINAL");
    const FsPath away = job.dir / L"away.txt";
    REQUIRE(RenameNoReplace(job.target, away, code, message));
    REQUIRE(WriteFileAt(job.target, "INTRUDER"));
    const json undone = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    CHECK(Field(FindItem(undone, PathToUtf8(job.source)), "code") ==
          "undo_target_changed");
    CHECK(ReadFileAt(job.target) == "INTRUDER");
    CHECK(ReadFileAt(away) == "ORIGINAL");
    CHECK_FALSE(PathExists(job.source));
  }

  // (e) Target locked by another handle -> file_in_use; once released the undo
  //     completes on retry.
  {
    AppliedJob job = make_job(L"ext-lock", "LOCKED");
    {
      LockedFile lock(job.target);
      REQUIRE(lock.ok());
      const json undone = hub.Undo(job.id, status, code, message);
      REQUIRE(status == 200);
      CHECK(Field(undone["data"], "state") == "undo_partial");
      const json item = FindItem(undone, PathToUtf8(job.source));
      CHECK(Field(item, "status") == "undo_failed");
      CHECK(Field(item, "code") == "file_in_use");
      CHECK(ReadFileAt(job.target) == "LOCKED");
      CHECK_FALSE(PathExists(job.source));
    }
    const json retried = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(retried["data"], "state") == "undone");
    CHECK(ReadFileAt(job.source) == "LOCKED");
    CHECK_FALSE(PathExists(job.target));
  }

  // (f) Original source path occupied again -> undo_source_exists; the
  //     occupying file and the renamed target are both preserved.
  {
    AppliedJob job = make_job(L"ext-source-occupied", "ORIGINAL");
    REQUIRE(WriteFileAt(job.source, "OCCUPIER"));
    const json undone = hub.Undo(job.id, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    const json item = FindItem(undone, PathToUtf8(job.source));
    CHECK(Field(item, "status") == "undo_failed");
    CHECK(Field(item, "code") == "undo_source_exists");
    CHECK(ReadFileAt(job.source) == "OCCUPIER");
    CHECK(ReadFileAt(job.target) == "ORIGINAL");
  }

  // (g) Partial batch: one item's target vanished, the other item is undone;
  //     the job ends in undo_partial and the failed item is reported per item.
  {
    const FsPath dir = temp.path / L"ext-batch";
    REQUIRE(CreateDirectoryAt(dir));
    const FsPath first = dir / L"001-one.txt";
    const FsPath second = dir / L"002-two.txt";
    REQUIRE(WriteFileAt(first, "ONE"));
    REQUIRE(WriteFileAt(second, "TWO"));
    json request = MakeRequest(
        {PathToUtf8(first), PathToUtf8(second)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(Field(applied["data"], "state") == "succeeded");
    const FsPath moved = dir / L"two-away.txt";
    REQUIRE(RenameNoReplace(dir / L"two.txt", moved, code, message));
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undo_partial");
    CHECK(Field(FindItem(undone, PathToUtf8(first)), "status") == "undone");
    const json failed = FindItem(undone, PathToUtf8(second));
    CHECK(Field(failed, "status") == "undo_failed");
    CHECK(Field(failed, "code") == "undo_target_missing");
    CHECK(ReadFileAt(first) == "ONE");
    CHECK(ReadFileAt(moved) == "TWO");
    CHECK_FALSE(PathExists(dir / L"one.txt"));
    CHECK_FALSE(PathExists(dir / L"two.txt"));
  }
}

}  // namespace

// ===========================================================================
// OPS-002: nested folders and case-only folder renames
// ===========================================================================

TEST_CASE("OPS-002 nested folder and child items execute child-first and undo folder-first") {
  TempDirectory temp;
  const FsPath root = temp.path / L"nested";
  const FsPath top = root / L"001-Top";
  const FsPath mid = top / L"001-Mid";
  const FsPath deep = mid / L"001-deep.txt";
  const FsPath leaf = top / L"001-leaf.txt";
  REQUIRE(EnsureDirectory(mid));
  REQUIRE(WriteFileAt(deep, "deep"));
  REQUIRE(WriteFileAt(leaf, "leaf"));

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  // Deliberately listed parent-first; execution must still be child-first.
  json request = MakeRequest(
      {PathToUtf8(top), PathToUtf8(mid), PathToUtf8(deep), PathToUtf8(leaf)},
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])", "mixed");
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(preview["data"]["summary"]["ready"] == 4);
  CHECK(Field(FindItem(preview, PathToUtf8(top)), "new_name") == "Top");
  CHECK(Field(FindItem(preview, PathToUtf8(mid)), "new_name") == "Mid");
  CHECK(Field(FindItem(preview, PathToUtf8(deep)), "new_name") == "deep.txt");
  CHECK(Field(FindItem(preview, PathToUtf8(leaf)), "new_name") == "leaf.txt");

  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(Field(applied["data"], "state") == "succeeded");
  CHECK(applied["data"]["summary"]["done"] == 4);

  // Every descendant must be scheduled before its ancestor folder.
  const int pos_deep = ItemPosition(applied, PathToUtf8(deep));
  const int pos_leaf = ItemPosition(applied, PathToUtf8(leaf));
  const int pos_mid = ItemPosition(applied, PathToUtf8(mid));
  const int pos_top = ItemPosition(applied, PathToUtf8(top));
  CHECK(pos_deep >= 0);
  CHECK(pos_leaf >= 0);
  CHECK(pos_mid >= 0);
  CHECK(pos_top >= 0);
  CHECK(pos_deep < pos_mid);
  CHECK(pos_mid < pos_top);
  CHECK(pos_leaf < pos_top);

  CHECK(ReadFileAt(root / L"Top" / L"Mid" / L"deep.txt") == "deep");
  CHECK(ReadFileAt(root / L"Top" / L"leaf.txt") == "leaf");
  CHECK_FALSE(PathExists(top));
  CHECK_FALSE(PathExists(mid));
  CHECK_FALSE(PathExists(deep));
  CHECK_FALSE(PathExists(leaf));

  const json undone =
      hub.Undo(Field(applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undone");
  CHECK(ReadFileAt(deep) == "deep");
  CHECK(ReadFileAt(leaf) == "leaf");
  CHECK_FALSE(PathExists(root / L"Top"));
}

TEST_CASE("OPS-002 case-only folder rename applies and undoes with children intact") {
  TempDirectory temp;
  const FsPath dir = temp.path / L"CaseDir";
  REQUIRE(CreateDirectoryAt(dir));
  REQUIRE(WriteFileAt(dir / L"Keep.txt", "keep"));
  REQUIRE(EnsureDirectory(dir / L"Inner"));
  REQUIRE(WriteFileAt(dir / L"Inner" / L"nested.txt", "nested"));

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  json request = MakeRequest({PathToUtf8(dir)},
                             R"([{"type":"case","mode":"lower"}])",
                             "directory");
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(preview["data"]["summary"]["ready"] == 1);
  const json preview_item = FindItem(preview, PathToUtf8(dir));
  CHECK(Field(preview_item, "code") == "case_only_rename");
  CHECK(Field(preview_item, "new_name") == "casedir");

  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(Field(applied["data"], "state") == "succeeded");
  CHECK(ActualName(temp.path / L"casedir") == L"casedir");
  CHECK(ReadFileAt(temp.path / L"casedir" / L"Keep.txt") == "keep");
  CHECK(ReadFileAt(temp.path / L"casedir" / L"Inner" / L"nested.txt") ==
        "nested");

  const json undone =
      hub.Undo(Field(applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undone");
  CHECK(ActualName(dir) == L"CaseDir");
  CHECK(ReadFileAt(dir / L"Keep.txt") == "keep");
  CHECK(ReadFileAt(dir / L"Inner" / L"nested.txt") == "nested");
}

TEST_CASE("OPS-002 folder and child case-only renames execute safely together") {
  TempDirectory temp;
  const FsPath dir = temp.path / L"MixedCase";
  const FsPath child = dir / L"Keep.txt";
  REQUIRE(CreateDirectoryAt(dir));
  REQUIRE(WriteFileAt(child, "keep"));

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  json request = MakeRequest({PathToUtf8(dir), PathToUtf8(child)},
                             R"([{"type":"case","mode":"lower"}])", "mixed");
  const json preview = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  CHECK(preview["data"]["summary"]["ready"] == 2);
  CHECK(Field(FindItem(preview, PathToUtf8(dir)), "code") ==
        "case_only_rename");
  CHECK(Field(FindItem(preview, PathToUtf8(child)), "code") ==
        "case_only_rename");

  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(Field(applied["data"], "state") == "succeeded");
  CHECK(ActualName(temp.path / L"mixedcase") == L"mixedcase");
  CHECK(ActualName(temp.path / L"mixedcase" / L"keep.txt") == L"keep.txt");
  CHECK(ReadFileAt(temp.path / L"mixedcase" / L"keep.txt") == "keep");

  const json undone =
      hub.Undo(Field(applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undone");
  CHECK(ActualName(dir) == L"MixedCase");
  CHECK(ActualName(child) == L"Keep.txt");
  CHECK(ReadFileAt(child) == "keep");
}

// ===========================================================================
// OPS-003: cross-volume move
// ===========================================================================

TEST_CASE("OPS-003 cross-volume move copies, removes source and undoes file and folder moves") {
  const CrossVolumePair pair = FindCrossVolumeRoots();
  if (!pair.ok) {
    MESSAGE("SKIP: no second fixed volume with free space was found for the "
            "cross-volume test");
    return;
  }
  TempDirectory temp;
  TempDirectory other(pair.other_root);
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath src_dir = temp.path / L"src";
  const FsPath dst_dir = other.path / L"dst";
  REQUIRE(CreateDirectoryAt(src_dir));
  REQUIRE(CreateDirectoryAt(dst_dir));

  // --- file: C: -> D:, then undo D: -> C:.
  const FsPath file = src_dir / L"001-report.txt";
  REQUIRE(WriteFileAt(file, "cross-file"));
  json file_request = MakeRequest(
      {PathToUtf8(file)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  file_request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
  const json file_applied = hub.Apply(file_request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(file_applied["ok"].get<bool>());
  CHECK(Field(file_applied["data"], "state") == "succeeded");
  CHECK_FALSE(PathExists(file));
  CHECK(ReadFileAt(dst_dir / L"report.txt") == "cross-file");
  const json file_undone =
      hub.Undo(Field(file_applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(file_undone["data"], "state") == "undone");
  CHECK(ReadFileAt(file) == "cross-file");
  CHECK_FALSE(PathExists(dst_dir / L"report.txt"));

  // --- folder with nested content: C: -> D:, then undo D: -> C:.
  const FsPath folder = src_dir / L"001-folder";
  REQUIRE(EnsureDirectory(folder / L"sub"));
  REQUIRE(WriteFileAt(folder / L"top.txt", "top"));
  REQUIRE(WriteFileAt(folder / L"sub" / L"inner.txt", "inner"));
  json folder_request = MakeRequest(
      {PathToUtf8(folder)},
      R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])", "directory");
  folder_request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
  const json folder_applied = hub.Apply(folder_request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(folder_applied["ok"].get<bool>());
  CHECK(Field(folder_applied["data"], "state") == "succeeded");
  CHECK_FALSE(PathExists(folder));
  CHECK(ReadFileAt(dst_dir / L"folder" / L"top.txt") == "top");
  CHECK(ReadFileAt(dst_dir / L"folder" / L"sub" / L"inner.txt") == "inner");
  const json folder_undone =
      hub.Undo(Field(folder_applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(folder_undone["data"], "state") == "undone");
  CHECK(ReadFileAt(folder / L"top.txt") == "top");
  CHECK(ReadFileAt(folder / L"sub" / L"inner.txt") == "inner");
  CHECK_FALSE(PathExists(dst_dir / L"folder"));
}

TEST_CASE("OPS-003 cross-volume replace backs up the target across volumes and undoes") {
  const CrossVolumePair pair = FindCrossVolumeRoots();
  if (!pair.ok) {
    MESSAGE("SKIP: no second fixed volume with free space was found for the "
            "cross-volume test");
    return;
  }
  TempDirectory temp;
  TempDirectory other(pair.other_root);
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath src_dir = temp.path / L"src";
  const FsPath dst_dir = other.path / L"dst";
  REQUIRE(CreateDirectoryAt(src_dir));
  REQUIRE(CreateDirectoryAt(dst_dir));
  const FsPath source = src_dir / L"report.txt";
  const FsPath target = dst_dir / L"new-report.txt";
  REQUIRE(WriteFileAt(source, "NEW"));
  REQUIRE(WriteFileAt(target, "OLD"));
  // Backup directory lives on C: while the replaced target lives on D:, so
  // both the backup and the restore cross a volume boundary.
  const FsPath backup_dir = temp.path / L"backups";

  json request = MakeRequest({PathToUtf8(source)},
                             R"([{"type":"add_prefix","text":"new-"}])");
  request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
  request["conflict"] = {{"policy", "replace"},
                         {"backup_dir", PathToUtf8(backup_dir)}};
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(Field(applied["data"], "state") == "succeeded");
  const json item = FindItem(applied, PathToUtf8(source));
  CHECK(Field(item, "status") == "done");
  const std::string backup_path = Field(item, "backup");
  REQUIRE(backup_path.size() > 0);
  CHECK(ReadFileAt(target) == "NEW");
  CHECK(ReadFileAt(Utf8ToPath(backup_path)) == "OLD");
  CHECK_FALSE(PathExists(source));

  const json undone =
      hub.Undo(Field(applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undone");
  CHECK(ReadFileAt(source) == "NEW");
  CHECK(ReadFileAt(target) == "OLD");
  CHECK_FALSE(PathExists(Utf8ToPath(backup_path)));
}

TEST_CASE("OPS-003 cross-volume move handles target exists, read-only source, denied target and rollback") {
  const CrossVolumePair pair = FindCrossVolumeRoots();
  if (!pair.ok) {
    MESSAGE("SKIP: no second fixed volume with free space was found for the "
            "cross-volume test");
    return;
  }
  TempDirectory temp;
  TempDirectory other(pair.other_root);
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath src_dir = temp.path / L"src";
  const FsPath dst_dir = other.path / L"dst";
  REQUIRE(CreateDirectoryAt(src_dir));
  REQUIRE(CreateDirectoryAt(dst_dir));

  // (a) Target already exists with the default fail policy: blocked, no loss.
  {
    const FsPath source = src_dir / L"001-report.txt";
    const FsPath target = dst_dir / L"report.txt";
    REQUIRE(WriteFileAt(source, "NEW"));
    REQUIRE(WriteFileAt(target, "OLD"));
    json request = MakeRequest(
        {PathToUtf8(source)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
    const json blocked = hub.Apply(request, status, code, message);
    CHECK(status == 409);
    CHECK(Field(blocked, "code") == "plan_blocked");
    CHECK(ReadFileAt(source) == "NEW");
    CHECK(ReadFileAt(target) == "OLD");
    REQUIRE(std::filesystem::remove(target));
  }

  // (b) Read-only source file: copy preserves attributes and the source is
  //     still removed; undo restores it.
  {
    status = 200;
    const FsPath source = src_dir / L"002-ro.txt";
    REQUIRE(WriteFileAt(source, "READONLY"));
    REQUIRE(SetAttributesOf(source, FILE_ATTRIBUTE_READONLY));
    json request = MakeRequest({PathToUtf8(source)},
                               R"([{"type":"add_prefix","text":"moved-"}])");
    request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK_FALSE(PathExists(source));
    CHECK(ReadFileAt(dst_dir / L"moved-002-ro.txt") == "READONLY");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(source) == "READONLY");
    CHECK_FALSE(PathExists(dst_dir / L"moved-002-ro.txt"));
  }

  // (c) Target directory denies writes: access_denied, source intact, no copy.
  {
    const FsPath denied_dir = dst_dir / L"denied";
    REQUIRE(CreateDirectoryAt(denied_dir));
    const FsPath source = src_dir / L"003-deny.txt";
    REQUIRE(WriteFileAt(source, "KEEP"));
    AclDenyGuard guard(denied_dir, L"WD,AD");
    REQUIRE(guard.ok());
    json request = MakeRequest({PathToUtf8(source)},
                               R"([{"type":"add_prefix","text":"moved-"}])");
    request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(denied_dir)}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "access_denied");
    CHECK(ReadFileAt(source) == "KEEP");
    CHECK_FALSE(PathExists(denied_dir / L"moved-003-deny.txt"));
  }

  // (d) Source delete denied by ACL: detected before copying so no copy debris
  //     is left behind and the source stays intact.
  {
    const FsPath deny_src_dir = src_dir / L"deny-delete-src";
    REQUIRE(CreateDirectoryAt(deny_src_dir));
    const FsPath source = deny_src_dir / L"004-deny-delete.txt";
    REQUIRE(WriteFileAt(source, "NO-DELETE"));
    // Deny DELETE on the file and FILE_DELETE_CHILD on its parent so the file
    // stays readable but cannot be removed by this user.
    AclDenyGuard dir_guard(deny_src_dir, L"DC");
    AclDenyGuard file_guard(source, L"DE");
    REQUIRE(dir_guard.ok());
    REQUIRE(file_guard.ok());
    json request = MakeRequest({PathToUtf8(source)},
                               R"([{"type":"add_prefix","text":"moved-"}])");
    request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "access_denied");
    CHECK(ReadFileAt(source) == "NO-DELETE");
    CHECK_FALSE(PathExists(dst_dir / L"moved-004-deny-delete.txt"));
  }

  // (e) A locked file inside a folder prevents source removal after the copy:
  //     the copied target tree is rolled back and the source folder is intact.
  {
    const FsPath folder = src_dir / L"005-folder";
    const FsPath child = folder / L"000-locked.txt";
    REQUIRE(EnsureDirectory(folder));
    REQUIRE(WriteFileAt(child, "LOCKED-CHILD"));
    LockedFile lock(child);
    REQUIRE(lock.ok());
    json request = MakeRequest({PathToUtf8(folder)},
                               R"([{"type":"add_prefix","text":"moved-"}])",
                               "directory");
    request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(folder));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "file_in_use");
    CHECK(Field(item, "message").find("could not remove source") !=
          std::string::npos);
    CHECK(ReadFileAt(child) == "LOCKED-CHILD");
    CHECK_FALSE(PathExists(dst_dir / L"moved-005-folder"));
  }
}

TEST_CASE("OPS-003 undo reports undo_source_exists when the original path is occupied after a cross-volume move") {
  const CrossVolumePair pair = FindCrossVolumeRoots();
  if (!pair.ok) {
    MESSAGE("SKIP: no second fixed volume with free space was found for the "
            "cross-volume test");
    return;
  }
  TempDirectory temp;
  TempDirectory other(pair.other_root);
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath src_dir = temp.path / L"src";
  const FsPath dst_dir = other.path / L"dst";
  REQUIRE(CreateDirectoryAt(src_dir));
  REQUIRE(CreateDirectoryAt(dst_dir));
  const FsPath source = src_dir / L"001-report.txt";
  REQUIRE(WriteFileAt(source, "MOVED"));
  json request = MakeRequest(
      {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
  request["output"] = {{"mode", "move"}, {"dir", PathToUtf8(dst_dir)}};
  const json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  REQUIRE(Field(applied["data"], "state") == "succeeded");

  // Something new now occupies the original path on C:.
  REQUIRE(WriteFileAt(source, "OCCUPIER"));
  const json undone =
      hub.Undo(Field(applied["data"], "id"), status, code, message);
  REQUIRE(status == 200);
  CHECK(Field(undone["data"], "state") == "undo_partial");
  const json item = FindItem(undone, PathToUtf8(source));
  CHECK(Field(item, "status") == "undo_failed");
  CHECK(Field(item, "code") == "undo_source_exists");
  CHECK(ReadFileAt(source) == "OCCUPIER");
  CHECK(ReadFileAt(dst_dir / L"report.txt") == "MOVED");
}

// ===========================================================================
// OPS-004: copy hash verification
// ===========================================================================

TEST_CASE("OPS-004 copy verify_hash detects a corrupted copy, removes it and reports hash_mismatch") {
  TempDirectory temp;
  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  const FsPath src_dir = temp.path / L"src";
  const FsPath out_dir = temp.path / L"out";
  REQUIRE(CreateDirectoryAt(src_dir));
  REQUIRE(CreateDirectoryAt(out_dir));
  const FsPath source = src_dir / L"001-data.bin";
  REQUIRE(WriteFileAt(source, "hash-me-please"));

  auto copy_request = [&](const FsPath& dir) {
    json request = MakeRequest(
        {PathToUtf8(source)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["output"] = {{"mode", "copy"},
                         {"dir", PathToUtf8(dir)},
                         {"verify_hash", true}};
    return request;
  };

  // --- Injected corruption with verify_hash on: copy removed, source intact.
  {
    ScopedEnv corrupt(L"RH_TEST_COPY_CORRUPT", L"1");
    const json applied = hub.Apply(copy_request(out_dir), status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "failed");
    CHECK(applied["data"]["verify_hash"] == true);
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "hash_mismatch");
    CHECK(Field(item, "message").find("hash") != std::string::npos);
    CHECK_FALSE(PathExists(out_dir / L"data.bin"));
    CHECK(ReadFileAt(source) == "hash-me-please");
  }

  // --- The hook only corrupts when verify_hash is enabled: without it the
  //     copy is byte-identical and succeeds.
  {
    const FsPath out_plain = temp.path / L"out-plain";
    REQUIRE(CreateDirectoryAt(out_plain));
    ScopedEnv corrupt(L"RH_TEST_COPY_CORRUPT", L"1");
    json request = copy_request(out_plain);
    request["output"]["verify_hash"] = false;
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(out_plain / L"data.bin") == "hash-me-please");
  }

  // --- Without the hook, verify_hash copy succeeds and can be undone.
  {
    const FsPath out_ok = temp.path / L"out-ok";
    REQUIRE(CreateDirectoryAt(out_ok));
    const json applied = hub.Apply(copy_request(out_ok), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(out_ok / L"data.bin") == "hash-me-please");
    CHECK(ReadFileAt(source) == "hash-me-please");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK_FALSE(PathExists(out_ok / L"data.bin"));
    CHECK(ReadFileAt(source) == "hash-me-please");
  }

  // --- Replace + verify_hash + corruption: the replaced target is restored
  //     from its backup after the corrupt copy is removed.
  {
    const FsPath out_replace = temp.path / L"out-replace";
    REQUIRE(CreateDirectoryAt(out_replace));
    REQUIRE(WriteFileAt(out_replace / L"data.bin", "OLD-TARGET"));
    json request = copy_request(out_replace);
    request["conflict"] = {
        {"policy", "replace"},
        {"backup_dir", PathToUtf8(temp.path / L"backups-verify")}};
    ScopedEnv corrupt(L"RH_TEST_COPY_CORRUPT", L"1");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "failed");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "failed");
    CHECK(Field(item, "code") == "hash_mismatch");
    CHECK(Field(item, "backup").empty());
    CHECK(ReadFileAt(out_replace / L"data.bin") == "OLD-TARGET");
    CHECK(ReadFileAt(source) == "hash-me-please");
    CHECK(CountFilesUnder(temp.path / L"backups-verify") == 0);
  }
}

// ===========================================================================
// SAFE-007: real SMB/UNC share (env-gated; set up by the PowerShell script)
// ===========================================================================

TEST_CASE("SAFE-007 real SMB/UNC share: scan, preview, apply, undo, Unicode and long paths") {
  const std::string unc_root = GetEnvUtf8("RH_TEST_SMB_UNC");
  if (unc_root.empty()) {
    MESSAGE("SKIP: RH_TEST_SMB_UNC is not set; run scripts/test-safety-v3-smb.ps1 "
            "to exercise a real SMB share");
    return;
  }
  const FsPath share_root = Utf8ToPath(unc_root);
  REQUIRE(IsDirectory(share_root));
  const FsPath work =
      share_root / Utf8ToPath("rh-v3-" + GenerateRandomHex(6));
  REQUIRE(EnsureDirectory(work));
  ScopedRemove cleanup(work);

  const FsPath alpha = work / L"001-alpha.txt";
  const FsPath beta = work / L"002-beta.txt";
  const FsPath unicode = work / L"中文 文件.txt";
  REQUIRE(WriteFileAt(alpha, "alpha-smb"));
  REQUIRE(WriteFileAt(beta, "beta-smb"));
  REQUIRE(WriteFileAt(unicode, "unicode-smb"));

  // Scan over UNC.
  {
    std::string scan_code;
    std::string scan_message;
    bool has_more = false;
    const auto entries = ScanDirectoryTree(work, true, true, true, 100,
                                           has_more, scan_code, scan_message);
    REQUIRE(entries.has_value());
    bool found_unicode = false;
    for (const DirectoryEntry& entry : *entries) {
      if (entry.name == "中文 文件.txt") {
        found_unicode = true;
      }
    }
    CHECK(found_unicode);
    CHECK(entries->size() >= 3);
  }

  TempDirectory data_temp;
  LocalHub hub(PathToUtf8(data_temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  // Preview + apply + undo over UNC, including a Unicode rename override.
  {
    json request = MakeRequest(
        {PathToUtf8(alpha), PathToUtf8(beta), PathToUtf8(unicode)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["overrides"] = json::object();
    request["overrides"][PathToUtf8(unicode)] = "中文 改名.txt";
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(preview["data"]["summary"]["ready"] == 3);
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(applied["data"]["summary"]["done"] == 3);
    CHECK(ReadFileAt(work / L"alpha.txt") == "alpha-smb");
    CHECK(ReadFileAt(work / L"beta.txt") == "beta-smb");
    CHECK(ReadFileAt(work / L"中文 改名.txt") == "unicode-smb");
    CHECK_FALSE(PathExists(alpha));
    CHECK_FALSE(PathExists(unicode));
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(alpha) == "alpha-smb");
    CHECK(ReadFileAt(beta) == "beta-smb");
    CHECK(ReadFileAt(unicode) == "unicode-smb");
    CHECK_FALSE(PathExists(work / L"alpha.txt"));
    CHECK_FALSE(PathExists(work / L"中文 改名.txt"));
  }

  // Long path over SMB (> 260 characters, converted to \\?\UNC\...).
  {
    FsPath long_dir = work / L"long";
    REQUIRE(CreateDirectoryAt(long_dir));
    const std::wstring segment(34, L'x');
    for (int index = 0; index < 8; ++index) {
      long_dir /=
          FsPath(L"seg" + std::to_wstring(index) + L"-" + segment);
      REQUIRE(CreateDirectoryAt(long_dir));
    }
    const FsPath long_file = long_dir / L"001-deep.txt";
    REQUIRE(WriteFileAt(long_file, "long-smb"));
    REQUIRE(PathToUtf8(long_file).size() > 260);
    json request = MakeRequest(
        {PathToUtf8(long_file)},
        R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(long_dir / L"deep.txt") == "long-smb");
    CHECK_FALSE(PathExists(long_file));
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(long_file) == "long-smb");
  }
}

TEST_CASE("SAFE-007 SMB conflict policies, case-only rename and locking") {
  const std::string unc_root = GetEnvUtf8("RH_TEST_SMB_UNC");
  if (unc_root.empty()) {
    MESSAGE("SKIP: RH_TEST_SMB_UNC is not set; run scripts/test-safety-v3-smb.ps1 "
            "to exercise a real SMB share");
    return;
  }
  const FsPath share_root = Utf8ToPath(unc_root);
  REQUIRE(IsDirectory(share_root));
  const FsPath work =
      share_root / Utf8ToPath("rh-v3-conflict-" + GenerateRandomHex(6));
  REQUIRE(EnsureDirectory(work));
  ScopedRemove cleanup(work);

  TempDirectory data_temp;
  LocalHub hub(PathToUtf8(data_temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));
  int status = 200;

  // (a) Default fail: target exists -> plan_blocked, nothing overwritten.
  {
    const FsPath source = work / L"001-alpha.txt";
    const FsPath target = work / L"alpha.txt";
    REQUIRE(WriteFileAt(source, "NEW"));
    REQUIRE(WriteFileAt(target, "OLD"));
    json request = MakeRequest(
        {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(FindItem(preview, PathToUtf8(source)), "code") ==
          "target_exists");
    const json blocked = hub.Apply(request, status, code, message);
    CHECK(status == 409);
    CHECK(Field(blocked, "code") == "plan_blocked");
    CHECK(ReadFileAt(source) == "NEW");
    CHECK(ReadFileAt(target) == "OLD");
  }

  // (b) skip: item skipped, nothing changes.
  {
    status = 200;
    const FsPath source = work / L"002-alpha.txt";
    const FsPath target = work / L"alpha.txt";
    REQUIRE(WriteFileAt(source, "NEW2"));
    json request = MakeRequest(
        {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["conflict"] = {{"policy", "skip"}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(Field(FindItem(applied, PathToUtf8(source)), "status") == "skipped");
    CHECK(ReadFileAt(source) == "NEW2");
    CHECK(ReadFileAt(target) == "OLD");
  }

  // (c) suffix: target gets a numeric suffix; undo removes the suffixed copy.
  {
    const FsPath source = work / L"003-alpha.txt";
    REQUIRE(WriteFileAt(source, "NEW3"));
    json request = MakeRequest(
        {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["conflict"] = {{"policy", "suffix"}};
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(FindItem(preview, PathToUtf8(source)), "new_name") ==
          "alpha (1).txt");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(work / L"alpha (1).txt") == "NEW3");
    CHECK(ReadFileAt(work / L"alpha.txt") == "OLD");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK_FALSE(PathExists(work / L"alpha (1).txt"));
    CHECK(ReadFileAt(source) == "NEW3");
  }

  // (d) replace: the old target is backed up on the share and restored on undo.
  {
    const FsPath source = work / L"004-alpha.txt";
    const FsPath target = work / L"alpha.txt";
    REQUIRE(WriteFileAt(source, "NEW4"));
    const FsPath backup_dir = work / L"backups";
    json request = MakeRequest(
        {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    request["conflict"] = {{"policy", "replace"},
                           {"backup_dir", PathToUtf8(backup_dir)}};
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "succeeded");
    const json item = FindItem(applied, PathToUtf8(source));
    CHECK(Field(item, "status") == "done");
    const std::string backup_path = Field(item, "backup");
    REQUIRE(backup_path.size() > 0);
    CHECK(ReadFileAt(target) == "NEW4");
    CHECK(ReadFileAt(Utf8ToPath(backup_path)) == "OLD");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ReadFileAt(source) == "NEW4");
    CHECK(ReadFileAt(target) == "OLD");
    CHECK_FALSE(PathExists(Utf8ToPath(backup_path)));
  }

  // (e) Case-only rename over SMB.
  {
    const FsPath source = work / L"CaseSMB.txt";
    REQUIRE(WriteFileAt(source, "case-smb"));
    json request = MakeRequest({PathToUtf8(source)},
                               R"([{"type":"case","mode":"lower"}])");
    const json preview = hub.Preview(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(FindItem(preview, PathToUtf8(source)), "code") ==
          "case_only_rename");
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    REQUIRE(applied["ok"].get<bool>());
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ActualName(work / L"casesmb.txt") == L"casesmb.txt");
    CHECK(ReadFileAt(work / L"casesmb.txt") == "case-smb");
    const json undone =
        hub.Undo(Field(applied["data"], "id"), status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(undone["data"], "state") == "undone");
    CHECK(ActualName(source) == L"CaseSMB.txt");
    CHECK(ReadFileAt(source) == "case-smb");
  }

  // (f) Locked file over SMB: rename reports file_in_use and leaves the source.
  {
    const FsPath source = work / L"005-lock.txt";
    REQUIRE(WriteFileAt(source, "LOCKED"));
    json request = MakeRequest(
        {PathToUtf8(source)}, R"([{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}])");
    {
      LockedFile lock(source);
      REQUIRE(lock.ok());
      const json applied = hub.Apply(request, status, code, message);
      REQUIRE(status == 200);
      CHECK(Field(applied["data"], "state") == "failed");
      const json item = FindItem(applied, PathToUtf8(source));
      CHECK(Field(item, "status") == "failed");
      CHECK(Field(item, "code") == "file_in_use");
      CHECK(ReadFileAt(source) == "LOCKED");
      CHECK_FALSE(PathExists(work / L"lock.txt"));
    }
    const json applied = hub.Apply(request, status, code, message);
    REQUIRE(status == 200);
    CHECK(Field(applied["data"], "state") == "succeeded");
    CHECK(ReadFileAt(work / L"lock.txt") == "LOCKED");
  }
}

// ===========================================================================
// SAFE-008: concurrency
// ===========================================================================

TEST_CASE("SAFE-008 two LocalHub instances serialize concurrent applies on the same paths") {
  TempDirectory temp;
  const FsPath dir = temp.path / L"conc-inproc";
  REQUIRE(CreateDirectoryAt(dir));
  const int file_count = 8;
  std::vector<std::string> paths;
  for (int index = 0; index < file_count; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "001-item%02d.txt", index);
    const FsPath file = dir / Utf8ToPath(name);
    REQUIRE(WriteFileAt(file, "content-" + std::to_string(index)));
    paths.push_back(PathToUtf8(file));
  }

  LocalHub hub1(PathToUtf8(temp.path / L"data1"));
  LocalHub hub2(PathToUtf8(temp.path / L"data2"));
  std::string code;
  std::string message;
  REQUIRE(hub1.Init(code, message));
  REQUIRE(hub2.Init(code, message));

  ScopedEnv delay(L"RH_TEST_ITEM_DELAY_MS", L"80");
  int statuses[2] = {0, 0};
  json results[2];
  std::thread first([&]() {
    json request = MakeRequest(
        paths, R"([{"type":"add_prefix","text":"p1-"}])");
    results[0] = hub1.Apply(request, statuses[0], code, message);
  });
  std::thread second([&]() {
    json request = MakeRequest(
        paths, R"([{"type":"add_prefix","text":"p2-"}])");
    results[1] = hub2.Apply(request, statuses[1], code, message);
  });
  first.join();
  second.join();

  int winner = -1;
  for (int index = 0; index < 2; ++index) {
    if (statuses[index] == 200 && results[index].value("ok", false) &&
        Field(results[index]["data"], "state") == "succeeded") {
      CHECK(winner == -1);
      winner = index;
    } else {
      CHECK(statuses[index] == 409);
      CHECK(Field(results[index], "code") == "plan_blocked");
    }
  }
  REQUIRE(winner != -1);
  const std::string prefix = winner == 0 ? "p1-" : "p2-";
  const std::string other_prefix = winner == 0 ? "p2-" : "p1-";
  // Every file was renamed exactly once, by the winner, with content intact.
  for (int index = 0; index < file_count; ++index) {
    char original[32];
    std::snprintf(original, sizeof(original), "001-item%02d.txt", index);
    char renamed[48];
    std::snprintf(renamed, sizeof(renamed), "%s001-item%02d.txt",
                  prefix.c_str(), index);
    CHECK_FALSE(PathExists(dir / Utf8ToPath(original)));
    CHECK_FALSE(PathExists(dir / Utf8ToPath(other_prefix + original)));
    CHECK(ReadFileAt(dir / Utf8ToPath(renamed)) ==
          "content-" + std::to_string(index));
  }
  // Undo of the winner restores the original names.
  LocalHub& winning_hub = winner == 0 ? hub1 : hub2;
  int undo_status = 200;
  const json undone = winning_hub.Undo(
      Field(results[winner]["data"], "id"), undo_status, code, message);
  REQUIRE(undo_status == 200);
  CHECK(Field(undone["data"], "state") == "undone");
  for (int index = 0; index < file_count; ++index) {
    char original[32];
    std::snprintf(original, sizeof(original), "001-item%02d.txt", index);
    CHECK(ReadFileAt(dir / Utf8ToPath(original)) ==
          "content-" + std::to_string(index));
  }
}

TEST_CASE("SAFE-008 two rh-hub processes serialize concurrent applies on the same paths") {
  const FsPath hub_exe = HubExePath();
  if (!PathExists(hub_exe)) {
    MESSAGE("SKIP: rh-hub.exe was not found next to the test binary");
    return;
  }
  TempDirectory temp;
  const FsPath dir = temp.path / L"conc-cli";
  REQUIRE(CreateDirectoryAt(dir));
  const int file_count = 10;
  std::vector<std::string> paths;
  for (int index = 0; index < file_count; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "001-item%02d.txt", index);
    const FsPath file = dir / Utf8ToPath(name);
    REQUIRE(WriteFileAt(file, "cli-content-" + std::to_string(index)));
    paths.push_back(PathToUtf8(file));
  }
  const FsPath paths_file = temp.path / L"paths.txt";
  REQUIRE(WritePathsFile(paths_file, paths));
  const FsPath rules1 = temp.path / L"rules1.json";
  const FsPath rules2 = temp.path / L"rules2.json";
  REQUIRE(WriteFileAt(rules1, R"([{"type":"add_prefix","text":"p1-"}])"));
  REQUIRE(WriteFileAt(rules2, R"([{"type":"add_prefix","text":"p2-"}])"));
  const FsPath data1 = temp.path / L"data1";
  const FsPath data2 = temp.path / L"data2";
  REQUIRE(CreateDirectoryAt(data1));
  REQUIRE(CreateDirectoryAt(data2));
  const FsPath out1 = temp.path / L"out1.json";
  const FsPath out2 = temp.path / L"out2.json";

  ScopedEnv delay(L"RH_TEST_ITEM_DELAY_MS", L"100");
  ProcessHandle first;
  ProcessHandle second;
  REQUIRE(SpawnProcess(hub_exe,
                       BuildCliApplyArgs(data1, paths_file, rules1, L"file",
                                         L"fail"),
                       out1, first));
  REQUIRE(SpawnProcess(hub_exe,
                       BuildCliApplyArgs(data2, paths_file, rules2, L"file",
                                         L"fail"),
                       out2, second));
  const ProcessResult result1 = WaitProcess(first);
  const ProcessResult result2 = WaitProcess(second);

  json json1;
  json json2;
  const bool parsed1 = ParseJsonFromOutput(result1.output, json1);
  const bool parsed2 = ParseJsonFromOutput(result2.output, json2);
  REQUIRE(parsed1);
  REQUIRE(parsed2);
  const bool ok1 = json1.value("ok", false);
  const bool ok2 = json2.value("ok", false);
  CHECK(ok1 != ok2);
  CHECK((result1.exit_code == 0) != (result2.exit_code == 0));
  const json& winner_json = ok1 ? json1 : json2;
  const json& loser_json = ok1 ? json2 : json1;
  CHECK(Field(winner_json["data"], "state") == "succeeded");
  CHECK(Field(loser_json, "code") == "plan_blocked");

  const std::string prefix = ok1 ? "p1-" : "p2-";
  const std::string other_prefix = ok1 ? "p2-" : "p1-";
  for (int index = 0; index < file_count; ++index) {
    char original[32];
    std::snprintf(original, sizeof(original), "001-item%02d.txt", index);
    char renamed[48];
    std::snprintf(renamed, sizeof(renamed), "%s001-item%02d.txt",
                  prefix.c_str(), index);
    CHECK_FALSE(PathExists(dir / Utf8ToPath(original)));
    CHECK_FALSE(PathExists(dir / Utf8ToPath(other_prefix + original)));
    CHECK(ReadFileAt(dir / Utf8ToPath(renamed)) ==
          "cli-content-" + std::to_string(index));
  }

  // Undo the winning job through the CLI of its own data directory.
  const FsPath winner_data = ok1 ? data1 : data2;
  const FsPath undo_out = temp.path / L"undo.json";
  const ProcessResult undo_result = RunProcess(
      hub_exe, BuildCliUndoArgs(winner_data, Field(winner_json["data"], "id")),
      undo_out);
  json undo_json;
  REQUIRE(ParseJsonFromOutput(undo_result.output, undo_json));
  CHECK(undo_result.exit_code == 0);
  CHECK(Field(undo_json["data"], "state") == "undone");
  for (int index = 0; index < file_count; ++index) {
    char original[32];
    std::snprintf(original, sizeof(original), "001-item%02d.txt", index);
    CHECK(ReadFileAt(dir / Utf8ToPath(original)) ==
          "cli-content-" + std::to_string(index));
  }
}

TEST_CASE("SAFE-008 preview and a second apply during an in-flight delayed job stay safe") {
  const FsPath hub_exe = HubExePath();
  if (!PathExists(hub_exe)) {
    MESSAGE("SKIP: rh-hub.exe was not found next to the test binary");
    return;
  }
  TempDirectory temp;
  const FsPath dir = temp.path / L"conc-preview";
  REQUIRE(CreateDirectoryAt(dir));
  const int file_count = 12;
  std::vector<std::string> paths;
  for (int index = 0; index < file_count; ++index) {
    char name[32];
    std::snprintf(name, sizeof(name), "001-item%02d.txt", index);
    const FsPath file = dir / Utf8ToPath(name);
    REQUIRE(WriteFileAt(file, "inflight-" + std::to_string(index)));
    paths.push_back(PathToUtf8(file));
  }
  const FsPath paths_file = temp.path / L"paths.txt";
  REQUIRE(WritePathsFile(paths_file, paths));
  const FsPath rules_first = temp.path / L"rules-first.json";
  const FsPath rules_second = temp.path / L"rules-second.json";
  REQUIRE(WriteFileAt(rules_first, R"([{"type":"add_prefix","text":"q-"}])"));
  REQUIRE(WriteFileAt(rules_second, R"([{"type":"add_prefix","text":"w-"}])"));
  const FsPath data1 = temp.path / L"data1";
  const FsPath data2 = temp.path / L"data2";
  REQUIRE(CreateDirectoryAt(data1));
  REQUIRE(CreateDirectoryAt(data2));
  const FsPath out1 = temp.path / L"first.json";
  const FsPath out2 = temp.path / L"second.json";

  ProcessHandle first;
  {
    ScopedEnv delay(L"RH_TEST_ITEM_DELAY_MS", L"150");
    REQUIRE(SpawnProcess(hub_exe,
                         BuildCliApplyArgs(data1, paths_file, rules_first,
                                           L"file", L"fail"),
                         out1, first));
  }
  // Wait until the first job has renamed at least one item (the cross-process
  // apply mutex may be held by another unrelated job for a moment), then
  // preview the same paths from another hub while the first job is still
  // running. With 12 items * 150 ms the first job still has items to go.
  const FsPath first_renamed = dir / L"q-001-item00.txt";
  const auto wait_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (!PathExists(first_renamed) &&
         std::chrono::steady_clock::now() < wait_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(PathExists(first_renamed));
  LocalHub preview_hub(PathToUtf8(temp.path / L"preview-data"));
  std::string code;
  std::string message;
  REQUIRE(preview_hub.Init(code, message));
  int preview_status = 200;
  json preview_request = MakeRequest(
      paths, R"([{"type":"add_prefix","text":"z-"}])");
  const json preview = preview_hub.Preview(preview_request, preview_status,
                                           code, message);
  CHECK(preview_status == 200);
  CHECK(preview.value("ok", false));
  if (preview.value("ok", false)) {
    CHECK(preview["data"]["items"].size() ==
          static_cast<std::size_t>(file_count));
    int not_found = 0;
    int ready = 0;
    for (const auto& item : preview["data"]["items"]) {
      const std::string state = Field(item, "status");
      if (state == "error" && Field(item, "code") == "not_found") {
        ++not_found;
      } else if (state == "ready") {
        ++ready;
      }
    }
    // Some items were already renamed, the rest are still ready.
    CHECK(not_found >= 1);
    CHECK(ready >= 1);
  }

  // A second apply for the same paths waits for the cross-process lock and
  // then re-plans against the final state, so it is blocked instead of
  // renaming anything twice.
  ProcessHandle second;
  {
    ScopedEnv delay(L"RH_TEST_ITEM_DELAY_MS", L"50");
    REQUIRE(SpawnProcess(hub_exe,
                         BuildCliApplyArgs(data2, paths_file, rules_second,
                                           L"file", L"fail"),
                         out2, second));
  }
  const ProcessResult result1 = WaitProcess(first);
  const ProcessResult result2 = WaitProcess(second);
  json json1;
  json json2;
  REQUIRE(ParseJsonFromOutput(result1.output, json1));
  REQUIRE(ParseJsonFromOutput(result2.output, json2));
  CHECK(json1.value("ok", false));
  CHECK(result1.exit_code == 0);
  CHECK(Field(json1["data"], "state") == "succeeded");
  CHECK_FALSE(json2.value("ok", false));
  CHECK(result2.exit_code != 0);
  CHECK(Field(json2, "code") == "plan_blocked");

  for (int index = 0; index < file_count; ++index) {
    char original[32];
    std::snprintf(original, sizeof(original), "001-item%02d.txt", index);
    char renamed[48];
    std::snprintf(renamed, sizeof(renamed), "q-001-item%02d.txt", index);
    char second_prefix[48];
    std::snprintf(second_prefix, sizeof(second_prefix), "w-001-item%02d.txt",
                  index);
    CHECK_FALSE(PathExists(dir / Utf8ToPath(original)));
    CHECK_FALSE(PathExists(dir / Utf8ToPath(second_prefix)));
    CHECK(ReadFileAt(dir / Utf8ToPath(renamed)) ==
          "inflight-" + std::to_string(index));
  }
}
