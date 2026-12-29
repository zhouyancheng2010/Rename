// RenameHub Windows service: boot autostart and Local Hub process guardian.
//
// The service runs as LocalSystem so it can query the active console session
// token and start the Local Hub *as the logged-in user* (never as LocalSystem),
// which keeps mapped drives and user ACLs correct. The Hub itself is the only
// process that touches user files.

#include <windows.h>
#include <wtsapi32.h>
#include <winhttp.h>
#include <userenv.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "shell32.lib")

namespace {

constexpr const wchar_t* kServiceName = L"RenameHubAgent";
constexpr const wchar_t* kServiceDisplay = L"RenameHub Agent";
constexpr const wchar_t* kServiceDescription =
    L"RenameHub 开机自启与进程守护服务：持续检查本机 Local Hub 健康状态，"
    L"在异常退出后以当前登录用户身份拉起 Hub。";
constexpr const wchar_t* kRegistryKey = L"Software\\RenameHubAgent";
constexpr const wchar_t* kLogDir = L"C:\\ProgramData\\RenameHub\\service";
constexpr const wchar_t* kLogFile = L"C:\\ProgramData\\RenameHub\\service\\service.log";
constexpr const wchar_t* kDefaultHubExe =
    L"C:\\ProgramData\\RenameHub\\hub\\rh-hub.exe";
constexpr const wchar_t* kDefaultWebRoot =
    L"C:\\ProgramData\\RenameHub\\hub\\web";
constexpr int kHubPort = 18420;
constexpr DWORD kCheckIntervalMs = 5000;
constexpr int kFailuresBeforeRestart = 2;

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;
std::wstring g_hubExe = kDefaultHubExe;
std::wstring g_webRoot = kDefaultWebRoot;
std::wstring g_logPath = kLogFile;

std::string WideToUtf8(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0,
                                       nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      result.data(), size, nullptr, nullptr);
  return result;
}

std::wstring Utf8ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0);
  if (size <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      result.data(), size);
  return result;
}

std::string JsonEscape(const std::string& value) {
  std::string result;
  result.reserve(value.size() + 8);
  for (const char character : value) {
    switch (character) {
      case '\\':
        result += "\\\\";
        break;
      case '"':
        result += "\\\"";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        result += character;
        break;
    }
  }
  return result;
}

std::string TimestampUtc() {
  SYSTEMTIME now{};
  GetSystemTime(&now);
  char buffer[40];
  std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                now.wSecond, now.wMilliseconds);
  return buffer;
}

void EnsureLogDirectory() {
  std::wstring directory = kLogDir;
  for (std::size_t index = 0; index < directory.size(); ++index) {
    if (directory[index] == L'\\' && index > 2) {
      CreateDirectoryW(directory.substr(0, index).c_str(), nullptr);
    }
  }
  CreateDirectoryW(directory.c_str(), nullptr);
}

void LogEvent(const char* level, const std::string& message) {
  EnsureLogDirectory();
  std::ofstream output(g_logPath, std::ios::app | std::ios::binary);
  if (!output) {
    return;
  }
  output << "{\"time\":\"" << TimestampUtc() << "\",\"level\":\"" << level
         << "\",\"component\":\"service\",\"msg\":\"" << JsonEscape(message)
         << "\"}\n";
}

void ReadConfigFromRegistry() {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRegistryKey, 0, KEY_READ, &key) !=
      ERROR_SUCCESS) {
    return;
  }
  auto read = [&](const wchar_t* name, std::wstring& out) {
    wchar_t buffer[1024];
    DWORD size = sizeof(buffer);
    DWORD type = 0;
    if (RegQueryValueExW(key, name, nullptr, &type,
                         reinterpret_cast<LPBYTE>(buffer), &size) ==
            ERROR_SUCCESS &&
        type == REG_SZ) {
      out.assign(buffer, size / sizeof(wchar_t));
      while (!out.empty() && out.back() == L'\0') {
        out.pop_back();
      }
    }
  };
  read(L"HubExe", g_hubExe);
  read(L"WebRoot", g_webRoot);
  read(L"LogFile", g_logPath);
  RegCloseKey(key);
}

