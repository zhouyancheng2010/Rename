#include "renamehub/local_hub.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

#include "renamehub/filesystem.hpp"
#include "renamehub/collector.hpp"
#include "renamehub/automation_runtime.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/version.hpp"

namespace rh {
namespace {

// Serialises rename/undo operations across processes (UI, CLI, multiple
// tabs) so two jobs cannot touch the same files at the same time.
class CrossProcessApplyLock {
 public:
  CrossProcessApplyLock() {
#ifdef _WIN32
    handle_ = CreateMutexW(nullptr, FALSE, L"Local\\RenameHub.ApplyMutex");
    if (handle_ != nullptr) {
      const DWORD wait = WaitForSingleObject(handle_, 60000);
      locked_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    }
#else
    locked_ = true;
#endif
  }
  ~CrossProcessApplyLock() {
#ifdef _WIN32
    if (locked_ && handle_ != nullptr) {
      ReleaseMutex(handle_);
    }
    if (handle_ != nullptr) {
      CloseHandle(handle_);
    }
#endif
  }
  bool locked() const { return locked_; }

 private:
#ifdef _WIN32
  HANDLE handle_ = nullptr;
#endif
  bool locked_ = false;
};

bool DebugApplyEnabled() {
  static const bool enabled = []() {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t length = 0;
    const bool present =
        _dupenv_s(&value, &length, "RH_DEBUG_APPLY") == 0 && value != nullptr;
    const bool on = present && *value != '\0';
    std::free(value);
    return on;
#else
    const char* value = std::getenv("RH_DEBUG_APPLY");
    return value != nullptr && *value != '\0';
#endif
  }();
  return enabled;
}

void DebugApplyLog(const std::string& message) {
  if (!DebugApplyEnabled()) {
    return;
  }
  std::cerr << "[apply] " << message << std::endl;
}

nlohmann::json MakeError(int& http_status, int status,
                         const std::string& error_code,
                         const std::string& message,
                         nlohmann::json data = nullptr) {
  http_status = status;
  nlohmann::json result = {
      {"ok", false}, {"code", error_code}, {"message", message}};
  if (!data.is_null()) {
    result["data"] = std::move(data);
  }
  return result;
}

nlohmann::json MakeOk(nlohmann::json data) {
  return nlohmann::json{{"ok", true}, {"data", std::move(data)}};
}

FileIdentity IdentityFrom(const JobItemRecord& item) {
  FileIdentity identity;
  identity.valid = item.file_index != 0;
  identity.size = item.size;
  identity.last_write_filetime = item.last_write_filetime;
  identity.volume_serial = item.volume_serial;
  identity.file_index = item.file_index;
  return identity;
}

// Copies get a new file index, so undo for a copy compares the preserved
// content metadata (size and last-write time) instead of the file identity.
bool SameCopyIdentity(const FileIdentity& original,
                      const FileIdentity& current) {
  return original.valid && current.valid && original.size == current.size &&
         original.last_write_filetime == current.last_write_filetime;
}

// Execution-time source identity check. Renaming entries inside a folder
// updates the folder's last-write time, so nested folder + child batches
// (OPS-002) would otherwise reject a folder whose children were just renamed.
// For directories the volume serial + file index still prove it is the same
// directory entry; files keep the strict size + timestamp check.
bool SameExecutionIdentity(const FileIdentity& expected,
                           const FileIdentity& current) {
  if (!expected.valid || !current.valid) {
    return false;
  }
  if (expected.volume_serial != current.volume_serial ||
      expected.file_index != current.file_index) {
    return false;
  }
  if ((current.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return true;
  }
  return expected.size == current.size &&
         expected.last_write_filetime == current.last_write_filetime;
}

// Undo-time target identity check. A cross-volume move is a copy followed by
// removing the source, so the moved entry has a new file index and volume;
// those items are verified by the preserved size + last-write metadata (and
// for folders by size only, because renaming children changes the folder
// timestamp). Same-volume moves keep the strict entry identity check.
bool SameUndoIdentity(const JobItemRecord& item, const FileIdentity& current,
                      const std::string& undo_mode, bool cross_volume_move) {
  const FileIdentity expected = IdentityFrom(item);
  if (!expected.valid || !current.valid) {
    return false;
  }
  const bool is_directory =
      (current.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (undo_mode == "copy") {
    return SameCopyIdentity(expected, current);
  }
  if (cross_volume_move) {
    if (is_directory) {
      return expected.size == current.size;
    }
    return SameCopyIdentity(expected, current);
  }
  if (expected.volume_serial != current.volume_serial ||
      expected.file_index != current.file_index) {
    return false;
  }
  if (is_directory) {
    return true;
  }
  return expected.size == current.size &&
         expected.last_write_filetime == current.last_write_filetime;
}

std::string TrimWhitespace(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && (value[begin] == ' ' || value[begin] == '\t' ||
                         value[begin] == '\r' || value[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' ||
                         value[end - 1] == '\r' || value[end - 1] == '\n')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

void AppendPatterns(const std::string& value, std::vector<std::string>& out) {
  std::size_t start = 0;
  for (std::size_t index = 0; index <= value.size(); ++index) {
    const bool separator =
        index == value.size() || value[index] == ';' || value[index] == ',' ||
        value[index] == '\n' || value[index] == '\r';
    if (!separator) {
      continue;
    }
    const std::string pattern = TrimWhitespace(value.substr(start, index - start));
    if (!pattern.empty()) {
      out.push_back(pattern);
    }
    start = index + 1;
  }
}

bool ReadPatternList(const nlohmann::json& filters, const char* key,
                     std::vector<std::string>& out, std::string& message) {
  out.clear();
  if (!filters.contains(key) || filters[key].is_null()) {
    return true;
  }
  const auto& value = filters[key];
  if (value.is_string()) {
    AppendPatterns(value.get<std::string>(), out);
  } else if (value.is_array()) {
    for (const auto& entry : value) {
      if (!entry.is_string()) {
        message = std::string(key) + " patterns must be strings";
        return false;
      }
      AppendPatterns(entry.get<std::string>(), out);
    }
  } else {
    message = std::string(key) + " must be a string or an array of strings";
    return false;
  }
  if (out.size() > 64) {
    message = std::string(key) + " has too many patterns";
    return false;
  }
  for (const std::string& pattern : out) {
    if (pattern.size() > 256) {
      message = std::string(key) + " pattern is too long";
      return false;
    }
  }
  return true;
}

std::string FormatLocalFileTime(const FILETIME& utcTime) {
#ifdef _WIN32
  FILETIME localTime{};
  if (!FileTimeToLocalFileTime(&utcTime, &localTime)) {
    return {};
  }
  SYSTEMTIME systemTime{};
  if (!FileTimeToSystemTime(&localTime, &systemTime)) {
    return {};
  }
  char buffer[40];
  std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d",
                systemTime.wYear, systemTime.wMonth, systemTime.wDay,
                systemTime.wHour, systemTime.wMinute, systemTime.wSecond);
  return buffer;
#else
  (void)utcTime;
  return {};
#endif
}

std::string FileSha256Hex(const std::string& path) {
#ifdef _WIN32
  HANDLE file = CreateFileW(
      Utf8ToPath(path).c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return {};
  }
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                  0) != 0) {
    CloseHandle(file);
    return {};
  }
  DWORD objectLength = 0;
  DWORD resultLength = 0;
  BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&objectLength),
                    sizeof(objectLength), &resultLength, 0);
  std::vector<UCHAR> hashObject(objectLength);
  BCRYPT_HASH_HANDLE hash = nullptr;
  bool ok = BCryptCreateHash(algorithm, &hash, hashObject.data(), objectLength,
                             nullptr, 0, 0) == 0;
  std::vector<UCHAR> buffer(64 * 1024);
  DWORD read = 0;
  while (ok && ReadFile(file, buffer.data(),
                        static_cast<DWORD>(buffer.size()), &read, nullptr) &&
         read > 0) {
    ok = BCryptHashData(hash, buffer.data(), read, 0) == 0;
  }
  UCHAR digest[32] = {0};
  if (ok) {
    ok = BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0;
  }
  if (hash != nullptr) {
    BCryptDestroyHash(hash);
  }
  BCryptCloseAlgorithmProvider(algorithm, 0);
  CloseHandle(file);
  if (!ok) {
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(64);
  for (const UCHAR byte : digest) {
    hex.push_back(kHex[byte >> 4]);
    hex.push_back(kHex[byte & 0x0F]);
  }
  return hex;
#else
  (void)path;
  return {};
#endif
}

bool ParseLocalDateTime(const std::string& text, FILETIME& out) {
#ifdef _WIN32
  SYSTEMTIME local{};
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  const int parsed = std::sscanf(text.c_str(), "%d-%d-%d%*[T ]%d:%d:%d", &year,
                                 &month, &day, &hour, &minute, &second);
  if (parsed < 5) {
    return false;
  }
  if (year < 1970 || year > 2999 || month < 1 || month > 12 || day < 1 ||
      day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 59) {
    return false;
  }
  local.wYear = static_cast<WORD>(year);
  local.wMonth = static_cast<WORD>(month);
  local.wDay = static_cast<WORD>(day);
  local.wHour = static_cast<WORD>(hour);
  local.wMinute = static_cast<WORD>(minute);
  local.wSecond = static_cast<WORD>(second);
  local.wMilliseconds = 0;
  SYSTEMTIME utc{};
  if (!TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc)) {
    return false;
  }
  return SystemTimeToFileTime(&utc, &out) != FALSE;
#else
  (void)text;
  (void)out;
  return false;
#endif
}

bool ReadFileTimes(const std::string& path, FILETIME& created,
                   FILETIME& accessed, FILETIME& modified) {
#ifdef _WIN32
  HANDLE handle = CreateFileW(
      Utf8ToPath(path).c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const BOOL ok = GetFileTime(handle, &created, &accessed, &modified);
  CloseHandle(handle);
  return ok != FALSE;
#else
  (void)path;
  (void)created;
  (void)accessed;
  (void)modified;
  return false;
#endif
}

bool WriteFileTimes(const std::string& path, bool setCreated,
                    const FILETIME& created, bool setAccessed,
                    const FILETIME& accessed, bool setModified,
                    const FILETIME& modified) {
#ifdef _WIN32
  HANDLE handle = CreateFileW(
      Utf8ToPath(path).c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const BOOL ok = SetFileTime(handle, setCreated ? &created : nullptr,
                              setAccessed ? &accessed : nullptr,
                              setModified ? &modified : nullptr);
  CloseHandle(handle);
  return ok != FALSE;
#else
  (void)path;
  (void)setCreated;
  (void)created;
  (void)setAccessed;
  (void)accessed;
  (void)setModified;
  (void)modified;
  return false;
#endif
}

bool WriteFileAttributes(const std::string& path, const std::string& readonly,
                         const std::string& hidden) {
#ifdef _WIN32
  const DWORD current = GetFileAttributesW(Utf8ToPath(path).c_str());
  if (current == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  DWORD next = current;
  if (readonly == "on") {
    next |= FILE_ATTRIBUTE_READONLY;
  } else if (readonly == "off") {
    next &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
  }
  if (hidden == "on") {
    next |= FILE_ATTRIBUTE_HIDDEN;
  } else if (hidden == "off") {
    next &= ~static_cast<DWORD>(FILE_ATTRIBUTE_HIDDEN);
  }
  return SetFileAttributesW(Utf8ToPath(path).c_str(), next) != FALSE;
#else
  (void)path;
  (void)readonly;
  (void)hidden;
  return false;
#endif
}

std::string CsvEscape(const std::string& value) {
  std::string escaped = "\"";
  for (const char character : value) {
    if (character == '"') {
      escaped += "\"\"";
    } else {
      escaped += character;
    }
  }
  escaped += "\"";
  return escaped;
}

std::string TxtEscape(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (const char character : value) {
    if (character == '\t' || character == '\r' || character == '\n') {
      escaped.push_back(' ');
    } else {
      escaped.push_back(character);
    }
  }
  return escaped;
}

std::string XmlEscape(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size() + 16);
  for (const unsigned char character : value) {
    switch (character) {
      case '&':
        escaped += "&amp;";
        break;
      case '<':
        escaped += "&lt;";
        break;
      case '>':
        escaped += "&gt;";
        break;
      case '"':
        escaped += "&quot;";
        break;
      case '\'':
        escaped += "&apos;";
        break;
      default:
        // XML 1.0 forbids most C0 control characters; keep printable ASCII,
        // tab/LF/CR and UTF-8 continuation/lead bytes.
        if (character == '\t' || character == '\n' || character == '\r' ||
            character >= 0x20) {
          escaped.push_back(static_cast<char>(character));
        }
        break;
    }
  }
  return escaped;
}

std::uint32_t Crc32(const std::string& data) {
  std::uint32_t table[256];
  for (std::uint32_t index = 0; index < 256; ++index) {
    std::uint32_t value = index;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1u) != 0 ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
    }
    table[index] = value;
  }
  std::uint32_t crc = 0xFFFFFFFFu;
  for (const unsigned char byte : data) {
    crc = table[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

void AppendLittleEndian16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFFu));
  out.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void AppendLittleEndian32(std::string& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<char>((value >> shift) & 0xFFu));
  }
}

struct ZipStoreEntry {
  std::string name;
  std::string data;
};

// XLSX is an OOXML (ZIP) package. Storing entries uncompressed (method 0)
// produces a fully valid archive without pulling in a compression library.
std::string BuildZipStore(const std::vector<ZipStoreEntry>& entries) {
  constexpr std::uint16_t kDosTime = 0;
  constexpr std::uint16_t kDosDate = (46u << 9) | (1u << 5) | 1u;  // 2026-01-01
  std::string archive;
  std::vector<std::uint32_t> offsets;
  offsets.reserve(entries.size());
  for (const auto& entry : entries) {
    offsets.push_back(static_cast<std::uint32_t>(archive.size()));
    const std::uint32_t crc = Crc32(entry.data);
    const std::uint32_t size = static_cast<std::uint32_t>(entry.data.size());
    AppendLittleEndian32(archive, 0x04034b50u);
    AppendLittleEndian16(archive, 20);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, kDosTime);
    AppendLittleEndian16(archive, kDosDate);
    AppendLittleEndian32(archive, crc);
    AppendLittleEndian32(archive, size);
    AppendLittleEndian32(archive, size);
    AppendLittleEndian16(archive, static_cast<std::uint16_t>(entry.name.size()));
    AppendLittleEndian16(archive, 0);
    archive += entry.name;
    archive += entry.data;
  }
  const std::uint32_t centralOffset =
      static_cast<std::uint32_t>(archive.size());
  for (std::size_t index = 0; index < entries.size(); ++index) {
    const auto& entry = entries[index];
    const std::uint32_t crc = Crc32(entry.data);
    const std::uint32_t size = static_cast<std::uint32_t>(entry.data.size());
    AppendLittleEndian32(archive, 0x02014b50u);
    AppendLittleEndian16(archive, 20);
    AppendLittleEndian16(archive, 20);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, kDosTime);
    AppendLittleEndian16(archive, kDosDate);
    AppendLittleEndian32(archive, crc);
    AppendLittleEndian32(archive, size);
    AppendLittleEndian32(archive, size);
    AppendLittleEndian16(archive, static_cast<std::uint16_t>(entry.name.size()));
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian16(archive, 0);
    AppendLittleEndian32(archive, 0);
    AppendLittleEndian32(archive, offsets[index]);
    archive += entry.name;
  }
  const std::uint32_t centralSize =
      static_cast<std::uint32_t>(archive.size()) - centralOffset;
  AppendLittleEndian32(archive, 0x06054b50u);
  AppendLittleEndian16(archive, 0);
  AppendLittleEndian16(archive, 0);
  AppendLittleEndian16(archive, static_cast<std::uint16_t>(entries.size()));
  AppendLittleEndian16(archive, static_cast<std::uint16_t>(entries.size()));
  AppendLittleEndian32(archive, centralSize);
  AppendLittleEndian32(archive, centralOffset);
  AppendLittleEndian16(archive, 0);
  return archive;
}

