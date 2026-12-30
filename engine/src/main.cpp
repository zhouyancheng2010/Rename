#include "httplib.h"
#include "nlohmann/json.hpp"

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/version.hpp"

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

void PrintUsage() {
  std::cout << "RenameHub Local Hub " << rh::version::kVersion << "\n"
            << "Usage: rh-hub [options]\n"
            << "  --host <loopback-address>   default 127.0.0.1\n"
            << "  --port <port>               default 18420\n"
            << "  --data-dir <path>           default LOCALAPPDATA/RenameHub/data\n"
            << "  --web-root <path>           default <exe-dir>/web\n"
            << "  --pick <file|folder>        show the native Windows picker\n"
            << "  --cli <preview|apply|undo|list|status> [options]\n"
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
  int port = 18420;
  std::string dataDir = rh::GetDefaultDataDirectory();
  std::string webRoot =
      rh::PathToUtf8(rh::Utf8ToPath(rh::GetExecutableDirectory()) / L"web");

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
    if (argument == "--host" || argument == "--port" ||
        argument == "--data-dir" || argument == "--web-root") {
      if (index + 1 >= arguments.size()) {
        std::cerr << argument << " requires a value\n";
        return 2;
      }
      const std::string value = arguments[++index];
      if (argument == "--host") {
        host = value;
      } else if (argument == "--port") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 65535) {
          std::cerr << "invalid port\n";
          return 2;
        }
        port = parsed;
      } else if (argument == "--data-dir") {
        dataDir = value;
      } else {
        webRoot = value;
      }
      continue;
    }
    std::cerr << "unknown argument: " << argument << "\n";
    return 2;
  }

  if (!IsLoopbackHost(host)) {
    std::cerr << "M0 only supports loopback hosts (127.0.0.1, localhost, ::1)\n";
    return 2;
  }

  std::error_code ec;
  dataDir = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(dataDir), ec));
  webRoot = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(webRoot), ec));

  rh::LocalHub hub(dataDir);
  std::string code;
  std::string message;
  if (!hub.Init(code, message)) {
    std::cerr << "failed to initialize local hub: " << code << ": " << message
              << "\n";
    return 1;
  }

  const std::string token = rh::GenerateRandomHex(32);
  if (token.empty()) {
    std::cerr << "failed to generate local session token\n";
    return 1;
  }

  httplib::Server server;
  server.set_payload_max_length(8 * 1024 * 1024);
  server.set_post_routing_handler([](const httplib::Request&,
                                     httplib::Response& response) {
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("X-Frame-Options", "DENY");
    response.set_header("Referrer-Policy", "no-referrer");
    response.set_header(
        "Content-Security-Policy",
        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
        "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; "
        "frame-ancestors 'none'; base-uri 'self'; form-action 'self'");
  });

  auto requireAuth = [&](const httplib::Request& request,
                         httplib::Response& response) -> bool {
    const std::string supplied = request.get_header_value("X-RH-Token");
    if (supplied.empty() || !SecureEquals(supplied, token)) {
      SendApiError(response, 401, "unauthorized",
                   "missing or invalid session token");
      return false;
    }
    const std::string origin = request.get_header_value("Origin");
    if (!origin.empty()) {
      const std::string localOrigin = "http://127.0.0.1:" + std::to_string(port);
      const std::string localhostOrigin =
          "http://localhost:" + std::to_string(port);
      if (origin != localOrigin && origin != localhostOrigin) {
        SendApiError(response, 403, "origin_not_allowed",
                     "cross-origin requests are not allowed");
        return false;
      }
    }
    return true;
  };

  server.Get("/api/v1/health",
             [&](const httplib::Request&, httplib::Response& response) {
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
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Scan(path, recursive, includeFiles,
                                 includeDirectories, limit, status, errorCode,
                                 errorMessage);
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
    const json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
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
    html = ReplaceAll(std::move(html), "__RH_TOKEN__", token);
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
              << response.status << "\n";
  });

  std::cout << rh::version::kProductName << " Local Hub " << rh::version::kVersion
            << " listening on http://" << host << ":" << port << "\n";
  std::cout << "web root: " << webRoot << "\n";
  std::cout << "data dir: " << dataDir << "\n";
  std::cout.flush();

  if (!server.listen(host, port)) {
    std::cerr << "failed to listen on " << host << ":" << port << "\n";
    return 1;
  }
  return 0;
}
