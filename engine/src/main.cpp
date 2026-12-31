#include "httplib.h"
#include "nlohmann/json.hpp"

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "renamehub/filesystem.hpp"
#include "renamehub/hub_auth.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/version.hpp"

namespace rh {
// Defined in local_hub.cpp. Toggles the compact job view (metadata, progress
// and counts without the per-item array) for job-returning LocalHub calls on
// the current thread; the HTTP layer sets it per request.
void SetJobResponseSummary(bool summary);
}  // namespace rh

namespace {

using json = nlohmann::json;

std::string ReadFileText(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return {};
  }
  std::string content;
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size >= 0) {
    content.resize(static_cast<std::size_t>(size));
    input.seekg(0, std::ios::beg);
    input.read(content.data(), size);
  }
  return content;
}

std::string ReplaceAll(std::string value, const std::string& from,
                       const std::string& to) {
  if (from.empty()) {
    return value;
  }
  std::size_t position = 0;
  while ((position = value.find(from, position)) != std::string::npos) {
    value.replace(position, from.size(), to);
    position += to.size();
  }
  return value;
}

bool SecureEquals(const std::string& left, const std::string& right) {
  if (left.size() != right.size()) {
    return false;
  }
  unsigned char difference = 0;
  for (std::size_t index = 0; index < left.size(); ++index) {
    difference |= static_cast<unsigned char>(left[index] ^ right[index]);
  }
  return difference == 0;
}

void SendJson(httplib::Response& response, int status, const json& value) {
  response.status = status;
  response.set_content(value.dump(), "application/json; charset=utf-8");
  response.set_header("Cache-Control", "no-store");
}

void SendApiError(httplib::Response& response, int status,
                  const std::string& code, const std::string& message) {
  SendJson(response, status, json{{"ok", false}, {"code", code},
                                  {"message", message}});
}

bool ParseInteger(const std::string& value, int fallback, int& out) {
  if (value.empty()) {
    out = fallback;
    return true;
  }
  int parsed = 0;
  const auto result =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc() || result.ptr != value.data() + value.size()) {
    return false;
  }
  out = parsed;
  return true;
}

json ParseBodyOrError(const httplib::Request& request,
                      httplib::Response& response, bool& ok) {
  ok = false;
  json body = json::parse(request.body, nullptr, false);
  if (body.is_discarded()) {
    SendApiError(response, 400, "invalid_json",
                 "request body must be valid JSON");
    return {};
  }
  ok = true;
  return body;
}

// Applies the compact job view for the lifetime of one HTTP handler call.
class JobSummaryScope {
 public:
  explicit JobSummaryScope(bool summary) { rh::SetJobResponseSummary(summary); }
  ~JobSummaryScope() { rh::SetJobResponseSummary(false); }
  JobSummaryScope(const JobSummaryScope&) = delete;
  JobSummaryScope& operator=(const JobSummaryScope&) = delete;
};

// Query flag: absent -> fallback; 1/true/yes/on -> true; 0/false/no/off -> false.
bool QueryFlag(const httplib::Request& request, const char* name,
               bool fallback) {
  if (!request.has_param(name)) {
    return fallback;
  }
  const std::string value = request.get_param_value(name);
  if (value == "1" || value == "true" || value == "yes" || value == "on") {
    return true;
  }
  if (value == "0" || value == "false" || value == "no" || value == "off") {
    return false;
  }
  return fallback;
}

void PrintUsage() {
  std::cout << "RenameHub Local Hub " << rh::version::kVersion << "\n"
            << "Usage: rh-hub [options]\n"
            << "  --host <address>            default 127.0.0.1; non-loopback requires --allow-lan\n"
            << "  --allow-lan                 explicit opt-in to bind a non-loopback IPv4 address\n"
            << "  --lan-confirm <phrase>      must be \"ENABLE LAN ACCESS\" together with --allow-lan\n"
            << "  --loopback-only             ignore persisted LAN config and bind 127.0.0.1\n"
            << "  --port <port>               default 18420\n"
            << "  --data-dir <path>           default LOCALAPPDATA/RenameHub/data\n"
            << "  --web-root <path>           default <exe-dir>/web\n"
            << "  --tls-cert <pem>            NOT supported in this build (use a TLS reverse proxy)\n"
            << "  --tls-key <pem>             NOT supported in this build (use a TLS reverse proxy)\n"
            << "  --tls-proxy                 behind a TLS-terminating proxy: Secure cookies + X-Forwarded-For\n"
            << "  --allowed-origin <origin>   extra allowed Origin (repeatable; for a reverse proxy)\n"
            << "  --allowed-host <host>       extra allowed Host header hostname (repeatable)\n"
            << "  --session-ttl-minutes <n>   login session lifetime (default 480)\n"
            << "  --session-ttl-seconds <n>   test override for the session lifetime\n"
            << "  --lan-max-failures <n>      failed logins before lockout (default 5)\n"
            << "  --lan-lockout-seconds <n>   lockout duration in seconds (default 300)\n"
            << "  --lan-failure-window-seconds <n> failure counting window (default 300)\n"
            << "  --pick <file|folder>        show the native Windows picker\n"
            << "  --cli <preview|apply|undo|list|status> [options]\n"
            << "  --summary                   preview: counts only (omit per-item rows)\n"
            << "  --version\n"
            << "  --help\n";
}

int RunCli(const std::vector<std::string>& arguments) {
  std::string command;
  std::string dataDir = rh::GetDefaultDataDirectory();
  std::string rulesText;
  std::string filtersText;
  std::vector<std::string> paths;
  std::string kind = "file";
  std::string outputMode = "inplace";
  std::string outputDir;
  std::string conflictPolicy = "fail";
  std::string backupDir;
  std::string jobId;
  int limit = 50;
  bool summaryOnly = false;
  auto nextValue = [&](std::size_t& index, const std::string& option,
                       std::string& target) {
    if (index + 1 >= arguments.size()) {
      std::cerr << option << " requires a value\n";
      return false;
    }
    target = arguments[++index];
    return true;
  };
  for (std::size_t index = 2; index < arguments.size(); ++index) {
    const std::string& argument = arguments[index];
    if (argument == "preview" || argument == "apply" || argument == "undo" ||
        argument == "list" || argument == "status") {
      if (command.empty()) {
        command = argument;
        continue;
      }
    }
    std::string value;
    if (argument == "--data-dir") {
      if (!nextValue(index, argument, dataDir)) return 2;
    } else if (argument == "--path") {
      if (!nextValue(index, argument, value)) return 2;
      paths.push_back(value);
    } else if (argument == "--paths-file") {
      if (!nextValue(index, argument, value)) return 2;
      const std::string content = ReadFileText(rh::Utf8ToPath(value));
      std::size_t start = 0;
      for (std::size_t cursor = 0; cursor <= content.size(); ++cursor) {
        if (cursor == content.size() || content[cursor] == '\n') {
          std::string line = content.substr(start, cursor - start);
          while (!line.empty() &&
                 (line.back() == '\r' || line.back() == ' ' ||
                  line.back() == '\t')) {
            line.pop_back();
          }
          std::size_t begin = 0;
          while (begin < line.size() &&
                 (line[begin] == ' ' || line[begin] == '\t')) {
            ++begin;
          }
          line = line.substr(begin);
          if (!line.empty()) paths.push_back(line);
          start = cursor + 1;
        }
      }
    } else if (argument == "--rules") {
      if (!nextValue(index, argument, rulesText)) return 2;
    } else if (argument == "--rules-file") {
      if (!nextValue(index, argument, value)) return 2;
      rulesText = ReadFileText(rh::Utf8ToPath(value));
    } else if (argument == "--filters") {
      if (!nextValue(index, argument, filtersText)) return 2;
    } else if (argument == "--filters-file") {
      if (!nextValue(index, argument, value)) return 2;
      filtersText = ReadFileText(rh::Utf8ToPath(value));
    } else if (argument == "--kind") {
      if (!nextValue(index, argument, kind)) return 2;
    } else if (argument == "--output-mode") {
      if (!nextValue(index, argument, outputMode)) return 2;
    } else if (argument == "--output-dir") {
      if (!nextValue(index, argument, outputDir)) return 2;
    } else if (argument == "--conflict") {
      if (!nextValue(index, argument, conflictPolicy)) return 2;
    } else if (argument == "--backup-dir") {
      if (!nextValue(index, argument, backupDir)) return 2;
    } else if (argument == "--job") {
      if (!nextValue(index, argument, jobId)) return 2;
    } else if (argument == "--limit") {
      if (!nextValue(index, argument, value)) return 2;
      int parsed = 0;
      if (!ParseInteger(value, 50, parsed) || parsed < 1) {
        std::cerr << "invalid limit\n";
        return 2;
      }
      limit = parsed;
    } else if (argument == "--json") {
      // JSON output is always used; flag accepted for clarity.
    } else if (argument == "--summary") {
      summaryOnly = true;
    } else {
      std::cerr << "unknown argument: " << argument << "\n";
      return 2;
    }
  }
  if (command.empty()) {
    std::cerr << "--cli requires a command: preview, apply, undo, list, status\n";
    return 2;
  }
  rh::LocalHub hub(dataDir);
  std::string code;
  std::string message;
  if (!hub.Init(code, message)) {
    std::cerr << "failed to initialize local hub: " << code << ": " << message
              << "\n";
    return 1;
  }
  int status = 200;
  json result;
  if (command == "status") {
    result = hub.Health();
  } else if (command == "list") {
    result = hub.Jobs(limit, status, code, message);
  } else if (command == "undo") {
    if (jobId.empty()) {
      std::cerr << "--job is required for undo\n";
      return 2;
    }
    result = hub.Undo(jobId, status, code, message);
  } else {
    if (paths.empty()) {
      std::cerr << "at least one --path or --paths-file is required\n";
      return 2;
    }
    if (rulesText.empty()) {
      std::cerr << "--rules or --rules-file is required\n";
      return 2;
    }
    json request;
    request["paths"] = paths;
    request["kind"] = kind;
    const json rules = json::parse(rulesText, nullptr, false);
    if (rules.is_discarded()) {
      std::cerr << "rules are not valid JSON\n";
      return 2;
    }
    request["rules"] = rules;
    if (!filtersText.empty()) {
      const json filters = json::parse(filtersText, nullptr, false);
      if (filters.is_discarded()) {
        std::cerr << "filters are not valid JSON\n";
        return 2;
      }
      request["filters"] = filters;
    }
    if (outputMode != "inplace" || !outputDir.empty()) {
      request["output"] = {{"mode", outputMode}, {"dir", outputDir}};
    }
    if (conflictPolicy != "fail" || !backupDir.empty()) {
      request["conflict"] = {{"policy", conflictPolicy},
                             {"backup_dir", backupDir}};
    }
    if (command == "preview") {
      if (summaryOnly) {
        request["summary"] = true;
      }
      result = hub.Preview(request, status, code, message);
    } else {
      result = hub.Apply(request, status, code, message);
    }
  }
  std::cout << result.dump(2) << "\n";
  const bool ok = result.value("ok", false);
  return ok ? 0 : 1;
}

