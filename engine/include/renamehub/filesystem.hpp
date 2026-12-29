#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace rh {

using FsPath = std::filesystem::path;

std::string PathToUtf8(const FsPath& path);
FsPath Utf8ToPath(const std::string& path);
std::string GetEnvUtf8(const char* name);
std::string GetDefaultDataDirectory();
std::string GetExecutableDirectory();

bool PathExists(const FsPath& path);
bool IsDirectory(const FsPath& path);
bool IsRegularFile(const FsPath& path);
bool IsAbsoluteUtf8(const std::string& path);

struct FileIdentity {
  bool valid = false;
  std::uint64_t size = 0;
  std::int64_t last_write_filetime = 0;
  std::uint32_t volume_serial = 0;
  std::uint64_t file_index = 0;
  std::uint32_t attributes = 0;
};

std::optional<FileIdentity> GetFileIdentity(const FsPath& path);
bool SameIdentity(const FileIdentity& left, const FileIdentity& right);

bool RenameNoReplace(const FsPath& source, const FsPath& target,
                     std::string& code, std::string& message);
bool CopyPathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message);
bool MovePathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message);
bool RemovePath(const FsPath& path, std::string& code, std::string& message);
bool ValidateFileNameUtf8(const std::string& name, std::string& reason);
std::string GenerateRandomHex(std::size_t bytes);
std::string UtcNowIso();
std::string LowerAscii(std::string value);

struct DriveInfo {
  std::string letter;
  std::string root;
  std::string label;
  std::string filesystem;
  std::string type;
  std::uint64_t total_bytes = 0;
  std::uint64_t free_bytes = 0;
};

std::vector<DriveInfo> ListDrives();

struct DirectoryEntry {
  std::string name;
  std::string path;
  bool is_directory = false;
  std::uint64_t size = 0;
  std::int64_t modified_filetime = 0;
};

struct DirectoryPage {
  std::vector<DirectoryEntry> entries;
  bool has_more = false;
};

std::optional<DirectoryPage> ListDirectoryPage(
    const FsPath& directory, int offset, int limit,
    std::string& code, std::string& message);

std::optional<std::vector<DirectoryEntry>> ScanDirectoryTree(
    const FsPath& directory, bool recursive, bool include_files,
    bool include_directories, int max_entries, bool& has_more,
    std::string& code, std::string& message);

}  // namespace rh
