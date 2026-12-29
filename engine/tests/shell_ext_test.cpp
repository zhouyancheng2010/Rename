// Verification harness for the RenameHub Explorer context menu handler.
//
// Creates the registered COM handler, builds an IShellItemArray from the given
// file paths, invokes it with RENAMEHUB_SHELL_DUMP set, and prints the paths
// the handler forwarded. Exit code 0 when every argument round-trips.

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

const CLSID kShellExtClsid = {0x6f1d2a3b, 0x4c5e, 0x4a7b,
                              {0x9d, 0x8c, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};

std::wstring ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0);
  std::wstring result(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      result.data(), size);
  return result;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc >= 3 && (std::wstring(argv[1]) == L"--register" ||
                    std::wstring(argv[1]) == L"--unregister")) {
    const bool registering = std::wstring(argv[1]) == L"--register";
    HMODULE module = LoadLibraryW(argv[2]);
    if (module == nullptr) {
      std::wcerr << L"LoadLibrary failed: " << GetLastError() << L"\n";
      return 1;
    }
    using Entry = HRESULT(__stdcall*)();
    const char* name = registering ? "DllRegisterServer" : "DllUnregisterServer";
    auto entry = reinterpret_cast<Entry>(GetProcAddress(module, name));
    if (entry == nullptr) {
      std::wcerr << L"GetProcAddress failed for " << name << L"\n";
      FreeLibrary(module);
      return 2;
    }
    const HRESULT result = entry();
    std::wcout << L"hr=0x" << std::hex << static_cast<unsigned long>(result)
               << L"\n";
    FreeLibrary(module);
    return SUCCEEDED(result) ? 0 : 3;
  }

  bool launchMode = false;
  int firstPathArg = 2;
  if (argc >= 2 && std::wstring(argv[1]) == L"--launch") {
    launchMode = true;
    firstPathArg = 2;
  }

  if (argc < 3) {
    std::wcerr << L"usage: rh_shell_ext_test <dump-file> <path> [path...]\n";
    return 2;
  }
  const std::wstring dumpFile = launchMode ? std::wstring() : std::wstring(argv[1]);
  if (launchMode) {
    SetEnvironmentVariableW(L"RENAMEHUB_SHELL_DUMP", nullptr);
  } else {
    SetEnvironmentVariableW(L"RENAMEHUB_SHELL_DUMP", dumpFile.c_str());
  }

  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init)) {
    std::wcerr << L"CoInitializeEx failed: 0x" << std::hex << init << L"\n";
    return 3;
  }

  std::vector<PCIDLIST_ABSOLUTE> pidls;
  for (int index = firstPathArg; index < argc; ++index) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    const HRESULT hr =
        SHParseDisplayName(argv[index], nullptr, &pidl, 0, nullptr);
    if (FAILED(hr) || pidl == nullptr) {
      std::wcerr << L"SHParseDisplayName failed for " << argv[index] << L": 0x"
                 << std::hex << hr << L"\n";
      return 4;
    }
    pidls.push_back(pidl);
  }

  IShellItemArray* array = nullptr;
  HRESULT hr = SHCreateShellItemArrayFromIDLists(
      static_cast<UINT>(pidls.size()), pidls.data(), &array);
  for (PCIDLIST_ABSOLUTE pidl : pidls) {
    CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(pidl));
  }
  if (FAILED(hr) || array == nullptr) {
    std::wcerr << L"SHCreateShellItemArrayFromIDLists failed: 0x" << std::hex
               << hr << L"\n";
    return 5;
  }

  IExplorerCommand* command = nullptr;
  hr = CoCreateInstance(kShellExtClsid, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&command));
  if (FAILED(hr) || command == nullptr) {
    std::wcerr << L"CoCreateInstance failed: 0x" << std::hex << hr
               << L" (is the shell extension registered?)\n";
    array->Release();
    return 6;
  }

  LPWSTR title = nullptr;
  if (SUCCEEDED(command->GetTitle(array, &title)) && title != nullptr) {
    std::wcout << L"title=" << title << L"\n";
    CoTaskMemFree(title);
  }

  DeleteFileW(dumpFile.c_str());
  hr = command->Invoke(array, nullptr);
  command->Release();
  array->Release();
  if (FAILED(hr)) {
    std::wcerr << L"Invoke failed: 0x" << std::hex << hr << L"\n";
    return 7;
  }
  if (launchMode) {
    std::cout << "SHELL_EXT_LAUNCH_OK\n";
    CoUninitialize();
    return 0;
  }

  std::ifstream input(dumpFile, std::ios::binary);
  if (!input) {
    std::wcerr << L"dump file was not written: " << dumpFile << L"\n";
    return 8;
  }
  std::string content((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
  std::cout << "dump=" << content << "\n";

  int expected = argc - 2;
  int found = 0;
  for (int index = 2; index < argc; ++index) {
    std::string utf8;
    const std::wstring& wide = argv[index];
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                         static_cast<int>(wide.size()), nullptr, 0,
                                         nullptr, nullptr);
    utf8.resize(static_cast<std::size_t>(size));
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        utf8.data(), size, nullptr, nullptr);
    // The handler escapes backslashes for JSON; compare the escaped form.
    std::string escaped;
    for (const char character : utf8) {
      if (character == '\\' || character == '"') {
        escaped.push_back('\\');
      }
      escaped.push_back(character);
    }
    if (content.find(escaped) != std::string::npos) {
      ++found;
    }
  }
  std::cout << "expected=" << expected << " found=" << found << "\n";
  CoUninitialize();
  if (found != expected) {
    std::cerr << "SHELL_EXT_TEST_MISMATCH\n";
    return 9;
  }
  std::cout << "SHELL_EXT_TEST_OK\n";
  return 0;
}
