#include "renamehub/filesystem.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <iomanip>
#include <iterator>
#include <random>
#include <sstream>
#include <string>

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
  return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsDirectory(const FsPath& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsRegularFile(const FsPath& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool IsAbsoluteUtf8(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  return Utf8ToPath(path).is_absolute();
}

std::optional<FileIdentity> GetFileIdentity(const FsPath& path) {
  if (path.empty()) {
    return std::nullopt;
  }
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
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
  if (!MoveFileExW(source.c_str(), target.c_str(), 0)) {
    const DWORD error = GetLastError();
    switch (error) {
      case ERROR_FILE_EXISTS:
      case ERROR_ALREADY_EXISTS:
        code = "target_exists";
        break;
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        code = "source_not_found";
        break;
      case ERROR_ACCESS_DENIED:
        code = "access_denied";
        break;
      case ERROR_SHARING_VIOLATION:
      case ERROR_LOCK_VIOLATION:
        code = "file_in_use";
        break;
      default:
        code = "rename_failed";
        break;
    }
    message = LastErrorText(error);
    return false;
  }
  return true;
}

namespace {

bool CopyFileNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message) {
  if (!CopyFileW(source.c_str(), target.c_str(), TRUE)) {
    const DWORD error = GetLastError();
    switch (error) {
      case ERROR_FILE_EXISTS:
      case ERROR_ALREADY_EXISTS:
        code = "target_exists";
        break;
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        code = "source_not_found";
        break;
      case ERROR_ACCESS_DENIED:
        code = "access_denied";
        break;
      case ERROR_SHARING_VIOLATION:
      case ERROR_LOCK_VIOLATION:
        code = "file_in_use";
        break;
      case ERROR_DISK_FULL:
      case ERROR_HANDLE_DISK_FULL:
        code = "disk_full";
        break;
      default:
        code = "copy_failed";
        break;
    }
    message = LastErrorText(error);
    return false;
  }
  return true;
}

bool CopyTreeNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message) {
  if (PathExists(target)) {
    code = "target_exists";
    message = "target already exists";
    return false;
  }
  if (!CreateDirectoryW(target.c_str(), nullptr)) {
    const DWORD error = GetLastError();
    code = error == ERROR_ALREADY_EXISTS ? "target_exists" : "copy_failed";
    message = LastErrorText(error);
    return false;
  }
  std::error_code ec;
  std::filesystem::directory_iterator iterator(
      source, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) {
    code = "copy_failed";
    message = ec.message();
    return false;
  }
  for (const auto& entry : iterator) {
    const FsPath childSource = entry.path();
    const FsPath childTarget = target / entry.path().filename();
    if (entry.is_directory(ec)) {
      if (!CopyTreeNoReplace(childSource, childTarget, code, message)) {
        return false;
      }
    } else {
      if (!CopyFileNoReplace(childSource, childTarget, code, message)) {
        return false;
      }
    }
  }
  // Preserve the folder's last-write time so a copied folder stays
  // recognisable (and undo can verify it was not modified afterwards).
  WIN32_FILE_ATTRIBUTE_DATA sourceData{};
  if (GetFileAttributesExW(source.c_str(), GetFileExInfoStandard,
                           &sourceData)) {
    HANDLE targetHandle = CreateFileW(
        target.c_str(), FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (targetHandle != INVALID_HANDLE_VALUE) {
      SetFileTime(targetHandle, nullptr, nullptr, &sourceData.ftLastWriteTime);
      CloseHandle(targetHandle);
    }
  }
  return true;
}

}  // namespace

bool CopyPathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message) {
  code.clear();
  message.clear();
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
  if (IsDirectory(source)) {
    return CopyTreeNoReplace(source, target, code, message);
  }
  return CopyFileNoReplace(source, target, code, message);
}

