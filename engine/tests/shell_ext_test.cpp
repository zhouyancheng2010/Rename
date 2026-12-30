// Verification harness for the RenameHub Explorer context menu handler.
//
// Modes:
//   rh_shell_ext_test <dump-file> <path> [path...]
//       Creates the registered COM handler (production CLSID via the registry),
//       builds an IShellItemArray from the paths, invokes it with
//       RENAMEHUB_SHELL_DUMP set and compares the dumped JSON with the input.
//   rh_shell_ext_test --dump <dump-file> <path> [path...]
//       Same as the default mode, explicit form.
//   rh_shell_ext_test --background <dump-file> <folder>
//       Invokes the registered handler with an empty IShellItemArray and an
//       IObjectWithSite mock that reports <folder>; verifies the folder is
//       forwarded (classic Directory\Background fallback).
//   rh_shell_ext_test --no-site <dump-file>
//       Invokes the registered handler with no selection and no site; verifies
//       it writes an empty JSON array instead of failing/crashing.
//   rh_shell_ext_test --launch <path> [path...]
//       Invokes the registered handler without a dump file (starts the app).
//   rh_shell_ext_test --launch-fail <path> [path...]
//       Simulates a missing RenameHub.exe with the browser fallback disabled and
//       verifies the handler returns a failure without crashing.
//   rh_shell_ext_test --lifecycle <dll>
//       Loads the DLL directly, creates/destroys COM objects for several rounds,
//       verifies DllCanUnloadNow and FreeLibrary.
//   rh_shell_ext_test --register <dll> | --unregister <dll>
//       Calls DllRegisterServer/DllUnregisterServer (writes HKCU; do not run
//       while testing against an installed HKLM registration).
//   rh_shell_ext_test --suite <dll> [--keep]
//       Self-contained edge-case suite: single/multi (15) selection, folder,
//       drive, spaces/Chinese/special characters, background fallback, empty
//       selection, icon/title/tooltip/state, launch hand-off, launch failure
//       fallback, repeated invoke and load/unload lifecycle. Uses only a temp
//       directory and never touches the registry.
//
// The suite loads <dll> directly (DllGetClassObject), so it can test a freshly
// built DLL without registering it or touching the current installation.

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>

#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

const CLSID kShellExtClsid = {0x6f1d2a3b, 0x4c5e, 0x4a7b,
                              {0x9d, 0x8c, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};
const GUID kCanonicalName = {0x5c3a9f2e, 0x7b1d, 0x4e6a,
                             {0x9f, 0x0c, 0x2d, 0x8b, 0x6a, 0x4e, 0x1c, 0x73}};
const wchar_t* kVerbTitle = L"使用 RenameHub 重命名";

// ---------------------------------------------------------------------------
// Small string/file/environment helpers
// ---------------------------------------------------------------------------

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

class ScopedEnv {
 public:
  ScopedEnv(const wchar_t* name, const std::wstring& value) : name_(name) {
    hadValue_ = GetEnvironmentVariableW(name, nullptr, 0) > 0;
    if (hadValue_) {
      oldValue_ = GetEnvString(name);
    }
    SetEnvironmentVariableW(name, value.empty() ? nullptr : value.c_str());
  }
  ~ScopedEnv() {
    SetEnvironmentVariableW(name_.c_str(), hadValue_ ? oldValue_.c_str() : nullptr);
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::wstring name_;
  std::wstring oldValue_;
  bool hadValue_ = false;
};

std::wstring ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0);
  if (size <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size);
  return result;
}

std::string ToUtf8(const std::wstring& value) {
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

bool ReadFileBytes(const std::wstring& path, std::string* content) {
  content->clear();
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  char buffer[8192];
  DWORD read = 0;
  while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
    content->append(buffer, read);
  }
  CloseHandle(file);
  return true;
}

bool WriteFileBytes(const std::wstring& path, const std::string& content,
                    bool append = false) {
  HANDLE file = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE,
                            FILE_SHARE_READ, nullptr,
                            append ? OPEN_ALWAYS : CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD written = 0;
  const BOOL ok = content.empty() ||
                  WriteFile(file, content.data(),
                            static_cast<DWORD>(content.size()), &written, nullptr);
  CloseHandle(file);
  return ok && written == content.size();
}

