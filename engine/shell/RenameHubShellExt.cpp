// RenameHub Explorer context menu handler (IExplorerCommand).
//
// Two registrations share this DLL and the CLSID below:
//   * Classic menu (Windows 10 and Windows 11 "Show more options"):
//     HKLM/HKCU Software\Classes\{*|Directory|Drive|Directory\Background}\shell\RenameHub
//     with ExplorerCommandHandler = CLSID and MultiSelectModel = Player.
//   * Windows 11 modern (top-level) menu: the sparse MSIX package under
//     packaging/windows/msix declares windows.comServer + windows.fileExplorerContextMenus
//     for the same CLSID. File Explorer activates the handler in a packaged
//     surrogate process (dllhost.exe) with package identity.
//
// Invoking the verb collects every selected item, writes a UTF-8 JSON selection
// file and starts RenameHub.exe with --selection-file=<path>. For a folder
// background click, where the shell may pass an empty IShellItemArray on the
// classic menu, the current folder is resolved through IObjectWithSite.
//
// IMPORTANT: COM lifetime rules. Explorer may load, call and unload this DLL
// many times in one process. Every object keeps its own reference count, and
// the module lock count is only touched when an object is created/destroyed
// (or LockServer is called). Sharing one global counter between the object's
// own refcount and the module count used to drive the counter negative after
// the first unload, producing a dangling factory pointer on the next load and
// crashing Explorer (shcore.dll / StackHash). Keep the two counters separate.

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <shlwapi.h>
#include <ocidl.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

const CLSID kShellExtClsid = {0x6f1d2a3b, 0x4c5e, 0x4a7b,
                              {0x9d, 0x8c, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};
const wchar_t* kShellExtClsidString = L"{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}";
const wchar_t* kVerbTitle = L"使用 RenameHub 重命名";
const wchar_t* kVerbTooltip = L"在 RenameHub 中预览并重命名所选项目";
const wchar_t* kMultiSelectModel = L"Player";
const wchar_t* kAppRegistryKey = L"Software\\RenameHub";

// Shell item contexts registered for the classic menu. The sparse MSIX package
// mirrors these in AppxManifest.xml (files, folders, folder background, drives).
const wchar_t* kVerbKeys[] = {
    L"Software\\Classes\\*\\shell\\RenameHub",
    L"Software\\Classes\\Directory\\shell\\RenameHub",
    L"Software\\Classes\\Drive\\shell\\RenameHub",
    L"Software\\Classes\\Directory\\Background\\shell\\RenameHub",
};

// Diagnostic overrides. Environment variables win; the HKCU/HKLM values make
// the same hooks usable when Explorer loads the handler in dllhost.exe with
// package identity (where a test cannot inject environment variables). They
// are unset in normal installations.
const wchar_t* kDumpEnv = L"RENAMEHUB_SHELL_DUMP";
const wchar_t* kDumpRegistryValue = L"ShellDumpPath";
const wchar_t* kDebugEnv = L"RENAMEHUB_SHELL_DEBUG";
const wchar_t* kDebugRegistryValue = L"ShellDebugLog";
const wchar_t* kNoBrowserEnv = L"RENAMEHUB_SHELL_NO_BROWSER";
const wchar_t* kNoBrowserRegistryValue = L"ShellNoBrowserFallback";
const wchar_t* kTitleOverrideEnv = L"RENAMEHUB_SHELL_TITLE";
const wchar_t* kTitleOverrideRegistryValue = L"ShellTitleOverride";

LONG g_moduleRefCount = 0;
LONG g_selectionCounter = 0;

const GUID kCanonicalName = {0x5c3a9f2e, 0x7b1d, 0x4e6a,
                             {0x9f, 0x0c, 0x2d, 0x8b, 0x6a, 0x4e, 0x1c, 0x73}};

std::wstring GetEnvString(const wchar_t* name) {
  const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
  if (needed == 0) {
    return {};
  }
  std::wstring value(needed, L'\0');
  const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
  if (written == 0 || written >= needed) {
    return {};
  }
  value.resize(written);
  return value;
}

std::wstring ExpandEnvString(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }
  const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
  if (needed == 0) {
    return value;
  }
  std::wstring expanded(needed, L'\0');
  const DWORD written =
      ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed);
  if (written == 0 || written > needed) {
    return value;
  }
  expanded.resize(written > 0 ? written - 1 : 0);
  return expanded;
}

