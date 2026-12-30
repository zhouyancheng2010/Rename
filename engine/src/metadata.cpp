#include "renamehub/metadata.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <propkey.h>
#include <propsys.h>
#include <shobjidl.h>
#endif

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

std::string LowerExtension(const FsPath& path) {
  std::string extension = PathToUtf8(path.extension());
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char character) {
                   return static_cast<char>(std::tolower(character));
                 });
  return extension;
}

std::string CompactLocalTime(const FILETIME& utc) {
#ifdef _WIN32
  FILETIME local{};
  if (!FileTimeToLocalFileTime(&utc, &local)) {
    return {};
  }
  SYSTEMTIME systemTime{};
  if (!FileTimeToSystemTime(&local, &systemTime)) {
    return {};
  }
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d%02d%02d%02d",
                systemTime.wYear, systemTime.wMonth, systemTime.wDay,
                systemTime.wHour, systemTime.wMinute, systemTime.wSecond);
  return buffer;
#else
  (void)utc;
  return {};
#endif
}

void FillFileTimes(const FsPath& path, MetadataInfo& out) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
    return;
  }
  if (out.created.empty()) {
    out.created = CompactLocalTime(data.ftCreationTime);
  }
  if (out.modified.empty()) {
    out.modified = CompactLocalTime(data.ftLastWriteTime);
  }
#else
  (void)path;
  (void)out;
#endif
}

std::string NormalizeDateDigits(const std::string& value) {
  std::string digits;
  for (const char character : value) {
    if (character >= '0' && character <= '9') {
      digits.push_back(character);
      if (digits.size() == 14) {
        break;
      }
    }
  }
  return digits;
}

std::string XmlUnescape(const std::string& value) {
  std::string output;
  output.reserve(value.size());
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (value[index] != '&') {
      output.push_back(value[index]);
      continue;
    }
    const std::size_t end = value.find(';', index + 1);
    if (end == std::string::npos || end - index > 10) {
      output.push_back(value[index]);
      continue;
    }
    const std::string entity = value.substr(index + 1, end - index - 1);
    if (entity == "amp") {
      output.push_back('&');
    } else if (entity == "lt") {
      output.push_back('<');
    } else if (entity == "gt") {
      output.push_back('>');
    } else if (entity == "quot") {
      output.push_back('"');
    } else if (entity == "apos") {
      output.push_back('\'');
    } else {
      output += value.substr(index, end - index + 1);
    }
    index = end;
  }
  return output;
}

std::string ReadXmlTag(const std::string& xml, const std::string& tag) {
  const std::string open = "<" + tag;
  std::size_t start = xml.find(open);
  if (start == std::string::npos) {
    return {};
  }
  start = xml.find('>', start + open.size());
  if (start == std::string::npos) {
    return {};
  }
  const std::string close = "</" + tag + ">";
  const std::size_t end = xml.find(close, start + 1);
  if (end == std::string::npos) {
    return {};
  }
  return XmlUnescape(xml.substr(start + 1, end - start - 1));
}

std::string WideToUtf8(const wchar_t* text, int length) {
  if (text == nullptr || length <= 0) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0,
                                       nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string output(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, length, output.data(), size, nullptr,
                      nullptr);
  return output;
}

bool ValidGpsCoordinate(double latitude, double longitude) {
  return std::isfinite(latitude) && std::isfinite(longitude) &&
         latitude >= -90.0 && latitude <= 90.0 && longitude >= -180.0 &&
         longitude <= 180.0;
}

void SetGps(MetadataInfo& out, double latitude, double longitude) {
  if (!ValidGpsCoordinate(latitude, longitude)) {
    return;
  }
  out.has_gps = true;
  out.gps_latitude = latitude;
  out.gps_longitude = longitude;
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.6f,%.6f", latitude, longitude);
  out.gps = buffer;
}

#ifdef _WIN32
std::string PropVariantString(const PROPVARIANT& value) {
  if (value.vt == VT_LPWSTR || value.vt == VT_BSTR) {
    return WideToUtf8(value.pwszVal,
                      static_cast<int>(wcslen(value.pwszVal)));
  }
  if (value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems > 0 &&
      value.calpwstr.pElems != nullptr) {
    return WideToUtf8(value.calpwstr.pElems[0],
                      static_cast<int>(wcslen(value.calpwstr.pElems[0])));
  }
  if (value.vt == VT_LPSTR && value.pszVal != nullptr) {
    return std::string(value.pszVal);
  }
  return {};
}

std::string PropVariantDate(const PROPVARIANT& value) {
  if (value.vt == VT_FILETIME && value.filetime.dwHighDateTime != 0) {
    return CompactLocalTime(value.filetime);
  }
  if (value.vt == VT_DATE) {
    SYSTEMTIME systemTime{};
    if (VariantTimeToSystemTime(value.date, &systemTime)) {
      char buffer[24];
      std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d%02d%02d%02d",
                    systemTime.wYear, systemTime.wMonth, systemTime.wDay,
                    systemTime.wHour, systemTime.wMinute, systemTime.wSecond);
      return buffer;
    }
  }
  return {};
}

std::string ReadShellProperty(IPropertyStore* store, const PROPERTYKEY& key) {
  PROPVARIANT value;
  PropVariantInit(&value);
  std::string output;
  if (SUCCEEDED(store->GetValue(key, &value))) {
    output = PropVariantString(value);
    if (output.empty()) {
      output = PropVariantDate(value);
    }
  }
  PropVariantClear(&value);
  return output;
}

std::uint64_t ReadShellUInt(IPropertyStore* store, const PROPERTYKEY& key) {
  PROPVARIANT value;
  PropVariantInit(&value);
  std::uint64_t output = 0;
  if (SUCCEEDED(store->GetValue(key, &value))) {
    if (value.vt == VT_UI4) {
      output = value.ulVal;
    } else if (value.vt == VT_UI8) {
      output = value.uhVal.QuadPart;
    } else if (value.vt == VT_I4) {
      output = static_cast<std::uint64_t>(value.lVal);
    }
  }
  PropVariantClear(&value);
  return output;
}

bool ReadShellDouble(IPropertyStore* store, const PROPERTYKEY& key, double& out) {
  PROPVARIANT value;
  PropVariantInit(&value);
  bool found = false;
  if (SUCCEEDED(store->GetValue(key, &value))) {
    if (value.vt == VT_R8) {
      out = value.dblVal;
      found = true;
    } else if (value.vt == VT_R4) {
      out = value.fltVal;
      found = true;
    } else if (value.vt == VT_I4) {
      out = static_cast<double>(value.lVal);
      found = true;
    } else if (value.vt == VT_LPSTR && value.pszVal != nullptr) {
      char* end = nullptr;
      const double parsed = std::strtod(value.pszVal, &end);
      if (end != value.pszVal) {
        out = parsed;
        found = true;
      }
    }
  }
  PropVariantClear(&value);
  return found;
}

bool ReadShellDoubleVector(IPropertyStore* store, const PROPERTYKEY& key,
                           std::vector<double>& out) {
  PROPVARIANT value;
  PropVariantInit(&value);
  bool found = false;
  if (SUCCEEDED(store->GetValue(key, &value))) {
    if (value.vt == (VT_VECTOR | VT_R8) && value.cadbl.cElems > 0 &&
        value.cadbl.pElems != nullptr) {
      out.assign(value.cadbl.pElems,
                 value.cadbl.pElems + value.cadbl.cElems);
      found = true;
    }
  }
  PropVariantClear(&value);
  return found;
}

void ReadShellGps(IPropertyStore* store, MetadataInfo& out) {
  double latitude = 0.0;
  double longitude = 0.0;
  bool hasLatitude = ReadShellDouble(store, PKEY_GPS_LatitudeDecimal, latitude);
  bool hasLongitude =
      ReadShellDouble(store, PKEY_GPS_LongitudeDecimal, longitude);
  if (!hasLatitude || !hasLongitude) {
    std::vector<double> latValues;
    std::vector<double> lonValues;
    if (ReadShellDoubleVector(store, PKEY_GPS_Latitude, latValues) &&
        ReadShellDoubleVector(store, PKEY_GPS_Longitude, lonValues) &&
        latValues.size() >= 3 && lonValues.size() >= 3) {
      latitude = latValues[0] + latValues[1] / 60.0 + latValues[2] / 3600.0;
      longitude = lonValues[0] + lonValues[1] / 60.0 + lonValues[2] / 3600.0;
      hasLatitude = true;
      hasLongitude = true;
    }
  }
  if (!hasLatitude || !hasLongitude) {
    return;
  }
  const std::string latitudeRef = ReadShellProperty(store, PKEY_GPS_LatitudeRef);
  const std::string longitudeRef =
      ReadShellProperty(store, PKEY_GPS_LongitudeRef);
  if (!latitudeRef.empty() && (latitudeRef[0] == 'S' || latitudeRef[0] == 's') &&
      latitude > 0.0) {
    latitude = -latitude;
  }
  if (!longitudeRef.empty() &&
      (longitudeRef[0] == 'W' || longitudeRef[0] == 'w') && longitude > 0.0) {
    longitude = -longitude;
  }
  SetGps(out, latitude, longitude);
}

void ReadImageMetadata(const FsPath& path, MetadataInfo& out) {
  const HRESULT init =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  IPropertyStore* store = nullptr;
  const HRESULT result = SHGetPropertyStoreFromParsingName(
      path.c_str(), nullptr, GPS_DEFAULT, IID_IPropertyStore,
      reinterpret_cast<void**>(&store));
  if (SUCCEEDED(result) && store != nullptr) {
    out.title = ReadShellProperty(store, PKEY_Title);
    out.author = ReadShellProperty(store, PKEY_Author);
    out.subject = ReadShellProperty(store, PKEY_Subject);
    out.taken = ReadShellProperty(store, PKEY_Photo_DateTaken);
    out.make = ReadShellProperty(store, PKEY_Photo_CameraManufacturer);
    out.model = ReadShellProperty(store, PKEY_Photo_CameraModel);
    out.width = static_cast<int>(ReadShellUInt(store, PKEY_Image_HorizontalSize));
    out.height = static_cast<int>(ReadShellUInt(store, PKEY_Image_VerticalSize));
    ReadShellGps(store, out);
    store->Release();
  }
  if (SUCCEEDED(init)) {
    CoUninitialize();
  }
}
#endif

