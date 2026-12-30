#include "renamehub/local_hub.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

#include "renamehub/filesystem.hpp"
#include "renamehub/collector.hpp"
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

}  // namespace

LocalHub::LocalHub(std::string data_dir)
    : data_dir_(std::move(data_dir)),
      store_(Utf8ToPath(data_dir_) / L"jobs.db") {}

bool LocalHub::Init(std::string& code, std::string& message) {
  if (!store_.Open(code, message)) {
    return false;
  }
  int recovered = 0;
  if (!store_.RecoverInterruptedJobs(recovered, code, message)) {
    return false;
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
                              std::string& message) {
  if (path.empty()) {
    return MakeError(http_status, 422, "path_empty", "path is required");
  }
  if (!IsAbsoluteUtf8(path)) {
    return MakeError(http_status, 422, "path_not_absolute",
                     "path must be absolute");
  }
  bool hasMore = false;
  const auto entries = ScanDirectoryTree(
      Utf8ToPath(path), recursive, include_files, include_directories, limit,
      hasMore, code, message);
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
                           filters.exclude_regex, filtersMessage)) {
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
  return data;
}

nlohmann::json LocalHub::JobToJson(const JobRecord& job) const {
  nlohmann::json items = nlohmann::json::array();
  bool canUndo = false;
  int doneCount = 0;
  int failedCount = 0;
  int unchangedCount = 0;
  int undoneCount = 0;
  int undoFailedCount = 0;
  int pendingCount = 0;
  int skippedCount = 0;
  for (const JobItemRecord& item : job.items) {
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
  return nlohmann::json{
      {"id", job.id},
      {"created_at", job.created_at},
      {"state", job.state},
      {"can_undo", canUndo},
      {"source_dir", sourceDir},
      {"output_mode", job.output_mode.empty() ? "inplace" : job.output_mode},
      {"output_dir", job.output_dir},
      {"conflict_policy", job.conflict_policy.empty() ? "fail" : job.conflict_policy},
      {"rules", std::move(rules)},
      {"items", std::move(items)},
      {"summary", {
          {"done", doneCount},
          {"failed", failedCount},
          {"unchanged", unchangedCount},
          {"undone", undoneCount},
          {"undo_failed", undoFailedCount},
          {"pending", pendingCount},
          {"skipped", skippedCount},
      }},
  };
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
  const Plan plan =
      BuildPlan(paths, rules, filters, allowDirectories, output, allowFiles,
                conflict, overrides);
  return MakeOk(PlanToJson(plan));
}

nlohmann::json LocalHub::Apply(const nlohmann::json& request,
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
  if (paths.empty()) {
    return MakeError(http_status, 422, "no_items", "no paths were provided");
  }
  std::lock_guard<std::mutex> lock(job_mutex_);
  CrossProcessApplyLock processLock;
  if (!processLock.locked()) {
    return MakeError(http_status, 409, "busy",
                     "another rename operation is in progress");
  }
  const Plan plan =
      BuildPlan(paths, rules, filters, allowDirectories, output, allowFiles,
                conflict, overrides);
  if (plan.summary.conflict > 0 || plan.summary.error > 0) {
    return MakeError(http_status, 409, "plan_blocked",
                     "preview contains conflicts or errors", PlanToJson(plan));
  }

  JobRecord job;
  job.id = GenerateRandomHex(16);
  if (job.id.empty()) {
    return MakeError(http_status, 500, "random_failed",
                     "could not generate job id");
  }
  job.created_at = UtcNowIso();
  job.state = "running";
  job.rules_json = rawRules;
  job.output_mode = output.mode;
  job.output_dir = output.mode == "inplace" ? std::string() : output.dir;
  job.conflict_policy = conflict.policy;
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

  if (!store_.CreateJob(job, code, message)) {
    return MakeError(http_status, 500, code, message);
  }

  std::size_t doneCount = 0;
  std::size_t failedCount = 0;
  std::string storeErrorCode;
  std::string storeErrorMessage;
  FsPath backupRoot;
  if (conflict.policy == "replace") {
    const FsPath base = conflict.backup_dir.empty()
                            ? Utf8ToPath(GetDefaultDataDirectory()) / L"backups"
                            : Utf8ToPath(conflict.backup_dir);
    backupRoot = base / Utf8ToPath(job.id);
  }

  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    const PlanItem& item = plan.items[index];
    if (item.state != PlanState::Ready) {
      continue;
    }
    DebugApplyLog("start index=" + std::to_string(index) + " source=" + item.source);
    JobItemRecord& record = job.items[index];
    std::string failureCode;
    std::string failureMessage;
    const FsPath sourcePath = Utf8ToPath(item.source);
    const FsPath targetPath = Utf8ToPath(item.target);

    if (!PathExists(sourcePath)) {
      failureCode = "source_not_found";
      failureMessage = "source no longer exists";
    } else {
      const auto currentIdentity = GetFileIdentity(sourcePath);
      if (!currentIdentity.has_value() ||
          !SameIdentity(item.identity, *currentIdentity)) {
        failureCode = "source_changed";
        failureMessage = "source changed since preview";
      } else {
        bool backedUp = false;
        FsPath backupPath;
        if (PathExists(targetPath)) {
          if (item.replace_existing) {
            std::error_code directoryError;
            std::filesystem::create_directories(backupRoot, directoryError);
            if (directoryError) {
              failureCode = "backup_failed";
              failureMessage = "could not create backup directory";
            } else {
              backupPath = backupRoot /
                           Utf8ToPath(std::to_string(item.index) + "-" +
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
        if (failureCode.empty()) {
          std::string operationCode;
          std::string operationMessage;
          bool operated = false;
          if (output.mode == "copy") {
            operated = CopyPathNoReplace(sourcePath, targetPath, operationCode,
                                         operationMessage);
          } else if (output.mode == "move") {
            operated = MovePathNoReplace(sourcePath, targetPath, operationCode,
                                         operationMessage);
          } else {
            operated = RenameNoReplace(sourcePath, targetPath, operationCode,
                                       operationMessage);
          }
          if (operated && output.verify_hash && !IsDirectory(sourcePath)) {
            const std::string sourceHash = FileSha256Hex(item.source);
            const std::string targetHash = FileSha256Hex(item.target);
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
            failureMessage = operationMessage;
            if (backedUp) {
              std::string restoreCode;
              std::string restoreMessage;
              if (MovePathNoReplace(backupPath, targetPath, restoreCode,
                                    restoreMessage)) {
                record.backup.clear();
                store_.SetItemBackup(job.id, record.index, "", storeErrorCode,
                                     storeErrorMessage);
              } else {
                failureMessage += "; backup kept at " +
                                  PathToUtf8(backupPath);
              }
            }
          }
        }
      }
    }

    if (failureCode.empty()) {
      record.status = "done";
      record.code.clear();
      record.message.clear();
      ++doneCount;
    } else {
      record.status = "failed";
      record.code = failureCode;
      record.message = failureMessage;
      ++failedCount;
    }
    if (!store_.SetItemStatus(job.id, record.index, record.status, record.code,
                              record.message, storeErrorCode,
                              storeErrorMessage)) {
      DebugApplyLog("set status failed index=" + std::to_string(index) + " code=" + storeErrorCode);
      break;
    }
    DebugApplyLog("done index=" + std::to_string(index) + " status=" + record.status);
  }
  DebugApplyLog("loop finished");

  if (!storeErrorCode.empty()) {
    std::string ignoredCode;
    std::string ignoredMessage;
    store_.SetJobState(job.id, "partial", ignoredCode, ignoredMessage);
    return MakeError(http_status, 500, "db_error", storeErrorMessage);
  }

  const std::string finalState =
      failedCount == 0 ? "succeeded" : (doneCount > 0 ? "partial" : "failed");
  if (!store_.SetJobState(job.id, finalState, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  JobRecord finalJob;
  if (!store_.GetJob(job.id, finalJob, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(JobToJson(finalJob));
}

nlohmann::json LocalHub::Undo(const std::string& job_id, int& http_status,
                              std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(job_mutex_);
  CrossProcessApplyLock processLock;
  if (!processLock.locked()) {
    return MakeError(http_status, 409, "busy",
                     "another rename operation is in progress");
  }
  JobRecord job;
  if (!store_.GetJob(job_id, job, code, message)) {
    const int status = code == "job_not_found" ? 404 : 500;
    return MakeError(http_status, status, code, message);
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
    if (!PathExists(targetPath)) {
      failureCode = "undo_target_missing";
      failureMessage = "renamed file no longer exists";
    } else {
      const auto currentIdentity = GetFileIdentity(targetPath);
      const bool identityMatches =
          currentIdentity.has_value() &&
          (undoMode == "copy"
               ? SameCopyIdentity(IdentityFrom(item), *currentIdentity)
               : SameIdentity(IdentityFrom(item), *currentIdentity));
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
      } else if (PathExists(sourcePath)) {
        failureCode = "undo_source_exists";
        failureMessage = "original path is now occupied";
      } else {
        std::string renameCode;
        std::string renameMessage;
        const bool restored =
            undoMode == "move"
                ? MovePathNoReplace(targetPath, sourcePath, renameCode,
                                    renameMessage)
                : RenameNoReplace(targetPath, sourcePath, renameCode,
                                  renameMessage);
        if (!restored) {
          failureCode = renameCode;
          failureMessage = renameMessage;
        }
      }
    }
    if (failureCode.empty() && !item.backup.empty()) {
      const FsPath backupPath = Utf8ToPath(item.backup);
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
          failureCode = restoreCode;
          failureMessage = restoreMessage;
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
  std::vector<JobSummary> summaries;
  if (!store_.ListJobs(limit, summaries, code, message)) {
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
        {"state", summary.state},
        {"item_count", summary.item_count},
        {"source_dir", sourceDir},
    });
  }
  return MakeOk(nlohmann::json{{"jobs", std::move(jobs)}});
}

nlohmann::json LocalHub::ClearJobs(int& deleted, int& http_status,
                                   std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(job_mutex_);
  deleted = 0;
  if (!store_.ClearJobs(deleted, code, message)) {
    return MakeError(http_status, 500, code, message);
  }
  return MakeOk(nlohmann::json{{"deleted", deleted}});
}

nlohmann::json LocalHub::Job(const std::string& job_id, int& http_status,
                             std::string& code, std::string& message) {
  std::lock_guard<std::mutex> lock(job_mutex_);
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
  return MakeOk(nlohmann::json{
      {"file", PathToUtf8(outputFile)},
      {"count", rows.size()},
      {"columns", headers},
      {"format", format},
  });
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