std::wstring ModuleFileName(HMODULE module) {
  std::wstring buffer(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  buffer.resize(length);
  return buffer;
}

std::wstring JoinPath(const std::wstring& directory, const std::wstring& name) {
  if (directory.empty()) {
    return name;
  }
  if (directory.back() == L'\\' || directory.back() == L'/') {
    return directory + name;
  }
  return directory + L"\\" + name;
}

std::wstring CanonicalPath(const std::wstring& path) {
  if (path.empty()) {
    return {};
  }
  std::wstring full(32768, L'\0');
  const DWORD fullLength =
      GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
  if (fullLength == 0 || fullLength >= full.size()) {
    return path;
  }
  full.resize(fullLength);
  std::wstring longPath(32768, L'\0');
  const DWORD longLength =
      GetLongPathNameW(full.c_str(), longPath.data(), static_cast<DWORD>(longPath.size()));
  if (longLength > 0 && longLength < longPath.size()) {
    longPath.resize(longLength);
    return longPath;
  }
  return full;
}

// Normalize for comparison: canonical long path, drop a trailing separator
// except for a drive root such as "C:\".
std::wstring NormalizePath(const std::wstring& path) {
  std::wstring value = CanonicalPath(path);
  while (value.size() > 1 && value.back() == L'\\') {
    if (value.size() == 3 && value[1] == L':') {
      break;
    }
    value.pop_back();
  }
  return value;
}

bool PathsEqual(const std::wstring& left, const std::wstring& right) {
  return _wcsicmp(NormalizePath(left).c_str(), NormalizePath(right).c_str()) == 0;
}

bool CreateDirectoryTree(const std::wstring& path) {
  if (CreateDirectoryW(path.c_str(), nullptr)) {
    return true;
  }
  const DWORD error = GetLastError();
  return error == ERROR_ALREADY_EXISTS;
}

bool CreateSampleFile(const std::wstring& path) {
  return WriteFileBytes(path, "RenameHub shell test\r\n");
}

void DeleteTree(const std::wstring& path) {
  if (path.empty() || !PathFileExistsW(path.c_str())) {
    return;
  }
  SHFILEOPSTRUCTW operation{};
  std::wstring doubleNull = path;
  doubleNull.push_back(L'\0');
  doubleNull.push_back(L'\0');
  operation.wFunc = FO_DELETE;
  operation.pFrom = doubleNull.c_str();
  operation.fFlags = FOF_NO_UI | FOF_NOCONFIRMATION | FOF_SILENT;
  SHFileOperationW(&operation);
}

// ---------------------------------------------------------------------------
// Minimal JSON array-of-strings parser (the handler only emits such arrays).
// ---------------------------------------------------------------------------

bool ParseJsonStringArray(const std::string& input, std::vector<std::string>* values,
                          std::string* error) {
  values->clear();
  auto fail = [&](const char* message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  std::size_t index = 0;
  auto skipWhitespace = [&]() {
    while (index < input.size() &&
           (input[index] == ' ' || input[index] == '\t' || input[index] == '\r' ||
            input[index] == '\n')) {
      ++index;
    }
  };
  auto appendUtf8 = [](std::string* out, unsigned int codePoint) {
    if (codePoint <= 0x7f) {
      out->push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7ff) {
      out->push_back(static_cast<char>(0xc0 | (codePoint >> 6)));
      out->push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
    } else if (codePoint <= 0xffff) {
      out->push_back(static_cast<char>(0xe0 | (codePoint >> 12)));
      out->push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3f)));
      out->push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
    } else {
      out->push_back(static_cast<char>(0xf0 | (codePoint >> 18)));
      out->push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3f)));
      out->push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3f)));
      out->push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
    }
  };
  auto parseHex4 = [&](unsigned int* value) {
    if (index + 4 > input.size()) {
      return false;
    }
    unsigned int result = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = input[index + i];
      result <<= 4;
      if (c >= '0' && c <= '9') {
        result |= static_cast<unsigned int>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        result |= static_cast<unsigned int>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        result |= static_cast<unsigned int>(c - 'A' + 10);
      } else {
        return false;
      }
    }
    index += 4;
    *value = result;
    return true;
  };

  skipWhitespace();
  if (index >= input.size() || input[index] != '[') {
    return fail("missing '['");
  }
  ++index;
  skipWhitespace();
  if (index < input.size() && input[index] == ']') {
    ++index;
  } else {
    while (true) {
      skipWhitespace();
      if (index >= input.size() || input[index] != '"') {
        return fail("expected string");
      }
      ++index;
      std::string value;
      bool closed = false;
      while (index < input.size()) {
        const unsigned char character = static_cast<unsigned char>(input[index++]);
        if (character == '"') {
          closed = true;
          break;
        }
        if (character != '\\') {
          if (character < 0x20) {
            return fail("unescaped control character");
          }
          value.push_back(static_cast<char>(character));
          continue;
        }
        if (index >= input.size()) {
          return fail("truncated escape");
        }
        const char escape = input[index++];
        switch (escape) {
          case '"':
            value.push_back('"');
            break;
          case '\\':
            value.push_back('\\');
            break;
          case '/':
            value.push_back('/');
            break;
          case 'b':
            value.push_back('\b');
            break;
          case 'f':
            value.push_back('\f');
            break;
          case 'n':
            value.push_back('\n');
            break;
          case 'r':
            value.push_back('\r');
            break;
          case 't':
            value.push_back('\t');
            break;
          case 'u': {
            unsigned int codePoint = 0;
            if (!parseHex4(&codePoint)) {
              return fail("invalid \\u escape");
            }
            if (codePoint >= 0xd800 && codePoint <= 0xdbff && index + 1 < input.size() &&
                input[index] == '\\' && input[index + 1] == 'u') {
              index += 2;
              unsigned int low = 0;
              if (!parseHex4(&low)) {
                return fail("invalid surrogate escape");
              }
              codePoint = 0x10000 + ((codePoint - 0xd800) << 10) + (low - 0xdc00);
            }
            appendUtf8(&value, codePoint);
            break;
          }
          default:
            return fail("unknown escape");
        }
      }
      if (!closed) {
        return fail("unterminated string");
      }
      values->push_back(std::move(value));
      skipWhitespace();
      if (index >= input.size()) {
        return fail("unterminated array");
      }
      if (input[index] == ',') {
        ++index;
        continue;
      }
      if (input[index] == ']') {
        ++index;
        break;
      }
      return fail("expected ',' or ']'");
    }
  }
  skipWhitespace();
  if (index != input.size()) {
    return fail("trailing data");
  }
  return true;
}

std::string BuildSelectionJson(const std::vector<std::wstring>& paths) {
  std::string json = "[";
  for (std::size_t i = 0; i < paths.size(); ++i) {
    if (i > 0) {
      json += ",";
    }
    const std::string utf8 = ToUtf8(paths[i]);
    json += "\"";
    for (const unsigned char c : utf8) {
      switch (c) {
        case '\\':
          json += "\\\\";
          break;
        case '"':
          json += "\\\"";
          break;
        case '\b':
          json += "\\b";
          break;
        case '\f':
          json += "\\f";
          break;
        case '\n':
          json += "\\n";
          break;
        case '\r':
          json += "\\r";
          break;
        case '\t':
          json += "\\t";
          break;
        default:
          if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
            json += buffer;
          } else {
            json.push_back(static_cast<char>(c));
          }
          break;
      }
    }
    json += "\"";
  }
  json += "]";
  return json;
}

// ---------------------------------------------------------------------------
// COM mocks for background / empty-selection tests
// ---------------------------------------------------------------------------

LONG g_mockObjects = 0;