std::string DecodePdfBytes(const std::string& bytes) {
  if (bytes.size() >= 2 &&
      static_cast<unsigned char>(bytes[0]) == 0xFE &&
      static_cast<unsigned char>(bytes[1]) == 0xFF) {
    std::string output;
    for (std::size_t index = 2; index + 1 < bytes.size(); index += 2) {
      const std::uint32_t code =
          (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index]))
           << 8) |
          static_cast<unsigned char>(bytes[index + 1]);
      if (code < 0x80) {
        output.push_back(static_cast<char>(code));
      } else if (code < 0x800) {
        output.push_back(static_cast<char>(0xC0 | (code >> 6)));
        output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
      } else {
        output.push_back(static_cast<char>(0xE0 | (code >> 12)));
        output.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
      }
    }
    return output;
  }
  // Treat other PDF strings as Latin-1; this keeps ASCII and common Western
  // metadata readable even without a full PDFDocEncoding table.
  std::string output;
  output.reserve(bytes.size());
  for (const char character : bytes) {
    const unsigned char value = static_cast<unsigned char>(character);
    if (value < 0x80) {
      output.push_back(character);
    } else {
      output.push_back(static_cast<char>(0xC0 | (value >> 6)));
      output.push_back(static_cast<char>(0x80 | (value & 0x3F)));
    }
  }
  return output;
}

bool ParsePdfLiteral(const std::string& text, std::size_t start,
                     std::string& out) {
  if (start >= text.size() || text[start] != '(') {
    return false;
  }
  int depth = 1;
  std::size_t index = start + 1;
  std::string bytes;
  while (index < text.size() && depth > 0) {
    const char character = text[index];
    if (character == '\\' && index + 1 < text.size()) {
      const char escaped = text[index + 1];
      if (escaped == 'n') {
        bytes.push_back('\n');
      } else if (escaped == 'r') {
        bytes.push_back('\r');
      } else if (escaped == 't') {
        bytes.push_back('\t');
      } else if (escaped == 'b') {
        bytes.push_back('\b');
      } else if (escaped == 'f') {
        bytes.push_back('\f');
      } else if (escaped >= '0' && escaped <= '7') {
        int value = 0;
        std::size_t digits = 0;
        std::size_t digitIndex = index + 1;
        while (digitIndex < text.size() && digits < 3 &&
               text[digitIndex] >= '0' && text[digitIndex] <= '7') {
          value = value * 8 + (text[digitIndex] - '0');
          ++digitIndex;
          ++digits;
        }
        bytes.push_back(static_cast<char>(value & 0xFF));
        index = digitIndex;
        continue;
      } else {
        bytes.push_back(escaped);
      }
      index += 2;
      continue;
    }
    if (character == '(') {
      ++depth;
      bytes.push_back(character);
    } else if (character == ')') {
      --depth;
      if (depth > 0) {
        bytes.push_back(character);
      }
    } else {
      bytes.push_back(character);
    }
    ++index;
  }
  if (depth != 0) {
    return false;
  }
  out = DecodePdfBytes(bytes);
  return true;
}

bool ParsePdfHex(const std::string& text, std::size_t start, std::string& out) {
  if (start >= text.size() || text[start] != '<') {
    return false;
  }
  const std::size_t end = text.find('>', start + 1);
  if (end == std::string::npos) {
    return false;
  }
  std::string digits;
  for (std::size_t index = start + 1; index < end; ++index) {
    const char character = text[index];
    if (std::isxdigit(static_cast<unsigned char>(character))) {
      digits.push_back(character);
    }
  }
  if (digits.size() % 2 != 0) {
    digits.push_back('0');
  }
  std::string bytes;
  bytes.reserve(digits.size() / 2);
  for (std::size_t index = 0; index + 1 < digits.size(); index += 2) {
    const auto hexValue = [](char character) {
      if (character >= '0' && character <= '9') return character - '0';
      if (character >= 'a' && character <= 'f') return character - 'a' + 10;
      return character - 'A' + 10;
    };
    bytes.push_back(static_cast<char>((hexValue(digits[index]) << 4) |
                                      hexValue(digits[index + 1])));
  }
  out = DecodePdfBytes(bytes);
  return true;
}

std::string FindPdfValue(const std::string& text, const std::string& key) {
  const std::size_t position = text.find(key);
  if (position == std::string::npos) {
    return {};
  }
  std::size_t index = position + key.size();
  while (index < text.size() &&
         (text[index] == ' ' || text[index] == '\t' || text[index] == '\r' ||
          text[index] == '\n')) {
    ++index;
  }
  std::string value;
  if (index < text.size() && text[index] == '(') {
    if (ParsePdfLiteral(text, index, value)) {
      return value;
    }
  } else if (index < text.size() && text[index] == '<') {
    if (ParsePdfHex(text, index, value)) {
      return value;
    }
  }
  return {};
}

void ReadPdfMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size <= 0 || size > 32 * 1024 * 1024) {
    return;
  }
  input.seekg(0, std::ios::beg);
  std::string content(static_cast<std::size_t>(size), '\0');
  input.read(content.data(), size);
  out.title = FindPdfValue(content, "/Title");
  out.author = FindPdfValue(content, "/Author");
  out.subject = FindPdfValue(content, "/Subject");
  out.created = NormalizeDateDigits(FindPdfValue(content, "/CreationDate"));
  out.modified = NormalizeDateDigits(FindPdfValue(content, "/ModDate"));
}

void ReadOfficeMetadata(const FsPath& path, MetadataInfo& out) {
#ifdef _WIN32
  wchar_t systemDirectory[MAX_PATH] = {0};
  if (GetSystemDirectoryW(systemDirectory, MAX_PATH) == 0) {
    return;
  }
  const std::wstring tarPath =
      std::wstring(systemDirectory) + L"\\tar.exe";
  if (GetFileAttributesW(tarPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return;
  }
  wchar_t tempRoot[MAX_PATH] = {0};
  if (GetTempPathW(MAX_PATH, tempRoot) == 0) {
    return;
  }
  const std::wstring folderName =
      L"renamehub-meta-" + Utf8ToPath(GenerateRandomHex(8)).wstring();
  const FsPath tempDirectory = FsPath(tempRoot) / folderName;
  std::error_code ec;
  std::filesystem::create_directories(tempDirectory, ec);
  if (ec) {
    return;
  }
  std::wstring command = L"\"" + tarPath + L"\" -xf \"" + path.wstring() +
                         L"\" -C \"" + tempDirectory.wstring() +
                         L"\" docProps/core.xml";
  std::vector<wchar_t> mutableCommand(command.begin(), command.end());
  mutableCommand.push_back(L'\0');
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
                     CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
    const DWORD wait = WaitForSingleObject(process.hProcess, 15000);
    if (wait == WAIT_TIMEOUT) {
      TerminateProcess(process.hProcess, 1);
      WaitForSingleObject(process.hProcess, 2000);
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (exitCode == 0) {
      const FsPath core = tempDirectory / L"docProps" / L"core.xml";
      std::ifstream input(core, std::ios::binary);
      if (input) {
        std::string xml((std::istreambuf_iterator<char>(input)),
                        std::istreambuf_iterator<char>());
        out.title = ReadXmlTag(xml, "dc:title");
        out.author = ReadXmlTag(xml, "dc:creator");
        out.subject = ReadXmlTag(xml, "dc:subject");
        out.created = NormalizeDateDigits(ReadXmlTag(xml, "dcterms:created"));
        out.modified = NormalizeDateDigits(ReadXmlTag(xml, "dcterms:modified"));
      }
    }
  }
  std::filesystem::remove_all(tempDirectory, ec);
#else
  (void)path;
  (void)out;
#endif
}

// ---------------------------------------------------------------------------
// Shared byte and text helpers
// ---------------------------------------------------------------------------

std::uint16_t ReadU16BE(std::string_view data, std::size_t offset) {
  if (offset + 2 > data.size()) {
    return 0;
  }
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset]))
       << 8) |
      static_cast<unsigned char>(data[offset + 1]));
}

std::uint16_t ReadU16LE(std::string_view data, std::size_t offset) {
  if (offset + 2 > data.size()) {
    return 0;
  }
  return static_cast<std::uint16_t>(
      static_cast<unsigned char>(data[offset]) |
      (static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset + 1]))
       << 8));
}

std::uint32_t ReadU32BE(std::string_view data, std::size_t offset) {
  if (offset + 4 > data.size()) {
    return 0;
  }
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset]))
          << 24) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 1]))
          << 16) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 2]))
          << 8) |
         static_cast<unsigned char>(data[offset + 3]);
}

std::uint32_t ReadU32LE(std::string_view data, std::size_t offset) {
  if (offset + 4 > data.size()) {
    return 0;
  }
  return static_cast<unsigned char>(data[offset]) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 1]))
          << 8) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 2]))
          << 16) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 3]))
          << 24);
}

std::uint64_t ReadU64BE(std::string_view data, std::size_t offset) {
  if (offset + 8 > data.size()) {
    return 0;
  }
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < 8; ++index) {
    value = (value << 8) |
            static_cast<unsigned char>(data[offset + index]);
  }
  return value;
}

std::uint32_t ReadSyncSafe32(std::string_view data, std::size_t offset) {
  if (offset + 4 > data.size()) {
    return 0;
  }
  return (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset]) & 0x7F)
          << 21) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 1]) & 0x7F)
          << 14) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 2]) & 0x7F)
          << 7) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(data[offset + 3]) & 0x7F));
}

bool ReadStreamExact(std::istream& input, void* buffer, std::size_t count) {
  if (count == 0) {
    return true;
  }
  input.read(static_cast<char*>(buffer),
             static_cast<std::streamsize>(count));
  return input.gcount() == static_cast<std::streamsize>(count);
}

bool ReadFileAt(const FsPath& path, std::uint64_t offset, std::uint64_t length,
                std::string& out) {
  out.clear();
  if (length == 0 || length > 64u * 1024u * 1024u) {
    return false;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size < 0 || offset > static_cast<std::uint64_t>(size)) {
    return false;
  }
  const std::uint64_t available =
      static_cast<std::uint64_t>(size) - offset;
  const std::uint64_t toRead = std::min(length, available);
  if (toRead == 0) {
    return false;
  }
  input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  if (!input) {
    return false;
  }
  out.resize(static_cast<std::size_t>(toRead));
  if (!ReadStreamExact(input, out.data(), out.size())) {
    out.clear();
    return false;
  }
  return true;
}

bool ReadFileHead(const FsPath& path, std::size_t maxBytes, std::string& out) {
  out.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size <= 0) {
    return false;
  }
  const std::uint64_t toRead =
      std::min<std::uint64_t>(static_cast<std::uint64_t>(size), maxBytes);
  input.seekg(0, std::ios::beg);
  if (!input) {
    return false;
  }
  out.resize(static_cast<std::size_t>(toRead));
  if (!ReadStreamExact(input, out.data(), out.size())) {
    out.clear();
    return false;
  }
  return true;
}

void AppendUtf8CodePoint(std::uint32_t codePoint, std::string& out) {
  if (codePoint <= 0x7F) {
    out.push_back(static_cast<char>(codePoint));
  } else if (codePoint <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
    out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
  } else if (codePoint <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
    out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
  } else if (codePoint <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
    out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
  }
}