bool HubHealthy(std::string* detail = nullptr) {
  HINTERNET session = WinHttpOpen(L"RenameHubAgent/1.0",
                                  WINHTTP_ACCESS_TYPE_NO_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (session == nullptr) {
    return false;
  }
  WinHttpSetTimeouts(session, 1500, 1500, 1500, 1500);
  HINTERNET connection =
      WinHttpConnect(session, L"127.0.0.1", static_cast<INTERNET_PORT>(kHubPort), 0);
  bool healthy = false;
  if (connection != nullptr) {
    HINTERNET request = WinHttpOpenRequest(
        connection, L"GET", L"/api/v1/health", nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (request != nullptr) {
      if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0;
        DWORD statusSize = sizeof(status);
        WinHttpQueryHeaders(request,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX);
        std::string body;
        DWORD available = 0;
        while (WinHttpQueryDataAvailable(request, &available) && available > 0 &&
               body.size() < 8192) {
          std::vector<char> chunk(available);
          DWORD read = 0;
          if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) {
            break;
          }
          body.append(chunk.data(), read);
        }
        if (detail != nullptr) {
          *detail = body;
        }
        healthy = status == 200 && body.find("\"ok\":true") != std::string::npos;
      }
      WinHttpCloseHandle(request);
    }
    WinHttpCloseHandle(connection);
  }
  WinHttpCloseHandle(session);
  return healthy;
}

bool LaunchHubInActiveSession(std::string& message) {
  const DWORD sessionId = WTSGetActiveConsoleSessionId();
  if (sessionId == 0xFFFFFFFF) {
    message = "no active console session";
    return false;
  }
  if (!g_hubExe.empty() &&
      GetFileAttributesW(g_hubExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    message = "hub executable not found: " + WideToUtf8(g_hubExe);
    return false;
  }

  HANDLE userToken = nullptr;
  if (!WTSQueryUserToken(sessionId, &userToken)) {
    message = "WTSQueryUserToken failed: " + std::to_string(GetLastError());
    return false;
  }
  HANDLE primaryToken = nullptr;
  if (!DuplicateTokenEx(userToken, MAXIMUM_ALLOWED, nullptr,
                        SecurityImpersonation, TokenPrimary, &primaryToken)) {
    message = "DuplicateTokenEx failed: " + std::to_string(GetLastError());
    CloseHandle(userToken);
    return false;
  }
  CloseHandle(userToken);

  LPVOID environment = nullptr;
  if (!CreateEnvironmentBlock(&environment, primaryToken, FALSE)) {
    environment = nullptr;
  }

  std::wstring commandLine = L"\"" + g_hubExe + L"\" --host 127.0.0.1 --port " +
                             std::to_wstring(kHubPort) + L" --web-root \"" +
                             g_webRoot + L"\"";
  std::vector<wchar_t> mutableCommandLine(commandLine.begin(), commandLine.end());
  mutableCommandLine.push_back(L'\0');

  std::wstring workDirectory = g_hubExe;
  const std::size_t slash = workDirectory.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    workDirectory.resize(slash);
  } else {
    workDirectory.clear();
  }

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION process{};
  const BOOL launched = CreateProcessAsUserW(
      primaryToken, g_hubExe.c_str(), mutableCommandLine.data(), nullptr, nullptr,
      FALSE,
      CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
      environment, workDirectory.empty() ? nullptr : workDirectory.c_str(),
      &startup, &process);
  const DWORD error = launched ? 0 : GetLastError();
  if (environment != nullptr) {
    DestroyEnvironmentBlock(environment);
  }
  CloseHandle(primaryToken);
  if (!launched) {
    message = "CreateProcessAsUser failed: " + std::to_string(error);
    return false;
  }
  message = "started Local Hub pid=" + std::to_string(process.dwProcessId) +
            " session=" + std::to_string(sessionId);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
}

void SetServiceState(DWORD state, DWORD errorCode = 0, DWORD waitHint = 0) {
  g_status.dwCurrentState = state;
  g_status.dwWin32ExitCode = errorCode;
  g_status.dwWaitHint = waitHint;
  g_status.dwCheckPoint =
      (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
          ? g_status.dwCheckPoint + 1
          : 0;
  if (state == SERVICE_RUNNING) {
    g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
  } else {
    g_status.dwControlsAccepted = 0;
  }
  if (g_statusHandle != nullptr) {
    SetServiceStatus(g_statusHandle, &g_status);
  }
}

DWORD WINAPI ControlHandler(DWORD control, DWORD, void*, void*) {
  switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
      SetServiceState(SERVICE_STOP_PENDING, 0, 3000);
      if (g_stopEvent != nullptr) {
        SetEvent(g_stopEvent);
      }
      return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
      return NO_ERROR;
    default:
      return ERROR_CALL_NOT_IMPLEMENTED;
  }
}