std::wstring ReadRegistryString(HKEY root, const wchar_t* subkey,
                                const wchar_t* name) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
    return {};
  }
  DWORD type = 0;
  DWORD size = 0;
  if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) !=
          ERROR_SUCCESS ||
      (type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) {
    RegCloseKey(key);
    return {};
  }
  std::wstring buffer(size / sizeof(wchar_t) + 1, L'\0');
  DWORD readSize = size;
  if (RegQueryValueExW(key, name, nullptr, &type,
                       reinterpret_cast<LPBYTE>(buffer.data()),
                       &readSize) != ERROR_SUCCESS) {
    RegCloseKey(key);
    return {};
  }
  RegCloseKey(key);
  buffer.resize(readSize / sizeof(wchar_t));
  while (!buffer.empty() && buffer.back() == L'\0') {
    buffer.pop_back();
  }
  if (type == REG_EXPAND_SZ) {
    return ExpandEnvString(buffer);
  }
  return buffer;
}

std::wstring GetDiagnosticSetting(const wchar_t* envName,
                                  const wchar_t* registryValue) {
  std::wstring value = GetEnvString(envName);
  if (!value.empty()) {
    return value;
  }
  value = ReadRegistryString(HKEY_CURRENT_USER, kAppRegistryKey, registryValue);
  if (!value.empty()) {
    return value;
  }
  return ReadRegistryString(HKEY_LOCAL_MACHINE, kAppRegistryKey,
                            registryValue);
}

bool IsTruthySetting(const wchar_t* envName, const wchar_t* registryValue) {
  const std::wstring value = GetDiagnosticSetting(envName, registryValue);
  return value == L"1" || value == L"true" || value == L"TRUE" ||
         value == L"yes" || value == L"YES" || value == L"on";
}

std::wstring ModulePath(HMODULE module) {
  std::wstring buffer(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  buffer.resize(length);
  return buffer;
}

HMODULE SelfModule() {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&SelfModule), &module);
  return module;
}

bool FileExists(const std::wstring& path) {
  return !path.empty() &&
         GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Resolution order:
//   1. RENAMEHUB_APP_PATH (explicit override; if set but missing, resolution
//      stops here so tests and diagnostics can simulate a missing app)
//   2. HKCU\Software\RenameHub\AppPath
//   3. HKLM\Software\RenameHub\AppPath
//   4. RenameHub.exe next to / one or two levels above the DLL (portable or
//      package external location)
//   5. %LOCALAPPDATA%\Programs\RenameHub\RenameHub.exe (legacy per-user install)
std::wstring ResolveAppPath() {
  const std::wstring overridePath = GetEnvString(L"RENAMEHUB_APP_PATH");
  if (!overridePath.empty()) {
    return FileExists(overridePath) ? overridePath : std::wstring();
  }
  const std::wstring configured =
      ReadRegistryString(HKEY_CURRENT_USER, kAppRegistryKey, L"AppPath");
  if (FileExists(configured)) {
    return configured;
  }
  const std::wstring machineConfigured =
      ReadRegistryString(HKEY_LOCAL_MACHINE, kAppRegistryKey, L"AppPath");
  if (FileExists(machineConfigured)) {
    return machineConfigured;
  }
  const std::wstring module = ModulePath(SelfModule());
  const std::size_t slash = module.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    const std::wstring directory = module.substr(0, slash);
    for (const wchar_t* candidate : {L"\\RenameHub.exe", L"\\..\\RenameHub.exe",
                                     L"\\..\\..\\RenameHub.exe"}) {
      const std::wstring path = directory + candidate;
      if (FileExists(path)) {
        return path;
      }
    }
  }
  const std::wstring localAppData = GetEnvString(L"LOCALAPPDATA");
  if (!localAppData.empty()) {
    const std::wstring installed =
        localAppData + L"\\Programs\\RenameHub\\RenameHub.exe";
    if (FileExists(installed)) {
      return installed;
    }
  }
  return {};
}