std::string Latin1ToUtf8(std::string_view bytes) {
  std::string output;
  output.reserve(bytes.size() * 2);
  for (const char character : bytes) {
    const unsigned char value = static_cast<unsigned char>(character);
    if (value < 0x80) {
      output.push_back(character);
    } else {
      output.push_back(static_cast<char>(0xC0 | (value >> 6)));
      output.push_back(static_cast<char>(0x80 | (value & 0x3F)));
    }
  }
  return output;
}

bool IsValidUtf8(std::string_view text) {
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char first = static_cast<unsigned char>(text[index]);
    if (first < 0x80) {
      ++index;
      continue;
    }
    std::size_t extra = 0;
    std::uint32_t codePoint = 0;
    if ((first & 0xE0) == 0xC0) {
      extra = 1;
      codePoint = first & 0x1F;
      if (codePoint < 2) {
        return false;
      }
    } else if ((first & 0xF0) == 0xE0) {
      extra = 2;
      codePoint = first & 0x0F;
    } else if ((first & 0xF8) == 0xF0) {
      extra = 3;
      codePoint = first & 0x07;
      if (codePoint > 4) {
        return false;
      }
    } else {
      return false;
    }
    if (index + extra >= text.size()) {
      return false;
    }
    for (std::size_t step = 1; step <= extra; ++step) {
      const unsigned char next =
          static_cast<unsigned char>(text[index + step]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
      codePoint = (codePoint << 6) | (next & 0x3F);
    }
    if (extra == 2 && codePoint < 0x800) {
      return false;
    }
    if (extra == 3 && (codePoint < 0x10000 || codePoint > 0x10FFFF)) {
      return false;
    }
    if (codePoint >= 0xD800 && codePoint <= 0xDFFF) {
      return false;
    }
    index += extra + 1;
  }
  return true;
}

std::string MacRomanToUtf8(std::string_view bytes) {
  static const char16_t kHigh[128] = {
      0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1,
      0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
      0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3,
      0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
      0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF,
      0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
      0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211,
      0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
      0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB,
      0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
      0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA,
      0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
      0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1,
      0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
      0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC,
      0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7};
  std::string output;
  output.reserve(bytes.size() * 2);
  for (const char character : bytes) {
    const unsigned char value = static_cast<unsigned char>(character);
    if (value < 0x80) {
      output.push_back(character);
    } else {
      AppendUtf8CodePoint(kHigh[value - 0x80], output);
    }
  }
  return output;
}

class Utf16Decoder {
 public:
  Utf16Decoder(std::string_view bytes, bool defaultBigEndian)
      : bytes_(bytes), bigEndian_(defaultBigEndian) {
    ConsumeBom();
  }

  bool Next(std::uint32_t& codePoint, bool& terminator) {
    terminator = false;
    if (position_ + 1 >= bytes_.size()) {
      return false;
    }
    const std::uint32_t unit = ReadUnit();
    if (unit == 0) {
      terminator = true;
      return true;
    }
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      if (position_ + 1 < bytes_.size()) {
        const std::size_t saved = position_;
        const std::uint32_t low = ReadUnit();
        if (low >= 0xDC00 && low <= 0xDFFF) {
          codePoint = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
          return true;
        }
        position_ = saved;
      }
      codePoint = 0xFFFD;
      return true;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
      codePoint = 0xFFFD;
      return true;
    }
    codePoint = unit;
    return true;
  }

  void ConsumeBom() {
    if (position_ + 1 < bytes_.size()) {
      const unsigned char first =
          static_cast<unsigned char>(bytes_[position_]);
      const unsigned char second =
          static_cast<unsigned char>(bytes_[position_ + 1]);
      if (first == 0xFE && second == 0xFF) {
        bigEndian_ = true;
        position_ += 2;
      } else if (first == 0xFF && second == 0xFE) {
        bigEndian_ = false;
        position_ += 2;
      }
    }
  }

 private:
  std::uint32_t ReadUnit() {
    const unsigned char first =
        static_cast<unsigned char>(bytes_[position_]);
    const unsigned char second =
        static_cast<unsigned char>(bytes_[position_ + 1]);
    position_ += 2;
    return bigEndian_
               ? ((static_cast<std::uint32_t>(first) << 8) | second)
               : ((static_cast<std::uint32_t>(second) << 8) | first);
  }

  std::string_view bytes_;
  std::size_t position_ = 0;
  bool bigEndian_ = false;
};

std::string Utf16ToUtf8(std::string_view bytes, bool defaultBigEndian) {
  Utf16Decoder decoder(bytes, defaultBigEndian);
  std::string output;
  std::uint32_t codePoint = 0;
  bool terminator = false;
  while (decoder.Next(codePoint, terminator)) {
    if (terminator) {
      break;
    }
    AppendUtf8CodePoint(codePoint, output);
  }
  return output;
}

std::string DecodeUtf16Segments(std::string_view bytes, bool defaultBigEndian) {
  Utf16Decoder decoder(bytes, defaultBigEndian);
  std::string output;
  std::string segment;
  std::uint32_t codePoint = 0;
  bool terminator = false;
  const auto flush = [&]() {
    if (!segment.empty()) {
      if (!output.empty()) {
        output.push_back('/');
      }
      output += segment;
      segment.clear();
    }
  };
  while (decoder.Next(codePoint, terminator)) {
    if (terminator) {
      flush();
      decoder.ConsumeBom();
      continue;
    }
    AppendUtf8CodePoint(codePoint, segment);
  }
  flush();
  return output;
}

std::string DecodeId3Text(std::string_view payload) {
  if (payload.empty()) {
    return {};
  }
  const unsigned char encoding =
      static_cast<unsigned char>(payload[0]);
  const std::string_view body = payload.substr(1);
  if (body.empty()) {
    return {};
  }
  if (encoding == 1) {
    return DecodeUtf16Segments(body, false);
  }
  if (encoding == 2) {
    return DecodeUtf16Segments(body, true);
  }
  std::string output;
  std::size_t start = 0;
  while (start <= body.size()) {
    std::size_t end = body.find('\0', start);
    if (end == std::string_view::npos) {
      end = body.size();
    }
    const std::string_view piece = body.substr(start, end - start);
    if (!piece.empty()) {
      std::string decoded;
      if (encoding == 3 && IsValidUtf8(piece)) {
        decoded.assign(piece);
      } else {
        decoded = Latin1ToUtf8(piece);
      }
      if (!output.empty()) {
        output.push_back('/');
      }
      output += decoded;
    }
    if (end >= body.size()) {
      break;
    }
    start = end + 1;
  }
  return output;
}

void TrimAsciiWhitespace(std::string& value) {
  const auto isSpace = [](char character) {
    const unsigned char byte = static_cast<unsigned char>(character);
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n' ||
           byte == '\0';
  };
  std::size_t start = 0;
  while (start < value.size() && isSpace(value[start])) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start && isSpace(value[end - 1])) {
    --end;
  }
  value = value.substr(start, end - start);
}

// ---------------------------------------------------------------------------
// Audio: ID3v2.2/2.3/2.4 tags and ID3v1 fallback (MP3)
// ---------------------------------------------------------------------------

struct Id3Fields {
  std::string title;
  std::string artist;
  std::string album;
  std::string track;
  std::string year;
};

std::string DeUnsyncBytes(std::string_view data) {
  std::string output;
  output.reserve(data.size());
  for (std::size_t index = 0; index < data.size(); ++index) {
    output.push_back(data[index]);
    if (static_cast<unsigned char>(data[index]) == 0xFF &&
        index + 1 < data.size() &&
        static_cast<unsigned char>(data[index + 1]) == 0x00) {
      ++index;
    }
  }
  return output;
}

bool IsValidId3FrameId(std::string_view id, int major) {
  const std::size_t expected = major == 2 ? 3 : 4;
  if (id.size() != expected) {
    return false;
  }
  for (const char character : id) {
    if (!((character >= 'A' && character <= 'Z') ||
          (character >= '0' && character <= '9'))) {
      return false;
    }
  }
  return true;
}

std::string CanonicalId3FrameId(std::string_view id, int major) {
  if (major == 2) {
    if (id == "TT2") return "TIT2";
    if (id == "TP1") return "TPE1";
    if (id == "TAL") return "TALB";
    if (id == "TRK") return "TRCK";
    if (id == "TYE") return "TYER";
    if (id == "TDA") return "TDAT";
  }
  return std::string(id);
}

std::string FirstFourDigits(std::string_view text) {
  std::string digits;
  for (const char character : text) {
    if (character >= '0' && character <= '9') {
      digits.push_back(character);
      if (digits.size() == 4) {
        break;
      }
    }
  }
  return digits;
}

void ParseId3v2Frames(std::string_view body, int major, int flags,
                      Id3Fields& fields) {
  std::size_t position = 0;
  if (major == 2) {
    if ((flags & 0x40) != 0) {
      return;  // Whole-tag compression is not supported.
    }
  } else if ((flags & 0x40) != 0) {
    if (position + 4 > body.size()) {
      return;
    }
    if (major == 3) {
      const std::uint32_t extendedSize = ReadU32BE(body, position);
      if (extendedSize > body.size() - position - 4) {
        return;
      }
      position += 4 + extendedSize;
    } else {
      const std::uint32_t extendedSize = ReadSyncSafe32(body, position);
      if (extendedSize < 6 || extendedSize > body.size() - position) {
        return;
      }
      position += extendedSize;
    }
  }
  int guard = 0;
  while (position < body.size() && guard++ < 8192) {
    std::string id;
    std::size_t frameSize = 0;
    int frameFlags = 0;
    if (major == 2) {
      if (position + 6 > body.size()) {
        break;
      }
      id.assign(body.data() + position, 3);
      if (!IsValidId3FrameId(id, 2)) {
        break;
      }
      frameSize =
          (static_cast<std::size_t>(
               static_cast<unsigned char>(body[position + 3]))
           << 16) |
          (static_cast<std::size_t>(
               static_cast<unsigned char>(body[position + 4]))
           << 8) |
          static_cast<unsigned char>(body[position + 5]);
      position += 6;
    } else {
      if (position + 10 > body.size()) {
        break;
      }
      id.assign(body.data() + position, 4);
      if (!IsValidId3FrameId(id, 4)) {
        break;
      }
      frameSize = major == 4 ? ReadSyncSafe32(body, position + 4)
                             : ReadU32BE(body, position + 4);
      frameFlags = ReadU16BE(body, position + 8);
      position += 10;
    }
    if (frameSize == 0 || frameSize > body.size() - position) {
      break;
    }
    std::string_view payload = body.substr(position, frameSize);
    position += frameSize;
    std::string decodedStorage;
    if (major == 3) {
      const int formatFlags = frameFlags & 0xFF;
      if ((formatFlags & 0x80) != 0 || (formatFlags & 0x40) != 0) {
        continue;  // Compressed or encrypted frame.
      }
      if ((formatFlags & 0x20) != 0) {
        if (payload.empty()) {
          continue;
        }
        payload.remove_prefix(1);  // Grouping identity byte.
      }
    } else if (major == 4) {
      const int formatFlags = frameFlags & 0xFF;
      if ((formatFlags & 0x08) != 0 || (formatFlags & 0x04) != 0) {
        continue;  // Compressed or encrypted frame.
      }
      if ((formatFlags & 0x40) != 0) {
        if (payload.empty()) {
          continue;
        }
        payload.remove_prefix(1);  // Grouping identity byte.
      }
      if ((formatFlags & 0x01) != 0) {
        if (payload.size() < 4) {
          continue;
        }
        payload.remove_prefix(4);  // Data length indicator.
      }
      if ((flags & 0x80) != 0 || (formatFlags & 0x02) != 0) {
        decodedStorage = DeUnsyncBytes(payload);
        payload = decodedStorage;
      }
    }
    const std::string frameId = CanonicalId3FrameId(id, major);
    if (frameId == "TIT2") {
      if (fields.title.empty()) {
        fields.title = DecodeId3Text(payload);
      }
    } else if (frameId == "TPE1") {
      if (fields.artist.empty()) {
        fields.artist = DecodeId3Text(payload);
      }
    } else if (frameId == "TALB") {
      if (fields.album.empty()) {
        fields.album = DecodeId3Text(payload);
      }
    } else if (frameId == "TRCK") {
      if (fields.track.empty()) {
        fields.track = DecodeId3Text(payload);
      }
    } else if (frameId == "TYER" || frameId == "TDRC") {
      if (fields.year.empty()) {
        fields.year = FirstFourDigits(DecodeId3Text(payload));
      }
    }
  }
}

