// RenameHub classic Explorer context menu (IExplorerCommand).
//
// Registered per-user under HKCU\Software\Classes\*\shell\RenameHub and
// Directory\shell\RenameHub. Invoking the verb collects every selected item,
// writes a selection file and starts RenameHub.exe with --selection-file.

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

const CLSID kShellExtClsid = {0x6f1d2a3b, 0x4c5e, 0x4a7b,
                              {0x9d, 0x8c, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};
const wchar_t* kShellExtClsidString = L"{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}";
const wchar_t* kVerb = L"RenameHub";
const wchar_t* kVerbTitle = L"使用 RenameHub 重命名";
const wchar_t* kVerbTooltip = L"在 RenameHub 中预览并重命名所选项目";

LONG g_objectCount = 0;

std::wstring ModulePath(HMODULE module) {
  wchar_t buffer[MAX_PATH * 4];
  const DWORD length = GetModuleFileNameW(module, buffer, _countof(buffer));
  return std::wstring(buffer, length);
}

HMODULE SelfModule() {
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&SelfModule), &module);
  return module;
}

std::wstring ReadRegistryString(HKEY root, const wchar_t* subkey,
                                const wchar_t* name) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
    return {};
  }
  wchar_t buffer[2048];
  DWORD size = sizeof(buffer);
  DWORD type = 0;
  std::wstring result;
  if (RegQueryValueExW(key, name, nullptr, &type,
                       reinterpret_cast<LPBYTE>(buffer), &size) ==
          ERROR_SUCCESS &&
      (type == REG_SZ || type == REG_EXPAND_SZ)) {
    result.assign(buffer, size / sizeof(wchar_t));
    while (!result.empty() && result.back() == L'\0') {
      result.pop_back();
    }
    if (type == REG_EXPAND_SZ) {
      wchar_t expanded[2048];
      const DWORD expandedLength =
          ExpandEnvironmentStringsW(result.c_str(), expanded, _countof(expanded));
      if (expandedLength > 0 && expandedLength <= _countof(expanded)) {
        result = expanded;
      }
    }
  }
  RegCloseKey(key);
  return result;
}