std::string SpreadsheetColumnName(std::size_t index) {
  std::string name;
  std::size_t value = index + 1;
  while (value > 0) {
    name.insert(name.begin(), static_cast<char>('A' + (value - 1) % 26));
    value = (value - 1) / 26;
  }
  return name;
}

std::string BuildXlsxArchive(const std::vector<std::string>& headers,
                             const std::vector<std::vector<std::string>>& rows) {
  std::size_t columnCount = headers.size();
  for (const auto& row : rows) {
    columnCount = std::max(columnCount, row.size());
  }
  std::vector<std::size_t> widths(columnCount, 8);
  auto considerWidth = [&widths](std::size_t column, const std::string& value) {
    if (column >= widths.size()) return;
    // Rough display width: count UTF-8 code points, then cap the column.
    std::size_t codepoints = 0;
    for (const unsigned char character : value) {
      if ((character & 0xC0u) != 0x80u) ++codepoints;
    }
    widths[column] = std::max(widths[column], codepoints + 2);
  };
  for (std::size_t column = 0; column < headers.size(); ++column) {
    considerWidth(column, headers[column]);
  }
  for (const auto& row : rows) {
    for (std::size_t column = 0; column < row.size(); ++column) {
      considerWidth(column, row[column]);
    }
  }
  std::string sheet =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<worksheet "
      "xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
  if (columnCount > 0) {
    sheet += "<cols>";
    for (std::size_t column = 0; column < columnCount; ++column) {
      const std::size_t width =
          std::min<std::size_t>(60, std::max<std::size_t>(10, widths[column]));
      sheet += "<col min=\"" + std::to_string(column + 1) + "\" max=\"" +
               std::to_string(column + 1) + "\" width=\"" +
               std::to_string(width) + "\" customWidth=\"1\"/>";
    }
    sheet += "</cols>";
  }
  sheet += "<sheetData>";
  auto appendRow = [&sheet](const std::vector<std::string>& cells,
                            std::size_t rowNumber) {
    sheet += "<row r=\"" + std::to_string(rowNumber) + "\">";
    for (std::size_t column = 0; column < cells.size(); ++column) {
      sheet += "<c r=\"" + SpreadsheetColumnName(column) +
               std::to_string(rowNumber) +
               "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">" +
               XmlEscape(cells[column]) + "</t></is></c>";
    }
    sheet += "</row>";
  };
  appendRow(headers, 1);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    appendRow(rows[index], index + 2);
  }
  sheet += "</sheetData></worksheet>";

  const std::string contentTypes =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Types "
      "xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
      "<Default Extension=\"rels\" "
      "ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
      "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
      "<Override PartName=\"/xl/workbook.xml\" "
      "ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
      "<Override PartName=\"/xl/worksheets/sheet1.xml\" "
      "ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
      "</Types>";
  const std::string rootRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships "
      "xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" "
      "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" "
      "Target=\"xl/workbook.xml\"/>"
      "</Relationships>";
  const std::string workbook =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<workbook "
      "xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
      "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
      "<sheets><sheet name=\"Sheet1\" sheetId=\"1\" r:id=\"rId1\"/></sheets>"
      "</workbook>";
  const std::string workbookRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships "
      "xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" "
      "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
      "Target=\"worksheets/sheet1.xml\"/>"
      "</Relationships>";

  return BuildZipStore({
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/worksheets/sheet1.xml", sheet},
  });
}

std::string FileNameStem(const std::string& name) {
  const FsPath path = Utf8ToPath(name);
  const std::string stem = PathToUtf8(path.stem());
  return stem.empty() ? name : stem;
}

std::string FormatPaddedNumber(int value, int padding) {
  std::string digits = std::to_string(value);
  if (padding > 0 && digits.size() < static_cast<std::size_t>(padding)) {
    digits.insert(0, static_cast<std::size_t>(padding) - digits.size(), '0');
  }
  return digits;
}

std::string AlphaToken(int number) {
  if (number <= 0) {
    number = 1;
  }
  std::string result;
  int value = number;
  while (value > 0) {
    const int remainder = (value - 1) % 26;
    result.insert(result.begin(), static_cast<char>('a' + remainder));
    value = (value - 1) / 26;
  }
  return result;
}

std::string RandomTokenLocal(int index, int length) {
  if (length <= 0) {
    length = 6;
  }
  if (length > 32) {
    length = 32;
  }
  static const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  std::uint64_t state =
      0x9e3779b97f4a7c15ULL ^ (static_cast<std::uint64_t>(index) + 1) *
                                    0xbf58476d1ce4e5b9ULL;
  std::string token;
  for (int step = 0; step < length; ++step) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    token.push_back(kAlphabet[state % (sizeof(kAlphabet) - 1)]);
  }
  return token;
}

std::string CurrentTimeText(const std::string& format) {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _MSC_VER
  if (localtime_s(&local, &now) != 0) {
    return {};
  }
#else
  if (localtime_r(&now, &local) == nullptr) {
    return {};
  }
#endif
  const std::string pattern = format.empty() ? "yyyyMMddHHmmss" : format;
  std::string output;
  char buffer[16];
  for (std::size_t index = 0; index < pattern.size();) {
    if (pattern.compare(index, 4, "yyyy") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%04d", local.tm_year + 1900);
      output += buffer;
      index += 4;
    } else if (pattern.compare(index, 2, "yy") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", (local.tm_year + 1900) % 100);
      output += buffer;
      index += 2;
    } else if (pattern.compare(index, 2, "MM") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", local.tm_mon + 1);
      output += buffer;
      index += 2;
    } else if (pattern.compare(index, 2, "dd") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", local.tm_mday);
      output += buffer;
      index += 2;
    } else if (pattern.compare(index, 2, "HH") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", local.tm_hour);
      output += buffer;
      index += 2;
    } else if (pattern.compare(index, 2, "mm") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", local.tm_min);
      output += buffer;
      index += 2;
    } else if (pattern.compare(index, 2, "ss") == 0) {
      std::snprintf(buffer, sizeof(buffer), "%02d", local.tm_sec);
      output += buffer;
      index += 2;
    } else {
      output += pattern[index];
      ++index;
    }
  }
  return output;
}

bool JobIsActiveState(const std::string& state) {
  return state == "running" || state == "paused" || state == "cancelling";
}

bool JobIsTerminalState(const std::string& state) {
  return state == "succeeded" || state == "partial" || state == "failed" ||
         state == "cancelled" || state == "undone" || state == "undo_partial";
}

std::string ReadStringField(const nlohmann::json& object, const char* key,
                            const std::string& fallback = {}) {
  if (!object.is_object() || !object.contains(key) ||
      !object[key].is_string()) {
    return fallback;
  }
  return object[key].get<std::string>();
}

int ReadIntField(const nlohmann::json& object, const char* key, int fallback,
                 int minimum, int maximum) {
  if (!object.is_object() || !object.contains(key) ||
      (!object[key].is_number_integer() && !object[key].is_number_unsigned())) {
    return fallback;
  }
  long long value = 0;
  if (object[key].is_number_unsigned()) {
    const unsigned long long raw = object[key].get<unsigned long long>();
    if (raw > static_cast<unsigned long long>(maximum)) {
      return maximum;
    }
    value = static_cast<long long>(raw);
  } else {
    value = object[key].get<long long>();
  }
  if (value < minimum) {
    return minimum;
  }
  if (value > maximum) {
    return maximum;
  }
  return static_cast<int>(value);
}

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             SystemClock::now().time_since_epoch())
      .count();
}

// Compact job view switch. The HTTP layer (main.cpp) sets this per request
// before calling a job-returning LocalHub method: control endpoints
// (pause/resume/cancel/retry/priority) and summary polling return the job
// metadata + counts without the per-item array. The full job stays available
// through GET /api/v1/jobs/{id} (and ?summary=0 for control endpoints).
thread_local bool g_job_response_summary = false;

// SEL-003: filtered directory walk used when /fs/scan receives exclude_dirs
// or max_depth. It reuses ScanDirectoryTree(recursive=false) per directory so
// hidden/system/reparse handling and entry ordering stay identical to the
// unfiltered walk, while excluded directories are never returned or descended
// into and depth is capped relative to the scan root (direct children = 0).
bool ScanFilteredTree(const FsPath& root, bool recursive, bool include_files,
                      bool include_directories, int max_entries,
                      const std::vector<std::string>& exclude_dirs,
                      int max_depth, std::vector<DirectoryEntry>& entries,
                      bool& has_more, std::string& code,
                      std::string& message) {
  code.clear();
  message.clear();
  has_more = false;
  if (max_entries <= 0) {
    max_entries = 5000;
  }
  if (max_entries > 50000) {
    max_entries = 50000;
  }
  if (!PathExists(root) || !IsDirectory(root)) {
    code = "not_a_directory";
    message = "path is not a directory";
    return false;
  }
  const std::string root_text = PathToUtf8(root);
  bool stopped = false;
  bool root_failed = false;
  const auto walk = [&](auto&& self, const FsPath& directory,
                        int depth) -> void {
    if (stopped) {
      return;
    }
    bool child_more = false;
    std::string child_code;
    std::string child_message;
    // Always ask for directories so the walk can descend into them; whether a
    // directory is returned to the caller is decided below. Passing the full
    // budget keeps directory entries from eating into the file limit.
    const auto children = ScanDirectoryTree(
        directory, false, include_files, true, max_entries, child_more,
        child_code, child_message);
    if (!children.has_value()) {
      if (directory == root) {
        root_failed = true;
        code = child_code;
        message = child_message;
      }
      return;
    }
    for (const DirectoryEntry& entry : *children) {
      if (stopped) {
        return;
      }
      const bool is_directory = entry.is_directory;
      const std::string relative =
          RelativeDirectoryPath(entry.path, root_text, is_directory);
      if (ExcludedByDirPatterns(relative, exclude_dirs)) {
        continue;
      }
      if (max_depth >= 0 && depth > max_depth) {
        continue;
      }
      if (is_directory) {
        if (include_directories) {
          if (static_cast<int>(entries.size()) >= max_entries) {
            has_more = true;
            stopped = true;
            return;
          }
          entries.push_back(entry);
        }
        if (recursive && (max_depth < 0 || depth < max_depth)) {
          self(self, Utf8ToPath(entry.path), depth + 1);
        }
      } else {
        if (static_cast<int>(entries.size()) >= max_entries) {
          has_more = true;
          stopped = true;
          return;
        }
        entries.push_back(entry);
      }
    }
    if (child_more && !stopped) {
      has_more = true;
      stopped = true;
    }
  };
  walk(walk, root, 0);
  if (root_failed) {
    return false;
  }
  // Match the unfiltered recursive scan, which returns entries sorted by path.
  std::sort(entries.begin(), entries.end(),
            [](const DirectoryEntry& left, const DirectoryEntry& right) {
              return LowerAscii(left.path) < LowerAscii(right.path);
            });
  return true;
}

// Test-only corruption hook for OPS-004: when RH_TEST_COPY_CORRUPT is set to a
// non-empty value, a freshly copied file is corrupted before verify_hash reads
// it so the mismatch path can be exercised deterministically. Default off.
bool TestCopyCorruptEnabled() {
  char* value = nullptr;
  std::size_t length = 0;
  const bool present =
      _dupenv_s(&value, &length, "RH_TEST_COPY_CORRUPT") == 0 &&
      value != nullptr;
  const bool on = present && *value != '\0' && std::string(value) != "0";
  std::free(value);
  return on;
}