void ReadId3v1Fields(const FsPath& path, Id3Fields& fields) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size < 128) {
    return;
  }
  input.seekg(size - 128, std::ios::beg);
  char tag[128];
  if (!ReadStreamExact(input, tag, sizeof(tag)) ||
      std::memcmp(tag, "TAG", 3) != 0) {
    return;
  }
  const auto decodeField = [](const char* data, std::size_t maxLength) {
    std::size_t length = 0;
    while (length < maxLength && data[length] != '\0') {
      ++length;
    }
    while (length > 0 && data[length - 1] == ' ') {
      --length;
    }
    return Latin1ToUtf8(std::string_view(data, length));
  };
  if (fields.title.empty()) {
    fields.title = decodeField(tag + 3, 30);
  }
  if (fields.artist.empty()) {
    fields.artist = decodeField(tag + 33, 30);
  }
  if (fields.album.empty()) {
    fields.album = decodeField(tag + 63, 30);
  }
  if (fields.year.empty()) {
    fields.year = decodeField(tag + 93, 4);
  }
  if (fields.track.empty() && tag[125] == '\0' &&
      static_cast<unsigned char>(tag[126]) != 0) {
    fields.track = std::to_string(static_cast<unsigned char>(tag[126]));
  }
}

void ReadId3Metadata(const FsPath& path, MetadataInfo& out) {
  Id3Fields fields;
  std::ifstream input(path, std::ios::binary);
  if (input) {
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size >= 10) {
      input.seekg(0, std::ios::beg);
      unsigned char header[10] = {0};
      if (ReadStreamExact(input, header, sizeof(header)) &&
          header[0] == 'I' && header[1] == 'D' && header[2] == '3') {
        const int major = header[3];
        const int flags = header[5];
        const std::uint32_t tagSize = ReadSyncSafe32(
            std::string_view(reinterpret_cast<const char*>(header) + 6, 4),
            0);
        if (major >= 2 && major <= 4 && tagSize > 0 &&
            tagSize <= 64u * 1024u * 1024u &&
            static_cast<std::uint64_t>(tagSize) <=
                static_cast<std::uint64_t>(size - 10)) {
          std::string body(static_cast<std::size_t>(tagSize), '\0');
          if (ReadStreamExact(input, body.data(), body.size())) {
            if (major <= 3 && (flags & 0x80) != 0) {
              body = DeUnsyncBytes(body);
            }
            ParseId3v2Frames(body, major, flags, fields);
          }
        }
      }
    }
  }
  if (fields.title.empty() || fields.artist.empty() ||
      fields.album.empty() || fields.track.empty() || fields.year.empty()) {
    ReadId3v1Fields(path, fields);
  }
  if (!fields.title.empty()) {
    out.title = fields.title;
  }
  if (!fields.artist.empty()) {
    out.artist = fields.artist;
  }
  if (!fields.album.empty()) {
    out.album = fields.album;
  }
  if (!fields.track.empty()) {
    out.track = fields.track;
  }
  if (!fields.year.empty()) {
    out.year = fields.year;
  }
  if (out.author.empty() && !fields.artist.empty()) {
    out.author = fields.artist;
  }
}

// ---------------------------------------------------------------------------
// Video: ISO Base Media (MP4/M4V/MOV/M4A)
// ---------------------------------------------------------------------------

template <typename Callback>
void ForEachMp4Box(std::string_view data, Callback&& callback) {
  std::size_t position = 0;
  int guard = 0;
  while (position + 8 <= data.size() && guard++ < 4096) {
    std::uint64_t size = ReadU32BE(data, position);
    const std::string_view type = data.substr(position + 4, 4);
    std::size_t headerSize = 8;
    if (size == 1) {
      if (position + 16 > data.size()) {
        return;
      }
      size = ReadU64BE(data, position + 8);
      headerSize = 16;
    } else if (size == 0) {
      size = data.size() - position;
    }
    if (size < headerSize || size > data.size() - position) {
      return;
    }
    if (type == "uuid") {
      if (size < headerSize + 16) {
        return;
      }
      headerSize += 16;
    }
    callback(type, data.substr(position + headerSize,
                               static_cast<std::size_t>(size - headerSize)));
    position += static_cast<std::size_t>(size);
  }
}

bool ReadMp4Moov(const FsPath& path, std::string& moov) {
  moov.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 8) {
    return false;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  std::uint64_t position = 0;
  int guard = 0;
  while (position + 8 <= fileSize && guard++ < 4096) {
    input.seekg(static_cast<std::streamoff>(position), std::ios::beg);
    if (!input) {
      return false;
    }
    unsigned char header[16] = {0};
    if (!ReadStreamExact(input, header, 8)) {
      return false;
    }
    const std::string_view headerView(reinterpret_cast<const char*>(header),
                                      8);
    std::uint64_t size = ReadU32BE(headerView, 0);
    const std::string type(headerView.substr(4, 4));
    std::uint64_t headerSize = 8;
    if (size == 1) {
      if (!ReadStreamExact(input, header + 8, 8)) {
        return false;
      }
      size = ReadU64BE(
          std::string_view(reinterpret_cast<const char*>(header) + 8, 8), 0);
      headerSize = 16;
    } else if (size == 0) {
      size = fileSize - position;
    }
    if (size < headerSize || size > fileSize - position) {
      return false;
    }
    if (type == "moov") {
      const std::uint64_t payloadSize = size - headerSize;
      if (payloadSize == 0 || payloadSize > 64u * 1024u * 1024u) {
        return false;
      }
      moov.resize(static_cast<std::size_t>(payloadSize));
      return ReadStreamExact(input, moov.data(), moov.size());
    }
    position += size;
  }
  return false;
}

std::string NormalizeMp4Codec(const std::string& fourcc) {
  if (fourcc == "avc1" || fourcc == "avc3") return "avc1";
  if (fourcc == "hvc1" || fourcc == "hev1") return "hevc";
  if (fourcc == "av01") return "av01";
  if (fourcc == "vp09") return "vp09";
  if (fourcc == "mp4v") return "mp4v";
  if (fourcc == "encv") return "encv";
  if (fourcc == "mp4a") return "aac";
  if (fourcc == "Opus") return "opus";
  if (fourcc == "alac") return "alac";
  if (fourcc == "fLaC") return "flac";
  return fourcc;
}

struct Mp4TrackInfo {
  std::string handler;
  std::string codec;
  int width = 0;
  int height = 0;
  int stsdWidth = 0;
  int stsdHeight = 0;
  std::uint32_t timescale = 0;
  std::uint64_t duration = 0;
  double fps = 0.0;
};

void ParseMp4Tkhd(std::string_view payload, Mp4TrackInfo& track) {
  if (payload.size() < 4) {
    return;
  }
  const unsigned char version = static_cast<unsigned char>(payload[0]);
  const std::size_t offset = version == 1 ? 88 : 76;
  if (payload.size() < offset + 8) {
    return;
  }
  const int width = static_cast<int>(ReadU32BE(payload, offset) >> 16);
  const int height = static_cast<int>(ReadU32BE(payload, offset + 4) >> 16);
  if (width > 0 && width < 100000) {
    track.width = width;
  }
  if (height > 0 && height < 100000) {
    track.height = height;
  }
}

void ParseMp4Mdhd(std::string_view payload, Mp4TrackInfo& track) {
  if (payload.size() < 4) {
    return;
  }
  const unsigned char version = static_cast<unsigned char>(payload[0]);
  if (version == 1) {
    if (payload.size() < 32) {
      return;
    }
    track.timescale = ReadU32BE(payload, 20);
    track.duration = ReadU64BE(payload, 24);
  } else {
    if (payload.size() < 20) {
      return;
    }
    track.timescale = ReadU32BE(payload, 12);
    track.duration = ReadU32BE(payload, 16);
  }
}

void ParseMp4Stsd(std::string_view payload, Mp4TrackInfo& track) {
  if (payload.size() < 16) {
    return;
  }
  // version/flags (4), entry_count (4), first sample entry: size (4), format
  // (4), then the fixed VisualSampleEntry fields.
  track.codec.assign(payload.substr(12, 4));
  if (payload.size() >= 8 + 36) {
    const int width = ReadU16BE(payload, 8 + 32);
    const int height = ReadU16BE(payload, 8 + 34);
    if (width > 0 && width < 100000) {
      track.stsdWidth = width;
    }
    if (height > 0 && height < 100000) {
      track.stsdHeight = height;
    }
  }
}

void ParseMp4Stts(std::string_view payload, Mp4TrackInfo& track) {
  if (payload.size() < 8) {
    return;
  }
  const std::uint32_t entryCount = ReadU32BE(payload, 4);
  std::uint64_t totalSamples = 0;
  std::uint64_t totalDelta = 0;
  for (std::uint32_t index = 0; index < entryCount && index < 4096; ++index) {
    const std::size_t offset = 8 + static_cast<std::size_t>(index) * 8;
    if (offset + 8 > payload.size()) {
      break;
    }
    const std::uint32_t sampleCount = ReadU32BE(payload, offset);
    const std::uint32_t sampleDelta = ReadU32BE(payload, offset + 4);
    totalSamples += sampleCount;
    totalDelta += static_cast<std::uint64_t>(sampleCount) * sampleDelta;
  }
  if (track.timescale > 0 && totalDelta > 0 && totalSamples > 0) {
    track.fps = static_cast<double>(totalSamples) *
                static_cast<double>(track.timescale) /
                static_cast<double>(totalDelta);
  }
}