// Prefer a small icon shipped next to the handler DLL (RenameHubShellExt.ico)
// over extracting the icon from the large Electron RenameHub.exe. Explorer's
// packaged COM surrogate can take several seconds to extract the icon from a
// 250 MB executable, delaying the modern menu; a small .ico avoids that.
// Falls back to RenameHub.exe when the .ico is not installed.
std::wstring ResolveIconPath() {
  const std::wstring module = ModulePath(SelfModule());
  const std::size_t slash = module.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    const std::wstring icon =
        module.substr(0, slash) + L"\\RenameHubShellExt.ico";
    if (FileExists(icon)) {
      return icon;
    }
  }
  return ResolveAppPath();
}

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

// JSON string escaping for UTF-8 bytes. Control characters below 0x20 are
// escaped as \u00XX so paths containing unusual characters never produce an
// invalid selection file.
std::string JsonEscape(const std::string& value) {
  static const char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(value.size() + 8);
  for (const unsigned char character : value) {
    switch (character) {
      case '\\':
        result += "\\\\";
        break;
      case '"':
        result += "\\\"";
        break;
      case '\b':
        result += "\\b";
        break;
      case '\f':
        result += "\\f";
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
        if (character < 0x20) {
          result += "\\u00";
          result.push_back(kHex[(character >> 4) & 0x0f]);
          result.push_back(kHex[character & 0x0f]);
        } else {
          result.push_back(static_cast<char>(character));
        }
        break;
    }
  }
  return result;
}

std::wstring TempSelectionPath() {
  std::wstring buffer(32768, L'\0');
  const DWORD length = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
  std::wstring directory =
      (length > 0 && length < buffer.size()) ? buffer.substr(0, length)
                                             : std::wstring(L"C:\\Windows\\Temp\\");
  if (!directory.empty() && directory.back() != L'\\') {
    directory.push_back(L'\\');
  }
  const LONG sequence = InterlockedIncrement(&g_selectionCounter);
  return directory + L"renamehub-selection-" +
         std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(sequence) +
         L".json";
}

bool WriteUtf8File(const std::wstring& path, const std::string& content) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD written = 0;
  const BOOL ok = WriteFile(file, content.data(),
                            static_cast<DWORD>(content.size()), &written, nullptr);
  CloseHandle(file);
  return ok && written == content.size();
}

void DebugLog(const std::string& text) {
  const std::wstring path =
      GetDiagnosticSetting(kDebugEnv, kDebugRegistryValue);
  if (path.empty()) {
    return;
  }
  HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return;
  }
  const std::string payload = "[pid=" + std::to_string(GetCurrentProcessId()) +
                              " tick=" + std::to_string(GetTickCount64()) +
                              "] " + text + "\r\n";
  DWORD written = 0;
  WriteFile(file, payload.data(), static_cast<DWORD>(payload.size()), &written,
            nullptr);
  CloseHandle(file);
}

void LogItemCount(const char* label, IShellItemArray* items) {
  if (items == nullptr) {
    DebugLog(std::string(label) + " items=null");
    return;
  }
  DWORD count = 0;
  const HRESULT result = items->GetCount(&count);
  DebugLog(std::string(label) + (SUCCEEDED(result)
                                     ? " count=" + std::to_string(count)
                                     : " count=error"));
}

HRESULT AllocString(const std::wstring& value, LPWSTR* output) {
  if (output == nullptr) {
    return E_POINTER;
  }
  const std::size_t bytes = (value.size() + 1) * sizeof(wchar_t);
  *output = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
  if (*output == nullptr) {
    return E_OUTOFMEMORY;
  }
  memcpy(*output, value.c_str(), bytes);
  return S_OK;
}

class ShellExt final : public IExplorerCommand, public IObjectWithSite {
 public:
  ShellExt() : m_refCount(1), m_site(nullptr) {
    InterlockedIncrement(&g_moduleRefCount);
  }
  ~ShellExt() {
    if (m_site != nullptr) {
      m_site->Release();
      m_site = nullptr;
    }
    InterlockedDecrement(&g_moduleRefCount);
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    if (riid == IID_IUnknown || riid == IID_IExplorerCommand) {
      *object = static_cast<IExplorerCommand*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == IID_IObjectWithSite) {
      *object = static_cast<IObjectWithSite*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG remaining = InterlockedDecrement(&m_refCount);
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }

  // IObjectWithSite. Explorer sets the site before building/invoking the menu;
  // for a folder background click the site is the fallback source of the
  // current folder when the shell passes an empty IShellItemArray.
  HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) override {
    DebugLog("SetSite");
    if (site != nullptr) {
      site->AddRef();
    }
    if (m_site != nullptr) {
      m_site->Release();
    }
    m_site = site;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** site) override {
    if (site == nullptr) {
      return E_POINTER;
    }
    *site = nullptr;
    if (m_site == nullptr) {
      return E_FAIL;
    }
    return m_site->QueryInterface(riid, site);
  }