void CorruptFileForTest(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle =
      CreateFileW(extended.c_str(), FILE_APPEND_DATA,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  const char marker[] = "RH_TEST_COPY_CORRUPT";
  DWORD written = 0;
  WriteFile(handle, marker, static_cast<DWORD>(sizeof(marker) - 1), &written,
            nullptr);
  CloseHandle(handle);
}

// Test-only hook for SAFE-003: occupy the target path right before a replace
// backup is restored during undo so undo_backup_target_exists can be tested
// without a concurrent race. Default off.
bool TestUndoOccupyTargetEnabled() {
  char* value = nullptr;
  std::size_t length = 0;
  const bool present =
      _dupenv_s(&value, &length, "RH_TEST_UNDO_OCCUPY_TARGET") == 0 &&
      value != nullptr;
  const bool on = present && *value != '\0' && std::string(value) != "0";
  std::free(value);
  return on;
}

bool WriteTestPlaceholder(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle = CreateFileW(extended.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const char content[] = "OCCUPIER";
  DWORD written = 0;
  const bool ok =
      WriteFile(handle, content, static_cast<DWORD>(sizeof(content) - 1),
                &written, nullptr) != FALSE;
  CloseHandle(handle);
  return ok;
}

// Case-insensitive, separator-normalized path key used for nested item
// ordering (OPS-002).
std::string ComparablePathKey(const std::string& path) {
  std::string key = PathToUtf8(Utf8ToPath(path).lexically_normal());
  if (key.rfind("\\\\?\\UNC\\", 0) == 0) {
    key = "\\\\" + key.substr(8);
  } else if (key.rfind("\\\\?\\", 0) == 0) {
    key = key.substr(4);
  }
  for (char& ch : key) {
    if (ch == '/') {
      ch = '\\';
    }
  }
  key = FoldCaseKey(key);
  while (key.size() > 3 && key.back() == '\\') {
    key.pop_back();
  }
  return key;
}

bool IsDescendantPath(const std::string& candidate,
                      const std::string& ancestor) {
  const std::string child = ComparablePathKey(candidate);
  const std::string parent = ComparablePathKey(ancestor);
  if (parent.empty() || child.size() <= parent.size()) {
    return false;
  }
  if (child.compare(0, parent.size(), parent) != 0) {
    return false;
  }
  return child[parent.size()] == '\\';
}

}  // namespace

void SetJobResponseSummary(bool summary) {
  g_job_response_summary = summary;
}

LocalHub::LocalHub(std::string data_dir)
    : data_dir_(std::move(data_dir)),
      store_(Utf8ToPath(data_dir_) / L"jobs.db") {}

LocalHub::~LocalHub() {
  if (automation_) {
    std::string ignoredCode;
    std::string ignoredMessage;
    automation_->Stop(ignoredCode, ignoredMessage);
    automation_.reset();
  }
  {
    std::lock_guard<std::mutex> lock(control_mutex_);
    stop_worker_ = true;
    for (auto& entry : controls_) {
      if (entry.second) {
        entry.second->stop.store(true);
      }
    }
    worker_cv_.notify_all();
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

bool LocalHub::Init(std::string& code, std::string& message) {
  if (!store_.Open(code, message)) {
    return false;
  }
  int recovered = 0;
  if (!store_.RecoverInterruptedJobs(recovered, code, message)) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(control_mutex_);
    stop_worker_ = false;
    worker_wake_ = false;
  }
  worker_ = std::thread(&LocalHub::WorkerLoop, this);

  // Automation runtime (AUTO-002/003/004/006). A malformed automation.json
  // must not prevent the local Hub from serving rename/preview/undo.
  AutomationJobBackend backend;
  backend.submit = [this](const AutomationJobRequest& request) {
    nlohmann::json body = {
        {"paths", request.paths},
        {"rules", request.rules},
        {"output", request.output},
        {"conflict", request.conflict},
        {"kind", request.kind},
        {"async", true},
        {"origin", request.origin},
        {"priority", request.priority},
        {"max_attempts", request.max_attempts},
        {"idempotency_key", request.idempotency_key},
    };
    int status = 200;
    std::string submitCode;
    std::string submitMessage;
    const nlohmann::json result =
        ApplyAsync(body, status, submitCode, submitMessage);
    AutomationJobHandle handle;
    if (!result.value("ok", false)) {
      handle.code = result.value("code", submitCode);
      handle.message = result.value("message", submitMessage);
      return handle;
    }
    const nlohmann::json& data = result["data"];
    handle.ok = true;
    handle.job_id = data.value("id", std::string());
    handle.state = data.value("state", std::string("running"));
    handle.total = data.value("items", nlohmann::json::array()).size();
    if (data.contains("summary") && data["summary"].is_object()) {
      handle.done = data["summary"].value("done", 0);
      handle.failed = data["summary"].value("failed", 0);
    }
    return handle;
  };
  backend.poll = [this](const std::string& job_id) {
    AutomationJobStatus status;
    int httpStatus = 200;
    std::string pollCode;
    std::string pollMessage;
    const nlohmann::json result =
        Job(job_id, httpStatus, pollCode, pollMessage);
    if (!result.value("ok", false)) {
      status.ok = false;
      status.code = result.value("code", pollCode);
      status.message = result.value("message", pollMessage);
      return status;
    }
    const nlohmann::json& data = result["data"];
    status.ok = true;
    status.found = true;
    status.state = data.value("state", std::string());
    status.total = data.value("items", nlohmann::json::array()).size();
    if (data.contains("summary") && data["summary"].is_object()) {
      status.done = data["summary"].value("done", 0);
      status.failed = data["summary"].value("failed", 0);
      status.cancelled = data["summary"].value("cancelled", 0);
    }
    return status;
  };
  automation_ = std::make_unique<AutomationRuntime>(Utf8ToPath(data_dir_),
                                                    std::move(backend));
  std::string automationCode;
  std::string automationMessage;
  if (!automation_->Load(automationCode, automationMessage)) {
    automation_load_error_ = automationCode + ": " + automationMessage;
  }
  if (automation_->Config().value("enabled", false) &&
      automation_->config_loaded()) {
    std::string startCode;
    std::string startMessage;
    if (!automation_->Start(startCode, startMessage)) {
      automation_load_error_ = startCode + ": " + startMessage;
    }
  }
  started_at_ = std::chrono::steady_clock::now();
  initialized_ = true;
  return true;
}

nlohmann::json LocalHub::Health() const {
  const auto uptime =
      initialized_
          ? std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - started_at_)
                .count()
          : 0;
  nlohmann::json data = {
      {"status", initialized_ ? "ok" : "not_initialized"},
      {"component", "local-hub"},
      {"version", version::kVersion},
      {"git_commit", version::kGitCommit},
      {"db", initialized_ ? "ok" : "not_open"},
      {"uptime_s", uptime},
  };
  return MakeOk(std::move(data));
}

nlohmann::json LocalHub::Drives() {
  nlohmann::json drives = nlohmann::json::array();
  for (const DriveInfo& drive : ListDrives()) {
    drives.push_back({
        {"letter", drive.letter},
        {"root", drive.root},
        {"label", drive.label},
        {"filesystem", drive.filesystem},
        {"type", drive.type},
        {"total_bytes", drive.total_bytes},
        {"free_bytes", drive.free_bytes},
    });
  }
  return MakeOk(nlohmann::json{{"drives", std::move(drives)}});
}

nlohmann::json LocalHub::ListDir(const std::string& path, int offset,
                                 int limit, int& http_status,
                                 std::string& code, std::string& message) {
  if (path.empty()) {
    return MakeError(http_status, 422, "path_empty", "path is required");
  }
  if (!IsAbsoluteUtf8(path)) {
    return MakeError(http_status, 422, "path_not_absolute",
                     "path must be absolute");
  }
  const FsPath directory = Utf8ToPath(path);
  if (!PathExists(directory)) {
    return MakeError(http_status, 404, "not_found",
                     "directory does not exist");
  }
  if (!IsDirectory(directory)) {
    return MakeError(http_status, 422, "not_a_directory",
                     "path is not a directory");
  }
  DirectoryPage page;
  const auto result = ListDirectoryPage(directory, offset, limit, code, message);
  if (!result.has_value()) {
    return MakeError(http_status, 500, code, message);
  }
  page = *result;
  nlohmann::json entries = nlohmann::json::array();
  for (const DirectoryEntry& entry : page.entries) {
    entries.push_back({
        {"name", entry.name},
        {"path", entry.path},
        {"is_directory", entry.is_directory},
        {"size", entry.size},
        {"modified_filetime", entry.modified_filetime},
    });
  }
  int next_offset = offset + static_cast<int>(page.entries.size());
  return MakeOk(nlohmann::json{
      {"path", path},
      {"entries", std::move(entries)},
      {"has_more", page.has_more},
      {"next_offset", next_offset},
  });
}

nlohmann::json LocalHub::Stat(const std::string& path, int& http_status,
                              std::string& code, std::string& message) {
  if (path.empty()) {
    return MakeError(http_status, 422, "path_empty", "path is required");
  }
  if (!IsAbsoluteUtf8(path)) {
    return MakeError(http_status, 422, "path_not_absolute",
                     "path must be absolute");
  }
  const FsPath target = Utf8ToPath(path);
  const bool exists = PathExists(target);
  const bool directory = exists && IsDirectory(target);
  return MakeOk(nlohmann::json{
      {"path", path},
      {"name", PathToUtf8(target.filename())},
      {"exists", exists},
      {"is_directory", directory},
      {"is_file", exists && !directory},
  });
}

nlohmann::json LocalHub::Scan(const std::string& path, bool recursive,
                              bool include_files, bool include_directories,
                              int limit, int& http_status, std::string& code,
                              std::string& message,
                              const std::string& exclude_dirs, int max_depth) {
  if (path.empty()) {
    return MakeError(http_status, 422, "path_empty", "path is required");
  }
  if (!IsAbsoluteUtf8(path)) {
    return MakeError(http_status, 422, "path_not_absolute",
                     "path must be absolute");
  }
  if (max_depth < -1 || max_depth > 512) {
    return MakeError(http_status, 422, "invalid_query",
                     "max_depth must be between -1 and 512");
  }
  std::vector<std::string> excluded_patterns;
  AppendPatterns(exclude_dirs, excluded_patterns);
  if (excluded_patterns.size() > 64) {
    return MakeError(http_status, 422, "invalid_query",
                     "exclude_dirs has too many patterns");
  }
  for (const std::string& pattern : excluded_patterns) {
    if (pattern.size() > 256) {
      return MakeError(http_status, 422, "invalid_query",
                       "exclude_dirs pattern is too long");
    }
  }
  bool hasMore = false;
  std::optional<std::vector<DirectoryEntry>> entries;
  if (excluded_patterns.empty() && max_depth < 0) {
    entries = ScanDirectoryTree(Utf8ToPath(path), recursive, include_files,
                                include_directories, limit, hasMore, code,
                                message);
  } else {
    std::vector<DirectoryEntry> filtered;
    const bool ok = ScanFilteredTree(
        Utf8ToPath(path), recursive, include_files, include_directories, limit,
        excluded_patterns, max_depth, filtered, hasMore, code, message);
    if (ok) {
      entries = std::move(filtered);
    }
  }
  if (!entries.has_value()) {
    const int status = code == "not_a_directory" ? 422 : 500;
    return MakeError(http_status, status, code, message);
  }
  nlohmann::json items = nlohmann::json::array();
  for (const DirectoryEntry& entry : *entries) {
    items.push_back({
        {"name", entry.name},
        {"path", entry.path},
        {"is_directory", entry.is_directory},
        {"size", entry.size},
        {"modified_filetime", entry.modified_filetime},
    });
  }
  return MakeOk(nlohmann::json{
      {"path", path},
      {"entries", std::move(items)},
      {"has_more", hasMore},
  });
}

nlohmann::json LocalHub::Collect(const nlohmann::json& request, bool apply,
                                 int& http_status, std::string& code,
                                 std::string& message) {
  std::vector<std::string> paths;
  RuleSet rules;
  Filters filters;
  std::string rawRules;
  bool allowDirectories = false;
  bool allowFiles = true;
  OutputOptions output;
  ConflictOptions conflict;
  NameOverrides overrides;
  if (!ParseRequest(request, paths, rules, filters, rawRules, code, message,
                    allowDirectories, allowFiles, output, conflict, overrides)) {
    return MakeError(http_status, 422, code, message);
  }
  CollectOptions options;
  options.group_regex = request.value("group_regex", std::string());
  options.group_from_path = request.value("group_from_path", false);
  options.group_case_insensitive =
      request.value("group_case_insensitive", false);
  const std::string fallback =
      request.value("group_fallback", std::string("parent"));
  if (fallback == "parent") {
    options.group_fallback = GroupFallback::ParentDirectory;
  } else if (fallback == "file") {
    options.group_fallback = GroupFallback::FileName;
  } else {
    return MakeError(http_status, 422, "invalid_request",
                     "group_fallback must be parent or file");
  }
  const std::string timeBasis =
      request.value("time_basis", std::string("modified"));
  if (timeBasis == "modified") {
    options.time_basis = CollectTimeBasis::Modified;
  } else if (timeBasis == "created") {
    options.time_basis = CollectTimeBasis::Created;
  } else {
    return MakeError(http_status, 422, "invalid_request",
                     "time_basis must be modified or created");
  }
  const bool hasOutput =
      request.contains("output") && !request["output"].is_null();
  options.output = hasOutput ? output : OutputOptions{"inplace"};
  options.conflict = conflict;
  options.rules = rules;
  options.dry_run = true;
  const CollectResult collected = CollectLatest(paths, options);
  if (!collected.ok) {
    return MakeError(http_status, 422,
                     collected.code.empty() ? "collect_failed"
                                            : collected.code,
                     collected.message);
  }
  nlohmann::json items = nlohmann::json::array();
  for (const CollectItem& item : collected.items) {
    items.push_back({
        {"index", item.index},
        {"source", item.source},
        {"group", item.group},
        {"selected", item.selected},
        {"is_latest", item.is_latest},
        {"modified", item.modified},
        {"created", item.created},
        {"time_value", item.time_value},
        {"modified_iso", item.modified_iso},
        {"created_iso", item.created_iso},
        {"time_iso", item.time_iso},
        {"time_fallback", item.time_fallback},
        {"tie_break", item.tie_break},
        {"new_name", item.new_name},
        {"target", item.target},
        {"status", CollectStatusName(item.status)},
        {"code", item.code},
        {"reason", item.reason},
        {"replace_existing", item.replace_existing},
    });
  }
  nlohmann::json data = {
      {"ok", true},
      {"dry_run", true},
      {"time_basis", CollectTimeBasisName(collected.time_basis)},
      {"group_regex", collected.group_regex},
      {"items", std::move(items)},
      {"summary",
       {
           {"groups", collected.summary.groups},
           {"selected", collected.summary.selected},
           {"skipped", collected.summary.skipped},
           {"ready", collected.summary.ready},
           {"conflict", collected.summary.conflict},
           {"error", collected.summary.error},
           {"tied_groups", collected.summary.tied_groups},
           {"replace", collected.summary.replace},
       }},
  };
  if (!apply) {
    return MakeOk(data);
  }
  if (collected.summary.conflict > 0 || collected.summary.error > 0) {
    return MakeError(http_status, 409, "collect_blocked",
                     "collect preview contains conflicts or errors", data);
  }
  std::vector<std::string> selected;
  for (const CollectItem& item : collected.items) {
    if (item.selected) {
      selected.push_back(item.source);
    }
  }
  if (selected.empty()) {
    return MakeError(http_status, 409, "no_items",
                     "no latest files were selected", data);
  }
  nlohmann::json applyRequest;
  applyRequest["paths"] = selected;
  applyRequest["kind"] = "file";
  applyRequest["rules"] =
      request.contains("rules") ? request["rules"] : nlohmann::json::array();
  if (hasOutput) {
    applyRequest["output"] = request["output"];
  }
  if (request.contains("conflict") && !request["conflict"].is_null()) {
    applyRequest["conflict"] = request["conflict"];
  }
  int applyStatus = 200;
  std::string applyCode;
  std::string applyMessage;
  const nlohmann::json job =
      Apply(applyRequest, applyStatus, applyCode, applyMessage);
  if (applyStatus != 200) {
    if (job.is_object() && job.contains("code")) {
      http_status = applyStatus;
      return job;
    }
    return MakeError(http_status, applyStatus, applyCode, applyMessage);
  }
  data["job"] = job["data"];
  return MakeOk(data);
}

bool LocalHub::ParseRequest(const nlohmann::json& request,
                            std::vector<std::string>& paths, RuleSet& rules,
                            Filters& filters, std::string& raw_rules,
                            std::string& code, std::string& message,
                            bool& allow_directories,
                            bool& allow_files,
                            OutputOptions& output,
                            ConflictOptions& conflict,
                            NameOverrides& overrides) const {
  paths.clear();
  filters = Filters{};
  raw_rules.clear();
  allow_directories = false;
  allow_files = true;
  output = OutputOptions{};
  conflict = ConflictOptions{};
  overrides.clear();
  if (!request.is_object()) {
    code = "invalid_request";
    message = "request body must be a JSON object";
    return false;
  }
  if (!request.contains("paths") || !request["paths"].is_array()) {
    code = "invalid_request";
    message = "paths must be an array";
    return false;
  }
  const auto& pathArray = request["paths"];
  if (pathArray.size() > 100000) {
    code = "invalid_request";
    message = "too many paths";
    return false;
  }
  paths.reserve(pathArray.size());
  for (const auto& entry : pathArray) {
    if (!entry.is_string()) {
      code = "invalid_request";
      message = "every path must be a string";
      return false;
    }
    paths.push_back(entry.get<std::string>());
  }
  nlohmann::json rulesJson = nlohmann::json::array();
  if (request.contains("rules")) {
    rulesJson = request["rules"];
  }
  if (!ParseRuleSet(rulesJson, rules, code, message)) {
    return false;
  }
  if (request.contains("kind") && !request["kind"].is_null()) {
    if (!request["kind"].is_string()) {
      code = "invalid_request";
      message = "kind must be a string";
      return false;
    }
    const std::string kind = request["kind"].get<std::string>();
    if (kind == "directory") {
      allow_directories = true;
      allow_files = false;
    } else if (kind == "mixed") {
      allow_directories = true;
      allow_files = true;
    } else if (kind != "file") {
      code = "invalid_request";
      message = "kind must be file, directory or mixed";
      return false;
    }
  }
  if (request.contains("filters") && !request["filters"].is_null()) {
    if (!request["filters"].is_object()) {
      code = "invalid_filters";
      message = "filters must be an object";
      return false;
    }
    const auto& filtersJson = request["filters"];
    std::string filtersMessage;
    if (!ReadPatternList(filtersJson, "include", filters.include,
                         filtersMessage) ||
        !ReadPatternList(filtersJson, "exclude", filters.exclude,
                         filtersMessage) ||
        !ReadPatternList(filtersJson, "extensions", filters.extensions,
                         filtersMessage) ||
        !ParseRegexFilters(filtersJson, filters.include_regex,
                           filters.exclude_regex, filtersMessage) ||
        !ParseAdvancedFilters(filtersJson, filters, filtersMessage)) {
      code = "invalid_filters";
      message = filtersMessage;
      return false;
    }
    const auto readUnsigned = [&](const char* key, std::uint64_t& out,
                                  std::uint64_t maximum) {
      out = 0;
      if (!filtersJson.contains(key) || filtersJson[key].is_null()) {
        return true;
      }
      if (!filtersJson[key].is_number_integer() &&
          !filtersJson[key].is_number_unsigned()) {
        filtersMessage = std::string(key) + " must be an integer";
        return false;
      }
      const long long value = filtersJson[key].get<long long>();
      if (value < 0 || static_cast<std::uint64_t>(value) > maximum) {
        filtersMessage = std::string(key) + " is out of range";
        return false;
      }
      out = static_cast<std::uint64_t>(value);
      return true;
    };
    std::uint64_t minSize = 0;
    std::uint64_t maxSize = 0;
    std::uint64_t modifiedAfter = 0;
    std::uint64_t modifiedBefore = 0;
    if (!readUnsigned("min_size", minSize, 1000000000000000ULL) ||
        !readUnsigned("max_size", maxSize, 1000000000000000ULL) ||
        !readUnsigned("modified_after", modifiedAfter, 4000000000ULL) ||
        !readUnsigned("modified_before", modifiedBefore, 4000000000ULL)) {
      code = "invalid_filters";
      message = filtersMessage;
      return false;
    }
    filters.min_size = minSize;
    filters.max_size = maxSize;
    filters.modified_after = static_cast<std::int64_t>(modifiedAfter);
    filters.modified_before = static_cast<std::int64_t>(modifiedBefore);
    if (filtersJson.contains("readonly") && !filtersJson["readonly"].is_null()) {
      if (!filtersJson["readonly"].is_boolean()) {
        code = "invalid_filters";
        message = "readonly must be a boolean";
        return false;
      }
      filters.only_readonly = filtersJson["readonly"].get<bool>();
    }
    if (filtersJson.contains("hidden") && !filtersJson["hidden"].is_null()) {
      if (!filtersJson["hidden"].is_boolean()) {
        code = "invalid_filters";
        message = "hidden must be a boolean";
        return false;
      }
      filters.only_hidden = filtersJson["hidden"].get<bool>();
    }
  }
  if (request.contains("output") && !request["output"].is_null()) {
    if (!request["output"].is_object()) {
      code = "invalid_output";
      message = "output must be an object";
      return false;
    }
    const auto& outputJson = request["output"];
    if (outputJson.contains("mode") && !outputJson["mode"].is_null()) {
      if (!outputJson["mode"].is_string()) {
        code = "invalid_output";
        message = "output.mode must be a string";
        return false;
      }
      output.mode = outputJson["mode"].get<std::string>();
    }
    if (output.mode != "inplace" && output.mode != "move" &&
        output.mode != "copy") {
      code = "invalid_output";
      message = "output.mode must be inplace, move or copy";
      return false;
    }
    if (outputJson.contains("dir") && !outputJson["dir"].is_null()) {
      if (!outputJson["dir"].is_string()) {
        code = "invalid_output";
        message = "output.dir must be a string";
        return false;
      }
      output.dir = outputJson["dir"].get<std::string>();
    }
    if (output.mode != "inplace") {
      if (output.dir.empty() || !IsAbsoluteUtf8(output.dir)) {
        code = "invalid_output";
        message = "output.dir must be an absolute path";
        return false;
      }
      if (!PathExists(Utf8ToPath(output.dir)) ||
          !IsDirectory(Utf8ToPath(output.dir))) {
        code = "output_dir_missing";
        message = "output directory does not exist";
        return false;
      }
    }
    if (outputJson.contains("verify_hash") &&
        !outputJson["verify_hash"].is_null()) {
      if (!outputJson["verify_hash"].is_boolean()) {
        code = "invalid_output";
        message = "output.verify_hash must be a boolean";
        return false;
      }
      output.verify_hash = outputJson["verify_hash"].get<bool>();
      if (output.verify_hash && output.mode != "copy") {
        code = "invalid_output";
        message = "output.verify_hash is only supported for copy mode";
        return false;
      }
    }
  }
  if (request.contains("conflict") && !request["conflict"].is_null()) {
    if (!request["conflict"].is_object()) {
      code = "invalid_conflict";
      message = "conflict must be an object";
      return false;
    }
    const auto& conflictJson = request["conflict"];
    if (conflictJson.contains("policy") && !conflictJson["policy"].is_null()) {
      if (!conflictJson["policy"].is_string()) {
        code = "invalid_conflict";
        message = "conflict.policy must be a string";
        return false;
      }
      conflict.policy = conflictJson["policy"].get<std::string>();
    }
    if (conflict.policy != "fail" && conflict.policy != "skip" &&
        conflict.policy != "suffix" && conflict.policy != "replace") {
      code = "invalid_conflict";
      message = "conflict.policy must be fail, skip, suffix or replace";
      return false;
    }
    if (conflictJson.contains("backup_dir") &&
        !conflictJson["backup_dir"].is_null()) {
      if (!conflictJson["backup_dir"].is_string()) {
        code = "invalid_conflict";
        message = "conflict.backup_dir must be a string";
        return false;
      }
      conflict.backup_dir = conflictJson["backup_dir"].get<std::string>();
      if (!conflict.backup_dir.empty() &&
          !IsAbsoluteUtf8(conflict.backup_dir)) {
        code = "invalid_conflict";
        message = "conflict.backup_dir must be an absolute path";
        return false;
      }
    }
  }
  if (request.contains("overrides") && !request["overrides"].is_null()) {
    const auto& overridesJson = request["overrides"];
    if (overridesJson.is_object()) {
      for (auto iterator = overridesJson.begin(); iterator != overridesJson.end();
           ++iterator) {
        if (!iterator.value().is_string()) {
          code = "invalid_overrides";
          message = "override values must be strings";
          return false;
        }
        overrides.emplace_back(iterator.key(),
                               iterator.value().get<std::string>());
      }
    } else if (overridesJson.is_array()) {
      for (const auto& entry : overridesJson) {
        if (!entry.is_object() || !entry.contains("source") ||
            !entry["source"].is_string() || !entry.contains("new_name") ||
            !entry["new_name"].is_string()) {
          code = "invalid_overrides";
          message = "each override must contain source and new_name";
          return false;
        }
        overrides.emplace_back(entry["source"].get<std::string>(),
                               entry["new_name"].get<std::string>());
      }
    } else {
      code = "invalid_overrides";
      message = "overrides must be an object or an array";
      return false;
    }
    if (overrides.size() > 100000) {
      code = "invalid_overrides";
      message = "too many overrides";
      return false;
    }
  }
  raw_rules = rulesJson.dump();
  return true;
}

nlohmann::json LocalHub::PlanToJson(const Plan& plan) const {
  nlohmann::json items = nlohmann::json::array();
  for (const PlanItem& item : plan.items) {
    items.push_back({
        {"index", item.index},
        {"source", item.source},
        {"target", item.target},
        {"old_name", item.old_name},
        {"new_name", item.new_name},
        {"status", PlanStateName(item.state)},
        {"code", item.code},
        {"message", item.message},
    });
  }
  nlohmann::json data = {
      {"items", std::move(items)},
      {"summary", {
          {"ready", plan.summary.ready},
          {"conflict", plan.summary.conflict},
          {"error", plan.summary.error},
          {"unchanged", plan.summary.unchanged},
          {"skipped", plan.summary.skipped},
      }},
  };
  // SEL-007: non-blocking warnings (for example protected_path_warning) are
  // only present when there is something to warn about, so the existing
  // response shape for ordinary paths is unchanged.
  if (!plan.warnings.empty()) {
    nlohmann::json warnings = nlohmann::json::array();
    for (const PlanWarning& warning : plan.warnings) {
      warnings.push_back({
          {"code", warning.code},
          {"message", warning.message},
          {"paths", warning.paths},
      });
    }
    data["warnings"] = std::move(warnings);
  }
  return data;
}

nlohmann::json LocalHub::JobToJson(const JobRecord& job) const {
  // Control endpoints and summary polling set the thread-local switch in the
  // HTTP layer; they receive the compact view below without the per-item
  // array. Counts, progress and summary are still computed over every item.
  const bool includeItems = !g_job_response_summary;
  nlohmann::json items = nlohmann::json::array();
  bool canUndo = false;
  int doneCount = 0;
  int failedCount = 0;
  int unchangedCount = 0;
  int undoneCount = 0;
  int undoFailedCount = 0;
  int pendingCount = 0;
  int skippedCount = 0;
  int cancelledCount = 0;
  for (const JobItemRecord& item : job.items) {
    if (includeItems) {
      const FsPath sourcePath = Utf8ToPath(item.source);
      const FsPath targetPath = Utf8ToPath(item.target);
      items.push_back({
          {"index", item.index},
          {"source", item.source},
          {"target", item.target},
          {"old_name", PathToUtf8(sourcePath.filename())},
          {"new_name", PathToUtf8(targetPath.filename())},
          {"status", item.status},
          {"code", item.code},
          {"message", item.message},
          {"backup", item.backup},
      });
    }
    if (item.status == "done" || item.status == "undo_failed") {
      canUndo = true;
    }
    if (item.status == "done") {
      ++doneCount;
    } else if (item.status == "failed") {
      ++failedCount;
    } else if (item.status == "unchanged") {
      ++unchangedCount;
    } else if (item.status == "undone") {
      ++undoneCount;
    } else if (item.status == "undo_failed") {
      ++undoFailedCount;
    } else if (item.status == "pending") {
      ++pendingCount;
    } else if (item.status == "skipped") {
      ++skippedCount;
    } else if (item.status == "cancelled") {
      ++cancelledCount;
    }
  }
  nlohmann::json rules = nlohmann::json::array();
  const auto parsed = nlohmann::json::parse(job.rules_json, nullptr, false);
  if (!parsed.is_discarded()) {
    rules = parsed;
  }
  std::string sourceDir;
  if (!job.items.empty()) {
    sourceDir = PathToUtf8(Utf8ToPath(job.items.front().source).parent_path());
  }
  const bool active = JobIsActiveState(job.state);
  const bool canPause = job.state == "running" && job.control.empty();
  const bool canResume = job.state == "paused" ||
                         (job.state == "running" && job.control == "pause");
  const bool canCancel = active;
  const bool canRetry = job.state == "failed" || job.state == "cancelled" ||
                        job.state == "partial";
  const int totalCount = static_cast<int>(job.items.size());
  int processedCount = doneCount + failedCount + unchangedCount + skippedCount +
                       cancelledCount + undoneCount + undoFailedCount;
  if (processedCount > totalCount) {
    processedCount = totalCount;
  }
  nlohmann::json data = nlohmann::json{
      {"id", job.id},
      {"created_at", job.created_at},
      {"state", job.state},
      {"updated_at", job.updated_at},
      {"can_undo", canUndo},
      {"can_pause", canPause},
      {"can_resume", canResume},
      {"can_cancel", canCancel},
      {"can_retry", canRetry},
      {"priority", job.priority},
      {"control", job.control},
      {"attempt", job.attempt},
      {"max_attempts", job.max_attempts < 1 ? 1 : job.max_attempts},
      {"origin", job.origin.empty() ? "manual" : job.origin},
      {"idempotency_key", job.idempotency_key},
      {"error", job.error},
      {"verify_hash", job.verify_hash},
      {"backup_dir", job.backup_dir},
      {"source_dir", sourceDir},
      {"output_mode", job.output_mode.empty() ? "inplace" : job.output_mode},
      {"output_dir", job.output_dir},
      {"conflict_policy", job.conflict_policy.empty() ? "fail" : job.conflict_policy},
      {"rules", std::move(rules)},
      {"items", std::move(items)},
      {"progress", {
          {"total", totalCount},
          {"processed", processedCount},
          {"percent", totalCount > 0 ? (processedCount * 100) / totalCount : 0},
      }},
      {"summary", {
          {"done", doneCount},
          {"failed", failedCount},
          {"unchanged", unchangedCount},
          {"undone", undoneCount},
          {"undo_failed", undoFailedCount},
          {"pending", pendingCount},
          {"skipped", skippedCount},
          {"cancelled", cancelledCount},
      }},
  };
  data["item_count"] = totalCount;
  if (!includeItems) {
    data["items"] = nlohmann::json::array();
    data["items_omitted"] = true;
  }
  return data;
}

nlohmann::json LocalHub::Preview(const nlohmann::json& request,
                                 int& http_status, std::string& code,
                                 std::string& message) {
  std::vector<std::string> paths;
  RuleSet rules;
  Filters filters;
  std::string rawRules;
  bool allowDirectories = false;
  bool allowFiles = true;
  OutputOptions output;
  ConflictOptions conflict;
  NameOverrides overrides;
  if (!ParseRequest(request, paths, rules, filters, rawRules, code, message,
                    allowDirectories, allowFiles, output, conflict, overrides)) {
    return MakeError(http_status, 422, code, message);
  }
  // Optional window over the request's path list for first-batch / paged
  // previews. offset=0 and limit=0 (defaults) plan every path exactly like
  // before; a window plans only paths[offset, offset+limit) and reports
  // total/has_more/next_offset so a client can render the first page quickly
  // and keep fetching. BuildPlan receives the window's global start index so
  // numbering/random/UUID/name-list rules match a full-batch plan.
  // Cross-window duplicate-target detection is NOT performed: callers that
  // need exact duplicate_target conflicts must use the non-paged preview
  // (offset=0, limit=0); execution always re-plans the full batch.
  const int total = static_cast<int>(paths.size());
  int offset = ReadIntField(request, "offset", 0, 0, 100000000);
  int limit = ReadIntField(request, "limit", 0, 0, 100000000);
  if (offset > total) {
    offset = total;
  }
  const int remaining = total - offset;
  const int planned = (limit > 0 && limit < remaining) ? limit : remaining;
  std::vector<std::string> window;
  window.reserve(static_cast<std::size_t>(planned));
  for (int index = 0; index < planned; ++index) {
    window.push_back(paths[static_cast<std::size_t>(offset + index)]);
  }
  const Plan plan =
      BuildPlan(window, rules, filters, allowDirectories, output, allowFiles,
                conflict, overrides, static_cast<std::size_t>(offset));
  // summary=1 keeps the counts and drops the per-item rows (a large-batch
  // summary probe; the CLI --summary flag and HTTP ?summary=1 use this). The
  // item rows are not serialized at all in that mode, which keeps a
  // million-path summary probe bounded in memory.
  bool summaryOnly = false;
  if (request.is_object() && request.contains("summary")) {
    const auto& value = request["summary"];
    if (value.is_boolean()) {
      summaryOnly = value.get<bool>();
    } else if (value.is_string()) {
      const std::string text = value.get<std::string>();
      summaryOnly = text == "1" || text == "true" || text == "yes";
    } else if (value.is_number_integer()) {
      summaryOnly = value.get<int>() != 0;
    }
  }
  nlohmann::json data;
  if (summaryOnly) {
    data = nlohmann::json{
        {"items", nlohmann::json::array()},
        {"items_omitted", true},
        {"summary", {
            {"ready", plan.summary.ready},
            {"conflict", plan.summary.conflict},
            {"error", plan.summary.error},
            {"unchanged", plan.summary.unchanged},
            {"skipped", plan.summary.skipped},
        }},
    };
    if (!plan.warnings.empty()) {
      nlohmann::json warnings = nlohmann::json::array();
      for (const PlanWarning& warning : plan.warnings) {
        warnings.push_back({
            {"code", warning.code},
            {"message", warning.message},
            {"paths", warning.paths},
        });
      }
      data["warnings"] = std::move(warnings);
    }
  } else {
    data = PlanToJson(plan);
  }
  const bool hasMore = (offset + planned) < total;
  data["offset"] = offset;
  data["limit"] = limit;
  data["total"] = total;
  data["planned"] = planned;
  data["has_more"] = hasMore;
  data["next_offset"] = offset + planned;
  data["partial"] = (offset > 0) || hasMore;
  return MakeOk(std::move(data));
}

bool LocalHub::PrepareJobRecord(const nlohmann::json& request, bool async,
                                JobRecord& job, nlohmann::json& error,
                                int& http_status, std::string& code,
                                std::string& message) {
  std::vector<std::string> paths;
  RuleSet rules;
  Filters filters;
  std::string rawRules;
  bool allowDirectories = false;
  bool allowFiles = true;
  OutputOptions output;
  ConflictOptions conflict;
  NameOverrides overrides;
  if (!ParseRequest(request, paths, rules, filters, rawRules, code, message,
                    allowDirectories, allowFiles, output, conflict, overrides)) {
    error = MakeError(http_status, 422, code, message);
    return false;
  }
  if (paths.empty()) {
    error = MakeError(http_status, 422, "no_items", "no paths were provided");
    return false;
  }
  const Plan plan =
      BuildPlan(paths, rules, filters, allowDirectories, output, allowFiles,
                conflict, overrides);
  if (plan.summary.conflict > 0 || plan.summary.error > 0) {
    error = MakeError(http_status, 409, "plan_blocked",
                      "preview contains conflicts or errors", PlanToJson(plan));
    return false;
  }

  job = JobRecord{};
  job.id = GenerateRandomHex(16);
  if (job.id.empty()) {
    error = MakeError(http_status, 500, "random_failed",
                      "could not generate job id");
    return false;
  }
  job.created_at = UtcNowIso();
  job.updated_at = job.created_at;
  job.state = "running";
  job.rules_json = rawRules;
  job.output_mode = output.mode;
  job.output_dir = output.mode == "inplace" ? std::string() : output.dir;
  job.conflict_policy = conflict.policy;
  job.verify_hash = output.verify_hash;
  job.backup_dir = conflict.backup_dir;
  job.origin = ReadStringField(request, "origin", "manual");
  if (job.origin.empty()) {
    job.origin = "manual";
  }
  if (job.origin.size() > 200) {
    job.origin.resize(200);
  }
  job.idempotency_key = ReadStringField(request, "idempotency_key");
  if (job.idempotency_key.size() > 256) {
    error = MakeError(http_status, 422, "invalid_request",
                      "idempotency_key must be at most 256 characters");
    return false;
  }
  job.priority = ReadIntField(request, "priority", 0, -100000, 100000);
  job.max_attempts = ReadIntField(request, "max_attempts", 1, 1, 10);
  // The synchronous path counts its single attempt up front; async jobs are
  // counted when the worker starts executing them.
  job.attempt = async ? 0 : 1;
  job.item_count = static_cast<int>(plan.items.size());
  job.items.reserve(plan.items.size());
  for (const PlanItem& item : plan.items) {
    JobItemRecord record;
    record.index = static_cast<int>(item.index);
    record.source = item.source;
    record.target = item.target;
    if (item.state == PlanState::Unchanged) {
      record.status = "unchanged";
      record.code = "unchanged";
      record.message = "name would not change";
    } else if (item.state == PlanState::Skipped) {
      record.status = "skipped";
      record.code = item.code.empty() ? "filtered_out" : item.code;
      record.message = item.message.empty()
                           ? "file did not match the include/exclude filters"
                           : item.message;
    } else {
      record.status = "pending";
    }
    if (item.has_identity) {
      record.size = item.identity.size;
      record.last_write_filetime = item.identity.last_write_filetime;
      record.volume_serial = item.identity.volume_serial;
      record.file_index = item.identity.file_index;
    }
    job.items.push_back(std::move(record));
  }
  // OPS-002: when a folder and entries inside it are both selected, the inner
  // items must run before the folder itself. Renaming the folder first would
  // make every child source path stale (source_not_found); executing children
  // first keeps every source valid. Undo walks items in reverse order, so
  // persisting children first also makes undo rename the ancestor folder back
  // first, restoring the paths its children need.
  //
  // The reorder is stable: only an item that is a descendant of another
  // selected item moves in front of that ancestor; all other items keep their
  // relative order.
  {
    std::vector<JobItemRecord> ordered;
    ordered.reserve(job.items.size());
    bool reordered = false;
    for (JobItemRecord& record : job.items) {
      std::size_t insert_at = ordered.size();
      for (std::size_t position = 0; position < ordered.size(); ++position) {
        if (IsDescendantPath(record.source, ordered[position].source)) {
          insert_at = position;
          break;
        }
      }
      if (insert_at != ordered.size()) {
        reordered = true;
      }
      ordered.insert(ordered.begin() +
                         static_cast<std::vector<JobItemRecord>::difference_type>(
                             insert_at),
                     std::move(record));
    }
    if (reordered) {
      for (std::size_t position = 0; position < ordered.size(); ++position) {
        ordered[position].index = static_cast<int>(position);
      }
    }
    job.items = std::move(ordered);
  }
  return true;
}

nlohmann::json LocalHub::Apply(const nlohmann::json& request,
                               int& http_status, std::string& code,
                               std::string& message) {
  http_status = 200;
  if (request.is_object() && request.contains("async") &&
      request["async"].is_boolean() && request["async"].get<bool>()) {
    return ApplyAsync(request, http_status, code, message);
  }
  const std::string idempotencyKey =
      ReadStringField(request, "idempotency_key");
  if (!idempotencyKey.empty()) {
    std::string existingId;
    std::string ignoredCode;
    std::string ignoredMessage;
    if (store_.FindJobIdByIdempotencyKey(idempotencyKey, existingId,
                                         ignoredCode, ignoredMessage)) {
      JobRecord existing;
      if (store_.GetJob(existingId, existing, code, message)) {
        nlohmann::json data = JobToJson(existing);
        data["idempotent_replay"] = true;
        return MakeOk(std::move(data));
      }
    }
  }
  std::lock_guard<std::mutex> lock(job_mutex_);
  CrossProcessApplyLock processLock;
  if (!processLock.locked()) {
    return MakeError(http_status, 409, "busy",
                     "another rename operation is in progress");
  }
  JobRecord job;
  nlohmann::json error;
  if (!PrepareJobRecord(request, false, job, error, http_status, code,
                        message)) {
    return error;
  }
  // Register the active job + control object before the row exists so the
  // worker cannot claim it and pause/cancel requests observe it atomically.
  auto control = std::make_shared<ExecutionControl>();
  {
    std::lock_guard<std::mutex> controlLock(control_mutex_);
    controls_[job.id] = control;
    sync_job_id_ = job.id;
  }
  if (!store_.CreateJob(job, code, message)) {
    ReleaseActive(job.id, true);
    return MakeError(http_status, 500, code, message);
  }
  const JobExecutionResult result = RunJobItems(job, control, false);
  ReleaseActive(job.id, true);
  if (result.store_error) {
    std::string ignoredCode;
    std::string ignoredMessage;
    store_.SetJobState(job.id, "partial", ignoredCode, ignoredMessage);
    return MakeError(http_status, 500, "db_error", result.error_message);
  }
  JobRecord finalJob;
  if (!store_.GetJob(job.id, finalJob, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(JobToJson(finalJob));
}

nlohmann::json LocalHub::ApplyAsync(const nlohmann::json& request,
                                    int& http_status, std::string& code,
                                    std::string& message) {
  http_status = 200;
  const std::string idempotencyKey =
      ReadStringField(request, "idempotency_key");
  auto replay = [&]() -> std::optional<nlohmann::json> {
    if (idempotencyKey.empty()) {
      return std::nullopt;
    }
    std::string existingId;
    std::string ignoredCode;
    std::string ignoredMessage;
    if (!store_.FindJobIdByIdempotencyKey(idempotencyKey, existingId,
                                          ignoredCode, ignoredMessage)) {
      return std::nullopt;
    }
    JobRecord existing;
    if (!store_.GetJob(existingId, existing, code, message)) {
      return std::nullopt;
    }
    nlohmann::json data = JobToJson(existing);
    data["idempotent_replay"] = true;
    return MakeOk(std::move(data));
  };
  if (auto replayed = replay(); replayed.has_value()) {
    return *replayed;
  }
  JobRecord job;
  nlohmann::json error;
  if (!PrepareJobRecord(request, true, job, error, http_status, code,
                        message)) {
    return error;
  }
  if (!store_.CreateJob(job, code, message)) {
    // A concurrent request with the same idempotency key may have won the
    // unique index race; replay its job instead of failing.
    if (auto replayed = replay(); replayed.has_value()) {
      return *replayed;
    }
    return MakeError(http_status, 500, code, message);
  }
  NotifyWorker();
  return MakeOk(JobToJson(job));
}

LocalHub::JobExecutionResult LocalHub::RunJobItems(
    JobRecord& job, const std::shared_ptr<ExecutionControl>& control,
    bool from_worker) {
  (void)from_worker;
  JobExecutionResult result;
  const std::string mode = job.output_mode.empty() ? "inplace" : job.output_mode;
  const std::string policy =
      job.conflict_policy.empty() ? "fail" : job.conflict_policy;
  FsPath backupRoot;
  if (policy == "replace") {
    const FsPath base =
        job.backup_dir.empty()
            ? Utf8ToPath(GetDefaultDataDirectory()) / L"backups"
            : Utf8ToPath(job.backup_dir);
    backupRoot = base / Utf8ToPath(job.id);
  }
  std::string storeErrorCode;
  std::string storeErrorMessage;
  // Test-only pacing hook: lets queue/control tests observe item boundaries
  // deterministically without slowing normal execution. Ignored unless
  // RH_TEST_ITEM_DELAY_MS is set to a positive number of milliseconds.
  int testDelayMs = 0;
#ifdef _WIN32
  {
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, "RH_TEST_ITEM_DELAY_MS") == 0 &&
        value != nullptr) {
      testDelayMs = std::atoi(value);
      std::free(value);
    }
  }
#endif
  testDelayMs = std::clamp(testDelayMs, 0, 5000);
  auto count_status = [&](const char* status) {
    int count = 0;
    for (const JobItemRecord& item : job.items) {
      if (item.status == status) {
        ++count;
      }
    }
    return count;
  };

  for (;;) {
    bool paused = false;
    bool cancelled = false;
    bool stopped = false;
    for (std::size_t index = 0; index < job.items.size(); ++index) {
      JobItemRecord& record = job.items[index];
      if (record.status != "pending") {
        continue;
      }
      // SAFE-006: control flags are only observed at item (transaction)
      // boundaries so a partially completed item is always left consistent.
      if (control) {
        if (control->stop.load()) {
          stopped = true;
          break;
        }
        if (control->cancel.load()) {
          cancelled = true;
          break;
        }
        if (control->pause.load()) {
          paused = true;
          break;
        }
      }
      if (testDelayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(testDelayMs));
        if (control) {
          if (control->stop.load()) {
            stopped = true;
            break;
          }
          if (control->cancel.load()) {
            cancelled = true;
            break;
          }
          if (control->pause.load()) {
            paused = true;
            break;
          }
        }
      }
      DebugApplyLog("start index=" + std::to_string(record.index) +
                    " source=" + record.source);
      std::string failureCode;
      std::string failureMessage;
      const FsPath sourcePath = Utf8ToPath(record.source);
      const FsPath targetPath = Utf8ToPath(record.target);
      FileIdentity expected;
      expected.valid = record.file_index != 0;
      expected.size = record.size;
      expected.last_write_filetime = record.last_write_filetime;
      expected.volume_serial = record.volume_serial;
      expected.file_index = record.file_index;
      // One open supplies existence and identity. The previous code stat'ed
      // the source first and then opened it again; at 10k items that extra
      // metadata call per item is measurable under real-time AV filtering.
      const auto currentIdentity = GetFileIdentity(sourcePath);
      if (!currentIdentity.has_value() && !PathExists(sourcePath)) {
        failureCode = "source_not_found";
        failureMessage = "source no longer exists";
      } else if (!currentIdentity.has_value() ||
                 !SameExecutionIdentity(expected, *currentIdentity)) {
        failureCode = "source_changed";
        failureMessage = "source changed since preview";
      } else {
        bool backedUp = false;
        FsPath backupPath;
        // Only policies that must inspect or back up an existing target need a
        // pre-flight stat. For the default "fail" policy the rename/move/copy
        // primitive itself refuses to overwrite, so let it report
        // target_exists and save one metadata call per item. A case-only
        // rename is accepted by MoveFileExW directly.
        const bool needsTargetInspection =
            policy == "replace" || policy == "skip" || policy == "suffix";
        if (needsTargetInspection) {
          const bool targetExists = PathExists(targetPath);
          bool caseOnlyTarget = false;
          if (targetExists) {
            const auto targetIdentity = GetFileIdentity(targetPath);
            caseOnlyTarget = targetIdentity.has_value() &&
                             SameIdentity(*currentIdentity, *targetIdentity);
          }
          if (targetExists && !caseOnlyTarget) {
            if (policy == "replace") {
              std::error_code directoryError;
              std::filesystem::create_directories(backupRoot, directoryError);
              if (directoryError) {
                failureCode = "backup_failed";
                failureMessage = "could not create backup directory";
              } else {
                backupPath =
                    backupRoot /
                    Utf8ToPath(std::to_string(record.index) + "-" +
                               PathToUtf8(targetPath.filename()));
                std::string backupCode;
                std::string backupMessage;
                if (MovePathNoReplace(targetPath, backupPath, backupCode,
                                      backupMessage)) {
                  backedUp = true;
                  record.backup = PathToUtf8(backupPath);
                  store_.SetItemBackup(job.id, record.index, record.backup,
                                       storeErrorCode, storeErrorMessage);
                } else {
                  failureCode = "backup_failed";
                  failureMessage = backupMessage;
                }
              }
            } else {
              failureCode = "target_exists";
              failureMessage = "target already exists";
            }
          }
        }
        if (failureCode.empty()) {
            std::string operationCode;
            std::string operationMessage;
            bool operated = false;
            if (mode == "copy") {
              operated = CopyPathNoReplace(sourcePath, targetPath,
                                           operationCode, operationMessage);
            } else if (mode == "move") {
              operated = MovePathNoReplace(sourcePath, targetPath,
                                           operationCode, operationMessage);
            } else {
              operated = RenameNoReplace(sourcePath, targetPath,
                                         operationCode, operationMessage);
            }
            if (operated && job.verify_hash && !IsDirectory(sourcePath)) {
              // OPS-004 test-only injection: corrupt the copy before hashing.
              // Default off; never affects normal runs.
              if (mode == "copy" && TestCopyCorruptEnabled()) {
                CorruptFileForTest(targetPath);
              }
              const std::string sourceHash = FileSha256Hex(record.source);
              const std::string targetHash = FileSha256Hex(record.target);
              if (sourceHash.empty() || targetHash.empty() ||
                  sourceHash != targetHash) {
                std::string removeCode;
                std::string removeMessage;
                RemovePath(targetPath, removeCode, removeMessage);
                operated = false;
                operationCode = "hash_mismatch";
                operationMessage = "copied file hash did not match source";
              }
            }
            if (!operated) {
              failureCode = operationCode;
              failureMessage = operationCode == "target_exists"
                                   ? "target already exists"
                                   : operationMessage;
              if (backedUp) {
                std::string restoreCode;
                std::string restoreMessage;
                if (MovePathNoReplace(backupPath, targetPath, restoreCode,
                                      restoreMessage)) {
                  record.backup.clear();
                  store_.SetItemBackup(job.id, record.index, "", storeErrorCode,
                                       storeErrorMessage);
                } else {
                  failureMessage +=
                      "; backup kept at " + PathToUtf8(backupPath);
                }
              }
            }
        }
      }
      if (failureCode.empty()) {
        record.status = "done";
        record.code.clear();
        record.message.clear();
      } else {
        record.status = "failed";
        record.code = failureCode;
        record.message = failureMessage;
      }
      if (!store_.SetItemStatus(job.id, record.index, record.status,
                                record.code, record.message, storeErrorCode,
                                storeErrorMessage)) {
        DebugApplyLog("set status failed index=" + std::to_string(index) +
                      " code=" + storeErrorCode);
        break;
      }
      DebugApplyLog("done index=" + std::to_string(record.index) +
                    " status=" + record.status);
    }

    if (!storeErrorCode.empty()) {
      result.store_error = true;
      result.error_code = storeErrorCode;
      result.error_message = storeErrorMessage;
      result.state = "partial";
      return result;
    }

    const int doneCount = count_status("done");
    const int failedCount = count_status("failed");
    std::string ignoredCode;
    std::string ignoredMessage;

    if (stopped) {
      // Process is shutting down: record remaining items as interrupted so a
      // restart never re-runs them silently.
      int interrupted = 0;
      for (JobItemRecord& record : job.items) {
        if (record.status != "pending") {
          continue;
        }
        record.status = "failed";
        record.code = "interrupted";
        record.message = "process exited before this item completed";
        ++interrupted;
        store_.SetItemStatus(job.id, record.index, record.status, record.code,
                             record.message, ignoredCode, ignoredMessage);
      }
      const std::string finalState = doneCount > 0 ? "partial" : "failed";
      store_.SetJobStateAndControl(job.id, finalState, "", ignoredCode,
                                   ignoredMessage);
      store_.SetJobError(job.id, "runtime stopped before the job completed",
                         ignoredCode, ignoredMessage);
      result.state = finalState;
      result.done = doneCount;
      result.failed = failedCount + interrupted;
      result.interrupted = true;
      return result;
    }
    if (cancelled) {
      int cancelledItems = 0;
      store_.CancelPendingItems(job.id, cancelledItems, ignoredCode,
                                ignoredMessage);
      for (JobItemRecord& record : job.items) {
        if (record.status == "pending") {
          record.status = "cancelled";
          record.code = "job_cancelled";
          record.message = "job was cancelled before this item ran";
        }
      }
      store_.SetJobStateAndControl(job.id, "cancelled", "", ignoredCode,
                                   ignoredMessage);
      result.state = "cancelled";
      result.done = doneCount;
      result.failed = failedCount;
      result.cancelled = cancelledItems;
      result.cancelled_by_user = true;
      return result;
    }
    if (paused) {
      store_.SetJobStateAndControl(job.id, "paused", "", ignoredCode,
                                   ignoredMessage);
      result.state = "paused";
      result.done = doneCount;
      result.failed = failedCount;
      result.paused = true;
      return result;
    }
    if (failedCount == 0) {
      store_.SetJobStateAndControl(job.id, "succeeded", "", ignoredCode,
                                   ignoredMessage);
      result.state = "succeeded";
      result.done = doneCount;
      result.failed = 0;
      return result;
    }
    // ENT-012: bounded automatic retry of failed items.
    if (job.attempt < job.max_attempts) {
      ++job.attempt;
      store_.SetJobAttempt(job.id, job.attempt, ignoredCode, ignoredMessage);
      int reset = 0;
      store_.ResetItemsForRetry(job.id, reset, ignoredCode, ignoredMessage);
      if (reset > 0) {
        for (JobItemRecord& record : job.items) {
          if (record.status == "failed") {
            record.status = "pending";
            record.code.clear();
            record.message.clear();
          }
        }
        DebugApplyLog("auto retry attempt=" + std::to_string(job.attempt));
        continue;
      }
    }
    const std::string finalState = doneCount > 0 ? "partial" : "failed";
    store_.SetJobStateAndControl(job.id, finalState, "", ignoredCode,
                                 ignoredMessage);
    result.state = finalState;
    result.done = doneCount;
    result.failed = failedCount;
    return result;
  }
}