bool FileExists(const std::wstring& path) {
  return !path.empty() &&
         GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring ResolveAppPath() {
  wchar_t envBuffer[MAX_PATH * 2];
  const DWORD envLength =
      GetEnvironmentVariableW(L"RENAMEHUB_APP_PATH", envBuffer, _countof(envBuffer));
  if (envLength > 0 && envLength < _countof(envBuffer)) {
    const std::wstring value(envBuffer, envLength);
    if (FileExists(value)) {
      return value;
    }
  }
  const std::wstring configured =
      ReadRegistryString(HKEY_CURRENT_USER, L"Software\\RenameHub", L"AppPath");
  if (FileExists(configured)) {
    return configured;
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
  wchar_t localAppData[MAX_PATH];
  if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0) {
    const std::wstring installed =
        std::wstring(localAppData) + L"\\Programs\\RenameHub\\RenameHub.exe";
    if (FileExists(installed)) {
      return installed;
    }
  }
  return {};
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

std::wstring TempSelectionPath() {
  wchar_t tempDirectory[MAX_PATH];
  DWORD length = GetTempPathW(_countof(tempDirectory), tempDirectory);
  std::wstring directory =
      length > 0 ? std::wstring(tempDirectory) : std::wstring(L"C:\\Windows\\Temp\\");
  if (!directory.empty() && directory.back() != L'\\') {
    directory.push_back(L'\\');
  }
  return directory + L"renamehub-selection-" + std::to_wstring(GetCurrentProcessId()) +
         L"-" + std::to_wstring(GetTickCount64()) + L".json";
}

bool WriteUtf8File(const std::wstring& path, const std::string& content) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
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
  wchar_t debugPath[MAX_PATH * 2];
  const DWORD length =
      GetEnvironmentVariableW(L"RENAMEHUB_SHELL_DEBUG", debugPath,
                              _countof(debugPath));
  if (length == 0 || length >= _countof(debugPath)) {
    return;
  }
  const std::wstring path(debugPath, length);
  HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return;
  }
  const std::string payload = text + "\r\n";
  DWORD written = 0;
  WriteFile(file, payload.data(), static_cast<DWORD>(payload.size()), &written,
            nullptr);
  CloseHandle(file);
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

class ShellExt final : public IExplorerCommand {
 public:
  ShellExt() { ++g_objectCount; }
  ~ShellExt() { --g_objectCount; }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IExplorerCommand) {
      *object = static_cast<IExplorerCommand*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&g_objectCount); }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG remaining = InterlockedDecrement(&g_objectCount);
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }

  // IExplorerCommand
  HRESULT STDMETHODCALLTYPE GetTitle(IShellItemArray*, LPWSTR* name) override {
    return AllocString(kVerbTitle, name);
  }
  HRESULT STDMETHODCALLTYPE GetIcon(IShellItemArray*, LPWSTR* icon) override {
    if (icon == nullptr) {
      return E_POINTER;
    }
    const std::wstring appPath = ResolveAppPath();
    if (appPath.empty()) {
      *icon = nullptr;
      return S_OK;
    }
    return AllocString(appPath, icon);
  }
  HRESULT STDMETHODCALLTYPE GetToolTip(IShellItemArray*, LPWSTR* tooltip) override {
    return AllocString(kVerbTooltip, tooltip);
  }
  HRESULT STDMETHODCALLTYPE GetCanonicalName(GUID* name) override {
    if (name != nullptr) {
      *name = GUID_NULL;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetState(IShellItemArray*, BOOL,
                                     EXPCMDSTATE* state) override {
    if (state == nullptr) {
      return E_POINTER;
    }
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
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE Invoke(IShellItemArray* items, IBindCtx*) override {
    DebugLog("Invoke entered");
    std::vector<std::wstring> paths;
    if (items != nullptr) {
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
    if (paths.empty()) {
      return E_FAIL;
    }

    std::string json = "[";
    for (std::size_t index = 0; index < paths.size(); ++index) {
      if (index > 0) {
        json += ",";
      }
      json += "\"" + JsonEscape(WideToUtf8(paths[index])) + "\"";
    }
    json += "]";

    wchar_t dumpBuffer[MAX_PATH * 2];
    const DWORD dumpLength = GetEnvironmentVariableW(
        L"RENAMEHUB_SHELL_DUMP", dumpBuffer, _countof(dumpBuffer));
    const std::wstring selectionPath =
        (dumpLength > 0 && dumpLength < _countof(dumpBuffer))
            ? std::wstring(dumpBuffer, dumpLength)
            : TempSelectionPath();
    if (!WriteUtf8File(selectionPath, json)) {
      return E_FAIL;
    }
    if (dumpLength > 0 && dumpLength < _countof(dumpBuffer)) {
      return S_OK;
    }

    const std::wstring appPath = ResolveAppPath();
    DebugLog("resolved app path: " + WideToUtf8(appPath));
    if (!appPath.empty()) {
      const std::wstring argument = L"\"--selection-file=" + selectionPath + L"\"";
      const HINSTANCE launched = ShellExecuteW(nullptr, L"open", appPath.c_str(),
                                              argument.c_str(), nullptr,
                                              SW_SHOWNORMAL);
      DebugLog("ShellExecute result: " + std::to_string(reinterpret_cast<INT_PTR>(launched)));
      if (reinterpret_cast<INT_PTR>(launched) > 32) {
        return S_OK;
      }
    }
    // Fallback: open the local workbench in the default browser.
    ShellExecuteW(nullptr, L"open", L"http://127.0.0.1:18420/#/workbench",
                  nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
  }
};

class ClassFactory final : public IClassFactory {
 public:
  ClassFactory() { ++g_objectCount; }
  ~ClassFactory() { --g_objectCount; }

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
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&g_objectCount); }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG remaining = InterlockedDecrement(&g_objectCount);
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }
  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid,
                                           void** object) override {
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
      InterlockedIncrement(&g_objectCount);
    } else {
      InterlockedDecrement(&g_objectCount);
    }
    return S_OK;
  }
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
  ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), L"ExplorerCommandHandler",
                      kShellExtClsidString) && ok;
  ok = WriteKeyString(HKEY_CURRENT_USER, base.c_str(), L"MUIVerb", kVerbTitle) && ok;
  return ok;
}

}  // namespace

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid,
                                               void** object) {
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
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
  return g_objectCount == 0 ? S_OK : S_FALSE;
}

extern "C" HRESULT __stdcall DllRegisterServer() {
  const std::wstring module = ModulePath(SelfModule());
  const std::wstring clsidBase =
      std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidString;
  bool ok = WriteKeyString(HKEY_CURRENT_USER, clsidBase.c_str(), nullptr,
                           L"RenameHub Shell Extension");
  ok = WriteKeyString(HKEY_CURRENT_USER, (clsidBase + L"\\InprocServer32").c_str(), nullptr,
                      module) &&
       ok;
  ok = WriteKeyString(HKEY_CURRENT_USER, (clsidBase + L"\\InprocServer32").c_str(),
                      L"ThreadingModel", L"Apartment") &&
       ok;
  ok = RegisterVerb(L"Software\\Classes\\*\\shell\\RenameHub") && ok;
  ok = RegisterVerb(L"Software\\Classes\\Directory\\shell\\RenameHub") && ok;
  ok = RegisterVerb(L"Software\\Classes\\Drive\\shell\\RenameHub") && ok;
  return ok ? S_OK : E_FAIL;
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
  const std::wstring clsidBase =
      std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidString;
  RegDeleteTreeW(HKEY_CURRENT_USER, clsidBase.c_str());
  RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\RenameHub");
  RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\RenameHub");
  RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Drive\\shell\\RenameHub");
  return S_OK;
}