void RunGuardianLoop() {
  int consecutiveFailures = 0;
  bool lastHealthy = false;
  bool loggedHealthy = false;
  while (WaitForSingleObject(g_stopEvent, 0) == WAIT_TIMEOUT) {
    std::string detail;
    const bool healthy = HubHealthy(&detail);
    if (healthy) {
      if (!loggedHealthy || !lastHealthy) {
        LogEvent("info", "local hub healthy on 127.0.0.1:" +
                             std::to_string(kHubPort));
      }
      loggedHealthy = true;
      lastHealthy = true;
      consecutiveFailures = 0;
    } else {
      if (lastHealthy || !loggedHealthy) {
        LogEvent("warn", "local hub health check failed");
      }
      lastHealthy = false;
      loggedHealthy = true;
      ++consecutiveFailures;
      if (consecutiveFailures >= kFailuresBeforeRestart) {
        std::string message;
        if (LaunchHubInActiveSession(message)) {
          LogEvent("info", "guardian restarted hub: " + message);
        } else {
          LogEvent("error", "guardian could not start hub: " + message);
        }
        consecutiveFailures = 0;
        // Give the Hub time to bind and become healthy before the next check.
        for (int attempt = 0; attempt < 20; ++attempt) {
          if (WaitForSingleObject(g_stopEvent, 500) != WAIT_TIMEOUT) {
            return;
          }
          std::string ignored;
          if (HubHealthy(&ignored)) {
            LogEvent("info", "local hub recovered after guardian restart");
            lastHealthy = true;
            break;
          }
        }
      }
    }
    const DWORD deadline = GetTickCount() + kCheckIntervalMs;
    while (GetTickCount() < deadline) {
      if (WaitForSingleObject(g_stopEvent, 250) != WAIT_TIMEOUT) {
        return;
      }
    }
  }
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
  g_statusHandle =
      RegisterServiceCtrlHandlerExW(kServiceName, ControlHandler, nullptr);
  if (g_statusHandle == nullptr) {
    return;
  }
  g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  g_status.dwServiceSpecificExitCode = 0;
  SetServiceState(SERVICE_START_PENDING, 0, 3000);
  g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

  ReadConfigFromRegistry();
  LogEvent("info", "service starting; hub=" + WideToUtf8(g_hubExe) +
                       " web=" + WideToUtf8(g_webRoot));
  SetServiceState(SERVICE_RUNNING);

  RunGuardianLoop();

  LogEvent("info", "service stopping");
  SetServiceState(SERVICE_STOP_PENDING, 0, 3000);
  if (g_stopEvent != nullptr) {
    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
  }
  SetServiceState(SERVICE_STOPPED);
}

std::wstring ModulePath() {
  wchar_t buffer[MAX_PATH * 4];
  const DWORD length = GetModuleFileNameW(nullptr, buffer, _countof(buffer));
  return std::wstring(buffer, length);
}