void ParseMp4Trak(std::string_view trak, Mp4TrackInfo& track) {
  ForEachMp4Box(trak, [&](std::string_view type, std::string_view payload) {
    if (type == "tkhd") {
      ParseMp4Tkhd(payload, track);
    } else if (type == "mdia") {
      ForEachMp4Box(payload, [&](std::string_view mediaType,
                                 std::string_view mediaPayload) {
        if (mediaType == "mdhd") {
          ParseMp4Mdhd(mediaPayload, track);
        } else if (mediaType == "hdlr") {
          if (mediaPayload.size() >= 12) {
            track.handler.assign(mediaPayload.substr(8, 4));
          }
        } else if (mediaType == "minf") {
          ForEachMp4Box(mediaPayload, [&](std::string_view infoType,
                                          std::string_view infoPayload) {
            if (infoType != "stbl") {
              return;
            }
            ForEachMp4Box(infoPayload, [&](std::string_view tableType,
                                           std::string_view tablePayload) {
              if (tableType == "stsd") {
                ParseMp4Stsd(tablePayload, track);
              } else if (tableType == "stts") {
                ParseMp4Stts(tablePayload, track);
              }
            });
          });
        }
      });
    }
  });
}

void ParseMp4Mvhd(std::string_view payload, double& durationSeconds) {
  if (payload.size() < 4) {
    return;
  }
  const unsigned char version = static_cast<unsigned char>(payload[0]);
  std::uint32_t timescale = 0;
  std::uint64_t duration = 0;
  if (version == 1) {
    if (payload.size() < 32) {
      return;
    }
    timescale = ReadU32BE(payload, 20);
    duration = ReadU64BE(payload, 24);
  } else {
    if (payload.size() < 20) {
      return;
    }
    timescale = ReadU32BE(payload, 12);
    duration = ReadU32BE(payload, 16);
  }
  if (timescale > 0 && duration > 0) {
    const double seconds = static_cast<double>(duration) /
                           static_cast<double>(timescale);
    if (seconds > 0.0 && seconds < 1e9) {
      durationSeconds = seconds;
    }
  }
}

void ReadMp4Metadata(const FsPath& path, MetadataInfo& out) {
  std::string moov;
  if (!ReadMp4Moov(path, moov)) {
    return;
  }
  double movieDuration = 0.0;
  std::vector<Mp4TrackInfo> tracks;
  ForEachMp4Box(moov, [&](std::string_view type, std::string_view payload) {
    if (type == "mvhd") {
      ParseMp4Mvhd(payload, movieDuration);
    } else if (type == "trak") {
      Mp4TrackInfo track;
      ParseMp4Trak(payload, track);
      tracks.push_back(std::move(track));
    }
  });
  const Mp4TrackInfo* video = nullptr;
  const Mp4TrackInfo* audio = nullptr;
  for (const Mp4TrackInfo& track : tracks) {
    if (track.handler == "vide" && video == nullptr) {
      video = &track;
    } else if (track.handler == "soun" && audio == nullptr) {
      audio = &track;
    }
  }
  const Mp4TrackInfo* chosen = video != nullptr ? video : audio;
  if (chosen == nullptr) {
    return;
  }
  if (video != nullptr) {
    int width = video->width;
    int height = video->height;
    if ((width <= 0 || height <= 0) && video->stsdWidth > 0 &&
        video->stsdHeight > 0) {
      width = video->stsdWidth;
      height = video->stsdHeight;
    }
    if (width > 0 && width < 100000) {
      out.width = width;
    }
    if (height > 0 && height < 100000) {
      out.height = height;
    }
    if (video->fps > 0.0 && video->fps < 1000.0) {
      out.frame_rate = video->fps;
    }
  }
  double duration = movieDuration;
  if (duration <= 0.0 && chosen->timescale > 0 && chosen->duration > 0) {
    duration = static_cast<double>(chosen->duration) /
               static_cast<double>(chosen->timescale);
  }
  if (duration > 0.0 && duration < 1e9) {
    out.duration = duration;
  }
  if (!chosen->codec.empty()) {
    out.codec = NormalizeMp4Codec(chosen->codec);
  }
}

// ---------------------------------------------------------------------------
// Video: Matroska / WebM (best effort)
// ---------------------------------------------------------------------------

bool ReadEbmlIdView(std::string_view data, std::size_t& position,
                    std::uint32_t& id) {
  if (position >= data.size()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(data[position]);
  int length = 0;
  if ((first & 0x80) != 0) {
    length = 1;
  } else if ((first & 0x40) != 0) {
    length = 2;
  } else if ((first & 0x20) != 0) {
    length = 3;
  } else if ((first & 0x10) != 0) {
    length = 4;
  } else {
    return false;
  }
  if (position + static_cast<std::size_t>(length) > data.size()) {
    return false;
  }
  std::uint32_t value = 0;
  for (int index = 0; index < length; ++index) {
    value = (value << 8) |
            static_cast<unsigned char>(data[position + index]);
  }
  id = value;
  position += static_cast<std::size_t>(length);
  return true;
}

bool ReadEbmlSizeView(std::string_view data, std::size_t& position,
                      std::uint64_t& size, bool& unknown) {
  if (position >= data.size()) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(data[position]);
  int length = 0;
  unsigned char mask = 0;
  for (int index = 0; index < 8; ++index) {
    const unsigned char bit = static_cast<unsigned char>(0x80 >> index);
    if ((first & bit) != 0) {
      length = index + 1;
      mask = bit;
      break;
    }
  }
  if (length == 0 ||
      position + static_cast<std::size_t>(length) > data.size()) {
    return false;
  }
  std::uint64_t value =
      static_cast<unsigned char>(first & static_cast<unsigned char>(~mask));
  for (int index = 1; index < length; ++index) {
    value = (value << 8) |
            static_cast<unsigned char>(data[position + index]);
  }
  position += static_cast<std::size_t>(length);
  const std::uint64_t allOnes =
      length == 8 ? 0x00FFFFFFFFFFFFFFULL : ((1ULL << (7 * length)) - 1ULL);
  unknown = value == allOnes;
  size = unknown ? 0 : value;
  return true;
}

bool ReadEbmlIdStream(std::istream& input, std::uint32_t& id) {
  const int firstByte = input.get();
  if (firstByte == EOF) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(firstByte);
  int length = 0;
  if ((first & 0x80) != 0) {
    length = 1;
  } else if ((first & 0x40) != 0) {
    length = 2;
  } else if ((first & 0x20) != 0) {
    length = 3;
  } else if ((first & 0x10) != 0) {
    length = 4;
  } else {
    return false;
  }
  std::uint32_t value = first;
  for (int index = 1; index < length; ++index) {
    const int next = input.get();
    if (next == EOF) {
      return false;
    }
    value = (value << 8) | static_cast<unsigned char>(next);
  }
  id = value;
  return true;
}

bool ReadEbmlSizeStream(std::istream& input, std::uint64_t& size,
                        bool& unknown) {
  const int firstByte = input.get();
  if (firstByte == EOF) {
    return false;
  }
  const unsigned char first = static_cast<unsigned char>(firstByte);
  int length = 0;
  unsigned char mask = 0;
  for (int index = 0; index < 8; ++index) {
    const unsigned char bit = static_cast<unsigned char>(0x80 >> index);
    if ((first & bit) != 0) {
      length = index + 1;
      mask = bit;
      break;
    }
  }
  if (length == 0) {
    return false;
  }
  std::uint64_t value =
      static_cast<unsigned char>(first & static_cast<unsigned char>(~mask));
  for (int index = 1; index < length; ++index) {
    const int next = input.get();
    if (next == EOF) {
      return false;
    }
    value = (value << 8) | static_cast<unsigned char>(next);
  }
  const std::uint64_t allOnes =
      length == 8 ? 0x00FFFFFFFFFFFFFFULL : ((1ULL << (7 * length)) - 1ULL);
  unknown = value == allOnes;
  size = unknown ? 0 : value;
  return true;
}

std::uint64_t ReadEbmlUInt(std::string_view payload) {
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < payload.size() && index < 8; ++index) {
    value = (value << 8) | static_cast<unsigned char>(payload[index]);
  }
  return value;
}

void ParseMatroskaInfo(std::string_view data, double& durationSeconds) {
  std::size_t position = 0;
  std::uint64_t timestampScale = 1000000;
  bool hasDuration = false;
  double duration = 0.0;
  int guard = 0;
  while (position < data.size() && guard++ < 256) {
    std::uint32_t id = 0;
    std::uint64_t size = 0;
    bool unknown = false;
    if (!ReadEbmlIdView(data, position, id) ||
        !ReadEbmlSizeView(data, position, size, unknown) || unknown ||
        size > data.size() - position) {
      break;
    }
    const std::string_view payload = data.substr(position, static_cast<std::size_t>(size));
    position += static_cast<std::size_t>(size);
    if (id == 0x2AD7B1u) {
      const std::uint64_t value = ReadEbmlUInt(payload);
      if (value > 0) {
        timestampScale = value;
      }
    } else if (id == 0x4489u) {
      if (payload.size() == 4) {
        const std::uint32_t bits = ReadU32BE(payload, 0);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        duration = static_cast<double>(value);
        hasDuration = true;
      } else if (payload.size() == 8) {
        const std::uint64_t bits = ReadU64BE(payload, 0);
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        duration = value;
        hasDuration = true;
      }
    }
  }
  if (hasDuration && duration > 0.0 && timestampScale > 0) {
    const double seconds =
        duration * static_cast<double>(timestampScale) / 1e9;
    if (seconds > 0.0 && seconds < 1e9) {
      durationSeconds = seconds;
    }
  }
}

struct MatroskaTrack {
  int type = 0;
  int width = 0;
  int height = 0;
  std::string codec;
  double fps = 0.0;
};