bool IsLoopbackHost(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

// ---------------------------------------------------------------------------
// LAN access (WEB-007 / DEP-015) helpers
// ---------------------------------------------------------------------------

constexpr const char* kLanConfirmPhrase = "ENABLE LAN ACCESS";
constexpr const char* kSessionCookieName = "rh_session";

// Removes the per-process loopback token <meta> tag from the SPA shell. LAN
// pages must never carry a token that any LAN client could read.
std::string StripRhTokenMeta(std::string html) {
  const std::string marker = "<meta name=\"rh-token\"";
  std::size_t position = html.find(marker);
  while (position != std::string::npos) {
    const std::size_t end = html.find('>', position);
    if (end == std::string::npos) {
      break;
    }
    html.erase(position, end - position + 1);
    while (position < html.size() &&
           (html[position] == ' ' || html[position] == '\t')) {
      ++position;
    }
    if (position < html.size() && html[position] == '\r') {
      ++position;
    }
    if (position < html.size() && html[position] == '\n') {
      html.erase(position, 1);
    }
    position = html.find(marker, position);
  }
  return html;
}

bool IsLoopbackPeer(const std::string& address) {
  const std::string value =
      rh::hubauth::AsciiLower(rh::hubauth::TrimAscii(address));
  if (value == "::1" || value == "localhost") {
    return true;
  }
  if (value.rfind("127.", 0) == 0) {
    return true;
  }
  if (value.rfind("::ffff:127.", 0) == 0) {
    return true;
  }
  return false;
}

std::filesystem::path LanControlTokenPath(const std::string& dataDir) {
  return rh::Utf8ToPath(dataDir) / L"lan-control.token";
}

std::string ReadLocalControlToken(const std::string& dataDir) {
  const std::string text = ReadFileText(LanControlTokenPath(dataDir));
  const std::string token = rh::hubauth::TrimAscii(text);
  if (token.size() != 64 || !rh::hubauth::IsHexString(token)) {
    return {};
  }
  return token;
}

bool WriteLocalControlToken(const std::string& dataDir, std::string& token) {
  token = rh::hubauth::RandomHex(32);
  if (token.empty()) {
    return false;
  }
  std::ofstream output(LanControlTokenPath(dataDir),
                       std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output << token << "\n";
  output.close();
  return static_cast<bool>(output);
}

void RemoveLocalControlToken(const std::string& dataDir) {
  std::error_code ignored;
  std::filesystem::remove(LanControlTokenPath(dataDir), ignored);
}

void WriteLanStateFile(const std::string& dataDir, bool lanMode,
                       const std::string& bindAddress, int port,
                       bool tlsProxy,
                       const std::string& fallbackReason = "") {
  json state = {
      {"schema", 1},
      {"mode", lanMode ? "lan" : "loopback"},
      {"bind_address", lanMode ? bindAddress : "127.0.0.1"},
      {"port", port},
      {"auth_required", lanMode},
      {"tls", "none"},
      {"tls_proxy", tlsProxy},
      {"updated_at", rh::hubauth::Iso8601Now()},
  };
  if (!fallbackReason.empty()) {
    state["fallback"] = true;
    state["fallback_reason"] = fallbackReason;
  }
  std::ofstream output(rh::Utf8ToPath(dataDir) / L"lan-access-state.json",
                       std::ios::binary | std::ios::trunc);
  if (output) {
    output << state.dump(2) << "\n";
  }
}

std::string BuildSessionCookie(const std::string& token, int maxAgeSeconds,
                               bool secure) {
  std::string cookie = std::string(kSessionCookieName) + "=" + token +
                       "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
                       std::to_string(maxAgeSeconds);
  if (secure) {
    cookie += "; Secure";
  }
  return cookie;
}

std::string BuildExpiredSessionCookie(bool secure) {
  return BuildSessionCookie("", 0, secure);
}

struct ModeSnapshot {
  bool lanMode = false;
  std::string bindAddress = "127.0.0.1";
  rh::hubauth::OriginPolicy origin;
};

struct HubRuntime {
  mutable std::mutex stateMutex;
  bool lanMode = false;
  std::string bindAddress = "127.0.0.1";
  rh::hubauth::OriginPolicy origin;
  bool tlsProxy = false;
  std::string dataDir;
  std::string loopbackToken;

  std::mutex controlMutex;
  std::condition_variable controlCv;
  std::uint64_t generation = 0;
  bool stopRequested = false;
  std::string pendingHost = "127.0.0.1";
  bool pendingLan = false;

  ModeSnapshot Snapshot() const {
    std::lock_guard<std::mutex> lock(stateMutex);
    ModeSnapshot snapshot;
    snapshot.lanMode = lanMode;
    snapshot.bindAddress = bindAddress;
    snapshot.origin = origin;
    return snapshot;
  }

  void ApplyMode(bool lan, const std::string& bind) {
    std::lock_guard<std::mutex> lock(stateMutex);
    lanMode = lan;
    bindAddress = lan ? bind : "127.0.0.1";
    origin.lanMode = lan;
    origin.bindAddress = bindAddress;
  }

  void RequestRestart(const std::string& host, bool lan) {
    {
      std::lock_guard<std::mutex> lock(controlMutex);
      pendingHost = host;
      pendingLan = lan;
      ++generation;
    }
    controlCv.notify_all();
  }
};

std::wstring CurrentExecutablePathW() {
  std::wstring buffer(32768, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                          static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  buffer.resize(length);
  return buffer;
}

// Runs inside a short-lived child process spawned by the Hub. It shows the
// real Windows Explorer dialog and writes the selected absolute paths
// (UTF-8, one per line) to --out.
int RunNativePicker(const std::string& mode, const std::string& outPath,
                    bool multiple) {
  const HRESULT init =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  IFileOpenDialog* dialog = nullptr;
  const HRESULT createResult = CoCreateInstance(
      CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
      IID_IFileOpenDialog, reinterpret_cast<void**>(&dialog));
  if (FAILED(createResult) || dialog == nullptr) {
    if (SUCCEEDED(init)) {
      CoUninitialize();
    }
    return 3;
  }
  DWORD options = 0;
  dialog->GetOptions(&options);
  options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
  if (multiple) {
    options |= FOS_ALLOWMULTISELECT;
  }
  if (mode == "folder") {
    options |= FOS_PICKFOLDERS;
  } else {
    options |= FOS_FILEMUSTEXIST;
  }
  dialog->SetOptions(options);
  dialog->SetTitle(mode == "folder" ? L"选择文件夹" : L"选择文件");
  const HRESULT showResult = dialog->Show(nullptr);
  std::string output;
  int exitCode = 1;
  if (SUCCEEDED(showResult)) {
    IShellItemArray* results = nullptr;
    if (SUCCEEDED(dialog->GetResults(&results)) && results != nullptr) {
      DWORD count = 0;
      results->GetCount(&count);
      for (DWORD index = 0; index < count; ++index) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(results->GetItemAt(index, &item)) && item != nullptr) {
          PWSTR path = nullptr;
          if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) &&
              path != nullptr) {
            output += rh::PathToUtf8(std::filesystem::path(path));
            output += "\n";
            CoTaskMemFree(path);
          }
          item->Release();
        }
      }
      results->Release();
      if (!output.empty()) {
        exitCode = 0;
      }
    }
  }
  dialog->Release();
  if (SUCCEEDED(init)) {
    CoUninitialize();
  }
  std::ofstream file(rh::Utf8ToPath(outPath), std::ios::binary | std::ios::trunc);
  if (file) {
    file.write(output.data(), static_cast<std::streamsize>(output.size()));
    file.close();
  }
  return exitCode;
}

struct PickerWindowSearch {
  DWORD pid = 0;
  HWND window = nullptr;
};