class MockView final : public IShellView, public IFolderView {
 public:
  explicit MockView(std::wstring folder) : m_refCount(1), m_folder(std::move(folder)) {
    InterlockedIncrement(&g_mockObjects);
  }
  ~MockView() { InterlockedDecrement(&g_mockObjects); }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    if (riid == IID_IUnknown || riid == IID_IShellView || riid == IID_IOleWindow) {
      *object = static_cast<IShellView*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == IID_IFolderView) {
      *object = static_cast<IFolderView*>(this);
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

  // IOleWindow
  HRESULT STDMETHODCALLTYPE GetWindow(HWND* window) override {
    if (window != nullptr) {
      *window = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

  // IShellView
  HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnableModeless(BOOL) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE UIActivate(UINT) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Refresh() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*,
                                             RECT*, HWND* window) override {
    if (window != nullptr) {
      *window = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE DestroyViewWindow() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetCurrentInfo(LPFOLDERSETTINGS) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE,
                                                  LPARAM) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SaveViewState() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SelectItem(PCUITEMID_CHILD, SVSIF) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetItemObject(UINT, REFIID, void** object) override {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_NOTIMPL;
  }

  // IFolderView
  HRESULT STDMETHODCALLTYPE GetCurrentViewMode(UINT*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetCurrentViewMode(UINT) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetFolder(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    IShellItem* item = nullptr;
    HRESULT result =
        SHCreateItemFromParsingName(m_folder.c_str(), nullptr, IID_PPV_ARGS(&item));
    if (FAILED(result) || item == nullptr) {
      return FAILED(result) ? result : E_FAIL;
    }
    result = item->QueryInterface(riid, object);
    item->Release();
    return result;
  }
  HRESULT STDMETHODCALLTYPE Item(int, PITEMID_CHILD* pidl) override {
    if (pidl != nullptr) {
      *pidl = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ItemCount(UINT, int* count) override {
    if (count != nullptr) {
      *count = 0;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE Items(UINT, REFIID, void** object) override {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetSelectionMarkedItem(int* item) override {
    if (item != nullptr) {
      *item = -1;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetFocusedItem(int* item) override {
    if (item != nullptr) {
      *item = -1;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetItemPosition(PCUITEMID_CHILD, POINT*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetSpacing(POINT*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDefaultSpacing(POINT*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetAutoArrange() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SelectItem(int, DWORD) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SelectAndPositionItems(UINT, PCUITEMID_CHILD_ARRAY, POINT*,
                                                   DWORD) override {
    return E_NOTIMPL;
  }

 private:
  LONG m_refCount;
  std::wstring m_folder;
};

class MockSite final : public IServiceProvider, public IShellBrowser {
 public:
  MockSite(MockView* view, bool exposeServiceProvider)
      : m_refCount(1), m_view(view), m_exposeServiceProvider(exposeServiceProvider) {
    if (m_view != nullptr) {
      m_view->AddRef();
    }
    InterlockedIncrement(&g_mockObjects);
  }
  ~MockSite() {
    if (m_view != nullptr) {
      m_view->Release();
      m_view = nullptr;
    }
    InterlockedDecrement(&g_mockObjects);
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    if (riid == IID_IUnknown || riid == IID_IServiceProvider) {
      if (riid == IID_IServiceProvider && !m_exposeServiceProvider) {
        return E_NOINTERFACE;
      }
      *object = static_cast<IServiceProvider*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == IID_IShellBrowser || riid == IID_IOleWindow) {
      *object = static_cast<IShellBrowser*>(this);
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

  // IServiceProvider
  HRESULT STDMETHODCALLTYPE QueryService(REFGUID service, REFIID riid,
                                         void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    if (IsEqualGUID(service, SID_STopLevelBrowser) && riid == IID_IShellBrowser) {
      *object = static_cast<IShellBrowser*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  // IOleWindow
  HRESULT STDMETHODCALLTYPE GetWindow(HWND* window) override {
    if (window != nullptr) {
      *window = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

  // IShellBrowser
  HRESULT STDMETHODCALLTYPE InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetStatusTextSB(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnableModelessSB(BOOL) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE TranslateAcceleratorSB(MSG*, WORD) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE BrowseObject(PCUIDLIST_RELATIVE, UINT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetViewStateStream(DWORD, IStream** stream) override {
    if (stream != nullptr) {
      *stream = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetControlWindow(UINT, HWND* window) override {
    if (window != nullptr) {
      *window = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT* result) override {
    if (result != nullptr) {
      *result = 0;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE QueryActiveShellView(IShellView** view) override {
    if (view == nullptr) {
      return E_POINTER;
    }
    *view = m_view;
    if (m_view != nullptr) {
      m_view->AddRef();
      return S_OK;
    }
    return E_FAIL;
  }
  HRESULT STDMETHODCALLTYPE OnViewWindowActive(IShellView*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override {
    return E_NOTIMPL;
  }

 private:
  LONG m_refCount;
  MockView* m_view;
  bool m_exposeServiceProvider;
};

class EmptyShellItemArray final : public IShellItemArray {
 public:
  EmptyShellItemArray() : m_refCount(1) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (object == nullptr) {
      return E_POINTER;
    }
    *object = nullptr;
    if (riid == IID_IUnknown || riid == IID_IShellItemArray) {
      *object = static_cast<IShellItemArray*>(this);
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
  HRESULT STDMETHODCALLTYPE BindToHandler(IBindCtx*, REFGUID, REFIID, void** object) override {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyStore(GETPROPERTYSTOREFLAGS, REFIID, void** object) override {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyDescriptionList(REFPROPERTYKEY, REFIID,
                                                       void** object) override {
    if (object != nullptr) {
      *object = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetAttributes(SIATTRIBFLAGS, SFGAOF, SFGAOF* attributes) override {
    if (attributes != nullptr) {
      *attributes = 0;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetCount(DWORD* count) override {
    if (count != nullptr) {
      *count = 0;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetItemAt(DWORD, IShellItem** item) override {
    if (item != nullptr) {
      *item = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE EnumItems(IEnumShellItems** enumerator) override {
    if (enumerator != nullptr) {
      *enumerator = nullptr;
    }
    return E_NOTIMPL;
  }

 private:
  LONG m_refCount;
};

// MockSite derives from two IUnknown-based interfaces; pass the first base as
// the site IUnknown (the handler queries the other interfaces from it).
IUnknown* AsSiteUnknown(MockSite* site) {
  return static_cast<IServiceProvider*>(site);
}

// ---------------------------------------------------------------------------
// DLL / COM helpers
// ---------------------------------------------------------------------------

using GetClassObjectFn = HRESULT(__stdcall*)(REFCLSID, REFIID, void**);
using CanUnloadNowFn = HRESULT(__stdcall*)();

struct LoadedDll {
  HMODULE module = nullptr;
  GetClassObjectFn getClassObject = nullptr;
  CanUnloadNowFn canUnloadNow = nullptr;

  bool Load(const std::wstring& path, std::wstring* error) {
    module = LoadLibraryW(path.c_str());
    if (module == nullptr) {
      *error = L"LoadLibrary failed: " + std::to_wstring(GetLastError());
      return false;
    }
    getClassObject = reinterpret_cast<GetClassObjectFn>(
        GetProcAddress(module, "DllGetClassObject"));
    canUnloadNow = reinterpret_cast<CanUnloadNowFn>(
        GetProcAddress(module, "DllCanUnloadNow"));
    if (getClassObject == nullptr || canUnloadNow == nullptr) {
      *error = L"missing DllGetClassObject/DllCanUnloadNow exports";
      FreeLibrary(module);
      module = nullptr;
      return false;
    }
    return true;
  }
  void Unload() {
    if (module != nullptr) {
      FreeLibrary(module);
      module = nullptr;
      getClassObject = nullptr;
      canUnloadNow = nullptr;
    }
  }
};

HRESULT CreateCommandFromDll(LoadedDll& dll, IExplorerCommand** command) {
  *command = nullptr;
  IClassFactory* factory = nullptr;
  HRESULT result = dll.getClassObject(kShellExtClsid, IID_IClassFactory,
                                      reinterpret_cast<void**>(&factory));
  if (FAILED(result) || factory == nullptr) {
    return FAILED(result) ? result : E_FAIL;
  }
  result = factory->CreateInstance(nullptr, IID_IExplorerCommand,
                                   reinterpret_cast<void**>(command));
  factory->Release();
  return result;
}

HRESULT CreateItemsFromPaths(const std::vector<std::wstring>& paths,
                             IShellItemArray** array) {
  *array = nullptr;
  std::vector<PCIDLIST_ABSOLUTE> pidls;
  pidls.reserve(paths.size());
  for (const std::wstring& path : paths) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    const HRESULT result = SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr);
    if (FAILED(result) || pidl == nullptr) {
      for (PCIDLIST_ABSOLUTE existing : pidls) {
        CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(existing));
      }
      return FAILED(result) ? result : E_FAIL;
    }
    pidls.push_back(pidl);
  }
  const HRESULT result = SHCreateShellItemArrayFromIDLists(
      static_cast<UINT>(pidls.size()), pidls.empty() ? nullptr : pidls.data(), array);
  for (PCIDLIST_ABSOLUTE pidl : pidls) {
    CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(pidl));
  }
  return result;
}

bool ReadDumpJson(const std::wstring& dumpPath, std::vector<std::wstring>* paths,
                  std::string* raw, std::string* error) {
  std::string content;
  if (!ReadFileBytes(dumpPath, &content)) {
    *error = "dump file was not written";
    return false;
  }
  if (raw != nullptr) {
    *raw = content;
  }
  std::vector<std::string> utf8Values;
  std::string parseError;
  if (!ParseJsonStringArray(content, &utf8Values, &parseError)) {
    *error = "invalid dump JSON: " + parseError;
    return false;
  }
  paths->clear();
  for (const std::string& value : utf8Values) {
    const std::wstring wide = ToWide(value);
    if (wide.empty() && !value.empty()) {
      *error = "dump contains invalid UTF-8";
      return false;
    }
    paths->push_back(wide);
  }
  return true;
}

bool ComparePathLists(const std::vector<std::wstring>& expected,
                      const std::vector<std::wstring>& actual,
                      std::wstring* detail) {
  if (expected.size() != actual.size()) {
    *detail = L"count mismatch: expected " + std::to_wstring(expected.size()) +
              L" got " + std::to_wstring(actual.size());
    return false;
  }
  for (std::size_t i = 0; i < expected.size(); ++i) {
    if (!PathsEqual(expected[i], actual[i])) {
      *detail = L"item " + std::to_wstring(i) + L" expected [" + expected[i] +
                L"] got [" + actual[i] + L"]";
      return false;
    }
  }
  return true;
}

// Invoke a command with an optional site and optional explicit items array.
HRESULT InvokeCommand(IExplorerCommand* command, IShellItemArray* items, IUnknown* site) {
  IObjectWithSite* withSite = nullptr;
  if (site != nullptr) {
    if (FAILED(command->QueryInterface(IID_PPV_ARGS(&withSite))) || withSite == nullptr) {
      return E_NOINTERFACE;
    }
    const HRESULT setResult = withSite->SetSite(site);
    withSite->Release();
    if (FAILED(setResult)) {
      return setResult;
    }
  }
  const HRESULT result = command->Invoke(items, nullptr);
  if (site != nullptr) {
    if (SUCCEEDED(command->QueryInterface(IID_PPV_ARGS(&withSite))) && withSite != nullptr) {
      withSite->SetSite(nullptr);
      withSite->Release();
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Test reporting
// ---------------------------------------------------------------------------

struct SuiteResult {
  int passed = 0;
  int failed = 0;
  std::vector<std::string> failures;

  void Check(bool ok, const char* name, const std::string& detail = {}) {
    if (ok) {
      ++passed;
      std::cout << "[PASS] " << name << "\n";
    } else {
      ++failed;
      failures.push_back(std::string(name) + (detail.empty() ? "" : ": " + detail));
      std::cout << "[FAIL] " << name;
      if (!detail.empty()) {
        std::cout << " - " << detail;
      }
      std::cout << "\n";
    }
  }
};

// ---------------------------------------------------------------------------
// Lifecycle test
// ---------------------------------------------------------------------------

bool RunLifecycle(const std::wstring& dllPath, int rounds, int iterations,
                  std::wstring* error) {
  for (int round = 0; round < rounds; ++round) {
    LoadedDll dll;
    if (!dll.Load(dllPath, error)) {
      return false;
    }
    for (int iteration = 0; iteration < iterations; ++iteration) {
      IExplorerCommand* command = nullptr;
      HRESULT result = CreateCommandFromDll(dll, &command);
      if (FAILED(result) || command == nullptr) {
        *error = L"CreateInstance failed at round " + std::to_wstring(round) +
                 L" iteration " + std::to_wstring(iteration);
        dll.Unload();
        return false;
      }
      IObjectWithSite* withSite = nullptr;
      if (FAILED(command->QueryInterface(IID_PPV_ARGS(&withSite))) ||
          withSite == nullptr) {
        *error = L"QueryInterface(IObjectWithSite) failed";
        command->Release();
        dll.Unload();
        return false;
      }
      IUnknown* site = nullptr;
      if (SUCCEEDED(withSite->GetSite(IID_IUnknown, reinterpret_cast<void**>(&site))) &&
          site != nullptr) {
        site->Release();
        *error = L"GetSite returned a site before SetSite";
        withSite->Release();
        command->Release();
        dll.Unload();
        return false;
      }
      withSite->SetSite(nullptr);
      withSite->Release();
      LPWSTR title = nullptr;
      if (SUCCEEDED(command->GetTitle(nullptr, &title)) && title != nullptr) {
        CoTaskMemFree(title);
      }
      LPWSTR tooltip = nullptr;
      if (SUCCEEDED(command->GetToolTip(nullptr, &tooltip)) && tooltip != nullptr) {
        CoTaskMemFree(tooltip);
      }
      LPWSTR icon = nullptr;
      if (SUCCEEDED(command->GetIcon(nullptr, &icon)) && icon != nullptr) {
        CoTaskMemFree(icon);
      }
      EXPCMDSTATE state = ECS_ENABLED;
      command->GetState(nullptr, FALSE, &state);
      EXPCMDFLAGS flags = ECF_DEFAULT;
      command->GetFlags(&flags);
      GUID canonical{};
      command->GetCanonicalName(&canonical);
      IEnumExplorerCommand* subCommands = nullptr;
      if (SUCCEEDED(command->EnumSubCommands(&subCommands)) &&
          subCommands != nullptr) {
        subCommands->Release();
      }
      command->Release();
      const HRESULT unload = dll.canUnloadNow();
      if (unload != S_OK) {
        *error = L"DllCanUnloadNow not S_OK at round " + std::to_wstring(round) +
                 L" iteration " + std::to_wstring(iteration);
        dll.Unload();
        return false;
      }
    }
    if (FreeLibrary(dll.module) == FALSE) {
      *error = L"FreeLibrary failed at round " + std::to_wstring(round) +
               L": " + std::to_wstring(GetLastError());
      dll.module = nullptr;
      return false;
    }
    dll.module = nullptr;
    std::wcout << L"round " << round << L" unloaded cleanly\n";
  }
  return true;
}

// ---------------------------------------------------------------------------
// Suite
// ---------------------------------------------------------------------------

struct SuiteOptions {
  std::wstring dllPath;
  std::wstring tempRoot;
  bool keep = false;
};

// Runs one dump-mode invocation with a fresh command object.
bool RunDumpInvoke(LoadedDll& dll, IShellItemArray* items, IUnknown* site,
                   const std::wstring& dumpPath,
                   const std::vector<std::wstring>& expected,
                   std::string* failure) {
  ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", dumpPath);
  DeleteFileW(dumpPath.c_str());
  IExplorerCommand* command = nullptr;
  const HRESULT createResult = CreateCommandFromDll(dll, &command);
  if (FAILED(createResult) || command == nullptr) {
    *failure = "CreateInstance failed";
    return false;
  }
  const HRESULT invokeResult = InvokeCommand(command, items, site);
  command->Release();
  if (FAILED(invokeResult)) {
    *failure = "Invoke failed";
    return false;
  }
  std::vector<std::wstring> actual;
  std::string raw;
  std::string error;
  if (!ReadDumpJson(dumpPath, &actual, &raw, &error)) {
    *failure = error + " (raw=" + raw + ")";
    return false;
  }
  std::wstring detail;
  if (!ComparePathLists(expected, actual, &detail)) {
    *failure = ToUtf8(detail);
    return false;
  }
  return true;
}

int RunSuite(const SuiteOptions& options) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::cerr << "CoInitializeEx failed: 0x" << std::hex << init << "\n";
    return 3;
  }
  SuiteResult result;
  LoadedDll dll;
  std::wstring error;
  if (!dll.Load(options.dllPath, &error)) {
    std::wcerr << L"cannot load DLL: " << error << L"\n";
    CoUninitialize();
    return 1;
  }

  // Prepare test data under a temp directory.
  const std::wstring tempBase = GetEnvString(L"TEMP");
  const std::wstring tempRoot = options.tempRoot.empty()
                                    ? JoinPath(tempBase.empty() ? L"C:\\Windows\\Temp" : tempBase,
                                               L"renamehub-shell-suite-" +
                                                   std::to_wstring(GetCurrentProcessId()) +
                                                   L"-" + std::to_wstring(GetTickCount64()))
                                    : options.tempRoot;
  const std::wstring multiDir = JoinPath(tempRoot, L"multi");
  const std::wstring unicodeDir = JoinPath(tempRoot, L"中文 目录 with space");
  const std::wstring plainDir = JoinPath(tempRoot, L"plain");
  const bool created = CreateDirectoryTree(tempRoot) && CreateDirectoryTree(multiDir) &&
                       CreateDirectoryTree(unicodeDir) && CreateDirectoryTree(plainDir);
  if (!created) {
    std::cerr << "could not create temp test directories under " << ToUtf8(tempRoot) << "\n";
    dll.Unload();
    CoUninitialize();
    return 2;
  }

  std::vector<std::wstring> multiPaths;
  for (int index = 1; index <= 15; ++index) {
    wchar_t name[64];
    if (index <= 5) {
      std::swprintf(name, 64, L"file-%02d.txt", index);
    } else if (index <= 10) {
      std::swprintf(name, 64, L"文件 %02d 号.txt", index);
    } else {
      std::swprintf(name, 64, L"item, %02d [x] & y.txt", index);
    }
    const std::wstring path = JoinPath(multiDir, name);
    if (!CreateSampleFile(path)) {
      std::cerr << "could not create sample file\n";
      DeleteTree(tempRoot);
      dll.Unload();
      CoUninitialize();
      return 2;
    }
    multiPaths.push_back(path);
  }
  const std::wstring sampleFile = JoinPath(plainDir, L"sample.txt");
  const std::wstring specialFile = JoinPath(plainDir, L"a,b [c] & d #e %.txt");
  const std::wstring unicodeFile = JoinPath(unicodeDir, L"内部 文件.txt");
  const std::wstring unicodeFolder = unicodeDir;
  if (!CreateSampleFile(sampleFile) || !CreateSampleFile(specialFile) ||
      !CreateSampleFile(unicodeFile)) {
    std::cerr << "could not create sample files\n";
    DeleteTree(tempRoot);
    dll.Unload();
    CoUninitialize();
    return 2;
  }

  const std::wstring dumpPath = JoinPath(tempRoot, L"dump.json");
  std::wstring siblingIcon;
  {
    const std::size_t slash = options.dllPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      siblingIcon = options.dllPath.substr(0, slash) + L"\\RenameHubShellExt.ico";
    }
  }
  const bool hasSiblingIcon =
      !siblingIcon.empty() && PathFileExistsW(siblingIcon.c_str()) != FALSE;
  std::string failure;

  // 1. Metadata: title/tooltip/icon/state/flags/canonical/EnumSubCommands/site.
  {
    const std::wstring selfExe = ModuleFileName(nullptr);
    ScopedEnv appEnv(L"RENAMEHUB_APP_PATH", selfExe);
    IExplorerCommand* command = nullptr;
    HRESULT createResult = CreateCommandFromDll(dll, &command);
    bool ok = SUCCEEDED(createResult) && command != nullptr;
    std::string detail;
    if (ok) {
      LPWSTR title = nullptr;
      LPWSTR tooltip = nullptr;
      LPWSTR icon = nullptr;
      EXPCMDSTATE state = ECS_DISABLED;
      EXPCMDFLAGS flags = ECF_DEFAULT;
      GUID canonical{};
      IEnumExplorerCommand* subCommands = nullptr;
      const bool titleOk = SUCCEEDED(command->GetTitle(nullptr, &title)) &&
                           title != nullptr && std::wstring(title) == kVerbTitle;
      const bool tooltipOk = SUCCEEDED(command->GetToolTip(nullptr, &tooltip)) &&
                             tooltip != nullptr && wcslen(tooltip) > 0;
      const std::wstring expectedIcon = hasSiblingIcon ? siblingIcon : selfExe;
      const bool iconOk = SUCCEEDED(command->GetIcon(nullptr, &icon)) &&
                          icon != nullptr && PathsEqual(icon, expectedIcon);
      const bool stateOk = SUCCEEDED(command->GetState(nullptr, FALSE, &state)) &&
                           state == ECS_ENABLED;
      const bool flagsOk = SUCCEEDED(command->GetFlags(&flags)) && flags == ECF_DEFAULT;
      const bool canonicalOk = SUCCEEDED(command->GetCanonicalName(&canonical)) &&
                               IsEqualGUID(canonical, kCanonicalName);
      const bool subOk = SUCCEEDED(command->EnumSubCommands(&subCommands)) &&
                         subCommands == nullptr;
      IObjectWithSite* withSite = nullptr;
      const bool siteQueryOk = SUCCEEDED(command->QueryInterface(
                                    IID_PPV_ARGS(&withSite))) &&
                                withSite != nullptr;
      if (withSite != nullptr) {
        withSite->Release();
      }
      if (title != nullptr) CoTaskMemFree(title);
      if (tooltip != nullptr) CoTaskMemFree(tooltip);
      if (icon != nullptr) CoTaskMemFree(icon);
      ok = titleOk && tooltipOk && iconOk && stateOk && flagsOk && canonicalOk &&
           subOk && siteQueryOk;
      if (!ok) {
        detail = std::string("title=") + (titleOk ? "1" : "0") +
                 " tooltip=" + (tooltipOk ? "1" : "0") +
                 " icon=" + (iconOk ? "1" : "0") +
                 " state=" + (stateOk ? "1" : "0") +
                 " flags=" + (flagsOk ? "1" : "0") +
                 " canonical=" + (canonicalOk ? "1" : "0") +
                 " sub=" + (subOk ? "1" : "0") +
                 " site=" + (siteQueryOk ? "1" : "0");
      }
      command->Release();
    } else {
      detail = "CreateInstance failed";
    }
    result.Check(ok, "metadata (title/tooltip/icon/state/flags/canonical/site)", detail);

    // When the app cannot be resolved (authoritative env), the icon is either
    // the small sibling .ico (if shipped) or omitted.
    ScopedEnv missingAppEnv(L"RENAMEHUB_APP_PATH", JoinPath(tempRoot, L"missing-app.exe"));
    command = nullptr;
    createResult = CreateCommandFromDll(dll, &command);
    bool iconMissingOk = SUCCEEDED(createResult) && command != nullptr;
    if (command != nullptr) {
      LPWSTR icon = reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(0x1));
      const HRESULT iconResult = command->GetIcon(nullptr, &icon);
      if (hasSiblingIcon) {
        iconMissingOk = SUCCEEDED(iconResult) && icon != nullptr &&
                        PathsEqual(icon, siblingIcon);
      } else {
        iconMissingOk = SUCCEEDED(iconResult) && icon == nullptr;
      }
      if (icon != nullptr) {
        CoTaskMemFree(icon);
      }
      command->Release();
    }
    result.Check(iconMissingOk, "icon uses sibling .ico or is omitted when app path is unresolved");
  }

  // 2. Single file.
  {
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({sampleFile}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, nullptr, dumpPath, {sampleFile}, &failure);
    if (items != nullptr) items->Release();
    result.Check(ok, "single file selection", ok ? "" : failure);
  }

  // 3. Multi-select 15 files (spaces, Chinese, punctuation).
  {
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths(multiPaths, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, nullptr, dumpPath, multiPaths, &failure);
    if (items != nullptr) items->Release();
    result.Check(ok, "multi-select 15 files in order", ok ? "" : failure);
  }

  // 4. Folder.
  {
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({unicodeFolder}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, nullptr, dumpPath, {unicodeFolder}, &failure);
    if (items != nullptr) items->Release();
    result.Check(ok, "folder selection with spaces/Chinese", ok ? "" : failure);
  }

  // 5. Drive root.
  {
    const std::wstring systemDrive = GetEnvString(L"SystemDrive");
    const std::wstring driveRoot = (systemDrive.empty() ? L"C:" : systemDrive) + L"\\";
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({driveRoot}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, nullptr, dumpPath, {driveRoot}, &failure);
    if (items != nullptr) items->Release();
    result.Check(ok, "drive root selection", ok ? "" : failure);
  }

  // 6. Special characters and unicode file.
  {
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({specialFile, unicodeFile}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, nullptr, dumpPath, {specialFile, unicodeFile},
                            &failure);
    if (items != nullptr) items->Release();
    result.Check(ok, "punctuation and unicode paths", ok ? "" : failure);
  }

  // 7. Folder background with empty IShellItemArray + site (classic fallback).
  {
    const LONG baseline = g_mockObjects;
    EmptyShellItemArray* empty = new EmptyShellItemArray();
    MockView* view = new MockView(unicodeFolder);
    MockSite* site = new MockSite(view, true);
    bool ok = RunDumpInvoke(dll, empty, AsSiteUnknown(site), dumpPath, {unicodeFolder}, &failure);
    // Release our own references; the handler must have released its site ref.
    site->Release();
    view->Release();
    empty->Release();
    const bool released = g_mockObjects == baseline;
    ok = ok && released;
    if (!released) {
      failure = "mock site/view objects leaked";
    }
    result.Check(ok, "background: empty array + IObjectWithSite", ok ? "" : failure);
  }

  // 8. Folder background with null items + site.
  {
    const LONG baseline = g_mockObjects;
    MockView* view = new MockView(unicodeFolder);
    MockSite* site = new MockSite(view, true);
    bool ok = RunDumpInvoke(dll, nullptr, AsSiteUnknown(site), dumpPath, {unicodeFolder}, &failure);
    site->Release();
    view->Release();
    ok = ok && g_mockObjects == baseline;
    result.Check(ok, "background: null items + IObjectWithSite", ok ? "" : failure);
  }

  // 9. Site exposing IShellBrowser directly (no IServiceProvider).
  {
    const LONG baseline = g_mockObjects;
    EmptyShellItemArray* empty = new EmptyShellItemArray();
    MockView* view = new MockView(unicodeFolder);
    MockSite* site = new MockSite(view, false);
    bool ok = RunDumpInvoke(dll, empty, AsSiteUnknown(site), dumpPath, {unicodeFolder}, &failure);
    site->Release();
    view->Release();
    empty->Release();
    ok = ok && g_mockObjects == baseline;
    result.Check(ok, "background: direct IShellBrowser site", ok ? "" : failure);
  }

  // 10. Empty selection without site: writes [] and does not fail.
  {
    EmptyShellItemArray* empty = new EmptyShellItemArray();
    bool ok = RunDumpInvoke(dll, empty, nullptr, dumpPath, {}, &failure);
    empty->Release();
    result.Check(ok, "empty selection without site writes []", ok ? "" : failure);
  }

  // 11. Null items without site: writes [].
  {
    bool ok = RunDumpInvoke(dll, nullptr, nullptr, dumpPath, {}, &failure);
    result.Check(ok, "null items without site writes []", ok ? "" : failure);
  }

  // 12. Explicit selection wins over the site folder.
  {
    const LONG baseline = g_mockObjects;
    const std::wstring otherFolder = plainDir;
    IShellItemArray* items = nullptr;
    MockView* view = new MockView(unicodeFolder);
    MockSite* site = new MockSite(view, true);
    HRESULT hr = CreateItemsFromPaths({otherFolder}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr &&
              RunDumpInvoke(dll, items, AsSiteUnknown(site), dumpPath, {otherFolder}, &failure);
    if (items != nullptr) items->Release();
    site->Release();
    view->Release();
    ok = ok && g_mockObjects == baseline;
    result.Check(ok, "selection wins over background site", ok ? "" : failure);
  }

  // 13. Launch hand-off: handler starts the app with --selection-file=<path>.
  {
    const std::wstring selfExe = ModuleFileName(nullptr);
    const std::wstring sentinelPath = JoinPath(tempRoot, L"launch-sentinel.json");
    DeleteFileW(sentinelPath.c_str());
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({unicodeFile, sampleFile}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr;
    std::string detail;
    if (ok) {
      ScopedEnv appEnv(L"RENAMEHUB_APP_PATH", selfExe);
      ScopedEnv noBrowserEnv(L"RENAMEHUB_SHELL_NO_BROWSER", L"1");
      ScopedEnv sentinelEnv(L"RENAMEHUB_TEST_SENTINEL", sentinelPath);
      ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", L"");
      IExplorerCommand* command = nullptr;
      const HRESULT createResult = CreateCommandFromDll(dll, &command);
      if (FAILED(createResult) || command == nullptr) {
        ok = false;
        detail = "CreateInstance failed";
      } else {
        const HRESULT invokeResult = command->Invoke(items, nullptr);
        command->Release();
        if (FAILED(invokeResult)) {
          ok = false;
          detail = "Invoke failed";
        } else {
          bool found = false;
          for (int attempt = 0; attempt < 200; ++attempt) {
            if (PathFileExistsW(sentinelPath.c_str())) {
              found = true;
              break;
            }
            Sleep(100);
          }
          if (!found) {
            ok = false;
            detail = "launched process did not write the sentinel";
          } else {
            std::string sentinel;
            ReadFileBytes(sentinelPath, &sentinel);
            std::vector<std::string> utf8Values;
            std::string parseError;
            if (!ParseJsonStringArray(sentinel, &utf8Values, &parseError)) {
              ok = false;
              detail = "sentinel content is not JSON: " + parseError;
            } else if (utf8Values.size() != 2 ||
                       !PathsEqual(ToWide(utf8Values[0]), unicodeFile) ||
                       !PathsEqual(ToWide(utf8Values[1]), sampleFile)) {
              ok = false;
              detail = "launched process received unexpected selection";
            }
          }
        }
      }
    } else {
      detail = "could not build item array";
    }
    if (items != nullptr) items->Release();
    result.Check(ok, "launch hand-off with --selection-file", ok ? "" : detail);
  }

  // 14. Launch failure: missing app + browser fallback disabled returns failure.
  {
    const std::wstring debugPath = JoinPath(tempRoot, L"launch-failure.log");
    DeleteFileW(debugPath.c_str());
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({sampleFile}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr;
    std::string detail;
    if (ok) {
      ScopedEnv appEnv(L"RENAMEHUB_APP_PATH", JoinPath(tempRoot, L"missing-app.exe"));
      ScopedEnv noBrowserEnv(L"RENAMEHUB_SHELL_NO_BROWSER", L"1");
      ScopedEnv debugEnv(L"RENAMEHUB_SHELL_DEBUG", debugPath);
      ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", L"");
      IExplorerCommand* command = nullptr;
      const HRESULT createResult = CreateCommandFromDll(dll, &command);
      if (FAILED(createResult) || command == nullptr) {
        ok = false;
        detail = "CreateInstance failed";
      } else {
        const HRESULT invokeResult = command->Invoke(items, nullptr);
        command->Release();
        if (SUCCEEDED(invokeResult)) {
          ok = false;
          detail = "Invoke unexpectedly succeeded without an app";
        } else {
          std::string log;
          ReadFileBytes(debugPath, &log);
          if (log.find("browser fallback suppressed") == std::string::npos) {
            ok = false;
            detail = "debug log does not show the suppressed browser fallback";
          }
        }
      }
    } else {
      detail = "could not build item array";
    }
    if (items != nullptr) items->Release();
    result.Check(ok, "launch failure fallback (no browser) returns failure", ok ? "" : detail);
  }

  // 15. Repeated invoke with one command object.
  {
    IShellItemArray* items = nullptr;
    HRESULT hr = CreateItemsFromPaths({sampleFile, unicodeFile}, &items);
    bool ok = SUCCEEDED(hr) && items != nullptr;
    std::string detail;
    if (ok) {
      ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", dumpPath);
      IExplorerCommand* command = nullptr;
      const HRESULT createResult = CreateCommandFromDll(dll, &command);
      if (FAILED(createResult) || command == nullptr) {
        ok = false;
        detail = "CreateInstance failed";
      } else {
        for (int iteration = 0; iteration < 10 && ok; ++iteration) {
          DeleteFileW(dumpPath.c_str());
          const HRESULT invokeResult = command->Invoke(items, nullptr);
          if (FAILED(invokeResult)) {
            ok = false;
            detail = "Invoke failed at iteration " + std::to_string(iteration);
            break;
          }
          std::vector<std::wstring> actual;
          std::string dumpError;
          if (!ReadDumpJson(dumpPath, &actual, nullptr, &dumpError)) {
            ok = false;
            detail = "dump missing at iteration " + std::to_string(iteration);
            break;
          }
          std::wstring mismatch;
          if (!ComparePathLists({sampleFile, unicodeFile}, actual, &mismatch)) {
            ok = false;
            detail = ToUtf8(mismatch);
            break;
          }
        }
        command->Release();
      }
    } else {
      detail = "could not build item array";
    }
    if (items != nullptr) items->Release();
    result.Check(ok, "repeated invoke (10x) on one command object", ok ? "" : detail);
  }

  // 16. DllCanUnloadNow after all objects are released.
  result.Check(dll.canUnloadNow() == S_OK, "DllCanUnloadNow is S_OK after release");

  // 17. Load/unload lifecycle.
  dll.Unload();
  {
    std::wstring lifecycleError;
    const bool ok = RunLifecycle(options.dllPath, 4, 32, &lifecycleError);
    result.Check(ok, "load/unload lifecycle (4 rounds x 32)", ok ? "" : ToUtf8(lifecycleError));
  }

  if (!options.keep) {
    DeleteTree(tempRoot);
  } else {
    std::cout << "kept test files at " << ToUtf8(tempRoot) << "\n";
  }

  std::cout << "passed=" << result.passed << " failed=" << result.failed << "\n";
  if (result.failed == 0) {
    std::cout << "SHELL_EXT_SUITE_OK cases=" << result.passed << "\n";
  } else {
    std::cout << "SHELL_EXT_SUITE_FAILED\n";
    for (const std::string& failureItem : result.failures) {
      std::cerr << "  " << failureItem << "\n";
    }
  }
  CoUninitialize();
  return result.failed == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Single-shot modes
// ---------------------------------------------------------------------------

HRESULT CreateRegisteredCommand(IExplorerCommand** command) {
  return CoCreateInstance(kShellExtClsid, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(command));
}

int RunDumpMode(const std::wstring& dumpFile, int firstPathArg, int argc,
                wchar_t** argv) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
    return 3;
  }
  std::vector<std::wstring> expected;
  for (int index = firstPathArg; index < argc; ++index) {
    expected.emplace_back(argv[index]);
  }
  SetEnvironmentVariableW(L"RENAMEHUB_SHELL_DUMP", dumpFile.c_str());
  DeleteFileW(dumpFile.c_str());
  IShellItemArray* array = nullptr;
  HRESULT hr = CreateItemsFromPaths(expected, &array);
  if (FAILED(hr) || array == nullptr) {
    std::wcerr << L"could not build IShellItemArray: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 5;
  }
  IExplorerCommand* command = nullptr;
  hr = CreateRegisteredCommand(&command);
  if (FAILED(hr) || command == nullptr) {
    std::wcerr << L"CoCreateInstance failed: 0x" << std::hex << hr
               << L" (is the shell extension registered?)\n";
    array->Release();
    CoUninitialize();
    return 6;
  }
  LPWSTR title = nullptr;
  if (SUCCEEDED(command->GetTitle(array, &title)) && title != nullptr) {
    std::wcout << L"title=" << title << L"\n";
    CoTaskMemFree(title);
  }
  hr = command->Invoke(array, nullptr);
  command->Release();
  array->Release();
  if (FAILED(hr)) {
    std::wcerr << L"Invoke failed: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 7;
  }
  std::vector<std::wstring> actual;
  std::string raw;
  std::string error;
  if (!ReadDumpJson(dumpFile, &actual, &raw, &error)) {
    std::wcerr << L"dump error: " << ToWide(error) << L"\n";
    CoUninitialize();
    return 8;
  }
  std::cout << "dump=" << raw << "\n";
  std::wstring detail;
  const bool ok = ComparePathLists(expected, actual, &detail);
  std::cout << "expected=" << expected.size() << " found=" << actual.size() << "\n";
  if (!ok) {
    std::cerr << "SHELL_EXT_TEST_MISMATCH: " << ToUtf8(detail) << "\n";
    CoUninitialize();
    return 9;
  }
  std::cout << "SHELL_EXT_TEST_OK\n";
  CoUninitialize();
  return 0;
}

int RunBackgroundMode(const std::wstring& dumpFile, const std::wstring& folder) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
    return 3;
  }
  ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", dumpFile);
  DeleteFileW(dumpFile.c_str());
  EmptyShellItemArray* empty = new EmptyShellItemArray();
  MockView* view = new MockView(folder);
  MockSite* site = new MockSite(view, true);
  IExplorerCommand* command = nullptr;
  HRESULT hr = CreateRegisteredCommand(&command);
  if (FAILED(hr) || command == nullptr) {
    std::wcerr << L"CoCreateInstance failed: 0x" << std::hex << hr << L"\n";
    site->Release();
    view->Release();
    empty->Release();
    CoUninitialize();
    return 6;
  }
  hr = InvokeCommand(command, empty, AsSiteUnknown(site));
  command->Release();
  site->Release();
  view->Release();
  empty->Release();
  if (FAILED(hr)) {
    std::wcerr << L"Invoke failed: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 7;
  }
  std::vector<std::wstring> actual;
  std::string raw;
  std::string error;
  if (!ReadDumpJson(dumpFile, &actual, &raw, &error)) {
    std::wcerr << L"dump error: " << ToWide(error) << L"\n";
    CoUninitialize();
    return 8;
  }
  std::wstring detail;
  const bool ok = ComparePathLists({folder}, actual, &detail);
  std::cout << "dump=" << raw << "\n";
  if (!ok) {
    std::cerr << "SHELL_EXT_BACKGROUND_MISMATCH: " << ToUtf8(detail) << "\n";
    CoUninitialize();
    return 9;
  }
  std::cout << "SHELL_EXT_BACKGROUND_OK\n";
  CoUninitialize();
  return 0;
}

int RunNoSiteMode(const std::wstring& dumpFile) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
    return 3;
  }
  ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", dumpFile);
  DeleteFileW(dumpFile.c_str());
  IExplorerCommand* command = nullptr;
  HRESULT hr = CreateRegisteredCommand(&command);
  if (FAILED(hr) || command == nullptr) {
    std::wcerr << L"CoCreateInstance failed: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 6;
  }
  hr = command->Invoke(nullptr, nullptr);
  command->Release();
  if (FAILED(hr)) {
    std::wcerr << L"Invoke failed: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 7;
  }
  std::vector<std::wstring> actual;
  std::string raw;
  std::string error;
  if (!ReadDumpJson(dumpFile, &actual, &raw, &error)) {
    std::wcerr << L"dump error: " << ToWide(error) << L"\n";
    CoUninitialize();
    return 8;
  }
  std::cout << "dump=" << raw << "\n";
  if (!actual.empty()) {
    std::cerr << "SHELL_EXT_NO_SITE_MISMATCH: expected []\n";
    CoUninitialize();
    return 9;
  }
  std::cout << "SHELL_EXT_NO_SITE_OK\n";
  CoUninitialize();
  return 0;
}

int RunLaunchMode(int firstPathArg, int argc, wchar_t** argv, bool expectFailure) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
    return 3;
  }
  std::vector<std::wstring> paths;
  for (int index = firstPathArg; index < argc; ++index) {
    paths.emplace_back(argv[index]);
  }
  ScopedEnv dumpEnv(L"RENAMEHUB_SHELL_DUMP", L"");
  if (expectFailure) {
    const std::wstring tempBase = GetEnvString(L"TEMP");
    ScopedEnv appEnv(L"RENAMEHUB_APP_PATH",
                     JoinPath(tempBase.empty() ? L"C:\\Windows\\Temp" : tempBase,
                              L"renamehub-shell-missing-app.exe"));
    ScopedEnv noBrowserEnv(L"RENAMEHUB_SHELL_NO_BROWSER", L"1");
  }
  IShellItemArray* array = nullptr;
  HRESULT hr = CreateItemsFromPaths(paths, &array);
  if (FAILED(hr) || array == nullptr) {
    std::wcerr << L"could not build IShellItemArray: 0x" << std::hex << hr << L"\n";
    CoUninitialize();
    return 5;
  }
  IExplorerCommand* command = nullptr;
  hr = CreateRegisteredCommand(&command);
  if (FAILED(hr) || command == nullptr) {
    std::wcerr << L"CoCreateInstance failed: 0x" << std::hex << hr << L"\n";
    array->Release();
    CoUninitialize();
    return 6;
  }
  hr = command->Invoke(array, nullptr);
  command->Release();
  array->Release();
  if (expectFailure) {
    if (SUCCEEDED(hr)) {
      std::cerr << "SHELL_EXT_LAUNCH_FAIL_MISMATCH: Invoke unexpectedly succeeded\n";
      CoUninitialize();
      return 7;
    }
    std::cout << "SHELL_EXT_LAUNCH_FAIL_OK\n";
  } else {
    if (FAILED(hr)) {
      std::wcerr << L"Invoke failed: 0x" << std::hex << hr << L"\n";
      CoUninitialize();
      return 7;
    }
    std::cout << "SHELL_EXT_LAUNCH_OK\n";
  }
  CoUninitialize();
  return 0;
}

// Child process mode used by the launch hand-off test: the handler starts this
// executable with --selection-file=<path>; record the file content and clean up.
int RunSelectionSink(const std::wstring& selectionPath) {
  const std::wstring sentinel = GetEnvString(L"RENAMEHUB_TEST_SENTINEL");
  std::string content;
  if (!ReadFileBytes(selectionPath, &content)) {
    return 2;
  }
  if (!sentinel.empty()) {
    WriteFileBytes(sentinel, content);
  }
  DeleteFileW(selectionPath.c_str());
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  // Launch hand-off child: rh_shell_ext_test.exe --selection-file=<path>
  if (argc == 2 && wcsncmp(argv[1], L"--selection-file=", 17) == 0) {
    return RunSelectionSink(std::wstring(argv[1] + 17));
  }

  if (argc >= 2) {
    const std::wstring mode = argv[1];
    if (mode == L"--suite") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --suite <dll> [--keep]\n";
        return 2;
      }
      SuiteOptions options;
      options.dllPath = argv[2];
      for (int index = 3; index < argc; ++index) {
        if (std::wstring(argv[index]) == L"--keep") {
          options.keep = true;
        } else if (std::wstring(argv[index]) == L"--temp-root" && index + 1 < argc) {
          options.tempRoot = argv[++index];
        }
      }
      return RunSuite(options);
    }
    if (mode == L"--lifecycle") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --lifecycle <dll>\n";
        return 2;
      }
      const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
      if (FAILED(init)) {
        std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
        return 3;
      }
      std::wstring error;
      const bool ok = RunLifecycle(argv[2], 4, 32, &error);
      CoUninitialize();
      if (!ok) {
        std::wcerr << L"lifecycle failed: " << error << L"\n";
        return 1;
      }
      std::wcout << L"SHELL_EXT_LIFECYCLE_OK rounds=4 iterations=32\n";
      return 0;
    }
    if (mode == L"--register" || mode == L"--unregister") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --register|--unregister <dll>\n";
        return 2;
      }
      HMODULE module = LoadLibraryW(argv[2]);
      if (module == nullptr) {
        std::wcerr << L"LoadLibrary failed: " << GetLastError() << L"\n";
        return 1;
      }
      using Entry = HRESULT(__stdcall*)();
      const char* name = mode == L"--register" ? "DllRegisterServer" : "DllUnregisterServer";
      auto entry = reinterpret_cast<Entry>(GetProcAddress(module, name));
      if (entry == nullptr) {
        std::wcerr << L"GetProcAddress failed for " << name << L"\n";
        FreeLibrary(module);
        return 2;
      }
      const HRESULT result = entry();
      std::wcout << L"hr=0x" << std::hex << static_cast<unsigned long>(result) << L"\n";
      FreeLibrary(module);
      return SUCCEEDED(result) ? 0 : 3;
    }
    if (mode == L"--dump") {
      if (argc < 4) {
        std::wcerr << L"usage: rh_shell_ext_test --dump <dump-file> <path> [path...]\n";
        return 2;
      }
      return RunDumpMode(argv[2], 3, argc, argv);
    }
    if (mode == L"--background") {
      if (argc < 4) {
        std::wcerr << L"usage: rh_shell_ext_test --background <dump-file> <folder>\n";
        return 2;
      }
      return RunBackgroundMode(argv[2], argv[3]);
    }
    if (mode == L"--no-site") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --no-site <dump-file>\n";
        return 2;
      }
      return RunNoSiteMode(argv[2]);
    }
    if (mode == L"--launch") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --launch <path> [path...]\n";
        return 2;
      }
      return RunLaunchMode(2, argc, argv, false);
    }
    if (mode == L"--launch-fail") {
      if (argc < 3) {
        std::wcerr << L"usage: rh_shell_ext_test --launch-fail <path> [path...]\n";
        return 2;
      }
      return RunLaunchMode(2, argc, argv, true);
    }
  }

  if (argc < 3) {
    std::wcerr << L"usage: rh_shell_ext_test <dump-file> <path> [path...]\n"
               << L"       rh_shell_ext_test --suite <dll> [--keep]\n"
               << L"       rh_shell_ext_test --lifecycle <dll>\n"
               << L"       rh_shell_ext_test --dump <dump-file> <path> [path...]\n"
               << L"       rh_shell_ext_test --background <dump-file> <folder>\n"
               << L"       rh_shell_ext_test --no-site <dump-file>\n"
               << L"       rh_shell_ext_test --launch <path> [path...]\n"
               << L"       rh_shell_ext_test --launch-fail <path> [path...]\n"
               << L"       rh_shell_ext_test --register|--unregister <dll>\n";
    return 2;
  }
  return RunDumpMode(argv[1], 2, argc, argv);
}