void ParseMatroskaTrackEntry(std::string_view entry, MatroskaTrack& track) {
  std::size_t position = 0;
  int guard = 0;
  while (position < entry.size() && guard++ < 256) {
    std::uint32_t id = 0;
    std::uint64_t size = 0;
    bool unknown = false;
    if (!ReadEbmlIdView(entry, position, id) ||
        !ReadEbmlSizeView(entry, position, size, unknown) || unknown ||
        size > entry.size() - position) {
      break;
    }
    const std::string_view payload =
        entry.substr(position, static_cast<std::size_t>(size));
    position += static_cast<std::size_t>(size);
    if (id == 0x83u) {
      track.type = static_cast<int>(ReadEbmlUInt(payload));
    } else if (id == 0x86u) {
      track.codec.assign(payload);
      TrimAsciiWhitespace(track.codec);
    } else if (id == 0x23E383u) {
      const std::uint64_t defaultDuration = ReadEbmlUInt(payload);
      if (defaultDuration > 0) {
        track.fps = 1e9 / static_cast<double>(defaultDuration);
      }
    } else if (id == 0xE0u) {
      std::size_t videoPosition = 0;
      int videoGuard = 0;
      while (videoPosition < payload.size() && videoGuard++ < 64) {
        std::uint32_t videoId = 0;
        std::uint64_t videoSize = 0;
        bool videoUnknown = false;
        if (!ReadEbmlIdView(payload, videoPosition, videoId) ||
            !ReadEbmlSizeView(payload, videoPosition, videoSize,
                              videoUnknown) ||
            videoUnknown || videoSize > payload.size() - videoPosition) {
          break;
        }
        const std::string_view videoPayload =
            payload.substr(videoPosition,
                           static_cast<std::size_t>(videoSize));
        videoPosition += static_cast<std::size_t>(videoSize);
        if (videoId == 0xB0u) {
          track.width = static_cast<int>(ReadEbmlUInt(videoPayload));
        } else if (videoId == 0xBAu) {
          track.height = static_cast<int>(ReadEbmlUInt(videoPayload));
        }
      }
    }
  }
}

std::string NormalizeMatroskaCodec(const std::string& codecId) {
  if (codecId == "V_MPEG4/ISO/AVC") return "avc1";
  if (codecId == "V_MPEGH/ISO/HEVC") return "hevc";
  if (codecId == "V_VP8") return "vp08";
  if (codecId == "V_VP9") return "vp09";
  if (codecId == "V_AV1") return "av01";
  if (codecId == "V_MPEG2") return "mpg2";
  if (codecId == "V_MPEG4/ISO/ASP" || codecId == "V_MPEG4/ISO/SP") {
    return "mp4v";
  }
  if (codecId == "V_THEORA") return "theora";
  if (codecId == "A_AAC") return "aac";
  if (codecId == "A_OPUS") return "opus";
  if (codecId == "A_VORBIS") return "vorbis";
  if (codecId == "A_FLAC") return "flac";
  if (codecId == "A_MPEG/L3") return "mp3";
  return codecId;
}

void ReadMatroskaMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff fileSizeOff = input.tellg();
  if (fileSizeOff < 8) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(fileSizeOff);
  input.seekg(0, std::ios::beg);
  std::uint32_t id = 0;
  std::uint64_t size = 0;
  bool unknown = false;
  if (!ReadEbmlIdStream(input, id) || id != 0x1A45DFA3u ||
      !ReadEbmlSizeStream(input, size, unknown) || unknown || size > 4096) {
    return;
  }
  input.seekg(static_cast<std::streamoff>(size), std::ios::cur);
  if (!input || !ReadEbmlIdStream(input, id) || id != 0x18538067u ||
      !ReadEbmlSizeStream(input, size, unknown)) {
    return;
  }
  const std::streamoff segmentStart = input.tellg();
  if (segmentStart < 0) {
    return;
  }
  const std::uint64_t segmentEnd =
      unknown ? fileSize
              : std::min<std::uint64_t>(
                    fileSize,
                    static_cast<std::uint64_t>(segmentStart) + size);
  std::string infoData;
  std::string tracksData;
  bool hasInfo = false;
  bool hasTracks = false;
  int guard = 0;
  while (guard++ < 4096) {
    const std::streamoff position = input.tellg();
    if (position < 0 ||
        static_cast<std::uint64_t>(position) >= segmentEnd) {
      break;
    }
    std::uint32_t childId = 0;
    std::uint64_t childSize = 0;
    bool childUnknown = false;
    if (!ReadEbmlIdStream(input, childId) ||
        !ReadEbmlSizeStream(input, childSize, childUnknown)) {
      break;
    }
    const std::streamoff payloadPosition = input.tellg();
    if (payloadPosition < 0) {
      break;
    }
    if (childId == 0x1549A966u && !hasInfo) {
      if (childUnknown || childSize == 0 || childSize > 8u * 1024u * 1024u) {
        break;
      }
      infoData.resize(static_cast<std::size_t>(childSize));
      if (!ReadStreamExact(input, infoData.data(), infoData.size())) {
        break;
      }
      hasInfo = true;
    } else if (childId == 0x1654AE6Bu && !hasTracks) {
      if (childUnknown || childSize == 0 ||
          childSize > 32u * 1024u * 1024u) {
        break;
      }
      tracksData.resize(static_cast<std::size_t>(childSize));
      if (!ReadStreamExact(input, tracksData.data(), tracksData.size())) {
        break;
      }
      hasTracks = true;
    } else {
      if (childUnknown ||
          static_cast<std::uint64_t>(payloadPosition) + childSize >
              segmentEnd) {
        break;
      }
      input.seekg(static_cast<std::streamoff>(childSize), std::ios::cur);
      if (!input) {
        break;
      }
    }
    if (hasInfo && hasTracks) {
      break;
    }
  }
  double duration = 0.0;
  if (hasInfo) {
    ParseMatroskaInfo(infoData, duration);
  }
  std::vector<MatroskaTrack> tracks;
  if (hasTracks) {
    std::size_t position = 0;
    int trackGuard = 0;
    while (position < tracksData.size() && trackGuard++ < 4096) {
      std::uint32_t elementId = 0;
      std::uint64_t elementSize = 0;
      bool elementUnknown = false;
      if (!ReadEbmlIdView(tracksData, position, elementId) ||
          !ReadEbmlSizeView(tracksData, position, elementSize,
                            elementUnknown) ||
          elementUnknown ||
          elementSize > tracksData.size() - position) {
        break;
      }
      const std::string_view payload = std::string_view(tracksData).substr(
          position, static_cast<std::size_t>(elementSize));
      position += static_cast<std::size_t>(elementSize);
      if (elementId == 0xAEu) {
        MatroskaTrack track;
        ParseMatroskaTrackEntry(payload, track);
        tracks.push_back(std::move(track));
      }
    }
  }
  const MatroskaTrack* video = nullptr;
  const MatroskaTrack* audio = nullptr;
  for (const MatroskaTrack& track : tracks) {
    if (track.type == 1 && video == nullptr) {
      video = &track;
    } else if (track.type == 2 && audio == nullptr) {
      audio = &track;
    }
  }
  const MatroskaTrack* chosen = video != nullptr ? video : audio;
  if (video != nullptr) {
    if (video->width > 0 && video->width < 100000) {
      out.width = video->width;
    }
    if (video->height > 0 && video->height < 100000) {
      out.height = video->height;
    }
    if (video->fps > 0.0 && video->fps < 1000.0) {
      out.frame_rate = video->fps;
    }
  }
  if (chosen != nullptr && !chosen->codec.empty()) {
    out.codec = NormalizeMatroskaCodec(chosen->codec);
  }
  if (duration > 0.0) {
    out.duration = duration;
  }
}

// ---------------------------------------------------------------------------
// Fonts: TrueType/OpenType 'name' table (TTF/OTF/TTC/OTC)
// ---------------------------------------------------------------------------

struct FontNameTable {
  std::string family;
  std::string subfamily;
  std::string fullName;
};

std::string DecodeFontName(std::string_view bytes, int platformId,
                           int encodingId) {
  if (bytes.empty()) {
    return {};
  }
  if (platformId == 3) {
    if (encodingId == 10) {
      std::string output;
      for (std::size_t index = 0; index + 3 < bytes.size(); index += 4) {
        std::uint32_t codePoint = ReadU32BE(bytes, index);
        if (codePoint == 0) {
          break;
        }
        if (codePoint > 0x10FFFF ||
            (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
          codePoint = 0xFFFD;
        }
        AppendUtf8CodePoint(codePoint, output);
      }
      return output;
    }
    return Utf16ToUtf8(bytes, true);
  }
  if (platformId == 0) {
    return Utf16ToUtf8(bytes, true);
  }
  if (platformId == 1 && encodingId == 0) {
    const std::size_t nul = bytes.find('\0');
    const std::string_view trimmed =
        nul == std::string_view::npos ? bytes : bytes.substr(0, nul);
    return MacRomanToUtf8(trimmed);
  }
  const bool looksUtf16 = bytes.size() >= 2 && (bytes.size() % 2 == 0) &&
                          static_cast<unsigned char>(bytes[0]) == 0;
  if (looksUtf16) {
    return Utf16ToUtf8(bytes, true);
  }
  const std::size_t nul = bytes.find('\0');
  const std::string_view trimmed =
      nul == std::string_view::npos ? bytes : bytes.substr(0, nul);
  return Latin1ToUtf8(trimmed);
}

int FontNameScore(int platformId, int encodingId, int languageId) {
  if (platformId == 3) {
    int score = 100;
    if (encodingId == 0 || encodingId == 1 || encodingId == 10) {
      score += 10;
    }
    if (languageId == 0x0409) {
      score += 20;
    } else if ((languageId & 0x3FF) == 0x09) {
      score += 15;
    }
    return score;
  }
  if (platformId == 0) {
    return 80;
  }
  if (platformId == 1) {
    int score = 50;
    if (encodingId == 0) {
      score += 10;
    }
    if (languageId == 0) {
      score += 5;
    }
    return score;
  }
  return 10;
}

void ParseFontNameTable(std::string_view table, FontNameTable& names) {
  if (table.size() < 6) {
    return;
  }
  const std::uint16_t count = ReadU16BE(table, 2);
  const std::uint16_t stringOffset = ReadU16BE(table, 4);
  if (6 + static_cast<std::size_t>(count) * 12 > table.size()) {
    return;
  }
  int bestScore[3] = {-1, -1, -1};
  for (std::uint16_t index = 0; index < count; ++index) {
    const std::size_t recordOffset = 6 + static_cast<std::size_t>(index) * 12;
    const int platformId = ReadU16BE(table, recordOffset);
    const int encodingId = ReadU16BE(table, recordOffset + 2);
    const int languageId = ReadU16BE(table, recordOffset + 4);
    const int nameId = ReadU16BE(table, recordOffset + 6);
    const std::size_t length = ReadU16BE(table, recordOffset + 8);
    const std::size_t stringIndex = ReadU16BE(table, recordOffset + 10);
    int slot = -1;
    if (nameId == 1) {
      slot = 0;
    } else if (nameId == 2) {
      slot = 1;
    } else if (nameId == 4) {
      slot = 2;
    } else {
      continue;
    }
    const std::size_t start = static_cast<std::size_t>(stringOffset) +
                              stringIndex;
    if (start > table.size() || length > table.size() - start) {
      continue;
    }
    std::string decoded =
        DecodeFontName(table.substr(start, length), platformId, encodingId);
    TrimAsciiWhitespace(decoded);
    if (decoded.empty()) {
      continue;
    }
    const int score = FontNameScore(platformId, encodingId, languageId);
    if (score > bestScore[slot]) {
      bestScore[slot] = score;
      if (slot == 0) {
        names.family = decoded;
      } else if (slot == 1) {
        names.subfamily = decoded;
      } else {
        names.fullName = decoded;
      }
    }
  }
}

void ReadFontMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 12) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  input.seekg(0, std::ios::beg);
  unsigned char header[12] = {0};
  if (!ReadStreamExact(input, header, sizeof(header))) {
    return;
  }
  const std::string_view headerView(reinterpret_cast<const char*>(header),
                                    12);
  std::uint64_t sfntOffset = 0;
  if (headerView.substr(0, 4) == "ttcf") {
    const std::uint32_t fontCount = ReadU32BE(headerView, 8);
    if (fontCount == 0 || fontCount > 4096) {
      return;
    }
    std::string offsets;
    if (!ReadFileAt(path, 12, static_cast<std::uint64_t>(fontCount) * 4,
                    offsets)) {
      return;
    }
    sfntOffset = ReadU32BE(offsets, 0);
    if (sfntOffset + 12 > fileSize) {
      return;
    }
  }
  std::string sfntHeader;
  if (!ReadFileAt(path, sfntOffset, 12, sfntHeader)) {
    return;
  }
  const std::uint32_t sfntVersion = ReadU32BE(sfntHeader, 0);
  if (sfntVersion != 0x00010000u && sfntVersion != 0x4F54544Fu &&
      sfntVersion != 0x74727565u && sfntVersion != 0x74797031u) {
    return;
  }
  const std::uint16_t tableCount = ReadU16BE(sfntHeader, 4);
  if (tableCount == 0 || tableCount > 256) {
    return;
  }
  std::string records;
  if (!ReadFileAt(path, sfntOffset + 12,
                  static_cast<std::uint64_t>(tableCount) * 16, records)) {
    return;
  }
  for (std::uint16_t index = 0; index < tableCount; ++index) {
    const std::size_t recordOffset = static_cast<std::size_t>(index) * 16;
    if (records.substr(recordOffset, 4) != "name") {
      continue;
    }
    const std::uint64_t tableOffset = ReadU32BE(records, recordOffset + 8);
    const std::uint64_t tableLength = ReadU32BE(records, recordOffset + 12);
    if (tableLength == 0 || tableLength > 8u * 1024u * 1024u ||
        tableOffset > fileSize || tableLength > fileSize - tableOffset) {
      return;
    }
    std::string table;
    if (!ReadFileAt(path, tableOffset, tableLength, table)) {
      return;
    }
    FontNameTable names;
    ParseFontNameTable(table, names);
    if (names.family.empty() && names.subfamily.empty() &&
        names.fullName.empty()) {
      return;
    }
    out.font_family = names.family;
    out.font_subfamily = names.subfamily;
    out.font_full_name = names.fullName;
    return;
  }
}