int InstallService(const std::wstring& hubExe, const std::wstring& webRoot) {
  const std::wstring self = ModulePath();
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kRegistryKey, 0, nullptr, 0,
                      KEY_WRITE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
    RegSetValueExW(key, L"HubExe", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(hubExe.c_str()),
                   static_cast<DWORD>((hubExe.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(key, L"WebRoot", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(webRoot.c_str()),
                   static_cast<DWORD>((webRoot.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
  }

  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (manager == nullptr) {
    std::wcerr << L"OpenSCManager failed: " << GetLastError() << L"\n";
    return 1;
  }
  const std::wstring commandLine = L"\"" + self + L"\" run";
  SC_HANDLE service = CreateServiceW(
      manager, kServiceName, kServiceDisplay, SERVICE_ALL_ACCESS,
      SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
      commandLine.c_str(), nullptr, nullptr, nullptr, L"LocalSystem", nullptr);
  DWORD created = ERROR_SUCCESS;
  if (service == nullptr) {
    created = GetLastError();
    if (created == ERROR_SERVICE_EXISTS) {
      service = OpenServiceW(manager, kServiceName, SERVICE_ALL_ACCESS);
      if (service != nullptr) {
        ChangeServiceConfigW(service, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                             commandLine.c_str(), nullptr, nullptr, nullptr,
                             L"LocalSystem", nullptr, kServiceDisplay);
        created = ERROR_SUCCESS;
      }
    }
  }
  if (service == nullptr) {
    std::wcerr << L"service install failed: " << created << L"\n";
    CloseServiceHandle(manager);
    return 1;
  }

  SERVICE_DESCRIPTIONW description{};
  description.lpDescription = const_cast<LPWSTR>(kServiceDescription);
  ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description);

  SC_ACTION actions[3] = {
      {SC_ACTION_RESTART, 5000},
      {SC_ACTION_RESTART, 10000},
      {SC_ACTION_RESTART, 30000},
  };
  SERVICE_FAILURE_ACTIONSW failure{};
  failure.dwResetPeriod = 86400;
  failure.cActions = 3;
  failure.lpsaActions = actions;
  failure.lpRebootMsg = nullptr;
  failure.lpCommand = nullptr;
  ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

  SERVICE_DELAYED_AUTO_START_INFO delayed{TRUE};
  ChangeServiceConfig2W(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &delayed);

  const BOOL started = StartServiceW(service, 0, nullptr);
  const DWORD startError = started ? 0 : GetLastError();

  CloseServiceHandle(service);
  CloseServiceHandle(manager);

  std::wcout << L"RenameHubAgent installed\n";
  std::wcout << L"  binPath: " << commandLine << L"\n";
  std::wcout << L"  start:   auto (delayed)"
             << (startError == 0 || startError == ERROR_SERVICE_ALREADY_RUNNING
                     ? L", running"
                     : L", start pending")
             << L"\n";
  if (!started && startError != ERROR_SERVICE_ALREADY_RUNNING) {
    std::wcerr << L"StartService failed: " << startError << L"\n";
    return 2;
  }
  return 0;
}

int UninstallService() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (manager == nullptr) {
    std::wcerr << L"OpenSCManager failed: " << GetLastError() << L"\n";
    return 1;
  }
  SC_HANDLE service = OpenServiceW(manager, kServiceName, SERVICE_ALL_ACCESS);
  if (service == nullptr) {
    const DWORD error = GetLastError();
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kRegistryKey);
    CloseServiceHandle(manager);
    std::wcout << L"RenameHubAgent is not installed\n";
    return error == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : 1;
  }
  SERVICE_STATUS status{};
  ControlService(service, SERVICE_CONTROL_STOP, &status);
  for (int attempt = 0; attempt < 30; ++attempt) {
    if (!QueryServiceStatus(service, &status)) {
      break;
    }
    if (status.dwCurrentState == SERVICE_STOPPED) {
      break;
    }
    Sleep(500);
  }
  const BOOL deleted = DeleteService(service);
  const DWORD deleteError = deleted ? 0 : GetLastError();
  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, kRegistryKey);
  if (!deleted && deleteError != ERROR_SERVICE_MARKED_FOR_DELETE) {
    std::wcerr << L"DeleteService failed: " << deleteError << L"\n";
    return 1;
  }
  std::wcout << L"RenameHubAgent removed\n";
  return 0;
}

int ShowStatus() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    std::wcerr << L"OpenSCManager failed: " << GetLastError() << L"\n";
    return 1;
  }
  SC_HANDLE service = OpenServiceW(manager, kServiceName, SERVICE_QUERY_STATUS);
  if (service == nullptr) {
    std::wcout << L"service: not installed\n";
    CloseServiceHandle(manager);
    return 3;
  }
  SERVICE_STATUS_PROCESS status{};
  DWORD needed = 0;
  QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                       reinterpret_cast<LPBYTE>(&status), sizeof(status), &needed);
  const wchar_t* state = L"unknown";
  switch (status.dwCurrentState) {
    case SERVICE_RUNNING:
      state = L"RUNNING";
      break;
    case SERVICE_STOPPED:
      state = L"STOPPED";
      break;
    case SERVICE_START_PENDING:
      state = L"START_PENDING";
      break;
    case SERVICE_STOP_PENDING:
      state = L"STOP_PENDING";
      break;
    case SERVICE_PAUSED:
      state = L"PAUSED";
      break;
  }
  std::wcout << L"service: " << state << L" (pid " << status.dwProcessId
             << L")\n";
  std::wcout << L"hub_health: " << (HubHealthy() ? L"ok" : L"unhealthy") << L"\n";
  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return 0;
}

void PrintUsage() {
  std::wcout
      << L"RenameHubAgent service\n"
      << L"Usage:\n"
      << L"  rh-service.exe run\n"
      << L"  rh-service.exe install [--hub <rh-hub.exe>] [--web-root <web dir>]\n"
      << L"  rh-service.exe uninstall\n"
      << L"  rh-service.exe status\n";
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  if (argc < 2) {
    PrintUsage();
    return 2;
  }
  const std::wstring command = argv[1];
  if (command == L"run") {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
      std::wcerr << L"StartServiceCtrlDispatcher failed: " << GetLastError()
                 << L"\n";
      return 1;
    }
    return 0;
  }
  if (command == L"install") {
    std::wstring hubExe = kDefaultHubExe;
    std::wstring webRoot = kDefaultWebRoot;
    for (int index = 2; index < argc; ++index) {
      const std::wstring argument = argv[index];
      if (argument == L"--hub" && index + 1 < argc) {
        hubExe = argv[++index];
      } else if (argument == L"--web-root" && index + 1 < argc) {
        webRoot = argv[++index];
      }
    }
    return InstallService(hubExe, webRoot);
  }
  if (command == L"uninstall") {
    return UninstallService();
  }
  if (command == L"status") {
    return ShowStatus();
  }
  PrintUsage();
  return 2;
}