BOOL CALLBACK FindPickerWindowProc(HWND hwnd, LPARAM lParam) {
  auto* search = reinterpret_cast<PickerWindowSearch*>(lParam);
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == search->pid && IsWindowVisible(hwnd)) {
    wchar_t title[128] = {0};
    GetWindowTextW(hwnd, title, 128);
    if (wcsstr(title, L"选择") != nullptr) {
      search->window = hwnd;
      return FALSE;
    }
  }
  return TRUE;
}

// The Hub runs in the background, so the picker dialog can open behind the
// browser. Poll briefly for the dialog window and bring it to the front.
void BringPickerToFront(HANDLE process) {
  for (int attempt = 0; attempt < 50; ++attempt) {
    if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
      return;
    }
    PickerWindowSearch search;
    search.pid = GetProcessId(process);
    EnumWindows(FindPickerWindowProc, reinterpret_cast<LPARAM>(&search));
    if (search.window != nullptr) {
      SetForegroundWindow(search.window);
      BringWindowToTop(search.window);
      return;
    }
    Sleep(100);
  }
}

std::vector<std::string> RunPickerChild(const std::string& mode, bool multiple,
                                        std::string& error) {
  error.clear();
  std::vector<std::string> paths;
  const std::wstring exe = CurrentExecutablePathW();
  if (exe.empty()) {
    error = "could not resolve hub executable path";
    return paths;
  }
  wchar_t tempDirectory[MAX_PATH] = {0};
  const DWORD tempLength = GetTempPathW(MAX_PATH, tempDirectory);
  if (tempLength == 0 || tempLength >= MAX_PATH) {
    error = "could not resolve temp directory";
    return paths;
  }
  const std::filesystem::path outputPath =
      std::filesystem::path(tempDirectory) /
      (std::wstring(L"renamehub-pick-") +
       rh::Utf8ToPath(rh::GenerateRandomHex(8)).wstring() + L".txt");
  std::wstring command = L"\"" + exe + L"\" --pick " +
                         (mode == "folder" ? L"folder" : L"file") +
                         L" --out \"" + outputPath.wstring() + L"\"";
  if (!multiple) {
    command += L" --single";
  }
  std::vector<wchar_t> mutableCommand(command.begin(), command.end());
  mutableCommand.push_back(L'\0');
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
    error = "could not start native picker";
    return paths;
  }
  BringPickerToFront(process.hProcess);
  const DWORD wait = WaitForSingleObject(process.hProcess, 600000);
  if (wait == WAIT_TIMEOUT) {
    TerminateProcess(process.hProcess, 1);
    WaitForSingleObject(process.hProcess, 5000);
  }
  DWORD exitCode = 0;
  GetExitCodeProcess(process.hProcess, &exitCode);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (exitCode == 0) {
    std::ifstream input(outputPath, std::ios::binary);
    std::string line;
    while (std::getline(input, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (!line.empty()) {
        paths.push_back(line);
      }
    }
  } else if (exitCode != 1) {
    error = "native picker failed";
  }
  std::error_code ignored;
  std::filesystem::remove(outputPath, ignored);
  return paths;
}

std::string MimeTypeFor(const std::string& fileName) {
  if (fileName.size() >= 3 && fileName.substr(fileName.size() - 3) == ".js") {
    return "text/javascript; charset=utf-8";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".css") {
    return "text/css; charset=utf-8";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".svg") {
    return "image/svg+xml";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".ico") {
    return "image/x-icon";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".png") {
    return "image/png";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".jpg") {
    return "image/jpeg";
  }
  if (fileName.size() >= 5 && fileName.substr(fileName.size() - 5) == ".json") {
    return "application/json; charset=utf-8";
  }
  return "application/octet-stream";
}

}  // namespace