// ---------------------------------------------------------------------------
// Images: EXIF GPS and fallback camera/date/dimension tags
// ---------------------------------------------------------------------------

struct TiffReader {
  std::string_view data;
  bool littleEndian = true;

  std::uint16_t U16(std::size_t offset) const {
    return littleEndian ? ReadU16LE(data, offset) : ReadU16BE(data, offset);
  }
  std::uint32_t U32(std::size_t offset) const {
    return littleEndian ? ReadU32LE(data, offset) : ReadU32BE(data, offset);
  }
};

struct TiffEntry {
  std::uint16_t tag = 0;
  std::uint16_t type = 0;
  std::uint32_t count = 0;
  std::size_t valueFieldOffset = 0;
};

std::size_t TiffTypeSize(std::uint16_t type) {
  switch (type) {
    case 1:
    case 2:
    case 6:
    case 7:
      return 1;
    case 3:
    case 8:
      return 2;
    case 4:
    case 9:
    case 11:
      return 4;
    case 5:
    case 10:
    case 12:
      return 8;
    default:
      return 0;
  }
}

bool ParseTiffIfd(const TiffReader& tiff, std::uint32_t offset,
                  std::vector<TiffEntry>& entries) {
  entries.clear();
  const std::size_t start = static_cast<std::size_t>(offset);
  if (start > tiff.data.size() || tiff.data.size() - start < 2) {
    return false;
  }
  const std::uint16_t count = tiff.U16(start);
  if (count > 1024) {
    return false;
  }
  const std::size_t entriesStart = start + 2;
  const std::size_t entriesBytes = static_cast<std::size_t>(count) * 12;
  if (entriesBytes > tiff.data.size() - entriesStart ||
      tiff.data.size() - entriesStart - entriesBytes < 4) {
    return false;
  }
  entries.reserve(count);
  for (std::uint16_t index = 0; index < count; ++index) {
    const std::size_t entryOffset = entriesStart +
                                    static_cast<std::size_t>(index) * 12;
    TiffEntry entry;
    entry.tag = tiff.U16(entryOffset);
    entry.type = tiff.U16(entryOffset + 2);
    entry.count = tiff.U32(entryOffset + 4);
    entry.valueFieldOffset = entryOffset + 8;
    entries.push_back(entry);
  }
  return true;
}

const TiffEntry* FindTiffEntry(const std::vector<TiffEntry>& entries,
                               std::uint16_t tag) {
  for (const TiffEntry& entry : entries) {
    if (entry.tag == tag) {
      return &entry;
    }
  }
  return nullptr;
}

std::string_view TiffEntryData(const TiffReader& tiff, const TiffEntry& entry,
                               std::size_t& length) {
  length = 0;
  const std::size_t unit = TiffTypeSize(entry.type);
  if (unit == 0 || entry.count == 0) {
    return {};
  }
  const std::uint64_t total = static_cast<std::uint64_t>(unit) * entry.count;
  if (total > 64u * 1024u * 1024u || entry.valueFieldOffset > tiff.data.size()) {
    return {};
  }
  if (total <= 4) {
    if (total > tiff.data.size() - entry.valueFieldOffset) {
      return {};
    }
    length = static_cast<std::size_t>(total);
    return tiff.data.substr(entry.valueFieldOffset, length);
  }
  const std::uint32_t offset = tiff.U32(entry.valueFieldOffset);
  if (static_cast<std::size_t>(offset) > tiff.data.size() ||
      total > tiff.data.size() - static_cast<std::size_t>(offset)) {
    return {};
  }
  length = static_cast<std::size_t>(total);
  return tiff.data.substr(static_cast<std::size_t>(offset), length);
}

std::string TiffAscii(const TiffReader& tiff, const TiffEntry& entry) {
  std::size_t length = 0;
  std::string_view raw = TiffEntryData(tiff, entry, length);
  if (raw.empty()) {
    return {};
  }
  std::size_t end = raw.find('\0');
  if (end == std::string_view::npos) {
    end = raw.size();
  }
  while (end > 0 &&
         (raw[end - 1] == ' ' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
    --end;
  }
  raw = raw.substr(0, end);
  return IsValidUtf8(raw) ? std::string(raw) : Latin1ToUtf8(raw);
}

std::uint64_t TiffUInt(const TiffReader& tiff, const TiffEntry& entry) {
  std::size_t length = 0;
  const std::string_view raw = TiffEntryData(tiff, entry, length);
  if (raw.empty()) {
    return 0;
  }
  if (entry.type == 1 && raw.size() >= 1) {
    return static_cast<unsigned char>(raw[0]);
  }
  if (entry.type == 3 && raw.size() >= 2) {
    return tiff.littleEndian ? ReadU16LE(raw, 0) : ReadU16BE(raw, 0);
  }
  if (entry.type == 4 && raw.size() >= 4) {
    return tiff.littleEndian ? ReadU32LE(raw, 0) : ReadU32BE(raw, 0);
  }
  return 0;
}

bool TiffRationals(const TiffReader& tiff, const TiffEntry& entry,
                   std::vector<double>& values) {
  if (entry.type != 5) {
    return false;
  }
  std::size_t length = 0;
  const std::string_view raw = TiffEntryData(tiff, entry, length);
  if (raw.size() < static_cast<std::size_t>(entry.count) * 8) {
    return false;
  }
  values.clear();
  for (std::uint32_t index = 0; index < entry.count && index < 16; ++index) {
    const std::size_t offset = static_cast<std::size_t>(index) * 8;
    const std::uint32_t numerator =
        tiff.littleEndian ? ReadU32LE(raw, offset) : ReadU32BE(raw, offset);
    const std::uint32_t denominator = tiff.littleEndian
                                          ? ReadU32LE(raw, offset + 4)
                                          : ReadU32BE(raw, offset + 4);
    if (denominator == 0) {
      return false;
    }
    values.push_back(static_cast<double>(numerator) /
                     static_cast<double>(denominator));
  }
  return !values.empty();
}

struct ExifInfo {
  bool hasGps = false;
  double latitude = 0.0;
  double longitude = 0.0;
  std::string make;
  std::string model;
  std::string taken;
  int width = 0;
  int height = 0;
};

bool ParseExifTiff(std::string_view tiffData, ExifInfo& out) {
  if (tiffData.size() < 8) {
    return false;
  }
  bool littleEndian = true;
  if (tiffData[0] == 'I' && tiffData[1] == 'I') {
    littleEndian = true;
  } else if (tiffData[0] == 'M' && tiffData[1] == 'M') {
    littleEndian = false;
  } else {
    return false;
  }
  const TiffReader tiff{tiffData, littleEndian};
  if (tiff.U16(2) != 42) {
    return false;
  }
  std::vector<TiffEntry> ifd0;
  if (!ParseTiffIfd(tiff, tiff.U32(4), ifd0)) {
    return false;
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x010F)) {
    out.make = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x0110)) {
    out.model = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x0132)) {
    out.taken = NormalizeDateDigits(TiffAscii(tiff, *entry));
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x0100)) {
    out.width = static_cast<int>(TiffUInt(tiff, *entry));
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x0101)) {
    out.height = static_cast<int>(TiffUInt(tiff, *entry));
  }
  if (const TiffEntry* pointer = FindTiffEntry(ifd0, 0x8769)) {
    std::vector<TiffEntry> exifIfd;
    if (ParseTiffIfd(tiff, static_cast<std::uint32_t>(TiffUInt(tiff, *pointer)),
                     exifIfd)) {
      if (const TiffEntry* entry = FindTiffEntry(exifIfd, 0x9003)) {
        const std::string taken =
            NormalizeDateDigits(TiffAscii(tiff, *entry));
        if (!taken.empty()) {
          out.taken = taken;
        }
      } else if (const TiffEntry* fallbackEntry =
                     FindTiffEntry(exifIfd, 0x9004)) {
        const std::string taken =
            NormalizeDateDigits(TiffAscii(tiff, *fallbackEntry));
        if (!taken.empty()) {
          out.taken = taken;
        }
      }
      if (out.width <= 0) {
        if (const TiffEntry* entry = FindTiffEntry(exifIfd, 0xA002)) {
          out.width = static_cast<int>(TiffUInt(tiff, *entry));
        }
      }
      if (out.height <= 0) {
        if (const TiffEntry* entry = FindTiffEntry(exifIfd, 0xA003)) {
          out.height = static_cast<int>(TiffUInt(tiff, *entry));
        }
      }
    }
  }
  if (const TiffEntry* pointer = FindTiffEntry(ifd0, 0x8825)) {
    std::vector<TiffEntry> gpsIfd;
    if (ParseTiffIfd(tiff, static_cast<std::uint32_t>(TiffUInt(tiff, *pointer)),
                     gpsIfd)) {
      const TiffEntry* latitudeEntry = FindTiffEntry(gpsIfd, 0x0002);
      const TiffEntry* longitudeEntry = FindTiffEntry(gpsIfd, 0x0004);
      if (latitudeEntry != nullptr && longitudeEntry != nullptr) {
        std::vector<double> latitudeValues;
        std::vector<double> longitudeValues;
        if (TiffRationals(tiff, *latitudeEntry, latitudeValues) &&
            TiffRationals(tiff, *longitudeEntry, longitudeValues) &&
            latitudeValues.size() >= 3 && longitudeValues.size() >= 3) {
          double latitude = latitudeValues[0] + latitudeValues[1] / 60.0 +
                            latitudeValues[2] / 3600.0;
          double longitude = longitudeValues[0] + longitudeValues[1] / 60.0 +
                             longitudeValues[2] / 3600.0;
          if (const TiffEntry* entry = FindTiffEntry(gpsIfd, 0x0001)) {
            const std::string ref = TiffAscii(tiff, *entry);
            if (!ref.empty() && (ref[0] == 'S' || ref[0] == 's')) {
              latitude = -latitude;
            }
          }
          if (const TiffEntry* entry = FindTiffEntry(gpsIfd, 0x0003)) {
            const std::string ref = TiffAscii(tiff, *entry);
            if (!ref.empty() && (ref[0] == 'W' || ref[0] == 'w')) {
              longitude = -longitude;
            }
          }
          if (ValidGpsCoordinate(latitude, longitude)) {
            out.hasGps = true;
            out.latitude = latitude;
            out.longitude = longitude;
          }
        }
      }
    }
  }
  return true;
}

