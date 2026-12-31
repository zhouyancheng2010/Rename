#include "renamehub/filesystem.hpp"

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <functional>
#include <iomanip>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#ifdef _MSC_VER
// ACL preservation uses the Win32 security APIs. rh_core is linked into several
// executables whose CMake targets do not list advapi32 explicitly, so request
// it from this translation unit instead of relying on CMake changes.
#pragma comment(lib, "advapi32.lib")
#endif

namespace rh {
namespace {

std::wstring Utf8ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
      nullptr, 0);
  if (size <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size);
  return result;
}

std::string WideToUtf8(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(
      CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
      nullptr, 0, nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size, nullptr,
                      nullptr);
  return result;
}

std::string LastErrorText(DWORD error) {
  wchar_t* buffer = nullptr;
  const DWORD length = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
  std::string message;
  if (length > 0 && buffer != nullptr) {
    message = WideToUtf8(std::wstring(buffer, length));
    while (!message.empty() &&
           (message.back() == '\r' || message.back() == '\n' ||
            message.back() == ' ')) {
      message.pop_back();
    }
    LocalFree(buffer);
  }
  if (message.empty()) {
    message = "Win32 error " + std::to_string(error);
  }
  return message;
}

std::uint64_t FileTimeToUInt64(const FILETIME& value) {
  return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) |
         static_cast<std::uint64_t>(value.dwLowDateTime);
}

std::string NormalizeAsciiUpper(std::string value) {
  for (char& ch : value) {
    if (ch >= 'a' && ch <= 'z') {
      ch = static_cast<char>(ch - 'a' + 'A');
    }
  }
  return value;
}

std::wstring ToWin32Path(const FsPath& path) {
  const std::wstring& raw = path.native();
  if (raw.empty()) {
    return raw;
  }
  if (raw.rfind(L"\\\\?\\", 0) == 0 || raw.rfind(L"\\\\.\\", 0) == 0) {
    return raw;
  }
  // Short paths keep their normal Win32 normalization (trailing dots/spaces,
  // forward slashes, "." / ".."). Only switch to the extended form when the
  // path can cross MAX_PATH, or when it is already long enough to need it.
  if (raw.size() < 248) {
    return raw;
  }
  const DWORD needed = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
  if (needed == 0) {
    return raw;
  }
  std::wstring full(needed, L'\0');
  const DWORD written =
      GetFullPathNameW(raw.c_str(), needed, full.data(), nullptr);
  if (written == 0 || written >= needed) {
    return raw;
  }
  full.resize(written);
  for (wchar_t& ch : full) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  if (full.rfind(L"\\\\", 0) == 0) {
    return L"\\\\?\\UNC\\" + full.substr(2);
  }
  if (full.size() >= 2 && full[1] == L':') {
    return L"\\\\?\\" + full;
  }
  return raw;
}

std::wstring ExtendWidePath(const std::wstring& path) {
  if (path.empty()) {
    return path;
  }
  if (path.rfind(L"\\\\?\\", 0) == 0 || path.rfind(L"\\\\.\\", 0) == 0) {
    return path;
  }
  if (path.size() < 248) {
    return path;
  }
  const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (needed == 0) {
    return path;
  }
  std::wstring full(needed, L'\0');
  const DWORD written =
      GetFullPathNameW(path.c_str(), needed, full.data(), nullptr);
  if (written == 0 || written >= needed) {
    return path;
  }
  full.resize(written);
  for (wchar_t& ch : full) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  if (full.rfind(L"\\\\", 0) == 0) {
    return L"\\\\?\\UNC\\" + full.substr(2);
  }
  if (full.size() >= 2 && full[1] == L':') {
    return L"\\\\?\\" + full;
  }
  return path;
}

std::string MapWin32ErrorCode(DWORD error, const char* fallback) {
  switch (error) {
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
      return "target_exists";
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
      return "source_not_found";
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
      return "access_denied";
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_USER_MAPPED_FILE:
      return "file_in_use";
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
      return "disk_full";
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
      return "invalid_path";
    case ERROR_FILENAME_EXCED_RANGE:
      return "path_too_long";
    default:
      return fallback;
  }
}

bool SameVolumeSerial(const FsPath& left, const FsPath& right) {
  const auto leftIdentity = GetFileIdentity(left);
  const auto rightIdentity = GetFileIdentity(right);
  return leftIdentity.has_value() && rightIdentity.has_value() &&
         leftIdentity->volume_serial == rightIdentity->volume_serial;
}

}  // namespace