int main() {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  int argc = 0;
  wchar_t** wideArguments = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (wideArguments == nullptr) {
    std::cerr << "failed to read command line arguments\n";
    return 2;
  }
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc));
  for (int index = 0; index < argc; ++index) {
    arguments.push_back(
        rh::PathToUtf8(std::filesystem::path(wideArguments[index])));
  }
  LocalFree(wideArguments);

  if (arguments.size() >= 2 && arguments[1] == "--cli") {
    return RunCli(arguments);
  }

  if (arguments.size() >= 2 && arguments[1] == "--pick") {
    std::string mode = "file";
    std::string outPath;
    bool multiple = true;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
      const std::string& argument = arguments[index];
      if (argument == "--pick" && index + 1 < arguments.size()) {
        mode = arguments[++index];
      } else if (argument == "--out" && index + 1 < arguments.size()) {
        outPath = arguments[++index];
      } else if (argument == "--single") {
        multiple = false;
      }
    }
    if (outPath.empty()) {
      return 2;
    }
    return RunNativePicker(mode, outPath, multiple);
  }

  std::string host = "127.0.0.1";
  bool hostExplicit = false;
  int port = 18420;
  std::string dataDir = rh::GetDefaultDataDirectory();
  std::string webRoot =
      rh::PathToUtf8(rh::Utf8ToPath(rh::GetExecutableDirectory()) / L"web");
  bool allowLan = false;
  std::string lanConfirm;
  bool loopbackOnly = false;
  std::string tlsCert;
  std::string tlsKey;
  bool tlsProxy = false;
  std::vector<std::string> allowedOrigins;
  std::vector<std::string> allowedHosts;
  int sessionTtlMinutes = 480;
  int sessionTtlSecondsOverride = 0;
  int lanMaxFailures = 5;
  int lanLockoutSeconds = 300;
  int lanFailureWindowSeconds = 300;

  for (std::size_t index = 1; index < arguments.size(); ++index) {
    const std::string argument = arguments[index];
    if (argument == "--version") {
      std::cout << rh::version::kProductName << " " << rh::version::kVersion
                << " (" << rh::version::kGitCommit << ")\n";
      return 0;
    }
    if (argument == "--help" || argument == "-h") {
      PrintUsage();
      return 0;
    }
    if (argument == "--allow-lan") {
      allowLan = true;
      continue;
    }
    if (argument == "--loopback-only") {
      loopbackOnly = true;
      continue;
    }
    if (argument == "--tls-proxy") {
      tlsProxy = true;
      continue;
    }
    if (argument == "--host" || argument == "--port" ||
        argument == "--data-dir" || argument == "--web-root" ||
        argument == "--lan-confirm" || argument == "--tls-cert" ||
        argument == "--tls-key" || argument == "--allowed-origin" ||
        argument == "--allowed-host" || argument == "--session-ttl-minutes" ||
        argument == "--session-ttl-seconds" || argument == "--lan-max-failures" ||
        argument == "--lan-lockout-seconds" ||
        argument == "--lan-failure-window-seconds") {
      if (index + 1 >= arguments.size()) {
        std::cerr << argument << " requires a value\n";
        return 2;
      }
      const std::string value = arguments[++index];
      if (argument == "--host") {
        host = value;
        hostExplicit = true;
      } else if (argument == "--port") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 65535) {
          std::cerr << "invalid port\n";
          return 2;
        }
        port = parsed;
      } else if (argument == "--data-dir") {
        dataDir = value;
      } else if (argument == "--web-root") {
        webRoot = value;
      } else if (argument == "--lan-confirm") {
        lanConfirm = value;
      } else if (argument == "--tls-cert") {
        tlsCert = value;
      } else if (argument == "--tls-key") {
        tlsKey = value;
      } else if (argument == "--allowed-origin") {
        allowedOrigins.push_back(value);
      } else if (argument == "--allowed-host") {
        allowedHosts.push_back(rh::hubauth::AsciiLower(
            rh::hubauth::TrimAscii(value)));
      } else if (argument == "--session-ttl-minutes") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 10080) {
          std::cerr << "invalid session ttl minutes\n";
          return 2;
        }
        sessionTtlMinutes = parsed;
      } else if (argument == "--session-ttl-seconds") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 10080 * 60) {
          std::cerr << "invalid session ttl seconds\n";
          return 2;
        }
        sessionTtlSecondsOverride = parsed;
      } else if (argument == "--lan-max-failures") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 100) {
          std::cerr << "invalid lan max failures\n";
          return 2;
        }
        lanMaxFailures = parsed;
      } else if (argument == "--lan-lockout-seconds") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 86400) {
          std::cerr << "invalid lan lockout seconds\n";
          return 2;
        }
        lanLockoutSeconds = parsed;
      } else {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 86400) {
          std::cerr << "invalid lan failure window seconds\n";
          return 2;
        }
        lanFailureWindowSeconds = parsed;
      }
      continue;
    }
    std::cerr << "unknown argument: " << argument << "\n";
    return 2;
  }

  // TLS is intentionally not advertised: this build has no OpenSSL and
  // cpp-httplib is compiled without TLS. Fail loudly instead of pretending.
  if (!tlsCert.empty() || !tlsKey.empty()) {
    std::cerr
        << "TLS is not supported by this build: rh-hub was compiled without "
           "OpenSSL, so --tls-cert/--tls-key cannot be honoured.\n"
        << "Do not expose the Hub directly to untrusted networks. Terminate TLS "
           "at a reverse proxy and run the Hub behind it with "
           "--tls-proxy --allowed-origin https://<public-host> "
           "(see packaging/windows/LAN-ACCESS.md).\n";
    return 2;
  }
  if (tlsProxy && allowedOrigins.empty() && allowedHosts.empty()) {
    std::cerr
        << "--tls-proxy requires at least one --allowed-origin or "
           "--allowed-host so reverse-proxied Host/Origin headers can be "
           "validated\n";
    return 2;
  }
  if (allowLan && loopbackOnly) {
    std::cerr << "--allow-lan cannot be combined with --loopback-only\n";
    return 2;
  }

  std::vector<std::string> normalizedOrigins;
  for (const std::string& origin : allowedOrigins) {
    const std::string normalized = rh::hubauth::NormalizeOrigin(origin);
    if (normalized.empty()) {
      std::cerr << "invalid --allowed-origin: " << origin << "\n";
      return 2;
    }
    normalizedOrigins.push_back(normalized);
  }

  std::error_code ec;
  dataDir = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(dataDir), ec));
  webRoot = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(webRoot), ec));

  // Resolve the effective bind mode.
  //   * explicit --host: loopback => loopback; non-loopback => requires
  //     --allow-lan + --lan-confirm "ENABLE LAN ACCESS".
  //   * --loopback-only: always loopback, ignoring persisted LAN state.
  //   * no --host: follow <data-dir>/lan-access.json when it is an effective
  //     explicit opt-in; otherwise loopback (the default).
  bool lanMode = false;
  std::string bindHost = "127.0.0.1";
  bool explicitLoopback = loopbackOnly || (hostExplicit && IsLoopbackHost(host));
  if (allowLan) {
    if (!hostExplicit || IsLoopbackHost(host)) {
      std::cerr << "--allow-lan requires --host <non-loopback IPv4 address>\n";
      return 2;
    }
    if (rh::hubauth::TrimAscii(lanConfirm) != kLanConfirmPhrase) {
      std::cerr << "--allow-lan requires --lan-confirm \"" << kLanConfirmPhrase
                << "\" (explicit confirmation)\n";
      return 2;
    }
    if (!rh::hubauth::IsValidLanBindAddress(host)) {
      std::cerr << "invalid LAN bind address: " << host
                << " (expected 0.0.0.0 or a non-loopback unicast IPv4 address)\n";
      return 2;
    }
    lanMode = true;
    bindHost = rh::hubauth::TrimAscii(host);
  } else if (hostExplicit && !IsLoopbackHost(host)) {
    std::cerr << "refusing non-loopback --host " << host
              << " without --allow-lan --lan-confirm \"" << kLanConfirmPhrase
              << "\" (default is loopback only)\n";
    return 2;
  } else if (!explicitLoopback && !hostExplicit) {
    rh::hubauth::LanConfig persisted;
    std::string configError;
    const auto configPath =
        rh::Utf8ToPath(dataDir) / L"lan-access.json";
    if (rh::hubauth::ReadLanConfigFile(configPath, persisted, configError) &&
        rh::hubauth::IsLanConfigEffective(persisted)) {
      lanMode = true;
      bindHost = persisted.bindAddress;
      std::cout << "LAN access: following persisted opt-in from "
                << rh::PathToUtf8(configPath) << " (bind " << bindHost << ")\n";
    } else if (rh::hubauth::ReadLanConfigFile(configPath, persisted, configError) &&
               persisted.enabled) {
      std::cerr << "LAN access: persisted config is not effective ("
                << configError << "); staying on 127.0.0.1\n";
    }
  }

  // A TLS-terminating reverse proxy must front a LAN-mode Hub (login required,
  // no embedded page token). Loopback mode embeds a token that any proxied
  // client could read, so --tls-proxy is refused there.
  if (tlsProxy && !lanMode) {
    std::cerr
        << "--tls-proxy requires LAN mode (--allow-lan --lan-confirm \""
        << kLanConfirmPhrase << "\" --host <non-loopback IPv4>, or a persisted "
        << "LAN opt-in)\n";
    return 2;
  }

  rh::LocalHub hub(dataDir);
  std::string code;
  std::string message;
  if (!hub.Init(code, message)) {
    std::cerr << "failed to initialize local hub: " << code << ": " << message
              << "\n";
    return 1;
  }

  const std::string loopbackToken = rh::GenerateRandomHex(32);
  if (loopbackToken.empty()) {
    std::cerr << "failed to generate local session token\n";
    return 1;
  }

  rh::hubauth::AuthManager auth;
  rh::hubauth::AuthManager::Options authOptions;
  authOptions.dataDir = rh::Utf8ToPath(dataDir);
  authOptions.sessionTtlSeconds =
      sessionTtlSecondsOverride > 0 ? sessionTtlSecondsOverride
                                    : sessionTtlMinutes * 60;
  authOptions.idleTimeoutSeconds =
      std::min(authOptions.sessionTtlSeconds, 2 * 3600);
  authOptions.maxFailures = lanMaxFailures;
  authOptions.failureWindowSeconds = lanFailureWindowSeconds;
  authOptions.lockoutSeconds = lanLockoutSeconds;
  std::string authError;
  if (!auth.Init(authOptions, authError)) {
    std::cerr << "failed to initialize LAN auth: " << authError << "\n";
    return 1;
  }

  if (lanMode) {
    std::string user;
    std::string generatedPassword;
    bool generated = false;
    std::string bootstrapError;
    if (!auth.EnsureBootstrap(user, generatedPassword, generated,
                              bootstrapError)) {
      std::cerr << "LAN auth bootstrap failed: " << bootstrapError << "\n";
      return 1;
    }
    rh::hubauth::LanConfig config;
    config.enabled = true;
    config.confirmed = true;
    config.bindAddress = bindHost;
    config.requireAuthentication = true;
    config.updatedAt = rh::hubauth::Iso8601Now();
    config.updatedBy = "rh-hub";
    std::string configError;
    if (!rh::hubauth::WriteLanConfigFile(
            rh::Utf8ToPath(dataDir) / L"lan-access.json", config,
            configError)) {
      std::cerr << "failed to persist LAN config: " << configError << "\n";
      return 1;
    }
    std::string controlToken;
    if (!WriteLocalControlToken(dataDir, controlToken)) {
      std::cerr << "failed to write local LAN control token\n";
      return 1;
    }
    if (generated) {
      std::cout << "LAN access: generated first-run credentials for user '"
                << user << "'.\n"
                << "Read the one-time credentials file (deleted after the "
                   "first login): "
                << rh::PathToUtf8(auth.OnceCredentialsPath()) << "\n";
    }
    auth.Audit("lan_enabled", "", "local", "", "",
               "bind=" + bindHost + " source=startup credentials_generated=" +
                   (generated ? "true" : "false"));
  } else {
    // Loopback mode never keeps a LAN control token around.
    RemoveLocalControlToken(dataDir);
  }

  rh::hubauth::OriginPolicy initialPolicy;
  initialPolicy.lanMode = lanMode;
  initialPolicy.bindAddress = bindHost;
  initialPolicy.port = port;
  initialPolicy.allowedOrigins = normalizedOrigins;
  initialPolicy.allowedHosts = allowedHosts;
  initialPolicy.tlsProxy = tlsProxy;

  HubRuntime runtime;
  runtime.lanMode = lanMode;
  runtime.bindAddress = bindHost;
  runtime.origin = initialPolicy;
  runtime.tlsProxy = tlsProxy;
  runtime.dataDir = dataDir;
  runtime.loopbackToken = loopbackToken;

  const auto hubStartedAt = std::chrono::steady_clock::now();
  const int lanSessionTtl = authOptions.sessionTtlSeconds;

  auto clientIp = [&](const httplib::Request& request) -> std::string {
    std::string ip = request.remote_addr;
    if (tlsProxy) {
      const std::string forwarded = request.get_header_value("X-Forwarded-For");
      if (!forwarded.empty()) {
        const std::size_t comma = forwarded.find(',');
        const std::string first = rh::hubauth::TrimAscii(
            comma == std::string::npos ? forwarded : forwarded.substr(0, comma));
        if (!first.empty() && first.size() <= 64) {
          ip = first;
        }
      }
    }
    return ip;
  };

  auto isUnsafeMethod = [](const std::string& method) {
    return method == "POST" || method == "PUT" || method == "PATCH" ||
           method == "DELETE";
  };

  auto requireAuth = [&](const httplib::Request& request,
                         httplib::Response& response) -> bool {
    const ModeSnapshot snapshot = runtime.Snapshot();
    const std::string hostHeader = request.get_header_value("Host");
    if (!snapshot.origin.IsAllowedHost(hostHeader)) {
      SendApiError(response, 403, "host_not_allowed",
                   "request Host header is not allowed");
      return false;
    }
    const std::string originHeader = request.get_header_value("Origin");
    const std::string refererHeader = request.get_header_value("Referer");
    const std::string method = request.method;
    if (snapshot.lanMode) {
      std::string sessionToken;
      if (!rh::hubauth::ExtractCookieValue(request.get_header_value("Cookie"),
                                           kSessionCookieName, sessionToken)) {
        SendApiError(response, 401, "authentication_required",
                     "login is required for LAN access");
        return false;
      }
      std::string user;
      std::string sessionError;
      if (!auth.ValidateSession(sessionToken, user, sessionError)) {
        SendApiError(response, 401, "session_invalid",
                     "login session is missing or expired");
        return false;
      }
      // Any request that carries an Origin must come from an allowed origin.
      if (!originHeader.empty() &&
          !snapshot.origin.IsAllowedOrigin(originHeader, hostHeader)) {
        auth.Audit("origin_rejected", clientIp(request), user, method,
                   request.path, "origin=" + originHeader);
        SendApiError(response, 403, "origin_not_allowed",
                     "cross-origin requests are not allowed");
        return false;
      }
      // State-changing requests require a same-origin Origin or Referer.
      if (isUnsafeMethod(method)) {
        if (originHeader.empty() && refererHeader.empty()) {
          auth.Audit("csrf_origin_required", clientIp(request), user, method,
                     request.path, "missing Origin/Referer");
          SendApiError(response, 403, "csrf_origin_required",
                       "state-changing requests require a same-origin Origin or "
                       "Referer header");
          return false;
        }
        if (originHeader.empty() &&
            !snapshot.origin.IsAllowedOrigin(refererHeader, hostHeader)) {
          auth.Audit("origin_rejected", clientIp(request), user, method,
                     request.path, "referer=" + refererHeader);
          SendApiError(response, 403, "origin_not_allowed",
                       "cross-origin requests are not allowed");
          return false;
        }
      }
      return true;
    }
    // Loopback mode keeps the historical X-RH-Token flow.
    const std::string supplied = request.get_header_value("X-RH-Token");
    if (supplied.empty() ||
        !SecureEquals(supplied, runtime.loopbackToken)) {
      SendApiError(response, 401, "unauthorized",
                   "missing or invalid session token");
      return false;
    }
    if (!originHeader.empty() &&
        !snapshot.origin.IsAllowedOrigin(originHeader, hostHeader)) {
      SendApiError(response, 403, "origin_not_allowed",
                   "cross-origin requests are not allowed");
      return false;
    }
    return true;
  };

  httplib::Server server;
  server.set_payload_max_length(8 * 1024 * 1024);
  server.set_pre_routing_handler(
      [&](const httplib::Request& request,
          httplib::Response& response) -> httplib::Server::HandlerResponse {
        const ModeSnapshot snapshot = runtime.Snapshot();
        if (!snapshot.origin.IsAllowedHost(
                request.get_header_value("Host"))) {
          SendApiError(response, 403, "host_not_allowed",
                       "request Host header is not allowed");
          return httplib::Server::HandlerResponse::Handled;
        }
        // Reject foreign origins early for every route (including the static
        // shell and the public auth status endpoint). Requests without an
        // Origin header (CLI, desktop, tests) keep working.
        const std::string originHeader = request.get_header_value("Origin");
        if (!originHeader.empty() &&
            !snapshot.origin.IsAllowedOrigin(
                originHeader, request.get_header_value("Host"))) {
          auth.Audit("origin_rejected", clientIp(request), "", request.method,
                     request.path, "origin=" + originHeader);
          SendApiError(response, 403, "origin_not_allowed",
                       "cross-origin requests are not allowed");
          return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
      });
  server.set_post_routing_handler([](const httplib::Request& request,
                                     httplib::Response& response) {
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("X-Frame-Options", "DENY");
    response.set_header("Referrer-Policy", "no-referrer");
    // The health endpoint is intentionally readable cross-origin so the
    // separate Go control console (127.0.0.1:18081) can probe the local
    // workbench. It exposes no files or secrets and still requires the
    // session in LAN mode.
    response.set_header(
        "Cross-Origin-Resource-Policy",
        request.path == "/api/v1/health" ? "cross-origin" : "same-origin");
    response.set_header("Permissions-Policy",
                        "camera=(), microphone=(), geolocation=()");
    response.set_header(
        "Content-Security-Policy",
        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
        "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; "
        "frame-ancestors 'none'; base-uri 'self'; form-action 'self'");
  });

  // ---------------------------------------------------------------------
  // Public authentication / LAN status endpoints
  // ---------------------------------------------------------------------
  server.Get("/api/v1/auth/status",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               const ModeSnapshot snapshot = runtime.Snapshot();
               const json health = hub.Health();
               json data = {
                   {"status", health.value("data", json::object())
                                  .value("status", "ok")},
                   {"component", "local-hub"},
                   {"version", rh::version::kVersion},
                   {"git_commit", rh::version::kGitCommit},
                   {"db", health.value("data", json::object())
                              .value("db", "unknown")},
                   {"uptime_s",
                    health.value("data", json::object())
                        .value("uptime_s", 0)},
                   {"mode", snapshot.lanMode ? "lan" : "loopback"},
                   {"auth_required", snapshot.lanMode},
                   {"authenticated", !snapshot.lanMode},
                   {"bind_address",
                    snapshot.lanMode ? snapshot.bindAddress : "127.0.0.1"},
                   {"port", port},
                   {"tls", "none"},
                   {"tls_proxy", tlsProxy},
                   {"setup_pending", snapshot.lanMode && auth.SetupPending()},
                   {"credentials_file", "lan-credentials-once.txt"},
               };
               if (snapshot.lanMode) {
                 std::string sessionToken;
                 std::string user;
                 std::string sessionError;
                 if (rh::hubauth::ExtractCookieValue(
                         request.get_header_value("Cookie"), kSessionCookieName,
                         sessionToken) &&
                     auth.ValidateSession(sessionToken, user, sessionError)) {
                   data["authenticated"] = true;
                   data["username"] = user;
                 }
               }
               SendJson(response, 200, json{{"ok", true}, {"data", data}});
             });

  server.Post("/api/v1/auth/login",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const ModeSnapshot snapshot = runtime.Snapshot();
                const std::string hostHeader = request.get_header_value("Host");
                const std::string originHeader =
                    request.get_header_value("Origin");
                const std::string refererHeader =
                    request.get_header_value("Referer");
                if ((!originHeader.empty() &&
                     !snapshot.origin.IsAllowedOrigin(originHeader,
                                                      hostHeader)) ||
                    (originHeader.empty() && !refererHeader.empty() &&
                     !snapshot.origin.IsAllowedOrigin(refererHeader,
                                                      hostHeader))) {
                  auth.Audit("origin_rejected", clientIp(request), "", "POST",
                             request.path,
                             originHeader.empty() ? "referer=" + refererHeader
                                                  : "origin=" + originHeader);
                  SendApiError(response, 403, "origin_not_allowed",
                               "cross-origin requests are not allowed");
                  return;
                }
                if (!snapshot.lanMode) {
                  SendApiError(response, 409, "lan_disabled",
                               "LAN access is not enabled; loopback mode uses "
                               "the local page token");
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                if (!body.is_object() || !body.contains("username") ||
                    !body.contains("password") ||
                    !body["username"].is_string() ||
                    !body["password"].is_string()) {
                  SendApiError(response, 422, "invalid_request",
                               "username and password are required");
                  return;
                }
                const std::string username =
                    body["username"].get<std::string>();
                const std::string password =
                    body["password"].get<std::string>();
                if (username.size() > 128 || password.size() > 512) {
                  SendApiError(response, 422, "invalid_request",
                               "username or password is too long");
                  return;
                }
                std::string sessionToken;
                int retryAfter = 0;
                std::string loginError;
                const auto result = auth.Login(username, password,
                                               clientIp(request), sessionToken,
                                               retryAfter, loginError);
                if (result == rh::hubauth::LoginResult::Ok) {
                  response.set_header(
                      "Set-Cookie",
                      BuildSessionCookie(sessionToken, lanSessionTtl,
                                         tlsProxy));
                  SendJson(response, 200,
                           json{{"ok", true},
                                {"data",
                                 {{"username", auth.Username()},
                                  {"mode", "lan"},
                                  {"expires_in", lanSessionTtl}}}});
                  return;
                }
                if (result == rh::hubauth::LoginResult::Locked) {
                  if (retryAfter > 0) {
                    response.set_header("Retry-After",
                                        std::to_string(retryAfter));
                  }
                  SendJson(response, 429,
                           json{{"ok", false},
                                {"code", "too_many_attempts"},
                                {"message",
                                 "too many failed login attempts; try again "
                                 "later"},
                                {"retry_after", retryAfter}});
                  return;
                }
                if (result == rh::hubauth::LoginResult::Error) {
                  SendApiError(response, 500, "login_failed",
                               loginError.empty() ? "login failed"
                                                  : loginError);
                  return;
                }
                SendApiError(response, 401, "invalid_credentials",
                             "invalid username or password");
              });

  server.Post("/api/v1/auth/logout",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const ModeSnapshot snapshot = runtime.Snapshot();
                const std::string hostHeader = request.get_header_value("Host");
                const std::string originHeader =
                    request.get_header_value("Origin");
                const std::string refererHeader =
                    request.get_header_value("Referer");
                if ((!originHeader.empty() &&
                     !snapshot.origin.IsAllowedOrigin(originHeader,
                                                      hostHeader)) ||
                    (originHeader.empty() && !refererHeader.empty() &&
                     !snapshot.origin.IsAllowedOrigin(refererHeader,
                                                      hostHeader))) {
                  auth.Audit("origin_rejected", clientIp(request), "", "POST",
                             request.path,
                             originHeader.empty() ? "referer=" + refererHeader
                                                  : "origin=" + originHeader);
                  SendApiError(response, 403, "origin_not_allowed",
                               "cross-origin requests are not allowed");
                  return;
                }
                std::string sessionToken;
                if (rh::hubauth::ExtractCookieValue(
                        request.get_header_value("Cookie"), kSessionCookieName,
                        sessionToken)) {
                  auth.Logout(sessionToken);
                }
                response.set_header(
                    "Set-Cookie", BuildExpiredSessionCookie(tlsProxy));
                SendJson(response, 200,
                         json{{"ok", true},
                              {"data",
                               {{"mode", snapshot.lanMode ? "lan" : "loopback"},
                                {"authenticated", false}}}});
              });

  server.Get("/api/v1/lan/status",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               const ModeSnapshot snapshot = runtime.Snapshot();
               json data = {
                   {"mode", snapshot.lanMode ? "lan" : "loopback"},
                   {"bind_address",
                    snapshot.lanMode ? snapshot.bindAddress : "127.0.0.1"},
                   {"port", port},
                   {"auth_required", snapshot.lanMode},
                   {"tls", "none"},
                   {"tls_proxy", tlsProxy},
                   {"setup_pending", snapshot.lanMode && auth.SetupPending()},
                   {"credentials_file", "lan-credentials-once.txt"},
                   {"username", snapshot.lanMode ? auth.Username() : ""},
                   {"allowed_origins", normalizedOrigins},
                   {"allowed_hosts", allowedHosts},
               };
               SendJson(response, 200, json{{"ok", true}, {"data", data}});
             });

  server.Post("/api/v1/lan/enable",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const ModeSnapshot snapshot = runtime.Snapshot();
                if (!requireAuth(request, response)) {
                  return;
                }
                if (snapshot.lanMode) {
                  SendApiError(response, 409, "already_enabled",
                               "LAN access is already enabled");
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                if (!body.is_object() ||
                    !body.contains("confirm") ||
                    !body["confirm"].is_string() ||
                    rh::hubauth::TrimAscii(
                        body["confirm"].get<std::string>()) !=
                        kLanConfirmPhrase) {
                  SendApiError(response, 422, "confirmation_required",
                               "confirm must be \"" +
                                   std::string(kLanConfirmPhrase) + "\"");
                  return;
                }
                std::string bindAddress = "0.0.0.0";
                if (body.contains("bind_address")) {
                  if (!body["bind_address"].is_string()) {
                    SendApiError(response, 422, "invalid_bind_address",
                                 "bind_address must be a string");
                    return;
                  }
                  bindAddress =
                      rh::hubauth::TrimAscii(body["bind_address"].get<std::string>());
                }
                if (!rh::hubauth::IsValidLanBindAddress(bindAddress)) {
                  SendApiError(response, 422, "invalid_bind_address",
                               "bind_address must be 0.0.0.0 or a non-loopback "
                               "unicast IPv4 address");
                  return;
                }
                if (bindAddress != "0.0.0.0" &&
                    !rh::hubauth::IsLocalIPv4Address(bindAddress)) {
                  SendApiError(response, 422, "invalid_bind_address",
                               "bind_address is not assigned to a local "
                               "network interface");
                  return;
                }
                std::string user;
                std::string generatedPassword;
                bool generated = false;
                std::string bootstrapError;
                if (!auth.EnsureBootstrap(user, generatedPassword, generated,
                                          bootstrapError)) {
                  SendApiError(response, 500, "credentials_error",
                               bootstrapError);
                  return;
                }
                rh::hubauth::LanConfig config;
                config.enabled = true;
                config.confirmed = true;
                config.bindAddress = bindAddress;
                config.requireAuthentication = true;
                config.updatedAt = rh::hubauth::Iso8601Now();
                config.updatedBy = "lan-enable-api";
                std::string configError;
                if (!rh::hubauth::WriteLanConfigFile(
                        rh::Utf8ToPath(dataDir) / L"lan-access.json", config,
                        configError)) {
                  SendApiError(response, 500, "config_write_failed",
                               configError);
                  return;
                }
                std::string controlToken;
                if (!WriteLocalControlToken(dataDir, controlToken)) {
                  SendApiError(response, 500, "control_token_failed",
                               "could not write the local LAN control token");
                  return;
                }
                auth.Audit("lan_enabled", clientIp(request), "local",
                           "POST", request.path,
                           "bind=" + bindAddress +
                               " credentials_generated=" +
                               (generated ? "true" : "false"));
                runtime.RequestRestart(bindAddress, true);
                json data = {
                    {"mode", "lan"},
                    {"bind_address", bindAddress},
                    {"port", port},
                    {"auth_required", true},
                    {"tls", "none"},
                    {"rebinding", true},
                    {"credentials", nullptr},
                };
                if (generated) {
                  data["credentials"] = {
                      {"username", user},
                      {"password", generatedPassword},
                      {"once_file", "lan-credentials-once.txt"},
                      {"note",
                       "Shown only once. Also written to "
                       "<data-dir>/lan-credentials-once.txt and deleted after "
                       "the first successful login."},
                  };
                }
                SendJson(response, 200, json{{"ok", true}, {"data", data}});
              });

  server.Post("/api/v1/lan/disable",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const ModeSnapshot snapshot = runtime.Snapshot();
                std::string actor;
                bool authorized = false;
                // Local control token: loopback peers only, used by the
                // toggle-lan-access.ps1 script for immediate shutdown when the
                // LAN page no longer carries a token.
                const std::string controlHeader =
                    request.get_header_value("X-RH-Local-Control");
                if (!controlHeader.empty()) {
                  // The control token is a local secret; accept it only from
                  // this machine (loopback or one of its own interface IPs,
                  // which is how a specific-LAN-IP bind is reached locally).
                  const std::string peer =
                      rh::hubauth::TrimAscii(request.remote_addr);
                  const bool localPeer =
                      IsLoopbackPeer(peer) ||
                      rh::hubauth::IsLocalIPv4Address(peer);
                  if (localPeer) {
                    const std::string expected = ReadLocalControlToken(dataDir);
                    if (!expected.empty() &&
                        SecureEquals(controlHeader, expected)) {
                      authorized = true;
                      actor = "local-control";
                    }
                  }
                }
                if (!authorized) {
                  if (!requireAuth(request, response)) {
                    return;
                  }
                  actor = snapshot.lanMode ? "session" : "loopback-token";
                }
                if (!snapshot.lanMode) {
                  // Already loopback: keep the default OFF state and make sure
                  // no stale control token or persisted opt-in remains.
                  RemoveLocalControlToken(dataDir);
                  rh::hubauth::LanConfig disabled;
                  disabled.enabled = false;
                  disabled.confirmed = false;
                  disabled.bindAddress = "";
                  disabled.requireAuthentication = true;
                  disabled.updatedAt = rh::hubauth::Iso8601Now();
                  disabled.updatedBy = "lan-disable-api";
                  std::string configError;
                  rh::hubauth::WriteLanConfigFile(
                      rh::Utf8ToPath(dataDir) / L"lan-access.json", disabled,
                      configError);
                  WriteLanStateFile(dataDir, false, "127.0.0.1", port, tlsProxy);
                  auth.Audit("lan_disabled", clientIp(request), actor, "POST",
                             request.path, "already_loopback");
                  SendJson(response, 200,
                           json{{"ok", true},
                                {"data",
                                 {{"mode", "loopback"},
                                  {"bind_address", "127.0.0.1"},
                                  {"port", port},
                                  {"rebinding", false}}}});
                  return;
                }
                auth.InvalidateAllSessions();
                RemoveLocalControlToken(dataDir);
                rh::hubauth::LanConfig disabled;
                disabled.enabled = false;
                disabled.confirmed = false;
                disabled.bindAddress = "";
                disabled.requireAuthentication = true;
                disabled.updatedAt = rh::hubauth::Iso8601Now();
                disabled.updatedBy = "lan-disable-api";
                std::string configError;
                rh::hubauth::WriteLanConfigFile(
                    rh::Utf8ToPath(dataDir) / L"lan-access.json", disabled,
                    configError);
                auth.Audit("lan_disabled", clientIp(request), actor, "POST",
                           request.path,
                           "bind=" + snapshot.bindAddress);
                runtime.RequestRestart("127.0.0.1", false);
                response.set_header(
                    "Set-Cookie", BuildExpiredSessionCookie(tlsProxy));
                SendJson(response, 200,
                         json{{"ok", true},
                              {"data",
                               {{"mode", "loopback"},
                                {"bind_address", "127.0.0.1"},
                                {"port", port},
                                {"rebinding", true}}}});
              });

  server.Get("/api/v1/health",
             [&](const httplib::Request& request, httplib::Response& response) {
               const ModeSnapshot snapshot = runtime.Snapshot();
               if (snapshot.lanMode && !requireAuth(request, response)) {
                 return;
               }
               SendJson(response, 200, hub.Health());
             });

  server.Get("/api/v1/drives", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    SendJson(response, 200, hub.Drives());
  });

  server.Get("/api/v1/fs/home", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    std::string home = rh::GetEnvUtf8("USERPROFILE");
    if (home.empty()) {
      home = rh::GetDefaultDataDirectory();
    }
    SendJson(response, 200, json{{"ok", true}, {"data", {{"path", home}}}});
  });

  server.Get("/api/v1/fs/list", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    const std::string path = request.get_param_value("path");
    int offset = 0;
    int limit = 200;
    if (!ParseInteger(request.get_param_value("offset"), 0, offset) ||
        !ParseInteger(request.get_param_value("limit"), 200, limit)) {
      SendApiError(response, 422, "invalid_query", "offset/limit must be integers");
      return;
    }
    std::string listCode;
    std::string listMessage;
    int status = 200;
    const json result =
        hub.ListDir(path, offset, limit, status, listCode, listMessage);
    SendJson(response, status, result);
  });

  server.Get("/api/v1/fs/stat", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    const std::string path =
        request.has_param("path") ? request.get_param_value("path") : "";
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Stat(path, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Get("/api/v1/fs/scan", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    const std::string path =
        request.has_param("path") ? request.get_param_value("path") : "";
    const auto flag = [&](const char* name, bool fallback) {
      if (!request.has_param(name)) {
        return fallback;
      }
      const std::string value = request.get_param_value(name);
      return value == "1" || value == "true" || value == "yes";
    };
    const bool recursive = flag("recursive", false);
    const bool includeFiles = flag("include_files", true);
    const bool includeDirectories = flag("include_dirs", false);
    int limit = 5000;
    if (request.has_param("limit") &&
        !ParseInteger(request.get_param_value("limit"), 5000, limit)) {
      SendApiError(response, 422, "invalid_query", "limit must be an integer");
      return;
    }
    // SEL-003 depth filter and SEL-007 excluded directories (raw string;
    // httplib has already URL-decoded the query value).
    const std::string excludeDirs =
        request.has_param("exclude_dirs")
            ? request.get_param_value("exclude_dirs")
            : std::string();
    int maxDepth = -1;
    if (request.has_param("max_depth") &&
        !ParseInteger(request.get_param_value("max_depth"), -1, maxDepth)) {
      SendApiError(response, 422, "invalid_query",
                   "max_depth must be an integer");
      return;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Scan(path, recursive, includeFiles,
                                 includeDirectories, limit, status, errorCode,
                                 errorMessage, excludeDirs, maxDepth);
    SendJson(response, status, result);
  });

  server.Post("/api/v1/dialog/pick", [&](const httplib::Request& request,
                                         httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    const json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    std::string mode = "file";
    bool multiple = true;
    if (body.is_object()) {
      if (body.contains("mode") && body["mode"].is_string()) {
        mode = body["mode"].get<std::string>();
      }
      if (body.contains("multiple") && body["multiple"].is_boolean()) {
        multiple = body["multiple"].get<bool>();
      }
    }
    if (mode != "file" && mode != "folder") {
      SendApiError(response, 422, "invalid_request",
                   "mode must be file or folder");
      return;
    }
    std::string error;
    const std::vector<std::string> paths =
        RunPickerChild(mode, multiple, error);
    if (!error.empty()) {
      SendApiError(response, 500, "picker_failed", error);
      return;
    }
    json list = json::array();
    for (const std::string& path : paths) {
      list.push_back(path);
    }
    SendJson(response, 200, json{{"ok", true}, {"data", {{"paths", list}}}});
  });

  server.Post("/api/v1/collect/preview",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.Collect(body, false, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/collect/apply",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.Collect(body, true, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/preview", [&](const httplib::Request& request,
                                     httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    // Paging / first-batch / summary options may arrive as query parameters so
    // existing JSON bodies stay unchanged; body values win when present.
    if (body.is_object()) {
      int offset = 0;
      if (request.has_param("offset")) {
        if (!ParseInteger(request.get_param_value("offset"), 0, offset) ||
            offset < 0) {
          SendApiError(response, 422, "invalid_query",
                       "offset must be a non-negative integer");
          return;
        }
        if (!body.contains("offset")) {
          body["offset"] = offset;
        }
      }
      int limit = 0;
      if (request.has_param("limit")) {
        if (!ParseInteger(request.get_param_value("limit"), 0, limit) ||
            limit < 0) {
          SendApiError(response, 422, "invalid_query",
                       "limit must be a non-negative integer");
          return;
        }
        if (!body.contains("limit")) {
          body["limit"] = limit;
        }
      }
      if (request.has_param("summary") && !body.contains("summary")) {
        body["summary"] = QueryFlag(request, "summary", false);
      }
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Preview(body, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Post("/api/v1/attributes/time",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result = hub.TimeAttributes(body, status, errorCode,
                                                       errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/extract",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.Extract(body, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/fs/mkdir",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.MakeFolders(body, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/jobs", [&](const httplib::Request& request,
                                  httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    if (!body.is_object()) {
      SendApiError(response, 422, "invalid_request",
                   "request body must be a JSON object");
      return;
    }
    if (request.has_param("async")) {
      const std::string value = request.get_param_value("async");
      if (value == "1" || value == "true" || value == "yes") {
        body["async"] = true;
      }
    }
    const std::string idempotencyHeader =
        request.get_header_value("Idempotency-Key");
    if (!idempotencyHeader.empty() && !body.contains("idempotency_key")) {
      body["idempotency_key"] = idempotencyHeader;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const bool asyncRequested = body.contains("async") &&
                                body["async"].is_boolean() &&
                                body["async"].get<bool>();
    // ?summary=1 returns the compact job (no per-item rows); default full.
    JobSummaryScope summaryScope(QueryFlag(request, "summary", false));
    const json result = asyncRequested
                            ? hub.ApplyAsync(body, status, errorCode,
                                             errorMessage)
                            : hub.Apply(body, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Post("/api/v1/jobs/queue", [&](const httplib::Request& request,
                                        httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    if (!body.is_object()) {
      SendApiError(response, 422, "invalid_request",
                   "request body must be a JSON object");
      return;
    }
    body["async"] = true;
    const std::string idempotencyHeader =
        request.get_header_value("Idempotency-Key");
    if (!idempotencyHeader.empty() && !body.contains("idempotency_key")) {
      body["idempotency_key"] = idempotencyHeader;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    // ?summary=1 returns the compact queued job; default full.
    JobSummaryScope summaryScope(QueryFlag(request, "summary", false));
    const json result =
        hub.ApplyAsync(body, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Get("/api/v1/jobs", [&](const httplib::Request& request,
                                 httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    rh::JobListQuery query;
    if (!ParseInteger(request.get_param_value("limit"), 50, query.limit)) {
      SendApiError(response, 422, "invalid_query", "limit must be an integer");
      return;
    }
    if (request.has_param("state")) {
      query.state = request.get_param_value("state");
    }
    if (request.has_param("origin")) {
      query.origin = request.get_param_value("origin");
    }
    if (request.has_param("order")) {
      query.order = request.get_param_value("order");
      if (query.order != "created_desc" && query.order != "created_asc" &&
          query.order != "priority") {
        SendApiError(response, 422, "invalid_query",
                     "order must be created_desc, created_asc or priority");
        return;
      }
    }
    if (request.has_param("priority")) {
      int priority = 0;
      if (!ParseInteger(request.get_param_value("priority"), 0, priority)) {
        SendApiError(response, 422, "invalid_query",
                     "priority must be an integer");
        return;
      }
      query.priority = priority;
    }
    if (request.has_param("min_priority")) {
      int minPriority = 0;
      if (!ParseInteger(request.get_param_value("min_priority"), 0,
                        minPriority)) {
        SendApiError(response, 422, "invalid_query",
                     "min_priority must be an integer");
        return;
      }
      query.min_priority = minPriority;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Jobs(query, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Delete("/api/v1/jobs", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    int deleted = 0;
    const json result =
        hub.ClearJobs(deleted, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Get(R"(/api/v1/jobs/([0-9a-f]+))",
             [&](const httplib::Request& request, httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               int status = 200;
               std::string errorCode;
               std::string errorMessage;
               const std::string jobId = request.matches[1].str();
               // ?summary=1 polls without the per-item rows; default full.
               JobSummaryScope summaryScope(
                   QueryFlag(request, "summary", false));
               const json result =
                   hub.Job(jobId, status, errorCode, errorMessage);
               SendJson(response, status, result);
             });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/pause)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                // Control endpoints return the compact job by default
                // (metadata + counts, no per-item rows); ?summary=0 opts back
                // into the full job payload.
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", true));
                const json result =
                    hub.PauseJob(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/resume)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", true));
                const json result =
                    hub.ResumeJob(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/cancel)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", true));
                const json result =
                    hub.CancelJob(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/retry)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", true));
                const json result =
                    hub.RetryJob(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/priority)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                if (!body.is_object() || !body.contains("priority") ||
                    (!body["priority"].is_number_integer() &&
                     !body["priority"].is_number_unsigned())) {
                  SendApiError(response, 422, "invalid_request",
                               "priority must be an integer");
                  return;
                }
                long long priorityValue = 0;
                if (body["priority"].is_number_unsigned()) {
                  const unsigned long long raw =
                      body["priority"].get<unsigned long long>();
                  priorityValue =
                      raw > 100000ULL ? 100000LL : static_cast<long long>(raw);
                } else {
                  priorityValue = body["priority"].get<long long>();
                }
                if (priorityValue < -100000LL) {
                  priorityValue = -100000LL;
                } else if (priorityValue > 100000LL) {
                  priorityValue = 100000LL;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", true));
                const json result = hub.SetJobPriority(
                    jobId, static_cast<int>(priorityValue), status, errorCode,
                    errorMessage);
                SendJson(response, status, result);
              });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/undo)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                // Undo keeps the full job by default; ?summary=1 trims it.
                JobSummaryScope summaryScope(
                    QueryFlag(request, "summary", false));
                const json result =
                    hub.Undo(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/selection",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                if (!body.is_object() || !body.contains("paths") ||
                    !body["paths"].is_array()) {
                  SendApiError(response, 422, "invalid_request",
                               "paths must be an array");
                  return;
                }
                if (body["paths"].size() > 1000) {
                  SendApiError(response, 422, "invalid_request",
                               "too many selected paths");
                  return;
                }
                std::vector<std::string> paths;
                paths.reserve(body["paths"].size());
                for (const auto& entry : body["paths"]) {
                  if (!entry.is_string()) {
                    SendApiError(response, 422, "invalid_request",
                                 "every selected path must be a string");
                    return;
                  }
                  const std::string value = entry.get<std::string>();
                  if (!rh::IsAbsoluteUtf8(value)) {
                    SendApiError(response, 422, "path_not_absolute",
                                 "selected paths must be absolute");
                    return;
                  }
                  paths.push_back(value);
                }
                SendJson(response, 200, hub.SetSelection(paths));
              });
  server.Get("/api/v1/selection",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               SendJson(response, 200, hub.GetSelection());
             });
  server.Post("/api/v1/selection/clear",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                SendJson(response, 200, hub.ClearSelection());
              });

  // ---------------------------------------------------------------------
  // Automation runtime (AUTO-002/003/004/006)
  // ---------------------------------------------------------------------
  server.Get("/api/v1/automation/status",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               SendJson(response, 200, hub.AutomationStatus());
             });

  server.Get("/api/v1/automation/config",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               SendJson(response, 200, hub.AutomationConfig());
             });

  server.Put("/api/v1/automation/config",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               bool ok = false;
               const json body = ParseBodyOrError(request, response, ok);
               if (!ok) {
                 return;
               }
               int status = 200;
               std::string errorCode;
               std::string errorMessage;
               const json result = hub.AutomationSaveConfig(
                   body, status, errorCode, errorMessage);
               SendJson(response, status, result);
             });

  server.Post("/api/v1/automation/start",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.AutomationStart(status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/automation/stop",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.AutomationStop(status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/automation/run",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.AutomationRun(body, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Get("/api/v1/automation/events",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               int limit = 50;
               if (!ParseInteger(request.get_param_value("limit"), 50, limit)) {
                 SendApiError(response, 422, "invalid_query",
                              "limit must be an integer");
                 return;
               }
               int status = 200;
               std::string errorCode;
               std::string errorMessage;
               const json result = hub.AutomationEvents(
                   limit, status, errorCode, errorMessage);
               SendJson(response, status, result);
             });

  server.Delete("/api/v1/automation/events",
                [&](const httplib::Request& request,
                    httplib::Response& response) {
                  if (!requireAuth(request, response)) {
                    return;
                  }
                  int status = 200;
                  std::string errorCode;
                  std::string errorMessage;
                  const json result = hub.AutomationClearEvents(
                      status, errorCode, errorMessage);
                  SendJson(response, status, result);
                });

  server.Post(R"(/api/v1/automation/watches/([^/]+)/(pause|resume))",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                const std::string watchId = request.matches[1].str();
                const std::string action = request.matches[2].str();
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result = hub.AutomationWatchControl(
                    watchId, action == "pause", status, errorCode,
                    errorMessage);
                SendJson(response, status, result);
              });

  auto serveIndex = [&](const httplib::Request&, httplib::Response& response) {
    const std::filesystem::path indexPath =
        rh::Utf8ToPath(webRoot) / L"index.html";
    std::string html = ReadFileText(indexPath);
    if (html.empty()) {
      SendApiError(response, 404, "web_root_missing",
                   "web/index.html was not found");
      return;
    }
    const ModeSnapshot snapshot = runtime.Snapshot();
    if (snapshot.lanMode) {
      // LAN pages must not carry a token that any LAN client could read.
      html = StripRhTokenMeta(std::move(html));
      html = ReplaceAll(std::move(html), "__RH_TOKEN__", "");
    } else {
      html = ReplaceAll(std::move(html), "__RH_TOKEN__",
                        runtime.loopbackToken);
    }
    response.status = 200;
    response.set_content(html, "text/html; charset=utf-8");
    response.set_header("Cache-Control", "no-store");
  };
  server.Get("/", serveIndex);
  server.Get("/index.html", serveIndex);

  auto serveStaticFile = [&](const httplib::Request& request,
                             httplib::Response& response) {
    const std::string fileName = request.path.substr(1);
    if (fileName.empty() || fileName.find("..") != std::string::npos ||
        fileName.find('/') != std::string::npos ||
        fileName.find('\\') != std::string::npos) {
      SendApiError(response, 404, "not_found", "file not found");
      return;
    }
    const std::filesystem::path filePath =
        rh::Utf8ToPath(webRoot) / rh::Utf8ToPath(fileName);
    const std::string content = ReadFileText(filePath);
    if (content.empty()) {
      SendApiError(response, 404, "not_found", "file not found");
      return;
    }
    response.status = 200;
    response.set_content(content, MimeTypeFor(fileName));
    response.set_header("Cache-Control", "no-store");
  };
  server.Get("/app.js", serveStaticFile);
  server.Get("/app.css", serveStaticFile);

  server.Get(R"(/assets/.+)",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const std::string relative = request.path.substr(1);
                if (relative.find("..") != std::string::npos ||
                    relative.find('\\') != std::string::npos) {
                  SendApiError(response, 404, "not_found", "file not found");
                  return;
                }
                const std::filesystem::path filePath =
                    rh::Utf8ToPath(webRoot) / rh::Utf8ToPath(relative);
                const std::string content = ReadFileText(filePath);
                if (content.empty()) {
                  SendApiError(response, 404, "not_found", "file not found");
                  return;
                }
                response.status = 200;
                response.set_content(content, MimeTypeFor(relative));
                response.set_header("Cache-Control", "public, max-age=3600");
              });

  if (!std::filesystem::exists(rh::Utf8ToPath(webRoot) / L"index.html")) {
    std::cerr << "warning: " << webRoot
              << " does not contain index.html; API will still run\n";
  }

  server.set_logger([](const httplib::Request& request,
                       const httplib::Response& response) {
    std::cerr << request.method << " " << request.path << " -> "
              << response.status << " from " << request.remote_addr << "\n";
  });

  auto writeState = [&](bool lan, const std::string& bind,
                        const std::string& fallbackReason = "") {
    WriteLanStateFile(dataDir, lan, bind, port, tlsProxy, fallbackReason);
  };

  std::string currentHost = bindHost;
  bool currentLan = lanMode;
  if (!server.bind_to_port(currentHost, port)) {
    // Fail loudly on startup so the desktop shell (or the user) can decide to
    // fall back to loopback. Never silently keep serving on another address.
    std::cerr << "failed to listen on " << currentHost << ":" << port << "\n";
    return 1;
  }
  runtime.ApplyMode(currentLan, currentHost);
  writeState(currentLan, currentHost);

  std::cout << rh::version::kProductName << " Local Hub " << rh::version::kVersion
            << "\n";
  std::cout << "listening on http://" << currentHost << ":" << port << "\n";
  std::cout << "mode: "
            << (currentLan ? "LAN (login required, HTTP only)"
                           : "loopback (local page token)")
            << "\n";
  if (currentLan) {
    std::cerr
        << "WARNING: LAN access is ENABLED on " << currentHost << ":" << port
        << " without TLS. Login is required, but traffic is unencrypted.\n"
        << "  * Use only on a trusted network; restrict this port with Windows "
           "Firewall.\n"
        << "  * For untrusted networks terminate TLS at a reverse proxy and "
           "run with --tls-proxy --allowed-origin https://<public-host>.\n"
        << "  * One-time credentials file (deleted after first login): "
        << rh::PathToUtf8(auth.OnceCredentialsPath()) << "\n";
  } else {
    std::cout << "LAN access: disabled (loopback only)\n";
  }
  std::cout << "web root: " << webRoot << "\n";
  std::cout << "data dir: " << dataDir << "\n";
  std::cout.flush();

  // The HTTP server runs in a worker thread so the main thread can stop it,
  // re-bind a different address (LAN enable/disable) and start it again.
  std::uint64_t handledGeneration = 0;
  while (true) {
    std::thread acceptThread([&server]() { server.listen_after_bind(); });
    std::string nextHost;
    bool nextLan = false;
    {
      std::unique_lock<std::mutex> lock(runtime.controlMutex);
      runtime.controlCv.wait(lock, [&]() {
        return runtime.stopRequested || runtime.generation > handledGeneration;
      });
      if (runtime.stopRequested) {
        lock.unlock();
        server.stop();
        acceptThread.join();
        break;
      }
      handledGeneration = runtime.generation;
      nextHost = runtime.pendingHost;
      nextLan = runtime.pendingLan;
    }
    // Let the HTTP response that requested the switch flush before closing
    // the listener (stop() waits for in-flight handlers).
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    server.stop();
    acceptThread.join();
    runtime.ApplyMode(nextLan, nextHost);
    std::string fallbackReason;
    bool bound = server.bind_to_port(nextHost, port);
    if (!bound && nextLan) {
      fallbackReason =
          "failed to listen on " + nextHost + ":" + std::to_string(port);
      std::cerr << "LAN rebind failed: " << fallbackReason
                << "; falling back to 127.0.0.1\n";
      nextHost = "127.0.0.1";
      nextLan = false;
      runtime.ApplyMode(false, nextHost);
      rh::hubauth::LanConfig disabled;
      disabled.enabled = false;
      disabled.confirmed = false;
      disabled.bindAddress = "";
      disabled.requireAuthentication = true;
      disabled.updatedAt = rh::hubauth::Iso8601Now();
      disabled.updatedBy = "rh-hub-fallback";
      std::string configError;
      rh::hubauth::WriteLanConfigFile(
          rh::Utf8ToPath(dataDir) / L"lan-access.json", disabled, configError);
      RemoveLocalControlToken(dataDir);
      auth.InvalidateAllSessions();
      auth.Audit("lan_bind_failed", "", "", "", "", fallbackReason);
      bound = server.bind_to_port(nextHost, port);
    }
    if (!bound) {
      std::cerr << "failed to rebind on " << nextHost << ":" << port << "\n";
      return 1;
    }
    currentHost = nextHost;
    currentLan = nextLan;
    writeState(currentLan, currentHost, fallbackReason);
    std::cout << "rebound: " << (currentLan ? "LAN " : "loopback ")
              << currentHost << ":" << port << "\n";
    std::cout.flush();
  }
  return 0;
}
