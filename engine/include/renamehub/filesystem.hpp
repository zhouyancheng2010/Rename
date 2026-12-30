#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace rh {

using FsPath = std::filesystem::path;

// Largest full path the Windows object manager accepts for an extended
// (\\?\-prefixed) path, in UTF-16 code units.
constexpr std::size_t kMaxWindowsPathLength = 32767;

std::string PathToUtf8(const FsPath& path);
FsPath Utf8ToPath(const std::string& path);
std::string GetEnvUtf8(const char* name);
std::string GetDefaultDataDirectory();
std::string GetExecutableDirectory();

bool PathExists(const FsPath& path);
bool IsDirectory(const FsPath& path);
bool IsRegularFile(const FsPath& path);
bool IsAbsoluteUtf8(const std::string& path);
// True when the directory entry itself is a reparse point (symlink, junction,
// mount point, ...). Does not follow the reparse point.
bool IsReparsePoint(const FsPath& path);

// Returns the path in Win32 extended-length form (\\?\C:\..., \\?\UNC\...)
// when it can exceed MAX_PATH or is a long UNC path. Short paths and paths
// that already carry a \\?\ or \\.\ prefix are returned unchanged.
FsPath ToExtendedPath(const FsPath& path);

// True when both paths exist and resolve to the same file identity (volume
// serial + file index). Case-only aliases on case-insensitive volumes and hard
// links to the same file both count as the same file.
bool IsSameFile(const FsPath& left, const FsPath& right);
bool IsSameFile(const std::string& left_utf8, const std::string& right_utf8);

// True when both existing paths live on the same volume.
bool SameVolume(const FsPath& left, const FsPath& right);

// Resolves reparse points and returns the final normalized path of an existing
// entry (UTF-8, without the \\?\ prefix), or nullopt when it cannot be opened.
std::optional<std::string> GetFinalPathUtf8(const FsPath& path);

// Case-insensitive key used for Windows path comparisons. ASCII and common
// extended-Latin (and other Unicode) letters fold consistently with NTFS's
// upcase table; invalid UTF-8 falls back to ASCII-only folding.
std::string FoldCaseKey(const std::string& value);

// Validates a full path for length and encoding limits (not per-component
// syntax). reason is one of: invalid_utf8, path_contains_nul, path_too_long.
bool ValidatePathLengthUtf8(const std::string& path, std::string& reason);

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

// Describes whether metadata was preserved or explicitly degraded by a copy or
// cross-volume move. Same-volume renames preserve ACLs/ADS natively.
struct TransferReport {
  bool acl_supported = true;
  bool acl_preserved = true;
  bool ads_supported = true;
  bool ads_preserved = true;
  std::vector<std::string> warnings;
};

bool RenameNoReplace(const FsPath& source, const FsPath& target,
                     std::string& code, std::string& message);
bool CopyPathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report = nullptr);
bool MovePathNoReplace(const FsPath& source, const FsPath& target,
                       std::string& code, std::string& message,
                       TransferReport* report = nullptr);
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