void LocalHub::ExecuteJob(const std::string& job_id,
                          const std::shared_ptr<ExecutionControl>& control) {
  JobRecord job;
  std::string code;
  std::string message;
  if (!store_.GetJob(job_id, job, code, message)) {
    return;
  }
  // Honour control flags persisted before the worker claimed the job.
  if (job.control == "cancel") {
    control->cancel.store(true);
  }
  if (job.control == "pause") {
    control->pause.store(true);
  }
  std::string ignoredCode;
  std::string ignoredMessage;
  if (control->cancel.load()) {
    int cancelledItems = 0;
    store_.CancelPendingItems(job_id, cancelledItems, ignoredCode,
                              ignoredMessage);
    store_.SetJobStateAndControl(job_id, "cancelled", "", ignoredCode,
                                 ignoredMessage);
    return;
  }
  if (control->pause.load()) {
    store_.SetJobStateAndControl(job_id, "paused", "", ignoredCode,
                                 ignoredMessage);
    return;
  }
  CrossProcessApplyLock processLock;
  if (!processLock.locked()) {
    // Another process is renaming right now. Requeue the job and let the
    // worker retry after a short delay; never run two apply operations at
    // once.
    if (control->cancel.load()) {
      int cancelledItems = 0;
      store_.CancelPendingItems(job_id, cancelledItems, ignoredCode,
                                ignoredMessage);
      store_.SetJobStateAndControl(job_id, "cancelled", "", ignoredCode,
                                   ignoredMessage);
    } else if (control->pause.load()) {
      store_.SetJobStateAndControl(job_id, "paused", "", ignoredCode,
                                   ignoredMessage);
    } else {
      store_.SetJobStateAndControl(job_id, "running", "", ignoredCode,
                                   ignoredMessage);
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return;
  }
  // Pause/cancel may have arrived while waiting for the cross-process lock.
  if (control->cancel.load()) {
    int cancelledItems = 0;
    store_.CancelPendingItems(job_id, cancelledItems, ignoredCode,
                              ignoredMessage);
    store_.SetJobStateAndControl(job_id, "cancelled", "", ignoredCode,
                                 ignoredMessage);
    return;
  }
  if (control->pause.load()) {
    store_.SetJobStateAndControl(job_id, "paused", "", ignoredCode,
                                 ignoredMessage);
    return;
  }
  // Count this execution attempt and clear any stale error/control.
  ++job.attempt;
  store_.SetJobAttempt(job_id, job.attempt, ignoredCode, ignoredMessage);
  store_.SetJobStateAndControl(job_id, "running", "", ignoredCode,
                               ignoredMessage);
  store_.SetJobError(job_id, "", ignoredCode, ignoredMessage);
  RunJobItems(job, control, true);
}

void LocalHub::WorkerLoop() {
  for (;;) {
    std::string jobId;
    std::shared_ptr<ExecutionControl> control;
    {
      std::unique_lock<std::mutex> lock(control_mutex_);
      if (stop_worker_) {
        break;
      }
      if (!sync_job_id_.empty()) {
        // A synchronous Apply/Undo is using the executor; do not claim work.
        worker_cv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
          return stop_worker_ || sync_job_id_.empty();
        });
        continue;
      }
      std::string code;
      std::string message;
      if (!store_.NextQueuedJob(jobId, code, message)) {
        worker_cv_.wait_for(lock, std::chrono::milliseconds(100), [&] {
          return stop_worker_ || worker_wake_;
        });
        worker_wake_ = false;
        continue;
      }
      control = std::make_shared<ExecutionControl>();
      controls_[jobId] = control;
      active_job_id_ = jobId;
    }
    ExecuteJob(jobId, control);
    {
      std::lock_guard<std::mutex> lock(control_mutex_);
      if (active_job_id_ == jobId) {
        active_job_id_.clear();
      }
      controls_.erase(jobId);
      worker_wake_ = false;
      control_cv_.notify_all();
    }
  }
}