std::string PathToUtf8(const FsPath& path) {
  const auto value = path.u8string();
  return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

FsPath Utf8ToPath(const std::string& path) {
  return FsPath(Utf8ToWide(path));
}

std::string GetEnvUtf8(const char* name) {
  const std::wstring wideName = Utf8ToWide(name == nullptr ? "" : name);
  if (wideName.empty()) {
    return {};
  }
  std::wstring buffer(32767, L'\0');
  const DWORD length =
      GetEnvironmentVariableW(wideName.c_str(), buffer.data(),
                              static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  buffer.resize(length);
  return WideToUtf8(buffer);
}

std::string GetDefaultDataDirectory() {
  const std::string localAppData = GetEnvUtf8("LOCALAPPDATA");
  FsPath base;
  if (!localAppData.empty()) {
    base = Utf8ToPath(localAppData);
  } else {
    base = Utf8ToPath(GetExecutableDirectory());
  }
  return PathToUtf8(base / L"RenameHub" / L"data");
}

std::string GetExecutableDirectory() {
  std::wstring buffer(32768, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                          static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return {};
  }
  buffer.resize(length);
  return PathToUtf8(FsPath(buffer).parent_path());
}

bool PathExists(const FsPath& path) {
  if (path.empty()) {
    return false;
  }
  return GetFileAttributesW(ToWin32Path(path).c_str()) !=
         INVALID_FILE_ATTRIBUTES;
}

bool IsDirectory(const FsPath& path) {
  const DWORD attributes = GetFileAttributesW(ToWin32Path(path).c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsRegularFile(const FsPath& path) {
  const DWORD attributes = GetFileAttributesW(ToWin32Path(path).c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool IsAbsoluteUtf8(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  return Utf8ToPath(path).is_absolute();
}

bool IsReparsePoint(const FsPath& path) {
  if (path.empty()) {
    return false;
  }
  const DWORD attributes = GetFileAttributesW(ToWin32Path(path).c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

FsPath ToExtendedPath(const FsPath& path) {
  return FsPath(ExtendWidePath(path.native()));
}

bool IsSameFile(const FsPath& left, const FsPath& right) {
  if (left.empty() || right.empty()) {
    return false;
  }
  const auto leftIdentity = GetFileIdentity(left);
  const auto rightIdentity = GetFileIdentity(right);
  return leftIdentity.has_value() && rightIdentity.has_value() &&
         SameIdentity(*leftIdentity, *rightIdentity);
}

bool IsSameFile(const std::string& left_utf8, const std::string& right_utf8) {
  return IsSameFile(Utf8ToPath(left_utf8), Utf8ToPath(right_utf8));
}

bool SameVolume(const FsPath& left, const FsPath& right) {
  return SameVolumeSerial(left, right);
}

std::optional<std::string> GetFinalPathUtf8(const FsPath& path) {
  if (path.empty()) {
    return std::nullopt;
  }
  const std::wstring extended = ToWin32Path(path);
  HANDLE handle = CreateFileW(
      extended.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  std::wstring buffer(32768, L'\0');
  DWORD length = GetFinalPathNameByHandleW(
      handle, buffer.data(), static_cast<DWORD>(buffer.size()),
      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (length == 0) {
    CloseHandle(handle);
    return std::nullopt;
  }
  if (length >= buffer.size()) {
    buffer.resize(length + 1, L'\0');
    length = GetFinalPathNameByHandleW(
        handle, buffer.data(), static_cast<DWORD>(buffer.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  }
  CloseHandle(handle);
  if (length == 0 || length >= buffer.size()) {
    return std::nullopt;
  }
  buffer.resize(length);
  if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    buffer = L"\\\\" + buffer.substr(8);
  } else if (buffer.rfind(L"\\\\?\\", 0) == 0) {
    buffer = buffer.substr(4);
  }
  return WideToUtf8(buffer);
}

std::string FoldCaseKey(const std::string& value) {
  if (value.empty()) {
    return value;
  }
  const std::wstring wide = Utf8ToWide(value);
  if (wide.empty()) {
    return NormalizeAsciiUpper(value);
  }
  const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                                   wide.data(), static_cast<int>(wide.size()),
                                   nullptr, 0, nullptr, nullptr, 0);
  if (needed <= 0) {
    return NormalizeAsciiUpper(value);
  }
  std::wstring folded(static_cast<std::size_t>(needed), L'\0');
  const int written = LCMapStringEx(
      LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, wide.data(),
      static_cast<int>(wide.size()), folded.data(), needed, nullptr, nullptr,
      0);
  if (written <= 0) {
    return NormalizeAsciiUpper(value);
  }
  folded.resize(static_cast<std::size_t>(written));
  const std::string result = WideToUtf8(folded);
  return result.empty() ? NormalizeAsciiUpper(value) : result;
}

bool ValidatePathLengthUtf8(const std::string& path, std::string& reason) {
  reason.clear();
  if (path.empty()) {
    return true;
  }
  const std::wstring wide = Utf8ToWide(path);
  if (wide.empty()) {
    reason = "invalid_utf8";
    return false;
  }
  for (const wchar_t ch : wide) {
    if (ch == L'\0') {
      reason = "path_contains_nul";
      return false;
    }
  }
  // Account for the \\?\ prefix (4 units) or \\?\UNC\ prefix (8 units) that
  // ToWin32Path adds for long paths.
  std::size_t extra = 0;
  if (wide.rfind(L"\\\\?\\", 0) != 0 && wide.rfind(L"\\\\.\\", 0) != 0) {
    if (wide.rfind(L"\\\\", 0) == 0) {
      extra = 6;
    } else if (wide.size() >= 2 && wide[1] == L':') {
      extra = 4;
    }
  }
  if (wide.size() + extra > kMaxWindowsPathLength) {
    reason = "path_too_long";
    return false;
  }
  return true;
}

std::optional<FileIdentity> GetFileIdentity(const FsPath& path) {
  if (path.empty()) {
    return std::nullopt;
  }
  // OPEN_REPARSE_POINT snapshots the directory entry itself (the link for a
  // symlink/junction) instead of silently following it to another object.
  const std::wstring extended = ToWin32Path(path);
  HANDLE handle = CreateFileW(
      extended.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  BY_HANDLE_FILE_INFORMATION information{};
  const BOOL ok = GetFileInformationByHandle(handle, &information);
  CloseHandle(handle);
  if (!ok) {
    return std::nullopt;
  }
  FileIdentity identity;
  identity.valid = true;
  identity.size = (static_cast<std::uint64_t>(information.nFileSizeHigh) << 32) |
                  information.nFileSizeLow;
  identity.last_write_filetime =
      static_cast<std::int64_t>(FileTimeToUInt64(information.ftLastWriteTime));
  identity.volume_serial = information.dwVolumeSerialNumber;
  identity.file_index =
      (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) |
      information.nFileIndexLow;
  identity.attributes = information.dwFileAttributes;
  return identity;
}

bool SameIdentity(const FileIdentity& left, const FileIdentity& right) {
  return left.valid && right.valid && left.size == right.size &&
         left.last_write_filetime == right.last_write_filetime &&
         left.volume_serial == right.volume_serial &&
         left.file_index == right.file_index;
}

bool RenameNoReplace(const FsPath& source, const FsPath& target,
                     std::string& code, std::string& message) {
  code.clear();
  message.clear();
  if (source.empty() || target.empty()) {
    code = "invalid_path";
    message = "source and target paths are required";
    return false;
  }
  const std::wstring sourceExtended = ToWin32Path(source);
  const std::wstring targetExtended = ToWin32Path(target);
  if (!MoveFileExW(sourceExtended.c_str(), targetExtended.c_str(), 0)) {
    const DWORD error = GetLastError();
    code = MapWin32ErrorCode(error, "rename_failed");
    message = LastErrorText(error);
    return false;
  }
  return true;
}

namespace {

std::wstring SearchPattern(const std::wstring& directory) {
  if (directory.empty()) {
    return L"*";
  }
  if (directory.back() == L'\\' || directory.back() == L'/') {
    return directory + L"*";
  }
  return directory + L"\\*";
}

bool IsUnsupportedSecurityError(DWORD error) {
  return error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION ||
         error == ERROR_CALL_NOT_IMPLEMENTED;
}

void AddTransferWarning(TransferReport* report, const std::string& warning) {
  if (report != nullptr) {
    report->warnings.push_back(warning);
  }
}

// Copies the source DACL (and owner/group when permitted) onto the target.
// Volumes without ACL support degrade with a warning; on ACL-capable volumes a
// failure to apply the DACL is reported as a hard failure so a copy never
// silently weakens security.
bool CopySecurityDescriptor(const std::wstring& source,
                            const std::wstring& target,
                            TransferReport* report, std::string& code,
                            std::string& message) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PSID owner = nullptr;
  PSID group = nullptr;
  PACL dacl = nullptr;
  const DWORD readResult = GetNamedSecurityInfoW(
      source.c_str(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
          DACL_SECURITY_INFORMATION,
      &owner, &group, &dacl, nullptr, &descriptor);
  if (readResult != ERROR_SUCCESS) {
    if (IsUnsupportedSecurityError(readResult)) {
      if (report != nullptr) {
        report->acl_supported = false;
        report->acl_preserved = true;
      }
      AddTransferWarning(report,
                         "source volume does not support ACLs; ACL preservation "
                         "was skipped");
      return true;
    }
    if (report != nullptr) {
      report->acl_preserved = false;
    }
    AddTransferWarning(report,
                       "could not read the source ACL (" +
                           LastErrorText(readResult) +
                           "); the copy was made without ACL preservation");
    return true;
  }
  DWORD setResult = SetNamedSecurityInfoW(
      const_cast<LPWSTR>(target.c_str()), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
          DACL_SECURITY_INFORMATION,
      owner, group, dacl, nullptr);
  bool ownerPreserved = setResult == ERROR_SUCCESS;
  if (!ownerPreserved) {
    // Changing the owner may require privileges the caller does not hold; the
    // DACL is the security-relevant part, so retry with the DACL alone.
    setResult = SetNamedSecurityInfoW(
        const_cast<LPWSTR>(target.c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
  }
  if (descriptor != nullptr) {
    LocalFree(descriptor);
  }
  if (setResult != ERROR_SUCCESS) {
    if (IsUnsupportedSecurityError(setResult)) {
      if (report != nullptr) {
        report->acl_supported = false;
        report->acl_preserved = true;
      }
      AddTransferWarning(report,
                         "target volume does not support ACLs; ACL preservation "
                         "was skipped");
      return true;
    }
    if (report != nullptr) {
      report->acl_preserved = false;
    }
    code = "acl_preserve_failed";
    message = "could not apply the source ACL to the copy: " +
              LastErrorText(setResult);
    return false;
  }
  if (!ownerPreserved) {
    AddTransferWarning(report,
                       "owner/group could not be preserved; the DACL was copied");
  }
  return true;
}

bool ListNamedStreams(const std::wstring& path,
                      std::vector<std::wstring>& streams, DWORD& error) {
  streams.clear();
  error = ERROR_SUCCESS;
  WIN32_FIND_STREAM_DATA data{};
  HANDLE find = FindFirstStreamW(path.c_str(), FindStreamInfoStandard, &data, 0);
  if (find == INVALID_HANDLE_VALUE) {
    error = GetLastError();
    if (error == ERROR_HANDLE_EOF || error == ERROR_FILE_NOT_FOUND) {
      error = ERROR_SUCCESS;
      return true;
    }
    return false;
  }
  do {
    if (data.cStreamName != nullptr &&
        wcscmp(data.cStreamName, L"::$DATA") != 0) {
      streams.emplace_back(data.cStreamName);
    }
  } while (FindNextStreamW(find, &data));
  error = GetLastError();
  if (error == ERROR_HANDLE_EOF) {
    error = ERROR_SUCCESS;
  }
  FindClose(find);
  return error == ERROR_SUCCESS;
}

bool CopyOneStream(const std::wstring& sourcePath,
                   const std::wstring& targetPath,
                   const std::wstring& streamName) {
  const std::wstring source = sourcePath + L":" + streamName;
  const std::wstring target = targetPath + L":" + streamName;
  HANDLE input = CreateFileW(
      source.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, 0, nullptr);
  if (input == INVALID_HANDLE_VALUE) {
    return false;
  }
  HANDLE output = CreateFileW(
      target.c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      CREATE_ALWAYS, 0, nullptr);
  if (output == INVALID_HANDLE_VALUE) {
    CloseHandle(input);
    return false;
  }
  std::vector<unsigned char> buffer(64 * 1024);
  bool ok = true;
  for (;;) {
    DWORD read = 0;
    if (!ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()),
                  &read, nullptr)) {
      ok = false;
      break;
    }
    if (read == 0) {
      break;
    }
    DWORD written = 0;
    if (!WriteFile(output, buffer.data(), read, &written, nullptr) ||
        written != read) {
      ok = false;
      break;
    }
  }
  CloseHandle(output);
  CloseHandle(input);
  if (!ok) {
    DeleteFileW(target.c_str());
  }
  return ok;
}

// CopyFileW already duplicates alternate data streams on NTFS; this verifies
// the named streams survived and fills any gap manually. Losing a named stream
// is treated as a hard failure so data is never silently dropped.
bool CopyAlternateStreams(const std::wstring& source,
                          const std::wstring& target,
                          TransferReport* report, std::string& code,
                          std::string& message) {
  std::vector<std::wstring> sourceStreams;
  DWORD error = ERROR_SUCCESS;
  if (!ListNamedStreams(source, sourceStreams, error)) {
    if (IsUnsupportedSecurityError(error)) {
      if (report != nullptr) {
        report->ads_supported = false;
      }
      AddTransferWarning(report,
                         "alternate data streams are not supported on the "
                         "source volume; ADS preservation was skipped");
      return true;
    }
    if (report != nullptr) {
      report->ads_supported = false;
    }
    AddTransferWarning(report,
                       "could not enumerate source alternate data streams (" +
                           LastErrorText(error) +
                           "); ADS preservation could not be verified");
    return true;
  }
  if (sourceStreams.empty()) {
    return true;
  }
  std::vector<std::wstring> targetStreams;
  DWORD targetError = ERROR_SUCCESS;
  if (!ListNamedStreams(target, targetStreams, targetError)) {
    if (report != nullptr) {
      report->ads_preserved = false;
    }
    code = "ads_copy_failed";
    message = "target volume cannot store alternate data streams: " +
              LastErrorText(targetError);
    return false;
  }
  for (const std::wstring& stream : sourceStreams) {
    bool present = false;
    for (const std::wstring& candidate : targetStreams) {
      if (_wcsicmp(candidate.c_str(), stream.c_str()) == 0) {
        present = true;
        break;
      }
    }
    if (present) {
      continue;
    }
    if (!CopyOneStream(source, target, stream)) {
      if (report != nullptr) {
        report->ads_preserved = false;
      }
      code = "ads_copy_failed";
      message = "could not copy alternate data stream " +
                WideToUtf8(stream);
      return false;
    }
  }
  return true;
}

bool CopyFileNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report, bool& targetCreated) {
  targetCreated = false;
  const std::wstring sourceExtended = ToWin32Path(source);
  const std::wstring targetExtended = ToWin32Path(target);
  if (!CopyFileW(sourceExtended.c_str(), targetExtended.c_str(), TRUE)) {
    const DWORD error = GetLastError();
    code = MapWin32ErrorCode(error, "copy_failed");
    message = LastErrorText(error);
    return false;
  }
  targetCreated = true;
  if (!CopySecurityDescriptor(sourceExtended, targetExtended, report, code,
                              message)) {
    return false;
  }
  if (!CopyAlternateStreams(sourceExtended, targetExtended, report, code,
                            message)) {
    return false;
  }
  return true;
}

bool CopyDirectoryMetadata(const std::wstring& source,
                           const std::wstring& target,
                           TransferReport* report, std::string& code,
                           std::string& message) {
  if (!CopySecurityDescriptor(source, target, report, code, message)) {
    return false;
  }
  WIN32_FILE_ATTRIBUTE_DATA sourceData{};
  if (GetFileAttributesExW(source.c_str(), GetFileExInfoStandard,
                           &sourceData)) {
    HANDLE targetHandle = CreateFileW(
        target.c_str(), FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (targetHandle != INVALID_HANDLE_VALUE) {
      // Preserve the folder's timestamps so a copied folder stays recognisable
      // (and undo can verify it was not modified afterwards).
      if (!SetFileTime(targetHandle, &sourceData.ftCreationTime,
                       nullptr, &sourceData.ftLastWriteTime)) {
        AddTransferWarning(report,
                           "could not preserve directory timestamps on " +
                               WideToUtf8(target));
      }
      CloseHandle(targetHandle);
    }
    const DWORD attributes = sourceData.dwFileAttributes;
    const DWORD preserved =
        attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                      FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
                      FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
    if (!SetFileAttributesW(target.c_str(), preserved)) {
      AddTransferWarning(report,
                         "could not preserve directory attributes on " +
                             WideToUtf8(target));
    }
  }
  return true;
}

bool CopyTreeNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report, bool& targetCreated) {
  targetCreated = false;
  if (PathExists(target)) {
    code = "target_exists";
    message = "target already exists";
    return false;
  }
  const std::wstring sourceExtended = ToWin32Path(source);
  const std::wstring targetExtended = ToWin32Path(target);
  if (!CreateDirectoryW(targetExtended.c_str(), nullptr)) {
    const DWORD error = GetLastError();
    code = error == ERROR_ALREADY_EXISTS
               ? "target_exists"
               : MapWin32ErrorCode(error, "copy_failed");
    message = LastErrorText(error);
    return false;
  }
  targetCreated = true;
  WIN32_FIND_DATAW data{};
  HANDLE find =
      FindFirstFileW(SearchPattern(sourceExtended).c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_NO_MORE_FILES) {
      code = MapWin32ErrorCode(error, "copy_failed");
      message = LastErrorText(error);
      return false;
    }
  } else {
    bool more = true;
    while (more) {
      const std::wstring name(data.cFileName);
      if (name != L"." && name != L"..") {
        const FsPath childSource = source / name;
        const FsPath childTarget = target / name;
        const DWORD attributes =
            GetFileAttributesW(ToWin32Path(childSource).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
          code = "copy_failed";
          message = "could not inspect " + PathToUtf8(childSource) + ": " +
                    LastErrorText(GetLastError());
          FindClose(find);
          return false;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
          code = "reparse_point_unsupported";
          message =
              "symbolic links and junctions are not copied: " +
              PathToUtf8(childSource);
          FindClose(find);
          return false;
        }
        bool childCreated = false;
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
          if (!CopyTreeNoReplace(childSource, childTarget, code, message,
                                 report, childCreated)) {
            FindClose(find);
            return false;
          }
        } else {
          if (!CopyFileNoReplace(childSource, childTarget, code, message,
                                 report, childCreated)) {
            FindClose(find);
            return false;
          }
        }
      }
      more = FindNextFileW(find, &data) != FALSE;
    }
    const DWORD error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES && error != ERROR_SUCCESS) {
      code = "copy_failed";
      message = LastErrorText(error);
      return false;
    }
  }
  return CopyDirectoryMetadata(sourceExtended, targetExtended, report, code,
                               message);
}

}  // namespace

bool CopyPathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report) {
  code.clear();
  message.clear();
  if (report != nullptr) {
    *report = TransferReport{};
  }
  if (source.empty() || target.empty()) {
    code = "invalid_path";
    message = "source and target paths are required";
    return false;
  }
  if (!PathExists(source)) {
    code = "source_not_found";
    message = "source no longer exists";
    return false;
  }
  if (PathExists(target)) {
    code = "target_exists";
    message = "target already exists";
    return false;
  }
  if (IsReparsePoint(source)) {
    code = "reparse_point_unsupported";
    message =
        "symbolic links and junctions cannot be copied; only the link itself "
        "can be renamed or moved on the same volume";
    return false;
  }
  bool targetCreated = false;
  bool ok = false;
  if (IsDirectory(source)) {
    ok = CopyTreeNoReplace(source, target, code, message, report,
                           targetCreated);
  } else {
    ok = CopyFileNoReplace(source, target, code, message, report,
                           targetCreated);
  }
  if (ok) {
    return true;
  }
  // Clean up a partially written target so a failed copy leaves no debris.
  // A pre-existing target (targetCreated == false) is never removed.
  if (targetCreated) {
    std::string cleanupCode;
    std::string cleanupMessage;
    if (!RemovePath(target, cleanupCode, cleanupMessage)) {
      message += "; could not remove partial target: " + cleanupMessage;
    }
  }
  return false;
}

bool MovePathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report) {
  code.clear();
  message.clear();
  if (report != nullptr) {
    *report = TransferReport{};
  }
  if (source.empty() || target.empty()) {
    code = "invalid_path";
    message = "source and target paths are required";
    return false;
  }
  if (!PathExists(source)) {
    code = "source_not_found";
    message = "source no longer exists";
    return false;
  }
  if (PathExists(target)) {
    code = "target_exists";
    message = "target already exists";
    return false;
  }
  const std::wstring sourceExtended = ToWin32Path(source);
  const std::wstring targetExtended = ToWin32Path(target);
  if (MoveFileExW(sourceExtended.c_str(), targetExtended.c_str(), 0)) {
    // Same-volume rename: ACLs, ADS, attributes and timestamps move with the
    // directory entry natively.
    return true;
  }
  const DWORD error = GetLastError();
  if (error != ERROR_NOT_SAME_DEVICE && error != ERROR_NOT_SUPPORTED) {
    code = MapWin32ErrorCode(error, "move_failed");
    message = LastErrorText(error);
    return false;
  }
  if (IsReparsePoint(source)) {
    code = "reparse_point_unsupported";
    message =
        "symbolic links and junctions cannot be moved across volumes; only "
        "the link itself can be renamed on the same volume";
    return false;
  }
  // OPS-003: verify the source can actually be deleted before copying it.
  // Otherwise a locked or delete-denied source would be copied and then fail
  // to be removed; the copy would inherit the same deny ACE and rollback
  // could fail too, leaving debris. Failing before the copy keeps the
  // operation clean and reports the real cause (file_in_use/access_denied).
  {
    HANDLE probe = CreateFileW(
        sourceExtended.c_str(), DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
      const DWORD probeError = GetLastError();
      code = MapWin32ErrorCode(probeError, "move_failed");
      message = LastErrorText(probeError);
      return false;
    }
    CloseHandle(probe);
  }
  // Cross-volume move: copy first, then remove the source only after the copy
  // succeeded, so an interrupted move never loses data.
  if (!CopyPathNoReplace(source, target, code, message, report)) {
    return false;
  }
  std::string removeCode;
  std::string removeMessage;
  if (!RemovePath(source, removeCode, removeMessage)) {
    // Roll back the copy so the operation remains all-or-nothing.
    std::string ignoredCode;
    std::string ignoredMessage;
    const bool rolledBack = RemovePath(target, ignoredCode, ignoredMessage);
    code = removeCode;
    message = "copied to target but could not remove source: " + removeMessage;
    if (!rolledBack) {
      message += "; could not roll back the copy: " + ignoredMessage;
    }
    return false;
  }
  return true;
}

namespace {

std::string MapRemoveError(DWORD error) {
  const std::string mapped = MapWin32ErrorCode(error, "remove_failed");
  if (mapped == "source_not_found") {
    return "not_found";
  }
  return mapped;
}

// Removes one entry without ever following a reparse point. Read-only
// attributes are cleared temporarily (and restored when deletion fails) so
// undo/rollback can remove copies of read-only files.
bool RemovePathInternal(const FsPath& path, std::string& code,
                        std::string& message) {
  const std::wstring extended = ToWin32Path(path);
  DWORD attributes = GetFileAttributesW(extended.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD error = GetLastError();
    code = MapRemoveError(error);
    message = LastErrorText(error);
    return false;
  }
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    // A symlink/junction is removed as a link only; its target is untouched.
    const BOOL ok = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                        ? RemoveDirectoryW(extended.c_str())
                        : DeleteFileW(extended.c_str());
    if (!ok) {
      const DWORD error = GetLastError();
      code = MapRemoveError(error);
      message = LastErrorText(error);
      return false;
    }
    return true;
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(SearchPattern(extended).c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
      bool more = true;
      while (more) {
        const std::wstring name(data.cFileName);
        if (name != L"." && name != L"..") {
          if (!RemovePathInternal(path / name, code, message)) {
            FindClose(find);
            return false;
          }
        }
        more = FindNextFileW(find, &data) != FALSE;
      }
      const DWORD error = GetLastError();
      FindClose(find);
      if (error != ERROR_NO_MORE_FILES && error != ERROR_SUCCESS) {
        code = "remove_failed";
        message = LastErrorText(error);
        return false;
      }
    } else {
      const DWORD error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND && error != ERROR_NO_MORE_FILES) {
        code = MapRemoveError(error);
        message = LastErrorText(error);
        return false;
      }
    }
    const bool wasReadOnly = (attributes & FILE_ATTRIBUTE_READONLY) != 0;
    if (wasReadOnly) {
      SetFileAttributesW(extended.c_str(),
                         attributes & ~FILE_ATTRIBUTE_READONLY);
    }
    if (!RemoveDirectoryW(extended.c_str())) {
      const DWORD error = GetLastError();
      if (wasReadOnly) {
        SetFileAttributesW(extended.c_str(), attributes);
      }
      code = MapRemoveError(error);
      message = LastErrorText(error);
      return false;
    }
    return true;
  }
  const bool wasReadOnly = (attributes & FILE_ATTRIBUTE_READONLY) != 0;
  if (wasReadOnly) {
    SetFileAttributesW(extended.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
  }
  if (!DeleteFileW(extended.c_str())) {
    const DWORD error = GetLastError();
    if (wasReadOnly) {
      SetFileAttributesW(extended.c_str(), attributes);
    }
    code = MapRemoveError(error);
    message = LastErrorText(error);
    return false;
  }
  return true;
}

}  // namespace

bool RemovePath(const FsPath& path, std::string& code, std::string& message) {
  code.clear();
  message.clear();
  if (path.empty() || !PathExists(path)) {
    code = "not_found";
    message = "path does not exist";
    return false;
  }
  return RemovePathInternal(path, code, message);
}

bool ValidateFileNameUtf8(const std::string& name, std::string& reason) {
  reason.clear();
  if (name.empty()) {
    reason = "empty_name";
    return false;
  }
  if (name == "." || name == "..") {
    reason = "reserved_name";
    return false;
  }
  const std::wstring wide = Utf8ToWide(name);
  if (wide.empty()) {
    reason = "invalid_utf8";
    return false;
  }
  if (wide.size() > 255) {
    reason = "name_too_long";
    return false;
  }
  if (wide.back() == L' ' || wide.back() == L'.') {
    reason = "trailing_space_or_dot";
    return false;
  }
  for (const wchar_t ch : wide) {
    if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
        ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
      reason = "illegal_character";
      return false;
    }
  }
  std::size_t dot = wide.find(L'.');
  const std::wstring base =
      dot == std::wstring::npos ? wide : wide.substr(0, dot);
  const std::string upperBase = NormalizeAsciiUpper(WideToUtf8(base));
  static const std::array<const char*, 22> kReserved = {
      "CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
      "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
      "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
  for (const char* reserved : kReserved) {
    if (upperBase == reserved) {
      reason = "reserved_name";
      return false;
    }
  }
  return true;
}

std::string GenerateRandomHex(std::size_t bytes) {
  if (bytes == 0) {
    return {};
  }
  std::vector<unsigned char> buffer(bytes);
  const NTSTATUS status =
      BCryptGenRandom(nullptr, buffer.data(), static_cast<ULONG>(buffer.size()),
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (status != 0) {
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes * 2);
  for (const unsigned char byte : buffer) {
    result.push_back(kHex[byte >> 4]);
    result.push_back(kHex[byte & 0x0F]);
  }
  return result;
}

std::string UtcNowIso() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
  gmtime_s(&utc, &time);
  const auto millis =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now.time_since_epoch())
          .count() %
      1000;
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &utc);
  char result[48];
  std::snprintf(result, sizeof(result), "%s.%03lldZ", buffer,
                static_cast<long long>(millis));
  return result;
}

std::string LowerAscii(std::string value) {
  for (char& ch : value) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return value;
}

std::vector<DriveInfo> ListDrives() {
  std::vector<DriveInfo> drives;
  const DWORD mask = GetLogicalDrives();
  for (int index = 0; index < 26; ++index) {
    if ((mask & (1u << index)) == 0) {
      continue;
    }
    const wchar_t letter = static_cast<wchar_t>(L'A' + index);
    std::wstring root;
    root.push_back(letter);
    root += L":\\";
    const UINT type = GetDriveTypeW(root.c_str());
    if (type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR) {
      continue;
    }
    DriveInfo info;
    info.letter.assign(1, static_cast<char>('A' + index));
    info.root = WideToUtf8(root);
    switch (type) {
      case DRIVE_FIXED:
        info.type = "fixed";
        break;
      case DRIVE_REMOVABLE:
        info.type = "removable";
        break;
      case DRIVE_REMOTE:
        info.type = "remote";
        break;
      case DRIVE_CDROM:
        info.type = "cdrom";
        break;
      case DRIVE_RAMDISK:
        info.type = "ramdisk";
        break;
      default:
        info.type = "unknown";
        break;
    }
    wchar_t volumeName[MAX_PATH + 1] = {};
    wchar_t fileSystem[MAX_PATH + 1] = {};
    if (GetVolumeInformationW(root.c_str(), volumeName,
                              static_cast<DWORD>(std::size(volumeName)), nullptr,
                              nullptr, nullptr, fileSystem,
                              static_cast<DWORD>(std::size(fileSystem)))) {
      info.label = WideToUtf8(volumeName);
      info.filesystem = WideToUtf8(fileSystem);
    }
    ULARGE_INTEGER freeBytes{};
    ULARGE_INTEGER totalBytes{};
    ULARGE_INTEGER totalFreeBytes{};
    if (GetDiskFreeSpaceExW(root.c_str(), &freeBytes, &totalBytes,
                            &totalFreeBytes)) {
      info.free_bytes = freeBytes.QuadPart;
      info.total_bytes = totalBytes.QuadPart;
    }
    drives.push_back(std::move(info));
  }
  return drives;
}

std::optional<DirectoryPage> ListDirectoryPage(
    const FsPath& directory, int offset, int limit,
    std::string& code, std::string& message) {
  code.clear();
  message.clear();
  if (limit <= 0) {
    limit = 200;
  } else if (limit > 1000) {
    limit = 1000;
  }
  if (offset < 0) {
    offset = 0;
  }
  const std::wstring searchPath = SearchPattern(ToWin32Path(directory));
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(searchPath.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES) {
      return DirectoryPage{};
    }
    code = "list_failed";
    message = LastErrorText(error);
    return std::nullopt;
  }
  DirectoryPage page;
  int seen = 0;
  bool finished = false;
  while (!finished) {
    const std::wstring name(data.cFileName);
    const bool hidden = (data.dwFileAttributes &
                         (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
    if (name != L"." && name != L".." && !hidden) {
      if (seen >= offset) {
        if (static_cast<int>(page.entries.size()) >= limit) {
          page.has_more = true;
          break;
        }
        DirectoryEntry entry;
        entry.name = WideToUtf8(name);
        entry.path = PathToUtf8(directory / name);
        entry.is_directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!entry.is_directory) {
          entry.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
                       data.nFileSizeLow;
        }
        entry.modified_filetime =
            static_cast<std::int64_t>(FileTimeToUInt64(data.ftLastWriteTime));
        page.entries.push_back(std::move(entry));
      }
      ++seen;
    }
    finished = FindNextFileW(find, &data) == FALSE;
  }
  FindClose(find);
  std::sort(page.entries.begin(), page.entries.end(),
            [](const DirectoryEntry& left, const DirectoryEntry& right) {
              if (left.is_directory != right.is_directory) {
                return left.is_directory > right.is_directory;
              }
              return LowerAscii(left.name) < LowerAscii(right.name);
            });
  return page;
}

std::optional<std::vector<DirectoryEntry>> ScanDirectoryTree(
    const FsPath& directory, bool recursive, bool include_files,
    bool include_directories, int max_entries, bool& has_more,
    std::string& code, std::string& message) {
  code.clear();
  message.clear();
  has_more = false;
  if (directory.empty() || !PathExists(directory) || !IsDirectory(directory)) {
    code = "not_a_directory";
    message = "path is not a directory";
    return std::nullopt;
  }
  if (max_entries <= 0) {
    max_entries = 5000;
  }
  if (max_entries > 50000) {
    max_entries = 50000;
  }
  std::vector<DirectoryEntry> entries;
  bool stopped = false;
  bool rootFailed = false;
  std::string rootError;
  // Walk with Win32 FindFirstFileW (extended-path aware) instead of
  // std::filesystem iterators: this handles long paths uniformly and never
  // descends into junctions/symlinks.
  const auto append_entry = [&](const FsPath& path,
                                const WIN32_FIND_DATAW& data) {
    if (stopped) {
      return;
    }
    const DWORD attributes = data.dwFileAttributes;
    if ((attributes &
         (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
          FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
      return;
    }
    const bool isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (isDirectory && !include_directories) {
      return;
    }
    if (!isDirectory && !include_files) {
      return;
    }
    if (static_cast<int>(entries.size()) >= max_entries) {
      has_more = true;
      stopped = true;
      return;
    }
    DirectoryEntry result;
    result.name = WideToUtf8(std::wstring(data.cFileName));
    result.path = PathToUtf8(path);
    result.is_directory = isDirectory;
    if (!isDirectory) {
      result.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
                    data.nFileSizeLow;
    }
    result.modified_filetime =
        static_cast<std::int64_t>(FileTimeToUInt64(data.ftLastWriteTime));
    entries.push_back(std::move(result));
  };
  std::function<void(const FsPath&, int)> scanDirectory;
  scanDirectory = [&](const FsPath& current, int depth) {
    if (stopped || depth > 512) {
      return;
    }
    WIN32_FIND_DATAW data{};
    HANDLE find =
        FindFirstFileW(SearchPattern(ToWin32Path(current)).c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
      const DWORD error = GetLastError();
      if (current == directory && error != ERROR_FILE_NOT_FOUND &&
          error != ERROR_NO_MORE_FILES) {
        rootFailed = true;
        rootError = LastErrorText(error);
      }
      return;
    }
    bool more = true;
    while (more && !stopped) {
      const std::wstring name(data.cFileName);
      if (name != L"." && name != L"..") {
        const FsPath child = current / name;
        const DWORD attributes = data.dwFileAttributes;
        const bool hiddenOrReparse =
            (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
                           FILE_ATTRIBUTE_REPARSE_POINT)) != 0;
        if (!hiddenOrReparse) {
          append_entry(child, data);
          if (recursive && !stopped &&
              (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            scanDirectory(child, depth + 1);
          }
        }
      }
      more = FindNextFileW(find, &data) != FALSE;
    }
    FindClose(find);
  };
  scanDirectory(directory, 0);
  if (rootFailed) {
    code = "scan_failed";
    message = rootError;
    return std::nullopt;
  }
  std::sort(entries.begin(), entries.end(),
            [](const DirectoryEntry& left, const DirectoryEntry& right) {
              return LowerAscii(left.path) < LowerAscii(right.path);
            });
  return entries;
}

}  // namespace rh