  // IExplorerCommand
  HRESULT STDMETHODCALLTYPE GetTitle(IShellItemArray* items, LPWSTR* name) override {
    try {
      DebugLog("GetTitle");
      LogItemCount("GetTitle", items);
      const std::wstring overrideTitle =
          GetDiagnosticSetting(kTitleOverrideEnv, kTitleOverrideRegistryValue);
      return AllocString(overrideTitle.empty() ? std::wstring(kVerbTitle)
                                               : overrideTitle,
                         name);
    } catch (...) {
      return E_FAIL;
    }
  }
  HRESULT STDMETHODCALLTYPE GetIcon(IShellItemArray* items, LPWSTR* icon) override {
    if (icon == nullptr) {
      return E_POINTER;
    }
    try {
      DebugLog("GetIcon enter");
      LogItemCount("GetIcon", items);
      const std::wstring iconPath = ResolveIconPath();
      if (iconPath.empty()) {
        *icon = nullptr;
        DebugLog("GetIcon empty");
        return S_OK;
      }
      DebugLog("GetIcon exit");
      return AllocString(iconPath, icon);
    } catch (...) {
      *icon = nullptr;
      return E_FAIL;
    }
  }
  HRESULT STDMETHODCALLTYPE GetToolTip(IShellItemArray*, LPWSTR* tooltip) override {
    try {
      return AllocString(kVerbTooltip, tooltip);
    } catch (...) {
      return E_FAIL;
    }
  }
  HRESULT STDMETHODCALLTYPE GetCanonicalName(GUID* name) override {
    if (name != nullptr) {
      *name = kCanonicalName;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetState(IShellItemArray* items, BOOL,
                                     EXPCMDSTATE* state) override {
    if (state == nullptr) {
      return E_POINTER;
    }
    DebugLog("GetState");
    LogItemCount("GetState", items);
    *state = ECS_ENABLED;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetFlags(EXPCMDFLAGS* flags) override {
    if (flags == nullptr) {
      return E_POINTER;
    }
    *flags = ECF_DEFAULT;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EnumSubCommands(IEnumExplorerCommand** commands) override {
    if (commands != nullptr) {
      *commands = nullptr;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Invoke(IShellItemArray* items, IBindCtx*) override {
    try {
      return InvokeImpl(items);
    } catch (...) {
      DebugLog("Invoke caught an exception");
      return E_FAIL;
    }
  }

 private:
  // Folder shown in the view that opened the menu. Used only when the shell
  // passes no selection (classic folder background click).
  std::wstring ResolveBackgroundFolder() {
    if (m_site == nullptr) {
      return {};
    }
    IShellBrowser* browser = nullptr;
    IServiceProvider* serviceProvider = nullptr;
    if (SUCCEEDED(m_site->QueryInterface(IID_PPV_ARGS(&serviceProvider))) &&
        serviceProvider != nullptr) {
      IShellBrowser* fromService = nullptr;
      if (SUCCEEDED(serviceProvider->QueryService(
              SID_STopLevelBrowser, IID_PPV_ARGS(&fromService))) &&
          fromService != nullptr) {
        browser = fromService;
      }
      serviceProvider->Release();
    }
    if (browser == nullptr &&
        SUCCEEDED(m_site->QueryInterface(IID_PPV_ARGS(&browser))) &&
        browser != nullptr) {
      // Some hosts hand the top-level browser directly to SetSite.
    }
    if (browser == nullptr) {
      return {};
    }
    IShellView* view = nullptr;
    const HRESULT viewResult = browser->QueryActiveShellView(&view);
    browser->Release();
    if (FAILED(viewResult) || view == nullptr) {
      return {};
    }
    IFolderView* folderView = nullptr;
    const HRESULT folderViewResult =
        view->QueryInterface(IID_PPV_ARGS(&folderView));
    view->Release();
    if (FAILED(folderViewResult) || folderView == nullptr) {
      return {};
    }
    IShellItem* folder = nullptr;
    const HRESULT folderResult = folderView->GetFolder(IID_PPV_ARGS(&folder));
    folderView->Release();
    if (FAILED(folderResult) || folder == nullptr) {
      return {};
    }
    PWSTR display = nullptr;
    std::wstring path;
    if (SUCCEEDED(folder->GetDisplayName(SIGDN_FILESYSPATH, &display)) &&
        display != nullptr) {
      path.assign(display);
      CoTaskMemFree(display);
    }
    folder->Release();
    return path;
  }

  HRESULT InvokeImpl(IShellItemArray* items) {
    DebugLog("Invoke entered");
    LogItemCount("Invoke", items);
    std::vector<std::wstring> paths;
    if (items != nullptr) {
      // Prefer GetCount/GetItemAt: the IShellItemArray that Explorer passes to
      // a Windows 11 modern-menu command has been observed to enumerate only
      // the right-clicked item through EnumItems even when 15 items are
      // selected, while GetCount/GetItemAt returns the full selection.
      DWORD count = 0;
      if (SUCCEEDED(items->GetCount(&count)) && count > 0) {
        for (DWORD index = 0; index < count; ++index) {
          IShellItem* item = nullptr;
          if (SUCCEEDED(items->GetItemAt(index, &item)) && item != nullptr) {
            PWSTR display = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &display)) &&
                display != nullptr) {
              paths.emplace_back(display);
              CoTaskMemFree(display);
            }
            item->Release();
          }
        }
      }
      if (paths.empty()) {
        IEnumShellItems* enumerator = nullptr;
        if (SUCCEEDED(items->EnumItems(&enumerator)) && enumerator != nullptr) {
          IShellItem* item = nullptr;
          while (enumerator->Next(1, &item, nullptr) == S_OK && item != nullptr) {
            PWSTR display = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &display)) &&
                display != nullptr) {
              paths.emplace_back(display);
              CoTaskMemFree(display);
            }
            item->Release();
            item = nullptr;
          }
          enumerator->Release();
        }
      }
    }
    DebugLog("items=" + std::to_string(paths.size()));
    if (paths.empty()) {
      const std::wstring backgroundFolder = ResolveBackgroundFolder();
      if (!backgroundFolder.empty()) {
        paths.push_back(backgroundFolder);
        DebugLog("background folder resolved");
      }
    }

    std::string json = "[";
    for (std::size_t index = 0; index < paths.size(); ++index) {
      if (index > 0) {
        json += ",";
      }
      json += "\"" + JsonEscape(WideToUtf8(paths[index])) + "\"";
    }
    json += "]";

    const std::wstring dumpPath = GetDiagnosticSetting(kDumpEnv, kDumpRegistryValue);
    const bool dumpMode = !dumpPath.empty();
    std::wstring selectionPath;
    if (dumpMode) {
      selectionPath = dumpPath;
    } else if (!paths.empty()) {
      selectionPath = TempSelectionPath();
    }
    if (!selectionPath.empty() && !WriteUtf8File(selectionPath, json)) {
      DebugLog("failed to write selection file");
      return E_FAIL;
    }
    if (dumpMode) {
      DebugLog("dump mode complete");
      return S_OK;
    }

    const std::wstring appPath = ResolveAppPath();
    DebugLog("resolved app path: " + WideToUtf8(appPath));
    if (!appPath.empty()) {
      std::wstring argument;
      if (!selectionPath.empty()) {
        argument = L"\"--selection-file=" + selectionPath + L"\"";
      }
      const HINSTANCE launched =
          ShellExecuteW(nullptr, L"open", appPath.c_str(),
                        argument.empty() ? nullptr : argument.c_str(), nullptr,
                        SW_SHOWNORMAL);
      const INT_PTR launchedCode = reinterpret_cast<INT_PTR>(launched);
      DebugLog("ShellExecute result: " + std::to_string(launchedCode));
      if (launchedCode > 32) {
        return S_OK;
      }
    }
    // Fallback: open the local workbench in the default browser. The selection
    // file is not used by the browser page, so remove it to avoid temp litter.
    if (!selectionPath.empty()) {
      DeleteFileW(selectionPath.c_str());
    }
    if (IsTruthySetting(kNoBrowserEnv, kNoBrowserRegistryValue)) {
      DebugLog("browser fallback suppressed");
      return E_FAIL;
    }
    const HINSTANCE browser =
        ShellExecuteW(nullptr, L"open", L"http://127.0.0.1:18420/#/files",
                      nullptr, nullptr, SW_SHOWNORMAL);
    DebugLog("browser fallback result: " +
             std::to_string(reinterpret_cast<INT_PTR>(browser)));
    return S_OK;
  }