void LocalHub::NotifyWorker() {
  std::lock_guard<std::mutex> lock(control_mutex_);
  worker_wake_ = true;
  worker_cv_.notify_all();
}

void LocalHub::ReleaseActive(const std::string& job_id, bool remove_control) {
  std::lock_guard<std::mutex> lock(control_mutex_);
  if (active_job_id_ == job_id) {
    active_job_id_.clear();
  }
  if (sync_job_id_ == job_id) {
    sync_job_id_.clear();
  }
  if (remove_control) {
    controls_.erase(job_id);
  }
  worker_cv_.notify_all();
  control_cv_.notify_all();
}

nlohmann::json LocalHub::ControlError(int& http_status, int status,
                                      const std::string& error_code,
                                      const std::string& message,
                                      const JobRecord* job) const {
  if (job != nullptr) {
    return MakeError(http_status, status, error_code, message,
                     JobToJson(*job));
  }
  return MakeError(http_status, status, error_code, message);
}

nlohmann::json LocalHub::JobResult(const std::string& job_id,
                                   int& http_status, std::string& code,
                                   std::string& message) {
  http_status = 200;
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  return MakeOk(JobToJson(job));
}

nlohmann::json LocalHub::PauseJob(const std::string& job_id,
                                  int& http_status, std::string& code,
                                  std::string& message) {
  http_status = 200;
  std::unique_lock<std::mutex> lock(control_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  if (job.state == "paused") {
    return MakeOk(JobToJson(job));
  }
  if (job.state != "running") {
    return ControlError(
        http_status, 409, "invalid_state",
        "job cannot be paused in state '" + job.state + "'", &job);
  }
  const bool active = active_job_id_ == job_id || sync_job_id_ == job_id;
  if (!active) {
    // Queued job: pause immediately. Holding control_mutex_ stops the worker
    // from claiming the job concurrently.
    if (!store_.SetJobStateAndControl(job_id, "paused", "", code, message)) {
      return MakeError(http_status, 500, code, message);
    }
    lock.unlock();
    return JobResult(job_id, http_status, code, message);
  }
  auto control = controls_[job_id];
  if (control) {
    control->pause.store(true);
  }
  if (!store_.SetJobControl(job_id, "pause", code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  lock.unlock();
  // Wait briefly for the worker to reach the next item boundary.
  {
    std::unique_lock<std::mutex> waitLock(control_mutex_);
    control_cv_.wait_for(waitLock, std::chrono::milliseconds(2000),
                         [&] {
                           return active_job_id_ != job_id &&
                                  sync_job_id_ != job_id;
                         });
  }
  return JobResult(job_id, http_status, code, message);
}

nlohmann::json LocalHub::ResumeJob(const std::string& job_id,
                                   int& http_status, std::string& code,
                                   std::string& message) {
  http_status = 200;
  std::unique_lock<std::mutex> lock(control_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  if (job.state == "paused") {
    if (!store_.SetJobStateAndControl(job_id, "running", "", code, message)) {
      return MakeError(http_status, 500, code, message);
    }
    worker_wake_ = true;
    worker_cv_.notify_all();
    lock.unlock();
    return JobResult(job_id, http_status, code, message);
  }
  if (job.state == "running") {
    if (job.control == "pause") {
      auto control = controls_[job_id];
      if (control) {
        control->pause.store(false);
      }
      if (!store_.SetJobControl(job_id, "", code, message)) {
        return MakeError(http_status, 500, code, message);
      }
      lock.unlock();
      return JobResult(job_id, http_status, code, message);
    }
    return MakeOk(JobToJson(job));
  }
  return ControlError(
      http_status, 409, "invalid_state",
      "job cannot be resumed in state '" + job.state + "'", &job);
}

nlohmann::json LocalHub::CancelJob(const std::string& job_id,
                                   int& http_status, std::string& code,
                                   std::string& message) {
  http_status = 200;
  std::unique_lock<std::mutex> lock(control_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  if (job.state == "cancelled") {
    return MakeOk(JobToJson(job));
  }
  if (!JobIsActiveState(job.state)) {
    return ControlError(
        http_status, 409, "invalid_state",
        "job is already finished and cannot be cancelled", &job);
  }
  const bool active = active_job_id_ == job_id || sync_job_id_ == job_id;
  if (!active) {
    // Queued or paused job: nothing is executing, so finalize immediately.
    std::string ignoredCode;
    std::string ignoredMessage;
    store_.SetJobStateAndControl(job_id, "cancelling", "cancel", ignoredCode,
                                 ignoredMessage);
    int cancelledItems = 0;
    store_.CancelPendingItems(job_id, cancelledItems, ignoredCode,
                              ignoredMessage);
    store_.SetJobStateAndControl(job_id, "cancelled", "", ignoredCode,
                                 ignoredMessage);
    lock.unlock();
    return JobResult(job_id, http_status, code, message);
  }
  auto control = controls_[job_id];
  if (control) {
    control->cancel.store(true);
  }
  if (!store_.SetJobStateAndControl(job_id, "cancelling", "cancel", code,
                                    message)) {
    return MakeError(http_status, 500, code, message);
  }
  lock.unlock();
  {
    std::unique_lock<std::mutex> waitLock(control_mutex_);
    control_cv_.wait_for(waitLock, std::chrono::milliseconds(3000),
                         [&] {
                           return active_job_id_ != job_id &&
                                  sync_job_id_ != job_id;
                         });
  }
  return JobResult(job_id, http_status, code, message);
}

nlohmann::json LocalHub::RetryJob(const std::string& job_id,
                                  int& http_status, std::string& code,
                                  std::string& message) {
  http_status = 200;
  std::unique_lock<std::mutex> lock(control_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  if (active_job_id_ == job_id || sync_job_id_ == job_id ||
      JobIsActiveState(job.state)) {
    return ControlError(
        http_status, 409, "job_active",
        "job is still active; cancel it or wait before retrying", &job);
  }
  if (job.state != "failed" && job.state != "cancelled" &&
      job.state != "partial") {
    return ControlError(
        http_status, 409, "nothing_to_retry",
        "job in state '" + job.state + "' cannot be retried", &job);
  }
  std::string ignoredCode;
  std::string ignoredMessage;
  int reset = 0;
  if (!store_.ResetItemsForRetry(job_id, reset, ignoredCode, ignoredMessage)) {
    return MakeError(http_status, 500, ignoredCode, ignoredMessage);
  }
  if (reset == 0) {
    bool hasPending = false;
    for (const JobItemRecord& item : job.items) {
      if (item.status == "pending") {
        hasPending = true;
      }
    }
    if (!hasPending) {
      return ControlError(
          http_status, 409, "nothing_to_retry",
          "job has no failed or cancelled items to retry", &job);
    }
  }
  store_.SetJobError(job_id, "", ignoredCode, ignoredMessage);
  if (!store_.SetJobStateAndControl(job_id, "running", "", code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  worker_wake_ = true;
  worker_cv_.notify_all();
  lock.unlock();
  return JobResult(job_id, http_status, code, message);
}

nlohmann::json LocalHub::SetJobPriority(const std::string& job_id,
                                        int priority, int& http_status,
                                        std::string& code,
                                        std::string& message) {
  http_status = 200;
  if (priority < -100000) {
    priority = -100000;
  } else if (priority > 100000) {
    priority = 100000;
  }
  std::unique_lock<std::mutex> lock(control_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  if (JobIsTerminalState(job.state)) {
    return ControlError(http_status, 409, "invalid_state",
                        "priority of a finished job cannot be changed", &job);
  }
  if (!store_.SetJobPriority(job_id, priority, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  lock.unlock();
  return JobResult(job_id, http_status, code, message);
}

nlohmann::json LocalHub::AutomationStatus() {
  if (!automation_) {
    return nlohmann::json{{"ok", false},
                          {"code", "not_initialized"},
                          {"message", "automation runtime is not initialized"}};
  }
  nlohmann::json data = automation_->Status();
  if (!automation_load_error_.empty()) {
    data["load_error"] = automation_load_error_;
  }
  return MakeOk(std::move(data));
}

nlohmann::json LocalHub::AutomationConfig() {
  if (!automation_) {
    return nlohmann::json{{"ok", false},
                          {"code", "not_initialized"},
                          {"message", "automation runtime is not initialized"}};
  }
  return MakeOk(automation_->Config());
}

nlohmann::json LocalHub::AutomationSaveConfig(const nlohmann::json& config,
                                              int& http_status,
                                              std::string& code,
                                              std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  std::string saveCode;
  std::string saveMessage;
  if (!automation_->SaveConfig(config, saveCode, saveMessage)) {
    code = saveCode;
    message = saveMessage;
    const int status = (saveCode == "io_error" || saveCode == "config_write_failed")
                           ? 500
                           : 422;
    return MakeError(http_status, status, saveCode, saveMessage);
  }
  nlohmann::json data = {
      {"saved", true},
      {"status", automation_->Status()},
  };
  return MakeOk(std::move(data));
}

nlohmann::json LocalHub::AutomationStart(int& http_status, std::string& code,
                                         std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  if (!automation_->Start(code, message)) {
    const int status = code == "config_invalid" ? 422 : 500;
    return MakeError(http_status, status, code, message);
  }
  return MakeOk(automation_->Status());
}

nlohmann::json LocalHub::AutomationStop(int& http_status, std::string& code,
                                        std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  if (!automation_->Stop(code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(automation_->Status());
}

nlohmann::json LocalHub::AutomationRun(const nlohmann::json& request,
                                       int& http_status, std::string& code,
                                       std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  if (!request.is_object() || !request.contains("task_id") ||
      !request["task_id"].is_string()) {
    return MakeError(http_status, 422, "invalid_request",
                     "task_id is required");
  }
  const std::string taskId = request["task_id"].get<std::string>();
  const int waitMs = ReadIntField(request, "wait_ms", 10000, 0, 60000);
  return automation_->RunNow(taskId, waitMs, http_status, code, message);
}

nlohmann::json LocalHub::AutomationEvents(int limit, int& http_status,
                                          std::string& code,
                                          std::string& message) {
  http_status = 200;
  (void)code;
  (void)message;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  return MakeOk(nlohmann::json{{"events", automation_->Events(limit)}});
}

nlohmann::json LocalHub::AutomationClearEvents(int& http_status,
                                               std::string& code,
                                               std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  if (!automation_->ClearEvents(code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(nlohmann::json{{"cleared", true}});
}

nlohmann::json LocalHub::AutomationWatchControl(const std::string& watch_id,
                                                bool pause, int& http_status,
                                                std::string& code,
                                                std::string& message) {
  http_status = 200;
  if (!automation_) {
    return MakeError(http_status, 500, "not_initialized",
                     "automation runtime is not initialized");
  }
  const bool ok = pause ? automation_->PauseWatch(watch_id, code, message)
                        : automation_->ResumeWatch(watch_id, code, message);
  if (!ok) {
    const int status = code == "watch_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  return MakeOk(automation_->Status());
}
nlohmann::json LocalHub::Undo(const std::string& job_id, int& http_status,
                              std::string& code, std::string& message) {
  http_status = 200;
  std::lock_guard<std::mutex> lock(job_mutex_);
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  // A running/paused/cancelling job can still change files; only terminal
  // jobs may be undone. (An async job does not hold job_mutex_, so this check
  // is what protects it.)
  if (JobIsActiveState(job.state)) {
    return MakeError(http_status, 409, "job_active",
                     "job is still active; pause/cancel it or wait before undo",
                     JobToJson(job));
  }
  CrossProcessApplyLock processLock;
  if (!processLock.locked()) {
    return MakeError(http_status, 409, "busy",
                     "another rename operation is in progress");
  }
  int attempted = 0;
  int failed = 0;
  std::string storeErrorCode;
  std::string storeErrorMessage;
  const std::string undoMode =
      job.output_mode.empty() ? "inplace" : job.output_mode;
  for (auto iterator = job.items.rbegin(); iterator != job.items.rend();
       ++iterator) {
    JobItemRecord& item = *iterator;
    if (item.status != "done" && item.status != "undo_failed") {
      continue;
    }
    ++attempted;
    std::string failureCode;
    std::string failureMessage;
    const FsPath sourcePath = Utf8ToPath(item.source);
    const FsPath targetPath = Utf8ToPath(item.target);
    // SAFE-003: a replace item whose backup has disappeared must fail before
    // the renamed file is moved back, so the item stays in its post-apply
    // state (and can be retried once the backup is restored) instead of being
    // left half-undone.
    const bool backupMissing =
        !item.backup.empty() && !PathExists(Utf8ToPath(item.backup));
    const auto currentIdentity = GetFileIdentity(targetPath);
    if (backupMissing) {
      failureCode = "undo_backup_missing";
      failureMessage = "backup file no longer exists";
    } else if (!currentIdentity.has_value() && !PathExists(targetPath)) {
      failureCode = "undo_target_missing";
      failureMessage = "renamed file no longer exists";
    } else {
      // A cross-volume move is a copy followed by removing the source, so the
      // moved entry has a new file index (and volume). Verify such items with
      // the preserved size + last-write metadata instead of the full identity;
      // same-volume moves keep the strict identity check.
      const bool crossVolumeMove =
          undoMode == "move" && item.volume_serial != 0 &&
          currentIdentity.has_value() &&
          currentIdentity->volume_serial != item.volume_serial;
      const bool identityMatches =
          currentIdentity.has_value() &&
          SameUndoIdentity(item, *currentIdentity, undoMode, crossVolumeMove);
      if (!identityMatches) {
        failureCode = "undo_target_changed";
        failureMessage = "renamed file changed after execution";
      } else if (undoMode == "copy") {
        std::string removeCode;
        std::string removeMessage;
        if (!RemovePath(targetPath, removeCode, removeMessage)) {
          failureCode = removeCode;
          failureMessage = removeMessage;
        }
      } else {
        // Let the no-replace primitive decide whether the original path is
        // occupied: MoveFileExW without REPLACE_EXISTING refuses an existing
        // target, and a case-only alias of the same entry is accepted. This
        // avoids two extra metadata opens per item compared with the previous
        // PathExists + IsSameFile pre-check.
        std::string renameCode;
        std::string renameMessage;
        const bool restored =
            undoMode == "move"
                ? MovePathNoReplace(targetPath, sourcePath, renameCode,
                                    renameMessage)
                : RenameNoReplace(targetPath, sourcePath, renameCode,
                                  renameMessage);
        if (!restored) {
          if (renameCode == "target_exists") {
            failureCode = "undo_source_exists";
            failureMessage = "original path is now occupied";
          } else {
            failureCode = renameCode;
            failureMessage = renameMessage;
          }
        }
      }
    }
    if (failureCode.empty() && !item.backup.empty()) {
      const FsPath backupPath = Utf8ToPath(item.backup);
      // SAFE-003 test-only injection: occupy the target path right before the
      // backup is restored (otherwise only reachable through a concurrent
      // race). Default off.
      if (TestUndoOccupyTargetEnabled() && !PathExists(targetPath)) {
        WriteTestPlaceholder(targetPath);
      }
      if (!PathExists(backupPath)) {
        failureCode = "undo_backup_missing";
        failureMessage = "backup file no longer exists";
      } else if (PathExists(targetPath)) {
        failureCode = "undo_backup_target_exists";
        failureMessage = "target path is occupied while restoring backup";
      } else {
        std::string restoreCode;
        std::string restoreMessage;
        if (!MovePathNoReplace(backupPath, targetPath, restoreCode,
                               restoreMessage)) {
          failureCode =
              restoreCode.empty() ? "undo_backup_restore_failed" : restoreCode;
          failureMessage =
              restoreMessage + "; backup kept at " + PathToUtf8(backupPath);
          // Keep the item consistent: put the renamed entry back at the target
          // path so the item is not left half-undone. The backup is kept.
          if (undoMode != "copy") {
            std::string rollbackCode;
            std::string rollbackMessage;
            const bool rolledBack =
                undoMode == "move"
                    ? MovePathNoReplace(sourcePath, targetPath, rollbackCode,
                                        rollbackMessage)
                    : RenameNoReplace(sourcePath, targetPath, rollbackCode,
                                      rollbackMessage);
            if (!rolledBack) {
              failureMessage +=
                  "; could not put the renamed file back at the target path: " +
                  rollbackMessage;
            }
          }
        } else {
          item.backup.clear();
          store_.SetItemBackup(job.id, item.index, "", storeErrorCode,
                               storeErrorMessage);
        }
      }
    }
    if (failureCode.empty()) {
      item.status = "undone";
      item.code.clear();
      item.message.clear();
    } else {
      item.status = "undo_failed";
      item.code = failureCode;
      item.message = failureMessage;
      ++failed;
    }
    if (!store_.SetItemStatus(job.id, item.index, item.status, item.code,
                              item.message, storeErrorCode,
                              storeErrorMessage)) {
      break;
    }
  }
  if (!storeErrorCode.empty()) {
    return MakeError(http_status, 500, "db_error", storeErrorMessage);
  }
  if (attempted == 0) {
    return MakeError(http_status, 409, "nothing_to_undo",
                     "job has no executed items to undo");
  }
  const std::string finalState = failed == 0 ? "undone" : "undo_partial";
  if (!store_.SetJobState(job.id, finalState, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  JobRecord finalJob;
  if (!store_.GetJob(job.id, finalJob, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(JobToJson(finalJob));
}

nlohmann::json LocalHub::Jobs(int limit, int& http_status, std::string& code,
                              std::string& message) {
  http_status = 200;
  JobListQuery query;
  query.limit = limit;
  return Jobs(query, http_status, code, message);
}

nlohmann::json LocalHub::Jobs(const JobListQuery& query, int& http_status,
                              std::string& code, std::string& message) {
  http_status = 200;
  std::vector<JobSummary> summaries;
  if (!store_.ListJobs(query, summaries, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  nlohmann::json jobs = nlohmann::json::array();
  for (const JobSummary& summary : summaries) {
    std::string sourceDir;
    if (!summary.first_source.empty()) {
      sourceDir = PathToUtf8(Utf8ToPath(summary.first_source).parent_path());
    }
    jobs.push_back({
        {"id", summary.id},
        {"created_at", summary.created_at},
        {"updated_at", summary.updated_at},
        {"state", summary.state},
        {"item_count", summary.item_count},
        {"source_dir", sourceDir},
        {"priority", summary.priority},
        {"control", summary.control},
        {"attempt", summary.attempt},
        {"max_attempts", summary.max_attempts < 1 ? 1 : summary.max_attempts},
        {"origin", summary.origin.empty() ? "manual" : summary.origin},
        {"done_count", summary.done_count},
        {"failed_count", summary.failed_count},
    });
  }
  return MakeOk(nlohmann::json{{"jobs", std::move(jobs)}});
}

nlohmann::json LocalHub::ClearJobs(int& deleted, int& http_status,
                                   std::string& code, std::string& message) {
  http_status = 200;
  std::lock_guard<std::mutex> lock(job_mutex_);
  deleted = 0;
  int activeCount = 0;
  {
    JobListQuery activeQuery;
    activeQuery.limit = 500;
    activeQuery.state = "active";
    std::vector<JobSummary> activeJobs;
    std::string ignoredCode;
    std::string ignoredMessage;
    if (store_.ListJobs(activeQuery, activeJobs, ignoredCode, ignoredMessage)) {
      activeCount = static_cast<int>(activeJobs.size());
    }
  }
  if (!store_.ClearJobs(deleted, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(nlohmann::json{{"deleted", deleted},
                               {"skipped_active", activeCount}});
}

nlohmann::json LocalHub::Job(const std::string& job_id, int& http_status,
                             std::string& code, std::string& message) {
  http_status = 200;
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
  }
  return MakeOk(JobToJson(job));
}

nlohmann::json LocalHub::SetSelection(const std::vector<std::string>& paths) {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  selection_ = paths;
  return MakeOk(nlohmann::json{{"count", selection_.size()}});
}

nlohmann::json LocalHub::GetSelection() {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  return MakeOk(nlohmann::json{{"paths", selection_}});
}

nlohmann::json LocalHub::ClearSelection() {
  std::lock_guard<std::mutex> lock(selection_mutex_);
  selection_.clear();
  return MakeOk(nlohmann::json{{"count", 0}});
}

nlohmann::json LocalHub::TimeAttributes(const nlohmann::json& request,
                                        int& http_status, std::string& code,
                                        std::string& message) {
  if (!request.is_object()) {
    return MakeError(http_status, 422, "invalid_request",
                     "request body must be a JSON object");
  }
  if (!request.contains("paths") || !request["paths"].is_array()) {
    return MakeError(http_status, 422, "invalid_request",
                     "paths must be an array");
  }
  const auto& pathArray = request["paths"];
  if (pathArray.empty()) {
    return MakeError(http_status, 422, "no_items", "no paths were provided");
  }
  if (pathArray.size() > 10000) {
    return MakeError(http_status, 422, "invalid_request", "too many paths");
  }
  const bool preview = request.value("preview", false);
  const bool setCreated = request.value("set_created", false);
  const bool setAccessed = request.value("set_accessed", false);
  const bool setModified = request.value("set_modified", false);
  std::string readonlyState = request.value("readonly", std::string("unchanged"));
  std::string hiddenState = request.value("hidden", std::string("unchanged"));
  const bool timeChanged = setCreated || setAccessed || setModified;
  const bool attributeChanged =
      readonlyState != "unchanged" || hiddenState != "unchanged";
  FILETIME createdTime{};
  FILETIME accessedTime{};
  FILETIME modifiedTime{};
  if (readonlyState != "unchanged" && readonlyState != "on" &&
      readonlyState != "off") {
    return MakeError(http_status, 422, "invalid_request",
                     "readonly must be unchanged, on or off");
  }
  if (hiddenState != "unchanged" && hiddenState != "on" &&
      hiddenState != "off") {
    return MakeError(http_status, 422, "invalid_request",
                     "hidden must be unchanged, on or off");
  }
  if (!preview) {
    if (!timeChanged && !attributeChanged) {
      return MakeError(http_status, 422, "no_attribute",
                       "select at least one time or file attribute to change");
    }
    if (setCreated) {
      if (!ParseLocalDateTime(request.value("created", std::string()),
                              createdTime)) {
        return MakeError(http_status, 422, "invalid_time",
                         "created must be a local time like 2026-12-29T10:00");
      }
    }
    if (setAccessed) {
      if (!ParseLocalDateTime(request.value("accessed", std::string()),
                              accessedTime)) {
        return MakeError(http_status, 422, "invalid_time",
                         "accessed must be a local time like 2026-12-29T10:00");
      }
    }
    if (setModified) {
      if (!ParseLocalDateTime(request.value("modified", std::string()),
                              modifiedTime)) {
        return MakeError(http_status, 422, "invalid_time",
                         "modified must be a local time like 2026-12-29T10:00");
      }
    }
  }
  nlohmann::json items = nlohmann::json::array();
  nlohmann::json failed = nlohmann::json::array();
  int updated = 0;
  for (const auto& entry : pathArray) {
    if (!entry.is_string()) {
      return MakeError(http_status, 422, "invalid_request",
                       "every path must be a string");
    }
    const std::string path = entry.get<std::string>();
    if (!IsAbsoluteUtf8(path)) {
      return MakeError(http_status, 422, "path_not_absolute",
                       "paths must be absolute");
    }
    if (!PathExists(Utf8ToPath(path))) {
      if (preview) {
        items.push_back({{"path", path},
                         {"name", PathToUtf8(Utf8ToPath(path).filename())},
                         {"exists", false},
                         {"error", "path does not exist"}});
      } else {
        failed.push_back({{"path", path}, {"message", "path does not exist"}});
      }
      continue;
    }
    FILETIME currentCreated{};
    FILETIME currentAccessed{};
    FILETIME currentModified{};
    if (!ReadFileTimes(path, currentCreated, currentAccessed, currentModified)) {
      if (preview) {
        items.push_back({{"path", path},
                         {"name", PathToUtf8(Utf8ToPath(path).filename())},
                         {"exists", true},
                         {"error", "could not read time attributes"}});
      } else {
        failed.push_back(
            {{"path", path}, {"message", "could not read time attributes"}});
      }
      continue;
    }
    if (preview) {
        items.push_back({{"path", path},
                         {"name", PathToUtf8(Utf8ToPath(path).filename())},
                         {"is_directory", IsDirectory(Utf8ToPath(path))},
                         {"exists", true},
                         {"created", FormatLocalFileTime(currentCreated)},
                         {"accessed", FormatLocalFileTime(currentAccessed)},
                         {"modified", FormatLocalFileTime(currentModified)},
                         {"readonly",
                          (GetFileAttributesW(Utf8ToPath(path).c_str()) &
                           FILE_ATTRIBUTE_READONLY) != 0},
                         {"hidden",
                          (GetFileAttributesW(Utf8ToPath(path).c_str()) &
                           FILE_ATTRIBUTE_HIDDEN) != 0}});
      continue;
    }
    bool ok = true;
    if (timeChanged) {
      ok = WriteFileTimes(path, setCreated, createdTime, setAccessed,
                          accessedTime, setModified, modifiedTime);
    }
    if (ok && attributeChanged) {
      ok = WriteFileAttributes(path, readonlyState, hiddenState);
    }
    if (ok) {
      ++updated;
    } else {
      failed.push_back(
          {{"path", path}, {"message", "could not update time or file attributes"}});
    }
  }
  if (preview) {
    return MakeOk(nlohmann::json{{"items", std::move(items)},
                                 {"count", items.size()}});
  }
  return MakeOk(nlohmann::json{{"updated", updated},
                               {"failed", std::move(failed)}});
}

nlohmann::json LocalHub::Extract(const nlohmann::json& request,
                                 int& http_status, std::string& code,
                                 std::string& message) {
  if (!request.is_object()) {
    return MakeError(http_status, 422, "invalid_request",
                     "request body must be a JSON object");
  }
  if (!request.contains("paths") || !request["paths"].is_array()) {
    return MakeError(http_status, 422, "invalid_request",
                     "paths must be an array");
  }
  const auto& pathArray = request["paths"];
  if (pathArray.empty()) {
    return MakeError(http_status, 422, "no_items", "no paths were provided");
  }
  if (pathArray.size() > 100000) {
    return MakeError(http_status, 422, "invalid_request", "too many paths");
  }
  std::string format = "csv";
  if (request.contains("format") && !request["format"].is_null()) {
    if (!request["format"].is_string()) {
      return MakeError(http_status, 422, "invalid_request",
                       "format must be csv, txt or xlsx");
    }
    format = LowerAscii(TrimWhitespace(request["format"].get<std::string>()));
  }
  if (format != "csv" && format != "txt" && format != "xlsx") {
    return MakeError(http_status, 422, "invalid_request",
                     "format must be csv, txt or xlsx");
  }
  // SEL-003: /extract accepts the same exclude_dirs/max_depth/base_dir filters
  // as preview/execute, so the exported name list matches the previewed list.
  Filters extractFilters;
  if (request.contains("filters") && !request["filters"].is_null()) {
    std::string filtersMessage;
    if (!ParseAdvancedFilters(request["filters"], extractFilters,
                              filtersMessage)) {
      return MakeError(http_status, 422, "invalid_filters", filtersMessage);
    }
  }
  const bool includeExtension = request.value("include_extension", true);
  const bool includePath = request.value("include_path", false);
  const bool includeCreated = request.value("include_created", false);
  const bool includeModified = request.value("include_modified", false);
  const std::string kind = request.value("kind", std::string("file"));
  const std::string outputDirText = request.value("output_dir", std::string());
  if (outputDirText.empty() || !IsAbsoluteUtf8(outputDirText)) {
    return MakeError(http_status, 422, "invalid_request",
                     "output_dir must be an absolute path");
  }
  const FsPath outputDir = Utf8ToPath(outputDirText);
  if (!PathExists(outputDir) || !IsDirectory(outputDir)) {
    return MakeError(http_status, 422, "output_dir_missing",
                     "output directory does not exist");
  }
  std::string fileName = request.value("file_name", std::string("文件名提取"));
  fileName = TrimWhitespace(fileName);
  if (fileName.empty()) {
    fileName = "文件名提取";
  }
  const std::string extension =
      format == "xlsx" ? ".xlsx" : format == "txt" ? ".txt" : ".csv";
  std::string invalidReason;
  if (!ValidateFileNameUtf8(fileName + extension, invalidReason)) {
    return MakeError(http_status, 422, "invalid_file_name", invalidReason);
  }
  std::vector<std::string> headers;
  headers.push_back(includeExtension ? "名称" : "名称（不含扩展名）");
  if (includePath) headers.push_back("路径");
  if (includeCreated) headers.push_back("创建时间");
  if (includeModified) headers.push_back("修改时间");

  std::vector<std::vector<std::string>> rows;
  rows.reserve(pathArray.size());
  std::vector<std::string> candidatePaths;
  candidatePaths.reserve(pathArray.size());
  for (const auto& entry : pathArray) {
    if (!entry.is_string()) {
      return MakeError(http_status, 422, "invalid_request",
                       "every path must be a string");
    }
    const std::string path = entry.get<std::string>();
    if (!IsAbsoluteUtf8(path)) {
      return MakeError(http_status, 422, "path_not_absolute",
                       "paths must be absolute");
    }
    candidatePaths.push_back(path);
  }
  const std::vector<bool> keepFlags =
      ApplyAdvancedFilters(candidatePaths, extractFilters);
  std::size_t filteredCount = 0;
  for (std::size_t pathIndex = 0; pathIndex < candidatePaths.size();
       ++pathIndex) {
    if (!keepFlags[pathIndex]) {
      ++filteredCount;
      continue;
    }
    const std::string& path = candidatePaths[pathIndex];
    const FsPath fsPath = Utf8ToPath(path);
    const std::string fullName = PathToUtf8(fsPath.filename());
    if (fullName.empty()) {
      continue;
    }
    std::string name = fullName;
    if (!includeExtension && kind != "folder") {
      name = FileNameStem(fullName);
    }
    std::vector<std::string> row;
    row.push_back(std::move(name));
    if (includePath) row.push_back(path);
    if (includeCreated || includeModified) {
      FILETIME createdTime{};
      FILETIME accessedTime{};
      FILETIME modifiedTime{};
      if (!ReadFileTimes(path, createdTime, accessedTime, modifiedTime)) {
        if (includeCreated) row.push_back("");
        if (includeModified) row.push_back("");
      } else {
        if (includeCreated) row.push_back(FormatLocalFileTime(createdTime));
        if (includeModified) row.push_back(FormatLocalFileTime(modifiedTime));
      }
    }
    rows.push_back(std::move(row));
  }

  std::string content;
  if (format == "xlsx") {
    content = BuildXlsxArchive(headers, rows);
  } else {
    content = "\xEF\xBB\xBF";
    auto appendRow = [&content](const std::vector<std::string>& cells,
                                bool tabSeparated) {
      for (std::size_t index = 0; index < cells.size(); ++index) {
        if (index > 0) content += tabSeparated ? "\t" : ",";
        content +=
            tabSeparated ? TxtEscape(cells[index]) : CsvEscape(cells[index]);
      }
      content += "\r\n";
    };
    const bool tabSeparated = format == "txt";
    appendRow(headers, tabSeparated);
    for (const auto& row : rows) {
      appendRow(row, tabSeparated);
    }
  }

  const FsPath outputFile = outputDir / Utf8ToPath(fileName + extension);
  std::ofstream output(outputFile, std::ios::binary | std::ios::trunc);
  if (!output) {
    return MakeError(http_status, 500, "write_failed",
                     "could not write the export file");
  }
  output.write(content.data(), static_cast<std::streamsize>(content.size()));
  output.close();
  if (!output) {
    return MakeError(http_status, 500, "write_failed",
                     "could not write the export file");
  }
  nlohmann::json result = {
      {"file", PathToUtf8(outputFile)},
      {"count", rows.size()},
      {"columns", headers},
      {"format", format},
  };
  if (filteredCount > 0 || !extractFilters.exclude_dirs.empty() ||
      extractFilters.max_depth >= 0) {
    result["filtered"] = filteredCount;
  }
  return MakeOk(std::move(result));
}

nlohmann::json LocalHub::MakeFolders(const nlohmann::json& request,
                                     int& http_status, std::string& code,
                                     std::string& message) {
  if (!request.is_object()) {
    return MakeError(http_status, 422, "invalid_request",
                     "request body must be a JSON object");
  }
  const std::string parentText = request.value("parent", std::string());
  if (parentText.empty() || !IsAbsoluteUtf8(parentText)) {
    return MakeError(http_status, 422, "invalid_request",
                     "parent must be an absolute path");
  }
  const FsPath parent = Utf8ToPath(parentText);
  if (!PathExists(parent) || !IsDirectory(parent)) {
    return MakeError(http_status, 422, "parent_missing",
                     "parent directory does not exist");
  }
  const std::string baseName = TrimWhitespace(request.value("name", std::string()));
  const bool onlyNumber = request.value("only_number", false);
  const bool dryRun = request.value("dry_run", false);
  const int count = request.value("count", 1);
  const int start = request.value("start", 1);
  const int step = request.value("step", 1);
  const int padding = request.value("padding", 1);
  const std::string mode = request.value("mode", std::string("number"));
  const std::string format =
      request.value("format", std::string("yyyyMMddHHmmss"));
  const std::string separator =
      request.value("separator", std::string("-"));
  const std::string position =
      request.value("position", std::string("prefix"));
  const std::string kind = request.value("kind", std::string("folder"));
  if (count < 1 || count > 1000) {
    return MakeError(http_status, 422, "invalid_request",
                     "count must be between 1 and 1000");
  }
  if (start < 0 || start > 999999 || step < 1 || step > 10000 || padding < 0 ||
      padding > 12 || separator.size() > 16) {
    return MakeError(http_status, 422, "invalid_request",
                     "numbering options are out of range");
  }
  if (!onlyNumber && baseName.empty()) {
    return MakeError(http_status, 422, "invalid_request",
                     "name is required unless only_number is set");
  }
  if (position != "prefix" && position != "suffix") {
    return MakeError(http_status, 422, "invalid_request",
                     "position must be prefix or suffix");
  }
  if (mode != "number" && mode != "alpha" && mode != "random" &&
      mode != "time") {
    return MakeError(http_status, 422, "invalid_request",
                     "mode must be number, alpha, random or time");
  }
  if (kind != "folder" && kind != "file") {
    return MakeError(http_status, 422, "invalid_request",
                     "kind must be folder or file");
  }
  nlohmann::json names = nlohmann::json::array();
  nlohmann::json created = nlohmann::json::array();
  nlohmann::json existing = nlohmann::json::array();
  std::vector<std::string> generated;
  generated.reserve(static_cast<std::size_t>(count));
  for (int index = 0; index < count; ++index) {
    const int number = start + step * index;
    std::string token;
    if (mode == "alpha") {
      token = AlphaToken(number);
    } else if (mode == "random") {
      token = RandomTokenLocal(index, padding > 0 ? padding : 6);
    } else if (mode == "time") {
      token = CurrentTimeText(format);
    } else {
      token = FormatPaddedNumber(number, padding);
    }
    std::string name;
    if (onlyNumber) {
      name = token;
    } else if (position == "suffix") {
      name = baseName + separator + token;
    } else {
      name = token + separator + baseName;
    }
    std::string reason;
    if (!ValidateFileNameUtf8(name, reason)) {
      return MakeError(http_status, 422, "invalid_target_name", reason);
    }
    generated.push_back(name);
    names.push_back({{"name", name},
                     {"exists", PathExists(parent / Utf8ToPath(name))}});
  }
  if (dryRun) {
    return MakeOk(nlohmann::json{
        {"parent", parentText},
        {"kind", kind},
        {"names", std::move(names)},
    });
  }
  for (const std::string& name : generated) {
    const FsPath target = parent / Utf8ToPath(name);
    if (PathExists(target)) {
      existing.push_back(name);
      continue;
    }
    std::error_code error;
    if (kind == "file") {
      std::ofstream output(target, std::ios::binary | std::ios::trunc);
      if (output) {
        output.close();
        created.push_back(name);
      } else {
        return MakeError(http_status, 500, "create_failed",
                         "could not create file: " + name);
      }
    } else if (std::filesystem::create_directory(target, error) && !error) {
      created.push_back(name);
    } else {
      return MakeError(http_status, 500, "mkdir_failed",
                       "could not create folder: " + name);
    }
  }
  return MakeOk(nlohmann::json{
      {"parent", parentText},
      {"kind", kind},
      {"created", std::move(created)},
      {"existing", std::move(existing)},
  });
}

}  // namespace rh