bool MovePathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message) {
  code.clear();
  message.clear();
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
  if (MoveFileExW(source.c_str(), target.c_str(), 0)) {
    return true;
  }
  const DWORD error = GetLastError();
  if (error != ERROR_NOT_SAME_DEVICE && error != ERROR_NOT_SUPPORTED) {
    switch (error) {
      case ERROR_FILE_EXISTS:
      case ERROR_ALREADY_EXISTS:
        code = "target_exists";
        break;
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        code = "source_not_found";
        break;
      case ERROR_ACCESS_DENIED:
        code = "access_denied";
        break;
      case ERROR_SHARING_VIOLATION:
      case ERROR_LOCK_VIOLATION:
        code = "file_in_use";
        break;
      default:
        code = "move_failed";
        break;
    }
    message = LastErrorText(error);
    return false;
  }
  // Cross-volume move: copy first, then remove the source only after the copy
  // succeeded, so an interrupted move never loses data.
  if (!CopyPathNoReplace(source, target, code, message)) {
    return false;
  }
  std::string removeCode;
  std::string removeMessage;
  if (!RemovePath(source, removeCode, removeMessage)) {
    // Roll back the copy so the operation remains all-or-nothing.
    std::string ignoredCode;
    std::string ignoredMessage;
    RemovePath(target, ignoredCode, ignoredMessage);
    code = removeCode;
    message = "copied to target but could not remove source: " + removeMessage;
    return false;
  }
  return true;
}

bool RemovePath(const FsPath& path, std::string& code, std::string& message) {
  code.clear();
  message.clear();
  if (path.empty() || !PathExists(path)) {
    code = "not_found";
    message = "path does not exist";
    return false;
  }
  std::error_code ec;
  if (IsDirectory(path)) {
    std::filesystem::remove_all(path, ec);
  } else {
    std::filesystem::remove(path, ec);
  }
  if (ec) {
    code = "remove_failed";
    message = ec.message();
    return false;
  }
  return true;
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
  const FsPath searchPath = directory / L"*";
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
  std::error_code error;
  const auto options = std::filesystem::directory_options::skip_permission_denied;
  auto append_entry = [&](const std::filesystem::directory_entry& entry) {
    const FsPath path = entry.path();
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      return;
    }
    if ((attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
      return;
    }
    const bool isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (isDirectory && !include_directories) {
      return;
    }
    if (!isDirectory && !include_files) {
      return;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
      return;
    }
    DirectoryEntry result;
    result.name = PathToUtf8(path.filename());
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
  if (recursive) {
    std::filesystem::recursive_directory_iterator iterator(directory, options,
                                                           error);
    if (error) {
      code = "scan_failed";
      message = error.message();
      return std::nullopt;
    }
    const std::filesystem::recursive_directory_iterator end;
    for (; iterator != end; iterator.increment(error)) {
      if (error) {
        error.clear();
        continue;
      }
      const FsPath path = iterator->path();
      const DWORD attributes = GetFileAttributesW(path.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      const bool hidden =
          (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
      const bool reparse = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
      if ((hidden || reparse) && iterator->is_directory(error)) {
        iterator.disable_recursion_pending();
        continue;
      }
      if (hidden || reparse) {
        continue;
      }
      if (static_cast<int>(entries.size()) >= max_entries) {
        has_more = true;
        break;
      }
      append_entry(*iterator);
    }
  } else {
    std::filesystem::directory_iterator iterator(directory, options, error);
    if (error) {
      code = "scan_failed";
      message = error.message();
      return std::nullopt;
    }
    const std::filesystem::directory_iterator end;
    for (; iterator != end; iterator.increment(error)) {
      if (error) {
        error.clear();
        continue;
      }
      if (static_cast<int>(entries.size()) >= max_entries) {
        has_more = true;
        break;
      }
      append_entry(*iterator);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const DirectoryEntry& left, const DirectoryEntry& right) {
              return LowerAscii(left.path) < LowerAscii(right.path);
            });
  return entries;
}

}  // namespace rh