  LONG m_refCount;
  IUnknown* m_site;
};

class ClassFactory final : public IClassFactory {
 public:
  ClassFactory() : m_refCount(1) { InterlockedIncrement(&g_moduleRefCount); }
  ~ClassFactory() { InterlockedDecrement(&g_moduleRefCount); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IClassFactory) {
      *object = static_cast<IClassFactory*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
  }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG remaining = InterlockedDecrement(&m_refCount);
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }
  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid,
                                           void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    DebugLog("CreateInstance");
    if (outer != nullptr) {
      return CLASS_E_NOAGGREGATION;
    }
    ShellExt* instance = new (std::nothrow) ShellExt();
    if (instance == nullptr) {
      return E_OUTOFMEMORY;
    }
    const HRESULT result = instance->QueryInterface(riid, object);
    instance->Release();
    return result;
  }
  HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
    if (lock) {
      InterlockedIncrement(&g_moduleRefCount);
    } else {
      InterlockedDecrement(&g_moduleRefCount);
    }
    return S_OK;
  }

 private:
  LONG m_refCount;
};

bool WriteKeyString(HKEY root, const wchar_t* subkey, const wchar_t* name,
                    const std::wstring& value) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS) {
    return false;
  }
  const LONG result =
      RegSetValueExW(key, name, 0, REG_SZ,
                     reinterpret_cast<const BYTE*>(value.c_str()),
                     static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  return result == ERROR_SUCCESS;
}