void ApplyExifInfo(const ExifInfo& exif, MetadataInfo& out) {
  if (out.make.empty()) {
    out.make = exif.make;
  }
  if (out.model.empty()) {
    out.model = exif.model;
  }
  if (out.taken.empty()) {
    out.taken = exif.taken;
  }
  if (out.width <= 0 && exif.width > 0) {
    out.width = exif.width;
  }
  if (out.height <= 0 && exif.height > 0) {
    out.height = exif.height;
  }
  if (exif.hasGps) {
    SetGps(out, exif.latitude, exif.longitude);
  }
}

bool ReadJpegExifTiff(const FsPath& path, std::string& tiff) {
  tiff.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 4) {
    return false;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  input.seekg(0, std::ios::beg);
  unsigned char soi[2] = {0};
  if (!ReadStreamExact(input, soi, sizeof(soi)) || soi[0] != 0xFF ||
      soi[1] != 0xD8) {
    return false;
  }
  int guard = 0;
  while (guard++ < 1024) {
    const std::streamoff markerStart = input.tellg();
    if (markerStart < 0 ||
        static_cast<std::uint64_t>(markerStart) + 2 > fileSize) {
      break;
    }
    if (input.get() != 0xFF) {
      break;
    }
    int marker = input.get();
    if (marker == EOF) {
      break;
    }
    while (marker == 0xFF) {
      marker = input.get();
      if (marker == EOF) {
        break;
      }
    }
    if (marker == EOF) {
      break;
    }
    if (marker == 0xD8 || marker == 0x01 ||
        (marker >= 0xD0 && marker <= 0xD7)) {
      continue;
    }
    if (marker == 0xD9 || marker == 0xDA) {
      break;
    }
    unsigned char lengthBytes[2] = {0};
    if (!ReadStreamExact(input, lengthBytes, sizeof(lengthBytes))) {
      break;
    }
    const std::uint16_t segmentLength =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(lengthBytes[0])
                                    << 8) |
                                   lengthBytes[1]);
    if (segmentLength < 2) {
      break;
    }
    const std::uint32_t payloadLength =
        static_cast<std::uint32_t>(segmentLength) - 2;
    const std::streamoff payloadStart = input.tellg();
    if (payloadStart < 0 ||
        static_cast<std::uint64_t>(payloadStart) + payloadLength > fileSize) {
      break;
    }
    if (marker == 0xE1 && payloadLength >= 6) {
      char signature[6] = {0};
      if (ReadStreamExact(input, signature, sizeof(signature)) &&
          std::memcmp(signature, "Exif\0\0", 6) == 0) {
        const std::uint32_t remaining = payloadLength - 6;
        if (remaining < 8 || remaining > 8u * 1024u * 1024u) {
          return false;
        }
        tiff.resize(remaining);
        if (ReadStreamExact(input, tiff.data(), tiff.size())) {
          return true;
        }
        tiff.clear();
        return false;
      }
    }
    input.clear();
    input.seekg(payloadStart + payloadLength, std::ios::beg);
    if (!input) {
      break;
    }
  }
  return false;
}

bool ReadPngExifTiff(const FsPath& path, std::string& tiff) {
  tiff.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  unsigned char signature[8] = {0};
  if (!ReadStreamExact(input, signature, sizeof(signature))) {
    return false;
  }
  static const unsigned char kPngSignature[8] = {0x89, 'P', 'N', 'G',
                                                 0x0D, 0x0A, 0x1A, 0x0A};
  if (std::memcmp(signature, kPngSignature, sizeof(signature)) != 0) {
    return false;
  }
  int guard = 0;
  while (guard++ < 4096) {
    unsigned char header[8] = {0};
    if (!ReadStreamExact(input, header, sizeof(header))) {
      break;
    }
    const std::string_view headerView(
        reinterpret_cast<const char*>(header), sizeof(header));
    const std::uint32_t length = ReadU32BE(headerView, 0);
    const std::string type(headerView.substr(4, 4));
    if (type == "eXIf") {
      if (length < 8 || length > 8u * 1024u * 1024u) {
        return false;
      }
      std::string payload(static_cast<std::size_t>(length), '\0');
      if (!ReadStreamExact(input, payload.data(), payload.size())) {
        return false;
      }
      constexpr std::string_view kExifHeader("Exif\0\0", 6);
      if (payload.size() >= 6 && payload.compare(0, 6, kExifHeader) == 0) {
        payload.erase(0, 6);
      }
      if (payload.size() < 8) {
        return false;
      }
      tiff = std::move(payload);
      return true;
    }
    if (type == "IEND") {
      break;
    }
    input.seekg(static_cast<std::streamoff>(length) + 4, std::ios::cur);
    if (!input) {
      break;
    }
  }
  return false;
}

bool ReadWebpExifTiff(const FsPath& path, std::string& tiff) {
  tiff.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  char header[12] = {0};
  if (!ReadStreamExact(input, header, sizeof(header)) ||
      std::memcmp(header, "RIFF", 4) != 0 ||
      std::memcmp(header + 8, "WEBP", 4) != 0) {
    return false;
  }
  int guard = 0;
  while (guard++ < 1024) {
    char chunkHeader[8] = {0};
    if (!ReadStreamExact(input, chunkHeader, sizeof(chunkHeader))) {
      break;
    }
    const std::string_view chunkView(chunkHeader, sizeof(chunkHeader));
    const std::uint32_t length = ReadU32LE(chunkView, 4);
    if (std::memcmp(chunkHeader, "EXIF", 4) == 0) {
      if (length < 8 || length > 8u * 1024u * 1024u) {
        return false;
      }
      std::string payload(static_cast<std::size_t>(length), '\0');
      if (!ReadStreamExact(input, payload.data(), payload.size())) {
        return false;
      }
      constexpr std::string_view kExifHeader("Exif\0\0", 6);
      if (payload.size() >= 6 && payload.compare(0, 6, kExifHeader) == 0) {
        payload.erase(0, 6);
      }
      if (payload.size() < 8) {
        return false;
      }
      tiff = std::move(payload);
      return true;
    }
    input.seekg(static_cast<std::streamoff>(length) + (length & 1u),
                std::ios::cur);
    if (!input) {
      break;
    }
  }
  return false;
}

void ReadImageExifMetadata(const FsPath& path, const std::string& extension,
                           MetadataInfo& out) {
  std::string tiff;
  bool found = false;
  if (extension == ".jpg" || extension == ".jpeg") {
    found = ReadJpegExifTiff(path, tiff);
  } else if (extension == ".tif" || extension == ".tiff") {
    found = ReadFileHead(path, 32u * 1024u * 1024u, tiff);
  } else if (extension == ".png") {
    found = ReadPngExifTiff(path, tiff);
  } else if (extension == ".webp") {
    found = ReadWebpExifTiff(path, tiff);
  }
  if (!found || tiff.empty()) {
    return;
  }
  ExifInfo exif;
  if (!ParseExifTiff(tiff, exif)) {
    return;
  }
  ApplyExifInfo(exif, out);
}

}  // namespace

bool ReadMetadata(const FsPath& source, MetadataInfo& out) {
  try {
    out = MetadataInfo{};
    if (source.empty() || !PathExists(source)) {
      return false;
    }
    const std::string extension = LowerExtension(source);
    if (extension == ".pdf") {
      ReadPdfMetadata(source, out);
    } else if (extension == ".docx" || extension == ".xlsx" ||
               extension == ".pptx" || extension == ".docm" ||
               extension == ".xlsm" || extension == ".pptm") {
      ReadOfficeMetadata(source, out);
    } else if (extension == ".jpg" || extension == ".jpeg" ||
               extension == ".png" || extension == ".tif" ||
               extension == ".tiff" || extension == ".bmp" ||
               extension == ".gif" || extension == ".webp" ||
               extension == ".heic" || extension == ".heif") {
#ifdef _WIN32
      ReadImageMetadata(source, out);
#endif
      ReadImageExifMetadata(source, extension, out);
    } else if (extension == ".mp3") {
      ReadId3Metadata(source, out);
    } else if (extension == ".mp4" || extension == ".m4v" ||
               extension == ".mov" || extension == ".m4a") {
      ReadMp4Metadata(source, out);
    } else if (extension == ".mkv" || extension == ".webm") {
      ReadMatroskaMetadata(source, out);
    } else if (extension == ".ttf" || extension == ".otf" ||
               extension == ".ttc" || extension == ".otc") {
      ReadFontMetadata(source, out);
    }
    FillFileTimes(source, out);
    return true;
  } catch (...) {
    out = MetadataInfo{};
    return false;
  }
}

}  // namespace rh