bool RegisterVerb(const std::wstring& base) {
  bool ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), nullptr, kVerbTitle);
  ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), L"MUIVerb", kVerbTitle) && ok;
  ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), L"ExplorerCommandHandler",
                      kShellExtClsidString) &&
       ok;
  // Player lets Explorer pass large multi-selections (well beyond the default
  // Document limit) to Invoke instead of hiding the verb.
  ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), L"MultiSelectModel",
                      kMultiSelectModel) &&
       ok;
  return ok;
}

}  // namespace

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid,
                                               void** object) {
  try {
    DebugLog("DllGetClassObject");
    if (object == nullptr) {
      return E_POINTER;
    }
    if (!IsEqualCLSID(clsid, kShellExtClsid)) {
      *object = nullptr;
      return CLASS_E_CLASSNOTAVAILABLE;
    }
    ClassFactory* factory = new (std::nothrow) ClassFactory();
    if (factory == nullptr) {
      return E_OUTOFMEMORY;
    }
    const HRESULT result = factory->QueryInterface(riid, object);
    factory->Release();
    return result;
  } catch (...) {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_FAIL;
  }
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
  return g_moduleRefCount == 0 ? S_OK : S_FALSE;
}

extern "C" HRESULT __stdcall DllRegisterServer() {
  try {
    const std::wstring module = ModulePath(SelfModule());
    const std::wstring clsidBase =
        std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidString;
    bool ok = WriteKeyString(HKEY_CURRENT_USER, clsidBase.c_str(), nullptr,
                             L"RenameHub Shell Extension");
    ok = WriteKeyString(HKEY_CURRENT_USER,
                        (clsidBase + L"\\InprocServer32").c_str(), nullptr,
                        module) &&
         ok;
    ok = WriteKeyString(HKEY_CURRENT_USER,
                        (clsidBase + L"\\InprocServer32").c_str(),
                        L"ThreadingModel", L"Apartment") &&
         ok;
    for (const wchar_t* key : kVerbKeys) {
      ok = RegisterVerb(key) && ok;
    }
    return ok ? S_OK : E_FAIL;
  } catch (...) {
    return E_FAIL;
  }
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
  try {
    const std::wstring clsidBase =
        std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidString;
    RegDeleteTreeW(HKEY_CURRENT_USER, clsidBase.c_str());
    for (const wchar_t* key : kVerbKeys) {
      RegDeleteTreeW(HKEY_CURRENT_USER, key);
    }
    return S_OK;
  } catch (...) {
    return E_FAIL;
  }
}
