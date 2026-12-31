#include "renamehub/metadata.hpp"

#include <algorithm>
#include <array>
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
    } else if (entity.size() >= 2 && entity[0] == '#') {
      // Numeric character reference: &#1234; or &#x1F600;.
      std::uint32_t codePoint = 0;
      bool valid = true;
      if (entity[1] == 'x' || entity[1] == 'X') {
        if (entity.size() < 3) {
          valid = false;
        }
        for (std::size_t digit = 2; digit < entity.size() && valid; ++digit) {
          const char character = entity[digit];
          int digitValue = -1;
          if (character >= '0' && character <= '9') {
            digitValue = character - '0';
          } else if (character >= 'a' && character <= 'f') {
            digitValue = character - 'a' + 10;
          } else if (character >= 'A' && character <= 'F') {
            digitValue = character - 'A' + 10;
          }
          if (digitValue < 0 || codePoint > 0x10FFFF) {
            valid = false;
          } else {
            codePoint = (codePoint << 4) |
                        static_cast<std::uint32_t>(digitValue);
          }
        }
      } else {
        for (std::size_t digit = 1; digit < entity.size() && valid; ++digit) {
          const char character = entity[digit];
          if (character < '0' || character > '9' ||
              codePoint > 0x10FFFF) {
            valid = false;
          } else {
            codePoint = codePoint * 10 +
                        static_cast<std::uint32_t>(character - '0');
          }
        }
      }
      if (valid && codePoint <= 0x10FFFF &&
          !(codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
        AppendUtf8CodePoint(codePoint, output);
      } else {
        output += value.substr(index, end - index + 1);
      }
    } else {
      output += value.substr(index, end - index + 1);
    }
    index = end;
  }
  return output;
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

std::string ReadShellStringVectorJoined(IPropertyStore* store,
                                        const PROPERTYKEY& key,
                                        const char* separator) {
  PROPVARIANT value;
  PropVariantInit(&value);
  std::string output;
  if (SUCCEEDED(store->GetValue(key, &value))) {
    if (value.vt == (VT_VECTOR | VT_LPWSTR) && value.calpwstr.cElems > 0 &&
        value.calpwstr.pElems != nullptr) {
      for (ULONG index = 0; index < value.calpwstr.cElems && index < 256;
           ++index) {
        std::string item =
            WideToUtf8(value.calpwstr.pElems[index],
                       static_cast<int>(wcslen(value.calpwstr.pElems[index])));
        std::size_t start = 0;
        while (start < item.size() &&
               (item[start] == ' ' || item[start] == '\t' ||
                item[start] == '\r' || item[start] == '\n')) {
          ++start;
        }
        std::size_t end = item.size();
        while (end > start &&
               (item[end - 1] == ' ' || item[end - 1] == '\t' ||
                item[end - 1] == '\r' || item[end - 1] == '\n')) {
          --end;
        }
        if (end > start) {
          if (!output.empty()) {
            output += separator;
          }
          output.append(item, start, end - start);
        }
      }
    } else {
      output = PropVariantString(value);
    }
  }
  PropVariantClear(&value);
  return output;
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
    out.description = ReadShellProperty(store, PKEY_Comment);
    out.copyright = ReadShellProperty(store, PKEY_Copyright);
    const std::string keywords =
        ReadShellStringVectorJoined(store, PKEY_Keywords, "; ");
    if (!keywords.empty()) {
      out.keywords = keywords;
    }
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

// Low-level helpers defined later in this file; forward declared here because
// the PDF and OOXML readers below use them before their definition.
std::uint16_t ReadU16BE(std::string_view data, std::size_t offset);
std::uint16_t ReadU16LE(std::string_view data, std::size_t offset);
std::uint32_t ReadU32BE(std::string_view data, std::size_t offset);
std::uint32_t ReadU32LE(std::string_view data, std::size_t offset);
std::uint64_t ReadU64BE(std::string_view data, std::size_t offset);
std::uint64_t ReadU64LE(std::string_view data, std::size_t offset);
bool ReadStreamExact(std::istream& input, void* buffer, std::size_t count);
bool ReadFileAt(const FsPath& path, std::uint64_t offset, std::uint64_t length,
                std::string& out);
bool ReadFileHead(const FsPath& path, std::size_t maxBytes, std::string& out);

// ---------------------------------------------------------------------------
// PDF Info dictionary (META-002)
// ---------------------------------------------------------------------------
//
// Scope and limits:
//   * Files up to 32 MiB are read into memory; larger files are skipped.
//   * The Info dictionary is located through the trailer /Info reference (or a
//     cross-reference stream dictionary), with a fallback to an unambiguous
//     top-level object dictionary carrying Info keys for minimal PDFs that
//     have no trailer.
//   * Only uncompressed top-level object dictionaries are inspected. Object
//     streams (/Type /ObjStm) and compressed cross-reference streams are not
//     inflated, so an Info dictionary stored inside them is not read.
//   * Info values must be direct literal or hex strings; indirect string
//     values (e.g. /Title 9 0 R) are not resolved.
//   * An /Encrypt entry in a trailer, a cross-reference stream dictionary or
//     any top-level dictionary marks the document as encrypted. Encrypted
//     documents are never decrypted: all metadata fields stay empty and
//     `encrypted` is set.
//   * Literal strings support nested parentheses, backslash escapes, octal
//     escapes and line continuations; hex strings and PDFDocEncoding,
//     UTF-16BE (BOM) and UTF-16LE (BOM, non-standard but common) text are
//     decoded. Individual values are capped at 64 KiB.

constexpr std::size_t kPdfMaxFileBytes = 32u * 1024u * 1024u;
constexpr std::size_t kPdfMaxStringBytes = 64u * 1024u;

std::uint32_t PdfDocEncodingCodePoint(unsigned char value) {
  static const std::uint16_t kTable[32] = {
      0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044,
      0x2039, 0x203A, 0x2212, 0x2030, 0x201E, 0x201C, 0x201D, 0x2018,
      0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160,
      0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E, 0xFFFD};
  return kTable[value - 0x80];
}

std::string DecodePdfBytes(const std::string& bytes) {
  std::string output;
  if (bytes.size() >= 2 &&
      static_cast<unsigned char>(bytes[0]) == 0xFE &&
      static_cast<unsigned char>(bytes[1]) == 0xFF) {
    // UTF-16BE with BOM (ISO 32000 text string).
    output.reserve(bytes.size());
    for (std::size_t index = 2; index + 1 < bytes.size(); index += 2) {
      const std::uint32_t code =
          (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index]))
           << 8) |
          static_cast<unsigned char>(bytes[index + 1]);
      AppendUtf8CodePoint(code, output);
    }
  } else if (bytes.size() >= 2 &&
             static_cast<unsigned char>(bytes[0]) == 0xFF &&
             static_cast<unsigned char>(bytes[1]) == 0xFE) {
    // UTF-16LE with BOM: not permitted by ISO 32000, but emitted by some
    // non-conforming writers. Decoded best effort.
    output.reserve(bytes.size());
    for (std::size_t index = 2; index + 1 < bytes.size(); index += 2) {
      const std::uint32_t code =
          static_cast<unsigned char>(bytes[index]) |
          (static_cast<std::uint32_t>(
               static_cast<unsigned char>(bytes[index + 1]))
           << 8);
      AppendUtf8CodePoint(code, output);
    }
  } else {
    // PDFDocEncoding: 0x80-0x9F and 0xA0 (Euro) are special; the remaining
    // high bytes match ISO-8859-1.
    output.reserve(bytes.size() * 2);
    for (const char character : bytes) {
      const unsigned char value = static_cast<unsigned char>(character);
      if (value < 0x80) {
        output.push_back(character);
      } else if (value <= 0x9F) {
        AppendUtf8CodePoint(PdfDocEncodingCodePoint(value), output);
      } else if (value == 0xA0) {
        AppendUtf8CodePoint(0x20AC, output);
      } else {
        AppendUtf8CodePoint(value, output);
      }
    }
  }
  while (!output.empty() && output.back() == '\0') {
    output.pop_back();
  }
  return output;
}

bool PdfIsWhitespace(char character) {
  return character == '\0' || character == '\t' || character == '\n' ||
         character == '\f' || character == '\r' || character == ' ';
}

bool PdfIsDelimiter(char character) {
  return PdfIsWhitespace(character) || character == '(' || character == ')' ||
         character == '<' || character == '>' || character == '[' ||
         character == ']' || character == '{' || character == '}' ||
         character == '/' || character == '%';
}

void PdfSkipSpaceAndComments(std::string_view data, std::size_t& pos) {
  while (pos < data.size()) {
    if (PdfIsWhitespace(data[pos])) {
      ++pos;
      continue;
    }
    if (data[pos] == '%') {
      while (pos < data.size() && data[pos] != '\n' && data[pos] != '\r') {
        ++pos;
      }
      continue;
    }
    break;
  }
}

bool PdfReadRegularToken(std::string_view data, std::size_t& pos,
                         std::string& token) {
  token.clear();
  while (pos < data.size() && !PdfIsDelimiter(data[pos])) {
    token.push_back(data[pos]);
    ++pos;
  }
  return !token.empty();
}

bool PdfReadName(std::string_view data, std::size_t& pos, std::string& name) {
  name.clear();
  if (pos >= data.size() || data[pos] != '/') {
    return false;
  }
  ++pos;
  const auto hexValue = [](char character) -> int {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
  };
  while (pos < data.size() && !PdfIsDelimiter(data[pos])) {
    const char character = data[pos++];
    if (character == '#' && pos + 1 < data.size()) {
      const int high = hexValue(data[pos]);
      const int low = hexValue(data[pos + 1]);
      if (high >= 0 && low >= 0) {
        name.push_back(static_cast<char>((high << 4) | low));
        pos += 2;
        continue;
      }
    }
    name.push_back(character);
  }
  return true;
}

bool PdfParseIntegerToken(std::string_view token, long long& out) {
  if (token.empty()) {
    return false;
  }
  std::size_t index = 0;
  bool negative = false;
  if (token[index] == '+' || token[index] == '-') {
    negative = token[index] == '-';
    ++index;
  }
  if (index >= token.size()) {
    return false;
  }
  unsigned long long value = 0;
  for (; index < token.size(); ++index) {
    if (token[index] < '0' || token[index] > '9') {
      return false;
    }
    if (value > 1000000000000ull) {
      return false;
    }
    value = value * 10 + static_cast<unsigned long long>(token[index] - '0');
  }
  out = negative ? -static_cast<long long>(value)
                 : static_cast<long long>(value);
  return true;
}

bool PdfReadInteger(std::string_view data, std::size_t& pos, long long& out) {
  const std::size_t save = pos;
  PdfSkipSpaceAndComments(data, pos);
  std::string token;
  if (!PdfReadRegularToken(data, pos, token) ||
      !PdfParseIntegerToken(token, out)) {
    pos = save;
    return false;
  }
  return true;
}

bool PdfReadKeyword(std::string_view data, std::size_t& pos,
                    std::string_view keyword) {
  const std::size_t save = pos;
  PdfSkipSpaceAndComments(data, pos);
  if (pos + keyword.size() > data.size() ||
      data.compare(pos, keyword.size(), keyword) != 0) {
    pos = save;
    return false;
  }
  const std::size_t after = pos + keyword.size();
  if (after < data.size() && !PdfIsDelimiter(data[after])) {
    pos = save;
    return false;
  }
  pos = after;
  return true;
}

bool ParsePdfLiteral(std::string_view text, std::size_t start,
                     std::string& out, std::size_t& next) {
  out.clear();
  if (start >= text.size() || text[start] != '(') {
    return false;
  }
  int depth = 1;
  std::size_t index = start + 1;
  std::string bytes;
  bytes.reserve(std::min<std::size_t>(text.size() - start, 256));
  while (index < text.size() && depth > 0) {
    const char character = text[index];
    if (character == '\\') {
      if (index + 1 >= text.size()) {
        return false;
      }
      const char escaped = text[index + 1];
      if (escaped == '\r' || escaped == '\n') {
        // Line continuation: backslash + end-of-line is dropped.
        index += 2;
        if (escaped == '\r' && index < text.size() && text[index] == '\n') {
          ++index;
        }
        continue;
      }
      if (escaped >= '0' && escaped <= '7') {
        int value = 0;
        int digits = 0;
        std::size_t digitIndex = index + 1;
        while (digitIndex < text.size() && digits < 3 &&
               text[digitIndex] >= '0' && text[digitIndex] <= '7') {
          value = value * 8 + (text[digitIndex] - '0');
          ++digitIndex;
          ++digits;
        }
        if (bytes.size() < kPdfMaxStringBytes) {
          bytes.push_back(static_cast<char>(value & 0xFF));
        }
        index = digitIndex;
        continue;
      }
      char decoded = escaped;
      if (escaped == 'n') {
        decoded = '\n';
      } else if (escaped == 'r') {
        decoded = '\r';
      } else if (escaped == 't') {
        decoded = '\t';
      } else if (escaped == 'b') {
        decoded = '\b';
      } else if (escaped == 'f') {
        decoded = '\f';
      }
      if (bytes.size() < kPdfMaxStringBytes) {
        bytes.push_back(decoded);
      }
      index += 2;
      continue;
    }
    if (character == '(') {
      ++depth;
      if (bytes.size() < kPdfMaxStringBytes) {
        bytes.push_back(character);
      }
    } else if (character == ')') {
      --depth;
      if (depth > 0 && bytes.size() < kPdfMaxStringBytes) {
        bytes.push_back(character);
      }
    } else if (bytes.size() < kPdfMaxStringBytes) {
      bytes.push_back(character);
    }
    ++index;
  }
  if (depth != 0) {
    return false;
  }
  next = index;
  out = DecodePdfBytes(bytes);
  return true;
}

bool ParsePdfHex(std::string_view text, std::size_t start, std::string& out,
                 std::size_t& next) {
  out.clear();
  if (start >= text.size() || text[start] != '<') {
    return false;
  }
  if (start + 1 < text.size() && text[start + 1] == '<') {
    return false;  // Dictionary, not a hex string.
  }
  const std::size_t end = text.find('>', start + 1);
  if (end == std::string_view::npos) {
    return false;
  }
  std::string digits;
  digits.reserve(std::min<std::size_t>(end - start, 256));
  for (std::size_t index = start + 1; index < end; ++index) {
    const char character = text[index];
    if (std::isxdigit(static_cast<unsigned char>(character)) &&
        digits.size() < kPdfMaxStringBytes * 2) {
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
  next = end + 1;
  out = DecodePdfBytes(bytes);
  return true;
}

struct PdfInfoFields {
  std::string title;
  std::string author;
  std::string subject;
  std::string keywords;
  std::string created;
  std::string modified;
  std::string creator;
  std::string producer;

  bool any() const {
    return !(title.empty() && author.empty() && subject.empty() &&
             keywords.empty() && created.empty() && modified.empty() &&
             creator.empty() && producer.empty());
  }

  int presentCount() const {
    int count = 0;
    count += title.empty() ? 0 : 1;
    count += author.empty() ? 0 : 1;
    count += subject.empty() ? 0 : 1;
    count += keywords.empty() ? 0 : 1;
    count += created.empty() ? 0 : 1;
    count += modified.empty() ? 0 : 1;
    count += creator.empty() ? 0 : 1;
    count += producer.empty() ? 0 : 1;
    return count;
  }
};

struct PdfDictScan {
  PdfInfoFields fields;
  bool hasDirectInfo = false;
  PdfInfoFields directInfo;
  bool isInfoRef = false;
  std::uint64_t infoRef = 0;
  bool hasEncrypt = false;
  bool hasLength = false;
  std::uint64_t length = 0;
  bool hasStructuralKey = false;
};

bool PdfParseDict(std::string_view data, std::size_t& pos, PdfDictScan& scan,
                  int depth);

bool PdfSkipValue(std::string_view data, std::size_t& pos, int depth) {
  if (depth > 32) {
    return false;
  }
  PdfSkipSpaceAndComments(data, pos);
  if (pos >= data.size()) {
    return false;
  }
  const char character = data[pos];
  if (character == '(') {
    std::string ignored;
    std::size_t next = pos;
    if (!ParsePdfLiteral(data, pos, ignored, next)) {
      return false;
    }
    pos = next;
    return true;
  }
  if (character == '<') {
    if (pos + 1 < data.size() && data[pos + 1] == '<') {
      PdfDictScan nested;
      return PdfParseDict(data, pos, nested, depth + 1);
    }
    std::string ignored;
    std::size_t next = pos;
    if (!ParsePdfHex(data, pos, ignored, next)) {
      return false;
    }
    pos = next;
    return true;
  }
  if (character == '[') {
    ++pos;
    int guard = 0;
    while (guard++ < 100000) {
      PdfSkipSpaceAndComments(data, pos);
      if (pos >= data.size()) {
        return false;
      }
      if (data[pos] == ']') {
        ++pos;
        return true;
      }
      if (!PdfSkipValue(data, pos, depth + 1)) {
        return false;
      }
    }
    return false;
  }
  if (character == '/') {
    std::string name;
    return PdfReadName(data, pos, name);
  }
  if (character == ')' || character == '>' || character == ']' ||
      character == '{' || character == '}') {
    ++pos;
    return true;
  }
  std::string token;
  if (!PdfReadRegularToken(data, pos, token)) {
    ++pos;
    return true;
  }
  long long first = 0;
  if (PdfParseIntegerToken(token, first)) {
    const std::size_t save = pos;
    long long second = 0;
    if (PdfReadInteger(data, pos, second) && PdfReadKeyword(data, pos, "R")) {
      return true;
    }
    pos = save;
  }
  return true;
}

bool PdfParseDict(std::string_view data, std::size_t& pos, PdfDictScan& scan,
                  int depth) {
  if (depth > 32) {
    return false;
  }
  PdfSkipSpaceAndComments(data, pos);
  if (pos + 1 >= data.size() || data[pos] != '<' || data[pos + 1] != '<') {
    return false;
  }
  pos += 2;
  int guard = 0;
  while (guard++ < 65536) {
    PdfSkipSpaceAndComments(data, pos);
    if (pos >= data.size()) {
      return false;
    }
    if (pos + 1 < data.size() && data[pos] == '>' && data[pos + 1] == '>') {
      pos += 2;
      return true;
    }
    if (data[pos] != '/') {
      return false;
    }
    std::string key;
    if (!PdfReadName(data, pos, key)) {
      return false;
    }
    PdfSkipSpaceAndComments(data, pos);
    if (pos >= data.size()) {
      return false;
    }
    if (pos + 1 < data.size() && data[pos] == '>' && data[pos + 1] == '>') {
      return false;  // Key without a value.
    }
    if (key == "Encrypt") {
      scan.hasEncrypt = true;
      if (!PdfSkipValue(data, pos, depth + 1)) {
        return false;
      }
      continue;
    }
    if (key == "Info") {
      PdfSkipSpaceAndComments(data, pos);
      if (pos + 1 < data.size() && data[pos] == '<' && data[pos + 1] == '<') {
        PdfDictScan nested;
        if (!PdfParseDict(data, pos, nested, depth + 1)) {
          return false;
        }
        if (nested.fields.any()) {
          scan.directInfo = nested.fields;
          scan.hasDirectInfo = true;
        }
        if (nested.hasEncrypt) {
          scan.hasEncrypt = true;
        }
        continue;
      }
      const std::size_t save = pos;
      long long number = 0;
      long long generation = 0;
      if (PdfReadInteger(data, pos, number) && number >= 0 &&
          PdfReadInteger(data, pos, generation) && generation >= 0 &&
          PdfReadKeyword(data, pos, "R")) {
        scan.isInfoRef = true;
        scan.infoRef = static_cast<std::uint64_t>(number);
        continue;
      }
      pos = save;
      if (!PdfSkipValue(data, pos, depth + 1)) {
        return false;
      }
      continue;
    }
    if (key == "Title" || key == "Author" || key == "Subject" ||
        key == "Keywords" || key == "CreationDate" || key == "ModDate" ||
        key == "Creator" || key == "Producer") {
      PdfSkipSpaceAndComments(data, pos);
      std::string value;
      bool haveValue = false;
      if (pos < data.size() && data[pos] == '(') {
        std::size_t next = pos;
        if (!ParsePdfLiteral(data, pos, value, next)) {
          return false;
        }
        pos = next;
        haveValue = true;
      } else if (pos < data.size() && data[pos] == '<' &&
                 !(pos + 1 < data.size() && data[pos + 1] == '<')) {
        std::size_t next = pos;
        if (!ParsePdfHex(data, pos, value, next)) {
          return false;
        }
        pos = next;
        haveValue = true;
      } else if (!PdfSkipValue(data, pos, depth + 1)) {
        return false;
      }
      if (haveValue && !value.empty()) {
        if (key == "Title" && scan.fields.title.empty()) {
          scan.fields.title = value;
        } else if (key == "Author" && scan.fields.author.empty()) {
          scan.fields.author = value;
        } else if (key == "Subject" && scan.fields.subject.empty()) {
          scan.fields.subject = value;
        } else if (key == "Keywords" && scan.fields.keywords.empty()) {
          scan.fields.keywords = value;
        } else if (key == "CreationDate" && scan.fields.created.empty()) {
          scan.fields.created = value;
        } else if (key == "ModDate" && scan.fields.modified.empty()) {
          scan.fields.modified = value;
        } else if (key == "Creator" && scan.fields.creator.empty()) {
          scan.fields.creator = value;
        } else if (key == "Producer" && scan.fields.producer.empty()) {
          scan.fields.producer = value;
        }
      }
      continue;
    }
    if (key == "Length") {
      const std::size_t save = pos;
      long long value = 0;
      if (PdfReadInteger(data, pos, value) && value >= 0) {
        scan.hasLength = true;
        scan.length = static_cast<std::uint64_t>(value);
      } else {
        pos = save;
        if (!PdfSkipValue(data, pos, depth + 1)) {
          return false;
        }
      }
      continue;
    }
    if (key == "Parent" || key == "Dest" || key == "A" || key == "Subtype" ||
        key == "Type" || key == "Kids" || key == "Rect" || key == "Names" ||
        key == "Pages" || key == "Outlines") {
      scan.hasStructuralKey = true;
    }
    if (!PdfSkipValue(data, pos, depth + 1)) {
      return false;
    }
  }
  return false;
}

void PdfSkipStream(std::string_view data, std::size_t& pos, bool hasLength,
                   std::uint64_t length) {
  PdfSkipSpaceAndComments(data, pos);
  if (!PdfReadKeyword(data, pos, "stream")) {
    return;
  }
  // The stream keyword is followed by CRLF or LF; tolerate CR alone.
  if (pos < data.size() && data[pos] == '\r') {
    ++pos;
  }
  if (pos < data.size() && data[pos] == '\n') {
    ++pos;
  }
  const std::size_t dataStart = pos;
  if (hasLength && length > 0 && length <= data.size() - dataStart) {
    const std::size_t expectedEnd =
        dataStart + static_cast<std::size_t>(length);
    std::size_t probe = expectedEnd;
    while (probe < data.size() && PdfIsWhitespace(data[probe])) {
      ++probe;
    }
    if (probe + 9 <= data.size() &&
        data.compare(probe, 9, "endstream") == 0) {
      pos = probe + 9;
      return;
    }
  }
  const std::size_t end = data.find("endstream", dataStart);
  if (end == std::string_view::npos) {
    pos = data.size();
    return;
  }
  pos = end + 9;
}

void PdfSkipStreamAfterDict(std::string_view data, std::size_t& pos,
                            const PdfDictScan& scan) {
  const std::size_t save = pos;
  PdfSkipSpaceAndComments(data, pos);
  if (pos + 6 <= data.size() && data.compare(pos, 6, "stream") == 0 &&
      (pos + 6 == data.size() || PdfIsDelimiter(data[pos + 6]))) {
    PdfSkipStream(data, pos, scan.hasLength, scan.length);
  } else {
    pos = save;
  }
}

struct PdfCandidate {
  std::uint64_t number = 0;
  int score = 0;
  std::size_t order = 0;
  PdfInfoFields fields;
};

void ScanPdfContent(std::string_view data, bool& encrypted,
                    std::vector<PdfCandidate>& candidates,
                    std::vector<std::uint64_t>& infoRefs,
                    bool& hasTrailerDirectInfo,
                    PdfInfoFields& trailerDirectInfo) {
  std::size_t pos = 0;
  std::size_t order = 0;
  int guard = 0;
  while (pos < data.size() && guard++ < 2000000) {
    PdfSkipSpaceAndComments(data, pos);
    if (pos >= data.size()) {
      break;
    }
    const char character = data[pos];
    if (character == '/' || character == '<' || character == '[' ||
        character == '(') {
      if (!PdfSkipValue(data, pos, 0)) {
        ++pos;
      }
      continue;
    }
    if (character == ']' || character == '>' || character == ')' ||
        character == '{' || character == '}') {
      ++pos;
      continue;
    }
    std::string token;
    if (!PdfReadRegularToken(data, pos, token)) {
      ++pos;
      continue;
    }
    if (token == "trailer") {
      PdfDictScan scan;
      if (PdfParseDict(data, pos, scan, 0)) {
        if (scan.hasEncrypt) {
          encrypted = true;
        }
        if (scan.isInfoRef) {
          infoRefs.push_back(scan.infoRef);
        }
        if (scan.hasDirectInfo) {
          trailerDirectInfo = scan.directInfo;
          hasTrailerDirectInfo = true;
        } else if (scan.fields.any()) {
          trailerDirectInfo = scan.fields;
          hasTrailerDirectInfo = true;
        }
      }
      continue;
    }
    if (token == "stream") {
      PdfSkipStream(data, pos, false, 0);
      continue;
    }
    long long number = 0;
    if (!PdfParseIntegerToken(token, number)) {
      continue;  // xref, endobj, startxref, obj, R, f, n, ...
    }
    const std::size_t save = pos;
    long long generation = 0;
    if (!PdfReadInteger(data, pos, generation) ||
        !PdfReadKeyword(data, pos, "obj")) {
      pos = save;
      continue;
    }
    PdfSkipSpaceAndComments(data, pos);
    const std::size_t valueStart = pos;
    bool parsedDict = false;
    PdfDictScan scan;
    if (pos + 1 < data.size() && data[pos] == '<' && data[pos + 1] == '<') {
      parsedDict = PdfParseDict(data, pos, scan, 0);
    }
    if (parsedDict) {
      if (scan.hasEncrypt) {
        encrypted = true;
      }
      if (scan.isInfoRef) {
        infoRefs.push_back(scan.infoRef);
      }
      // An inline /Info dictionary nested inside a regular object (for
      // example the Catalog's /Info<</Producer(...)>>) is only a fallback
      // candidate; it must not override the trailer's /Info reference.
      // Only an actual trailer / xref-stream dictionary (handled below and in
      // the "trailer" branch) may claim trailerDirectInfo priority.
      if (scan.fields.any()) {
        PdfCandidate candidate;
        candidate.number =
            number >= 0 ? static_cast<std::uint64_t>(number) : 0;
        candidate.order = order++;
        candidate.fields = scan.fields;
        const PdfInfoFields& fields = scan.fields;
        candidate.score = 0;
        if (!fields.author.empty() || !fields.subject.empty() ||
            !fields.created.empty() || !fields.modified.empty() ||
            !fields.creator.empty() || !fields.producer.empty() ||
            !fields.keywords.empty()) {
          candidate.score += 3;
        }
        candidate.score += fields.presentCount();
        if (scan.hasStructuralKey) {
          candidate.score -= 10;
        }
        candidates.push_back(std::move(candidate));
      }
      PdfSkipStreamAfterDict(data, pos, scan);
      continue;
    }
    // Not a dictionary object: skip the value and any following stream.
    pos = valueStart;
    if (!PdfSkipValue(data, pos, 0)) {
      pos = valueStart + 1;
    }
    PdfDictScan emptyScan;
    PdfSkipStreamAfterDict(data, pos, emptyScan);
  }
}

void ReadPdfMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff <= 0 ||
      static_cast<std::uint64_t>(sizeOff) > kPdfMaxFileBytes) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  input.seekg(0, std::ios::beg);
  std::string content(static_cast<std::size_t>(fileSize), '\0');
  if (!ReadStreamExact(input, content.data(), content.size())) {
    return;
  }
  const std::string_view data(content);
  const std::string_view head =
      data.substr(0, std::min<std::size_t>(data.size(), 1024));
  if (head.find("%PDF-") == std::string_view::npos) {
    return;  // Not a PDF; refuse to guess.
  }
  bool encrypted = false;
  std::vector<PdfCandidate> candidates;
  std::vector<std::uint64_t> infoRefs;
  bool hasTrailerDirectInfo = false;
  PdfInfoFields trailerDirectInfo;
  ScanPdfContent(data, encrypted, candidates, infoRefs, hasTrailerDirectInfo,
                 trailerDirectInfo);
  if (encrypted) {
    out.encrypted = true;
    return;
  }
  PdfInfoFields chosen;
  bool haveChosen = false;
  if (hasTrailerDirectInfo) {
    chosen = trailerDirectInfo;
    haveChosen = true;
  }
  if (!haveChosen) {
    // Prefer the last trailer's /Info reference (incremental updates append
    // newer trailers). If that object is not a top-level dictionary (for
    // example it lives in an object stream) fall through to the best
    // unambiguous candidate.
    for (auto it = infoRefs.rbegin(); it != infoRefs.rend() && !haveChosen;
         ++it) {
      for (const PdfCandidate& candidate : candidates) {
        if (candidate.number == *it) {
          chosen = candidate.fields;
          haveChosen = true;
          break;
        }
      }
    }
  }
  if (!haveChosen) {
    const PdfCandidate* best = nullptr;
    for (const PdfCandidate& candidate : candidates) {
      if (candidate.score <= 0) {
        continue;
      }
      if (best == nullptr || candidate.score > best->score) {
        best = &candidate;
      }
    }
    if (best != nullptr) {
      chosen = best->fields;
      haveChosen = true;
    }
  }
  if (!haveChosen) {
    return;
  }
  out.title = chosen.title;
  out.author = chosen.author;
  out.subject = chosen.subject;
  out.keywords = chosen.keywords;
  out.created = NormalizeDateDigits(chosen.created);
  out.modified = NormalizeDateDigits(chosen.modified);
  out.application = chosen.creator.empty() ? chosen.producer : chosen.creator;
}

// ---------------------------------------------------------------------------
// Minimal raw DEFLATE inflater (RFC 1951) + zlib/CRC helpers
// ---------------------------------------------------------------------------
// Used by the OOXML ZIP reader (docProps/core.xml, docProps/app.xml) and by
// PNG compressed text chunks (iTXt/zTXt). Output is always bounded by the
// caller; malformed streams return false without throwing.

class DeflateBitReader {
 public:
  explicit DeflateBitReader(std::string_view input) : input_(input) {}

  bool ReadBits(int count, std::uint32_t& out) {
    if (count < 0 || count > 24) {
      return false;
    }
    while (bitCount_ < count) {
      if (position_ >= input_.size()) {
        return false;
      }
      bitBuffer_ |=
          static_cast<std::uint32_t>(
              static_cast<unsigned char>(input_[position_++]))
          << bitCount_;
      bitCount_ += 8;
    }
    out = bitBuffer_ & ((1u << count) - 1u);
    bitBuffer_ >>= count;
    bitCount_ -= count;
    return true;
  }

  void AlignToByte() {
    bitBuffer_ = 0;
    bitCount_ = 0;
  }

  bool ReadU16(std::uint16_t& out) {
    if (bitCount_ != 0 || position_ + 2 > input_.size()) {
      return false;
    }
    out = static_cast<std::uint16_t>(
        static_cast<unsigned char>(input_[position_]) |
        (static_cast<std::uint16_t>(
             static_cast<unsigned char>(input_[position_ + 1]))
         << 8));
    position_ += 2;
    return true;
  }

  bool AppendBytes(std::size_t count, std::string& out) {
    if (bitCount_ != 0 || count > input_.size() - position_) {
      return false;
    }
    out.append(input_.data() + position_, count);
    position_ += count;
    return true;
  }

 private:
  std::string_view input_;
  std::size_t position_ = 0;
  std::uint32_t bitBuffer_ = 0;
  int bitCount_ = 0;
};

struct HuffmanTable {
  std::array<int, 16> counts{};
  std::vector<int> symbols;
};

bool BuildHuffmanTable(const std::uint8_t* lengths, int count,
                       HuffmanTable& table) {
  table.counts.fill(0);
  table.symbols.clear();
  if (count < 0 || count > 320) {
    return false;
  }
  for (int index = 0; index < count; ++index) {
    if (lengths[index] > 15) {
      return false;
    }
    ++table.counts[lengths[index]];
  }
  int left = 1;
  for (int length = 1; length <= 15; ++length) {
    left <<= 1;
    left -= table.counts[length];
    if (left < 0) {
      return false;  // Over-subscribed code.
    }
  }
  std::array<int, 16> offsets{};
  int total = 0;
  for (int length = 1; length <= 15; ++length) {
    offsets[length] = total;
    total += table.counts[length];
  }
  table.symbols.assign(static_cast<std::size_t>(total), 0);
  for (int symbol = 0; symbol < count; ++symbol) {
    const int length = lengths[symbol];
    if (length != 0) {
      table.symbols[static_cast<std::size_t>(offsets[length]++)] = symbol;
    }
  }
  return true;
}

const HuffmanTable& FixedLiteralTable() {
  static const HuffmanTable table = [] {
    std::array<std::uint8_t, 288> lengths{};
    for (int index = 0; index < 144; ++index) lengths[index] = 8;
    for (int index = 144; index < 256; ++index) lengths[index] = 9;
    for (int index = 256; index < 280; ++index) lengths[index] = 7;
    for (int index = 280; index < 288; ++index) lengths[index] = 8;
    HuffmanTable result;
    BuildHuffmanTable(lengths.data(), static_cast<int>(lengths.size()),
                      result);
    return result;
  }();
  return table;
}

const HuffmanTable& FixedDistanceTable() {
  static const HuffmanTable table = [] {
    std::array<std::uint8_t, 32> lengths{};
    lengths.fill(5);
    HuffmanTable result;
    BuildHuffmanTable(lengths.data(), static_cast<int>(lengths.size()),
                      result);
    return result;
  }();
  return table;
}

bool DecodeHuffmanSymbol(DeflateBitReader& reader, const HuffmanTable& table,
                         int& symbol) {
  int code = 0;
  int first = 0;
  int index = 0;
  for (int length = 1; length <= 15; ++length) {
    std::uint32_t bit = 0;
    if (!reader.ReadBits(1, bit)) {
      return false;
    }
    code |= static_cast<int>(bit);
    const int count = table.counts[length];
    if (code - count < first) {
      const int position = index + (code - first);
      if (position < 0 ||
          position >= static_cast<int>(table.symbols.size())) {
        return false;
      }
      symbol = table.symbols[static_cast<std::size_t>(position)];
      return true;
    }
    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return false;
}

bool InflateHuffmanBlock(DeflateBitReader& reader,
                         const HuffmanTable& literalTable,
                         const HuffmanTable& distanceTable,
                         std::size_t maxOutput, std::string& output,
                         bool& limitReached) {
  static constexpr int kLengthBase[29] = {
      3,  4,  5,  6,  7,  8,  9,  10, 11, 13, 15, 17, 19, 23, 27,
      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static constexpr int kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                           1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                           4, 4, 4, 4, 5, 5, 5, 5, 0};
  static constexpr int kDistanceBase[30] = {
      1,    2,    3,    4,    5,    7,    9,     13,    17,    25,
      33,   49,   65,   97,   129,  193,  257,   385,   513,   769,
      1025, 1537, 2049, 3073, 4097, 6145, 8193,  12289, 16385, 24577};
  static constexpr int kDistanceExtra[30] = {
      0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
      6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
  std::size_t steps = 0;
  const std::size_t maxSteps = maxOutput * 4 + 4096;
  while (steps++ < maxSteps) {
    int symbol = 0;
    if (!DecodeHuffmanSymbol(reader, literalTable, symbol)) {
      return false;
    }
    if (symbol < 256) {
      if (output.size() >= maxOutput) {
        limitReached = true;
        return false;
      }
      output.push_back(static_cast<char>(symbol));
      continue;
    }
    if (symbol == 256) {
      return true;
    }
    const int lengthIndex = symbol - 257;
    if (lengthIndex < 0 || lengthIndex >= 29) {
      return false;
    }
    std::uint32_t extra = 0;
    if (kLengthExtra[lengthIndex] > 0 &&
        !reader.ReadBits(kLengthExtra[lengthIndex], extra)) {
      return false;
    }
    const std::size_t length = static_cast<std::size_t>(
        kLengthBase[lengthIndex] + static_cast<int>(extra));
    int distanceSymbol = 0;
    if (!DecodeHuffmanSymbol(reader, distanceTable, distanceSymbol)) {
      return false;
    }
    if (distanceSymbol < 0 || distanceSymbol >= 30) {
      return false;
    }
    std::uint32_t distanceExtra = 0;
    if (kDistanceExtra[distanceSymbol] > 0 &&
        !reader.ReadBits(kDistanceExtra[distanceSymbol], distanceExtra)) {
      return false;
    }
    const std::size_t distance = static_cast<std::size_t>(
        kDistanceBase[distanceSymbol] + static_cast<int>(distanceExtra));
    if (distance == 0 || distance > output.size()) {
      return false;
    }
    if (output.size() + length > maxOutput) {
      limitReached = true;
      return false;
    }
    for (std::size_t index = 0; index < length; ++index) {
      const char value = output[output.size() - distance];
      output.push_back(value);
    }
  }
  return false;
}

bool ReadDynamicHuffmanTables(DeflateBitReader& reader,
                              HuffmanTable& literalTable,
                              HuffmanTable& distanceTable) {
  std::uint32_t hlit = 0;
  std::uint32_t hdist = 0;
  std::uint32_t hclen = 0;
  if (!reader.ReadBits(5, hlit) || !reader.ReadBits(5, hdist) ||
      !reader.ReadBits(4, hclen)) {
    return false;
  }
  const int literalCount = static_cast<int>(hlit) + 257;
  const int distanceCount = static_cast<int>(hdist) + 1;
  const int codeCount = static_cast<int>(hclen) + 4;
  if (literalCount > 286 || distanceCount > 30) {
    return false;
  }
  static constexpr int kOrder[19] = {16, 17, 18, 0,  8,  7, 9,  6,  10, 5,
                                     11, 4,  12, 3,  13, 2, 14, 1,  15};
  std::array<std::uint8_t, 19> codeLengths{};
  for (int index = 0; index < codeCount; ++index) {
    std::uint32_t value = 0;
    if (!reader.ReadBits(3, value)) {
      return false;
    }
    codeLengths[static_cast<std::size_t>(kOrder[index])] =
        static_cast<std::uint8_t>(value);
  }
  HuffmanTable codeTable;
  if (!BuildHuffmanTable(codeLengths.data(), 19, codeTable)) {
    return false;
  }
  std::vector<std::uint8_t> lengths(
      static_cast<std::size_t>(literalCount + distanceCount), 0);
  int index = 0;
  const int total = literalCount + distanceCount;
  while (index < total) {
    int symbol = 0;
    if (!DecodeHuffmanSymbol(reader, codeTable, symbol)) {
      return false;
    }
    if (symbol < 16) {
      lengths[static_cast<std::size_t>(index++)] =
          static_cast<std::uint8_t>(symbol);
      continue;
    }
    std::uint8_t repeatValue = 0;
    int repeat = 0;
    if (symbol == 16) {
      if (index == 0) {
        return false;
      }
      repeatValue = lengths[static_cast<std::size_t>(index - 1)];
      std::uint32_t extra = 0;
      if (!reader.ReadBits(2, extra)) {
        return false;
      }
      repeat = 3 + static_cast<int>(extra);
    } else if (symbol == 17) {
      std::uint32_t extra = 0;
      if (!reader.ReadBits(3, extra)) {
        return false;
      }
      repeat = 3 + static_cast<int>(extra);
    } else if (symbol == 18) {
      std::uint32_t extra = 0;
      if (!reader.ReadBits(7, extra)) {
        return false;
      }
      repeat = 11 + static_cast<int>(extra);
    } else {
      return false;
    }
    if (index + repeat > total) {
      return false;
    }
    for (int count = 0; count < repeat; ++count) {
      lengths[static_cast<std::size_t>(index++)] = repeatValue;
    }
  }
  if (!BuildHuffmanTable(lengths.data(), literalCount, literalTable)) {
    return false;
  }
  return BuildHuffmanTable(lengths.data() + literalCount, distanceCount,
                           distanceTable);
}

bool InflateRaw(std::string_view input, std::size_t maxOutput,
                std::string& output, bool& limitReached) {
  output.clear();
  limitReached = false;
  DeflateBitReader reader(input);
  bool finalBlock = false;
  int blockGuard = 0;
  while (!finalBlock && blockGuard++ < 100000) {
    std::uint32_t finalFlag = 0;
    std::uint32_t blockType = 0;
    if (!reader.ReadBits(1, finalFlag) || !reader.ReadBits(2, blockType)) {
      return false;
    }
    finalBlock = finalFlag != 0;
    if (blockType == 0) {
      reader.AlignToByte();
      std::uint16_t length = 0;
      std::uint16_t complement = 0;
      if (!reader.ReadU16(length) || !reader.ReadU16(complement)) {
        return false;
      }
      if (static_cast<std::uint16_t>(~length) != complement) {
        return false;
      }
      if (output.size() + length > maxOutput) {
        limitReached = true;
        return false;
      }
      if (!reader.AppendBytes(length, output)) {
        return false;
      }
    } else if (blockType == 1) {
      if (!InflateHuffmanBlock(reader, FixedLiteralTable(),
                               FixedDistanceTable(), maxOutput, output,
                               limitReached)) {
        return false;
      }
    } else if (blockType == 2) {
      HuffmanTable literalTable;
      HuffmanTable distanceTable;
      if (!ReadDynamicHuffmanTables(reader, literalTable, distanceTable)) {
        return false;
      }
      if (!InflateHuffmanBlock(reader, literalTable, distanceTable, maxOutput,
                               output, limitReached)) {
        return false;
      }
    } else {
      return false;
    }
  }
  return finalBlock;
}

std::uint32_t Adler32(std::string_view data) {
  std::uint32_t a = 1;
  std::uint32_t b = 0;
  for (const char character : data) {
    a = (a + static_cast<unsigned char>(character)) % 65521u;
    b = (b + a) % 65521u;
  }
  return (b << 16) | a;
}

bool InflateZlib(std::string_view input, std::size_t maxOutput,
                 std::string& output, bool& limitReached) {
  output.clear();
  limitReached = false;
  if (input.size() < 6) {
    return false;
  }
  const unsigned cmf = static_cast<unsigned char>(input[0]);
  const unsigned flg = static_cast<unsigned char>(input[1]);
  if ((cmf & 0x0F) != 8) {
    return false;
  }
  if (((cmf << 8) | flg) % 31 != 0) {
    return false;
  }
  if ((flg & 0x20) != 0) {
    return false;  // Preset dictionary is not supported.
  }
  const std::string_view raw = input.substr(2, input.size() - 6);
  if (!InflateRaw(raw, maxOutput, output, limitReached)) {
    output.clear();
    return false;
  }
  const std::size_t tail = input.size() - 4;
  const std::uint32_t expected =
      (static_cast<std::uint32_t>(
           static_cast<unsigned char>(input[tail]))
       << 24) |
      (static_cast<std::uint32_t>(
           static_cast<unsigned char>(input[tail + 1]))
       << 16) |
      (static_cast<std::uint32_t>(
           static_cast<unsigned char>(input[tail + 2]))
       << 8) |
      static_cast<unsigned char>(input[tail + 3]);
  if (Adler32(output) != expected) {
    output.clear();
    return false;
  }
  return true;
}

const std::array<std::uint32_t, 256>& Crc32Table() {
  static const std::array<std::uint32_t, 256> table = [] {
    std::array<std::uint32_t, 256> result{};
    for (std::uint32_t index = 0; index < 256; ++index) {
      std::uint32_t value = index;
      for (int bit = 0; bit < 8; ++bit) {
        value = (value & 1u) != 0 ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
      }
      result[index] = value;
    }
    return result;
  }();
  return table;
}

std::uint32_t Crc32(std::string_view data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  const std::array<std::uint32_t, 256>& table = Crc32Table();
  for (const char character : data) {
    crc = table[(crc ^ static_cast<unsigned char>(character)) & 0xFFu] ^
          (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// OOXML document properties (META-003): docProps/core.xml + docProps/app.xml
// ---------------------------------------------------------------------------
//
// The ZIP package is read in-process: the end-of-central-directory record and
// the central directory are located from the tail, then only the two property
// entries are read. Entries may be stored (method 0) or deflated (method 8).
// Limits: at most 1 MiB uncompressed per property entry (larger entries are
// skipped), CRC32 is verified, ZIP64 and multi-disk archives are rejected, and
// ZIP-level encrypted entries mark the document as encrypted. OLE/CFB
// containers (password-protected OOXML or legacy binary files using an OOXML
// extension) are reported through `encrypted` and never parsed. A ZIP that
// lacks [Content_Types].xml is not an OOXML package and yields no fields.

constexpr std::size_t kOfficeMaxXmlBytes = 1024u * 1024u;

struct ZipEntry {
  std::string name;
  std::uint16_t flags = 0;
  std::uint16_t method = 0;
  std::uint32_t crc = 0;
  std::uint64_t compressedSize = 0;
  std::uint64_t uncompressedSize = 0;
  std::uint64_t localHeaderOffset = 0;
};

struct ZipArchive {
  std::uint64_t fileSize = 0;
  std::vector<ZipEntry> entries;
  bool hasEncryptedEntry = false;
  bool valid = false;
};

bool ParseZipArchive(const FsPath& path, ZipArchive& archive) {
  archive = ZipArchive{};
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 22) {
    return false;
  }
  archive.fileSize = static_cast<std::uint64_t>(sizeOff);
  const std::uint64_t tailSize =
      std::min<std::uint64_t>(archive.fileSize, 65557);
  input.seekg(static_cast<std::streamoff>(archive.fileSize - tailSize),
              std::ios::beg);
  std::string tail(static_cast<std::size_t>(tailSize), '\0');
  if (!ReadStreamExact(input, tail.data(), tail.size())) {
    return false;
  }
  const std::string_view eocdSignature("PK\x05\x06", 4);
  std::size_t eocd = tail.rfind(eocdSignature);
  while (eocd != std::string::npos) {
    if (eocd + 22 <= tail.size()) {
      const std::uint16_t candidateComment = ReadU16LE(tail, eocd + 20);
      if (eocd + 22 + candidateComment == tail.size()) {
        break;
      }
    }
    eocd = eocd == 0 ? std::string::npos : tail.rfind(eocdSignature, eocd - 1);
  }
  if (eocd == std::string::npos || eocd + 22 > tail.size()) {
    return false;
  }
  const std::string_view record = std::string_view(tail).substr(eocd, 22);
  const std::uint16_t diskNumber = ReadU16LE(record, 4);
  const std::uint16_t cdDisk = ReadU16LE(record, 6);
  const std::uint16_t entriesOnDisk = ReadU16LE(record, 8);
  const std::uint16_t entriesTotal = ReadU16LE(record, 10);
  const std::uint32_t cdSize = ReadU32LE(record, 12);
  const std::uint32_t cdOffset = ReadU32LE(record, 16);
  const std::uint16_t commentLength = ReadU16LE(record, 20);
  if (eocd + 22 + commentLength > tail.size()) {
    return false;
  }
  if (diskNumber != 0 || cdDisk != 0 || entriesOnDisk != entriesTotal) {
    return false;  // Multi-disk archives are not supported.
  }
  if (entriesTotal == 0xFFFF || cdSize == 0xFFFFFFFFu ||
      cdOffset == 0xFFFFFFFFu) {
    return false;  // ZIP64 archives are not supported.
  }
  if (cdSize > 16u * 1024u * 1024u) {
    return false;
  }
  if (static_cast<std::uint64_t>(cdOffset) + cdSize > archive.fileSize) {
    return false;
  }
  std::string directory;
  if (cdSize > 0 && !ReadFileAt(path, cdOffset, cdSize, directory)) {
    return false;
  }
  if (directory.size() != cdSize) {
    return false;
  }
  std::size_t pos = 0;
  for (std::uint32_t index = 0; index < entriesTotal; ++index) {
    if (pos + 46 > directory.size()) {
      return false;
    }
    if (directory.compare(pos, 4, "PK\x01\x02") != 0) {
      return false;
    }
    ZipEntry entry;
    entry.flags = ReadU16LE(directory, pos + 8);
    entry.method = ReadU16LE(directory, pos + 10);
    entry.crc = ReadU32LE(directory, pos + 16);
    entry.compressedSize = ReadU32LE(directory, pos + 20);
    entry.uncompressedSize = ReadU32LE(directory, pos + 24);
    const std::uint16_t nameLength = ReadU16LE(directory, pos + 28);
    const std::uint16_t extraLength = ReadU16LE(directory, pos + 30);
    const std::uint16_t entryCommentLength = ReadU16LE(directory, pos + 32);
    const std::uint16_t startDisk = ReadU16LE(directory, pos + 34);
    entry.localHeaderOffset = ReadU32LE(directory, pos + 42);
    pos += 46;
    if (pos + nameLength + extraLength + entryCommentLength >
        directory.size()) {
      return false;
    }
    entry.name.assign(directory, pos, nameLength);
    pos += nameLength + extraLength + entryCommentLength;
    if (entry.uncompressedSize == 0xFFFFFFFFu ||
        entry.compressedSize == 0xFFFFFFFFu ||
        entry.localHeaderOffset == 0xFFFFFFFFu || startDisk == 0xFFFF) {
      return false;  // ZIP64 entry; not supported.
    }
    if ((entry.flags & 1u) != 0) {
      archive.hasEncryptedEntry = true;
    }
    if (entry.localHeaderOffset + 30 > archive.fileSize) {
      return false;
    }
    if (archive.entries.size() < 65535) {
      archive.entries.push_back(std::move(entry));
    }
  }
  archive.valid = true;
  return true;
}

std::string AsciiLower(std::string_view value) {
  std::string output;
  output.reserve(value.size());
  for (const char character : value) {
    output.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(character))));
  }
  return output;
}

const ZipEntry* FindZipEntry(const ZipArchive& archive, std::string_view name) {
  for (const ZipEntry& entry : archive.entries) {
    if (entry.name == name) {
      return &entry;
    }
  }
  const std::string lowerName = AsciiLower(name);
  for (const ZipEntry& entry : archive.entries) {
    if (AsciiLower(entry.name) == lowerName) {
      return &entry;
    }
  }
  return nullptr;
}

bool ExtractZipEntry(const FsPath& path, const ZipArchive& archive,
                     const ZipEntry& entry, std::size_t maxUncompressed,
                     std::string& out, bool& tooLarge) {
  out.clear();
  tooLarge = false;
  if ((entry.flags & 1u) != 0) {
    return false;
  }
  if (entry.uncompressedSize > maxUncompressed) {
    tooLarge = true;
    return false;
  }
  const std::uint64_t maxCompressed =
      static_cast<std::uint64_t>(maxUncompressed) * 2 + 1024u * 1024u;
  if (entry.compressedSize > maxCompressed) {
    tooLarge = true;
    return false;
  }
  if (entry.uncompressedSize == 0) {
    return entry.crc == 0;
  }
  std::string localHeader;
  if (!ReadFileAt(path, entry.localHeaderOffset, 30, localHeader) ||
      localHeader.size() != 30 ||
      localHeader.compare(0, 4, "PK\x03\x04") != 0) {
    return false;
  }
  const std::uint16_t localNameLength = ReadU16LE(localHeader, 26);
  const std::uint16_t localExtraLength = ReadU16LE(localHeader, 28);
  const std::uint64_t dataOffset = entry.localHeaderOffset + 30 +
                                   localNameLength + localExtraLength;
  if (dataOffset > archive.fileSize ||
      entry.compressedSize > archive.fileSize - dataOffset) {
    return false;
  }
  std::string compressed;
  if (!ReadFileAt(path, dataOffset, entry.compressedSize, compressed) ||
      compressed.size() != entry.compressedSize) {
    return false;
  }
  if (entry.method == 0) {
    if (compressed.size() != entry.uncompressedSize) {
      return false;
    }
    out = std::move(compressed);
  } else if (entry.method == 8) {
    bool limitReached = false;
    if (!InflateRaw(compressed, maxUncompressed, out, limitReached)) {
      tooLarge = limitReached;
      out.clear();
      return false;
    }
    if (out.size() != entry.uncompressedSize) {
      out.clear();
      return false;
    }
  } else {
    return false;  // Unsupported compression method.
  }
  if (Crc32(out) != entry.crc) {
    out.clear();
    return false;
  }
  return true;
}

bool OfficeXmlSpace(char character) {
  return character == ' ' || character == '\t' || character == '\r' ||
         character == '\n';
}

std::string TrimOfficeXmlText(std::string value) {
  std::size_t start = 0;
  while (start < value.size() && OfficeXmlSpace(value[start])) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start && OfficeXmlSpace(value[end - 1])) {
    --end;
  }
  return value.substr(start, end - start);
}

// Reads the text of the first element whose local name (namespace prefix
// stripped) matches `localName`. Attributes, namespace prefixes and
// pretty-printed whitespace are handled; a self-closing element yields an
// empty value. Missing or truncated elements return an empty string.
std::string ReadXmlLocalTag(std::string_view xml, std::string_view localName) {
  std::size_t position = 0;
  while (position < xml.size()) {
    const std::size_t open = xml.find('<', position);
    if (open == std::string_view::npos) {
      return {};
    }
    position = open + 1;
    if (position >= xml.size()) {
      return {};
    }
    const char first = xml[position];
    if (first == '/') {
      continue;
    }
    if (first == '?') {
      const std::size_t end = xml.find("?>", position + 1);
      if (end == std::string_view::npos) {
        return {};
      }
      position = end + 2;
      continue;
    }
    if (first == '!') {
      if (xml.compare(position, 3, "!--") == 0) {
        const std::size_t end = xml.find("-->", position + 3);
        if (end == std::string_view::npos) {
          return {};
        }
        position = end + 3;
      } else {
        const std::size_t end = xml.find('>', position + 1);
        if (end == std::string_view::npos) {
          return {};
        }
        position = end + 1;
      }
      continue;
    }
    std::size_t nameEnd = position;
    while (nameEnd < xml.size() && !OfficeXmlSpace(xml[nameEnd]) &&
           xml[nameEnd] != '>' && xml[nameEnd] != '/') {
      ++nameEnd;
    }
    if (nameEnd == position) {
      ++position;
      continue;
    }
    const std::string_view name = xml.substr(position, nameEnd - position);
    const std::size_t colon = name.rfind(':');
    const std::string_view local =
        colon == std::string_view::npos ? name : name.substr(colon + 1);
    if (local != localName) {
      position = nameEnd;
      continue;
    }
    std::size_t cursor = nameEnd;
    char quote = 0;
    while (cursor < xml.size()) {
      const char character = xml[cursor];
      if (quote != 0) {
        if (character == quote) {
          quote = 0;
        }
      } else if (character == '"' || character == '\'') {
        quote = character;
      } else if (character == '>') {
        break;
      }
      ++cursor;
    }
    if (cursor >= xml.size()) {
      return {};
    }
    std::size_t back = cursor;
    while (back > nameEnd && OfficeXmlSpace(xml[back - 1])) {
      --back;
    }
    if (back > nameEnd && xml[back - 1] == '/') {
      return {};  // Self-closing element.
    }
    const std::string closeName = "</" + std::string(name) + ">";
    std::size_t close = xml.find(closeName, cursor + 1);
    if (close == std::string_view::npos) {
      const std::string closeLocal = "</" + std::string(local) + ">";
      close = xml.find(closeLocal, cursor + 1);
    }
    if (close == std::string_view::npos) {
      return {};
    }
    return TrimOfficeXmlText(XmlUnescape(
        std::string(xml.substr(cursor + 1, close - cursor - 1))));
  }
  return {};
}

void ApplyCoreXml(std::string_view xml, MetadataInfo& out) {
  if (xml.empty() || xml.size() > kOfficeMaxXmlBytes ||
      xml.find("coreProperties") == std::string_view::npos) {
    return;
  }
  const std::string title = ReadXmlLocalTag(xml, "title");
  if (!title.empty()) {
    out.title = title;
  }
  const std::string creator = ReadXmlLocalTag(xml, "creator");
  if (!creator.empty()) {
    out.author = creator;
  }
  const std::string subject = ReadXmlLocalTag(xml, "subject");
  if (!subject.empty()) {
    out.subject = subject;
  }
  const std::string description = ReadXmlLocalTag(xml, "description");
  if (!description.empty()) {
    out.description = description;
  }
  const std::string keywords = ReadXmlLocalTag(xml, "keywords");
  if (!keywords.empty()) {
    out.keywords = keywords;
  }
  const std::string category = ReadXmlLocalTag(xml, "category");
  if (!category.empty()) {
    out.category = category;
  }
  const std::string created = ReadXmlLocalTag(xml, "created");
  if (!created.empty()) {
    out.created = NormalizeDateDigits(created);
  }
  const std::string modified = ReadXmlLocalTag(xml, "modified");
  if (!modified.empty()) {
    out.modified = NormalizeDateDigits(modified);
  }
  const std::string lastModifiedBy = ReadXmlLocalTag(xml, "lastModifiedBy");
  if (!lastModifiedBy.empty()) {
    out.last_modified_by = lastModifiedBy;
  }
}

// OOXML property parts are normally UTF-8, but some producers write UTF-16
// with a BOM. Normalize those to UTF-8 before tag scanning.
std::string NormalizeOfficeXml(std::string_view xml) {
  if (xml.size() >= 2) {
    const unsigned char first = static_cast<unsigned char>(xml[0]);
    const unsigned char second = static_cast<unsigned char>(xml[1]);
    if ((first == 0xFE && second == 0xFF) ||
        (first == 0xFF && second == 0xFE)) {
      return DecodePdfBytes(std::string(xml));
    }
  }
  return std::string(xml);
}

void ApplyAppXml(std::string_view xml, MetadataInfo& out) {
  if (xml.empty() || xml.size() > kOfficeMaxXmlBytes ||
      xml.find("Properties") == std::string_view::npos) {
    return;
  }
  const std::string application = ReadXmlLocalTag(xml, "Application");
  if (!application.empty()) {
    out.application = application;
  }
  const std::string appVersion = ReadXmlLocalTag(xml, "AppVersion");
  if (!appVersion.empty()) {
    out.app_version = appVersion;
  }
  const std::string company = ReadXmlLocalTag(xml, "Company");
  if (!company.empty()) {
    out.company = company;
  }
  const std::string manager = ReadXmlLocalTag(xml, "Manager");
  if (!manager.empty()) {
    out.manager = manager;
  }
}

void ReadOfficeMetadata(const FsPath& path, MetadataInfo& out) {
  // OLE/CFB compound container: normally a password-protected OOXML package,
  // or a legacy binary document using an OOXML extension. Never parsed.
  std::string magic;
  if (ReadFileAt(path, 0, 8, magic) && magic.size() == 8) {
    static const unsigned char kCfbMagic[8] = {0xD0, 0xCF, 0x11, 0xE0,
                                               0xA1, 0xB1, 0x1A, 0xE1};
    if (std::memcmp(magic.data(), kCfbMagic, 8) == 0) {
      out.encrypted = true;
      return;
    }
  }
  ZipArchive archive;
  if (!ParseZipArchive(path, archive) || !archive.valid) {
    return;
  }
  if (archive.hasEncryptedEntry) {
    out.encrypted = true;
    return;
  }
  if (FindZipEntry(archive, "[Content_Types].xml") == nullptr) {
    return;  // Not an OOXML package.
  }
  const ZipEntry* core = FindZipEntry(archive, "docProps/core.xml");
  const ZipEntry* app = FindZipEntry(archive, "docProps/app.xml");
  std::string xml;
  bool tooLarge = false;
  if (core != nullptr &&
      ExtractZipEntry(path, archive, *core, kOfficeMaxXmlBytes, xml,
                      tooLarge)) {
    ApplyCoreXml(NormalizeOfficeXml(xml), out);
  }
  if (app != nullptr &&
      ExtractZipEntry(path, archive, *app, kOfficeMaxXmlBytes, xml,
                      tooLarge)) {
    ApplyAppXml(NormalizeOfficeXml(xml), out);
  }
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

std::uint64_t ReadU64LE(std::string_view data, std::size_t offset) {
  if (offset + 8 > data.size()) {
    return 0;
  }
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < 8; ++index) {
    value |= static_cast<std::uint64_t>(
                 static_cast<unsigned char>(data[offset + index]))
             << (index * 8);
  }
  return value;
}

std::int64_t ReadI64BE(std::string_view data, std::size_t offset) {
  const std::uint64_t raw = ReadU64BE(data, offset);
  std::int64_t value = 0;
  std::memcpy(&value, &raw, sizeof(value));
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
// Audio: shared Vorbis comments (FLAC / OGG Vorbis / OGG Opus), MP3 duration
// ---------------------------------------------------------------------------

std::string UpperAscii(std::string_view value) {
  std::string output;
  output.reserve(value.size());
  for (const char character : value) {
    output.push_back(static_cast<char>(
        std::toupper(static_cast<unsigned char>(character))));
  }
  return output;
}

std::string DecodeTextBytes(std::string_view bytes) {
  if (bytes.empty()) {
    return {};
  }
  if (IsValidUtf8(bytes)) {
    return std::string(bytes);
  }
  return Latin1ToUtf8(bytes);
}

struct VorbisCommentFields {
  std::string title;
  std::string artist;
  std::string album;
  std::string track;
  std::string year;
  std::string copyright;
  std::string description;
};

void ParseVorbisCommentBlock(std::string_view payload,
                             VorbisCommentFields& fields) {
  if (payload.size() < 8) {
    return;
  }
  std::size_t position = 0;
  const std::uint32_t vendorLength = ReadU32LE(payload, position);
  position += 4;
  if (vendorLength > payload.size() - position) {
    return;
  }
  position += vendorLength;
  if (position + 4 > payload.size()) {
    return;
  }
  const std::uint32_t count = ReadU32LE(payload, position);
  position += 4;
  for (std::uint32_t index = 0; index < count && index < 4096; ++index) {
    if (position + 4 > payload.size()) {
      break;
    }
    const std::uint32_t length = ReadU32LE(payload, position);
    position += 4;
    if (length == 0 || length > payload.size() - position) {
      break;
    }
    const std::string_view entry = payload.substr(position, length);
    position += length;
    const std::size_t equals = entry.find('=');
    if (equals == std::string_view::npos || equals == 0) {
      continue;
    }
    const std::string key = UpperAscii(entry.substr(0, equals));
    const std::string value = DecodeTextBytes(entry.substr(equals + 1));
    if (value.empty()) {
      continue;
    }
    if (key == "TITLE") {
      if (fields.title.empty()) {
        fields.title = value;
      }
    } else if (key == "ARTIST") {
      if (!fields.artist.empty()) {
        fields.artist.push_back('/');
      }
      fields.artist += value;
    } else if (key == "ALBUM") {
      if (fields.album.empty()) {
        fields.album = value;
      }
    } else if (key == "TRACKNUMBER") {
      if (fields.track.empty()) {
        fields.track = value;
      }
    } else if (key == "DATE" || key == "YEAR") {
      if (fields.year.empty()) {
        fields.year = FirstFourDigits(value);
      }
    } else if (key == "COPYRIGHT") {
      if (fields.copyright.empty()) {
        fields.copyright = value;
      }
    } else if (key == "COMMENT" || key == "DESCRIPTION") {
      if (fields.description.empty()) {
        fields.description = value;
      }
    }
  }
}

void ApplyVorbisComments(const VorbisCommentFields& fields,
                         MetadataInfo& out) {
  if (out.title.empty()) {
    out.title = fields.title;
  }
  if (out.artist.empty()) {
    out.artist = fields.artist;
  }
  if (out.author.empty() && !fields.artist.empty()) {
    out.author = fields.artist;
  }
  if (out.album.empty()) {
    out.album = fields.album;
  }
  if (out.track.empty()) {
    out.track = fields.track;
  }
  if (out.year.empty()) {
    out.year = fields.year;
  }
  if (out.copyright.empty()) {
    out.copyright = fields.copyright;
  }
  if (out.description.empty()) {
    out.description = fields.description;
  }
}

bool HasId3Prefix(const FsPath& path) {
  std::string prefix;
  return ReadFileAt(path, 0, 3, prefix) && prefix == "ID3";
}

std::uint64_t Id3v2EndOffset(const FsPath& path, std::uint64_t fileSize) {
  std::uint64_t position = 0;
  for (int guard = 0; guard < 4; ++guard) {
    std::string header;
    if (!ReadFileAt(path, position, 10, header) || header.size() < 10 ||
        header.compare(0, 3, "ID3") != 0) {
      break;
    }
    const int major = static_cast<unsigned char>(header[3]);
    const int flags = static_cast<unsigned char>(header[5]);
    if (major < 2 || major > 4) {
      break;
    }
    const std::uint32_t tagSize = ReadSyncSafe32(header, 6);
    if (tagSize == 0 || tagSize > 64u * 1024u * 1024u) {
      break;
    }
    std::uint64_t next = position + 10 + tagSize;
    if (major == 4 && (flags & 0x10) != 0) {
      next += 10;  // ID3v2.4 footer.
    }
    if (next > fileSize) {
      return fileSize;
    }
    position = next;
  }
  return position;
}

void ReadFlacMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream probe(path, std::ios::binary);
  if (!probe) {
    return;
  }
  probe.seekg(0, std::ios::end);
  const std::streamoff sizeOff = probe.tellg();
  if (sizeOff < 4) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  if (HasId3Prefix(path)) {
    ReadId3Metadata(path, out);
  }
  const std::uint64_t start = Id3v2EndOffset(path, fileSize);
  if (start >= fileSize) {
    return;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(static_cast<std::streamoff>(start), std::ios::beg);
  char magic[4] = {0};
  if (!ReadStreamExact(input, magic, sizeof(magic)) ||
      std::memcmp(magic, "fLaC", 4) != 0) {
    return;
  }
  out.codec = "flac";
  VorbisCommentFields comments;
  double duration = 0.0;
  int guard = 0;
  while (guard++ < 256) {
    unsigned char header[4] = {0};
    if (!ReadStreamExact(input, header, sizeof(header))) {
      break;
    }
    const bool last = (header[0] & 0x80) != 0;
    const int type = header[0] & 0x7F;
    const std::uint32_t length =
        (static_cast<std::uint32_t>(header[1]) << 16) |
        (static_cast<std::uint32_t>(header[2]) << 8) |
        static_cast<std::uint32_t>(header[3]);
    if (length > 16u * 1024u * 1024u) {
      break;
    }
    if (type == 0) {
      if (length < 34) {
        break;
      }
      std::string payload(length, '\0');
      if (!ReadStreamExact(input, payload.data(), payload.size())) {
        break;
      }
      const std::uint64_t packed = ReadU64BE(payload, 10);
      const std::uint32_t sampleRate =
          static_cast<std::uint32_t>((packed >> 44) & 0xFFFFF);
      const std::uint64_t totalSamples = packed & 0xFFFFFFFFFULL;
      if (sampleRate > 0 && totalSamples > 0) {
        const double seconds = static_cast<double>(totalSamples) /
                               static_cast<double>(sampleRate);
        if (seconds > 0.0 && seconds < 1e9) {
          duration = seconds;
        }
      }
    } else if (type == 4) {
      if (length > 8u * 1024u * 1024u) {
        break;
      }
      if (length > 0) {
        std::string payload(length, '\0');
        if (!ReadStreamExact(input, payload.data(), payload.size())) {
          break;
        }
        ParseVorbisCommentBlock(payload, comments);
      }
    } else {
      input.seekg(static_cast<std::streamoff>(length), std::ios::cur);
      if (!input) {
        break;
      }
    }
    if (last) {
      break;
    }
  }
  ApplyVorbisComments(comments, out);
  if (duration > 0.0) {
    out.duration = duration;
  }
}

struct OggCommentInfo {
  VorbisCommentFields comments;
  std::string codec;
  int sampleRate = 0;
  int preSkip = 0;
  std::uint64_t lastGranule = 0;
  bool hasLastGranule = false;
};

bool ParseOggPageHeader(std::string_view data, std::size_t position,
                        std::uint64_t& granule, std::size_t& pageLength) {
  if (position + 27 > data.size() ||
      data.compare(position, 4, "OggS") != 0 ||
      static_cast<unsigned char>(data[position + 4]) != 0) {
    return false;
  }
  const unsigned char segments =
      static_cast<unsigned char>(data[position + 26]);
  const std::size_t segmentTable = position + 27;
  if (segmentTable + segments > data.size()) {
    return false;
  }
  std::size_t dataLength = 0;
  for (std::size_t index = 0; index < segments; ++index) {
    dataLength += static_cast<unsigned char>(data[segmentTable + index]);
  }
  const std::size_t total =
      27 + static_cast<std::size_t>(segments) + dataLength;
  if (position + total > data.size()) {
    return false;
  }
  granule = ReadU64LE(data, position + 6);
  pageLength = total;
  return true;
}

void ProcessOggPacket(std::string_view packet, OggCommentInfo& info) {
  if (packet.size() >= 30 && packet[0] == '\x01' &&
      packet.compare(1, 6, "vorbis") == 0) {
    info.codec = "vorbis";
    info.sampleRate = static_cast<int>(ReadU32LE(packet, 12));
    info.preSkip = 0;
  } else if (packet.size() >= 7 && packet[0] == '\x03' &&
             packet.compare(1, 6, "vorbis") == 0) {
    ParseVorbisCommentBlock(packet.substr(7), info.comments);
  } else if (packet.size() >= 19 && packet.compare(0, 8, "OpusHead") == 0) {
    info.codec = "opus";
    info.sampleRate = 48000;
    info.preSkip = static_cast<int>(ReadU16LE(packet, 10));
  } else if (packet.size() >= 8 && packet.compare(0, 8, "OpusTags") == 0) {
    ParseVorbisCommentBlock(packet.substr(8), info.comments);
  }
}

void ReadOggMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 27) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  const std::uint64_t headSize =
      std::min<std::uint64_t>(fileSize, 256u * 1024u);
  std::string head;
  if (!ReadFileAt(path, 0, headSize, head) || head.size() < 27 ||
      head.compare(0, 4, "OggS") != 0) {
    return;
  }
  OggCommentInfo info;
  std::string packet;
  std::size_t position = 0;
  int guard = 0;
  while (position + 27 <= head.size() && guard++ < 128) {
    if (head.compare(position, 4, "OggS") != 0 ||
        static_cast<unsigned char>(head[position + 4]) != 0) {
      break;
    }
    const unsigned char headerType =
        static_cast<unsigned char>(head[position + 5]);
    const std::uint64_t granule = ReadU64LE(head, position + 6);
    const unsigned char segments =
        static_cast<unsigned char>(head[position + 26]);
    const std::size_t segmentTable = position + 27;
    if (segmentTable + segments > head.size()) {
      break;
    }
    std::size_t dataLength = 0;
    for (std::size_t index = 0; index < segments; ++index) {
      dataLength +=
          static_cast<unsigned char>(head[segmentTable + index]);
    }
    const std::size_t dataStart = segmentTable + segments;
    if (dataStart + dataLength > head.size()) {
      break;
    }
    if ((headerType & 0x01) == 0) {
      packet.clear();
    }
    std::size_t cursor = dataStart;
    for (std::size_t index = 0; index < segments; ++index) {
      const std::size_t segmentLength =
          static_cast<unsigned char>(head[segmentTable + index]);
      if (packet.size() + segmentLength > 8u * 1024u * 1024u) {
        packet.clear();
        break;
      }
      packet.append(head, cursor, segmentLength);
      cursor += segmentLength;
      if (segmentLength < 255) {
        ProcessOggPacket(packet, info);
        packet.clear();
      }
    }
    if (granule != 0xFFFFFFFFFFFFFFFFULL) {
      info.lastGranule = granule;
      info.hasLastGranule = true;
    }
    position = dataStart + dataLength;
  }
  // Read the tail to find the final page granule position (total samples).
  const std::uint64_t tailSize =
      std::min<std::uint64_t>(fileSize, 64u * 1024u);
  std::string tail;
  if (ReadFileAt(path, fileSize - tailSize, tailSize, tail)) {
    std::size_t scan = tail.size();
    while (scan >= 27) {
      const std::size_t found = tail.rfind("OggS", scan - 1);
      if (found == std::string::npos) {
        break;
      }
      std::uint64_t granule = 0;
      std::size_t pageLength = 0;
      if (ParseOggPageHeader(tail, found, granule, pageLength)) {
        if (granule != 0xFFFFFFFFFFFFFFFFULL) {
          info.lastGranule = granule;
          info.hasLastGranule = true;
          break;
        }
      }
      if (found == 0) {
        break;
      }
      scan = found;
    }
  }
  ApplyVorbisComments(info.comments, out);
  if (!info.codec.empty()) {
    out.codec = info.codec;
  }
  if (info.hasLastGranule && info.sampleRate > 0 && info.lastGranule > 0) {
    double seconds = 0.0;
    if (info.codec == "opus") {
      if (info.lastGranule > static_cast<std::uint64_t>(info.preSkip)) {
        seconds = static_cast<double>(info.lastGranule - info.preSkip) /
                  48000.0;
      }
    } else {
      seconds = static_cast<double>(info.lastGranule) /
                static_cast<double>(info.sampleRate);
    }
    if (seconds > 0.0 && seconds < 1e9) {
      out.duration = seconds;
    }
  }
}

struct Mp3FrameInfo {
  int bitrateKbps = 0;
  int sampleRate = 0;
  int samplesPerFrame = 0;
  int frameSize = 0;
  int channels = 2;
  int version = 1;  // 1 = MPEG-1, 2 = MPEG-2, 25 = MPEG-2.5
  int layer = 3;
};

bool ParseMp3FrameHeader(std::uint32_t header, Mp3FrameInfo& info) {
  if ((header & 0xFFE00000u) != 0xFFE00000u) {
    return false;
  }
  const int versionBits = static_cast<int>((header >> 19) & 0x3u);
  const int layerBits = static_cast<int>((header >> 17) & 0x3u);
  const int bitrateIndex = static_cast<int>((header >> 12) & 0xFu);
  const int sampleRateIndex = static_cast<int>((header >> 10) & 0x3u);
  const int padding = static_cast<int>((header >> 9) & 0x1u);
  const int channelMode = static_cast<int>((header >> 6) & 0x3u);
  if (versionBits == 1 || layerBits == 0 || bitrateIndex == 0 ||
      bitrateIndex == 15 || sampleRateIndex == 3) {
    return false;
  }
  const int version = versionBits == 3 ? 1 : (versionBits == 2 ? 2 : 25);
  const int layer = 4 - layerBits;
  static const int kBitrateV1L1[16] = {0,  32,  64,  96, 128, 160, 192, 224,
                                       256, 288, 320, 352, 384, 416, 448, 0};
  static const int kBitrateV1L2[16] = {0,  32,  48,  56,  64,  80,  96,  112,
                                       128, 160, 192, 224, 256, 320, 384, 0};
  static const int kBitrateV1L3[16] = {0,  32,  40,  48,  56,  64,  80,  96,
                                       112, 128, 160, 192, 224, 256, 320, 0};
  static const int kBitrateV2L1[16] = {0,  32,  48,  56,  64,  80,  96,  112,
                                       128, 144, 160, 176, 192, 224, 256, 0};
  static const int kBitrateV2L2L3[16] = {0,  8,  16,  24,  32,  40,  48,  56,
                                         64, 80, 96, 112, 128, 144, 160, 0};
  int bitrate = 0;
  if (version == 1) {
    if (layer == 1) {
      bitrate = kBitrateV1L1[bitrateIndex];
    } else if (layer == 2) {
      bitrate = kBitrateV1L2[bitrateIndex];
    } else {
      bitrate = kBitrateV1L3[bitrateIndex];
    }
  } else {
    if (layer == 1) {
      bitrate = kBitrateV2L1[bitrateIndex];
    } else {
      bitrate = kBitrateV2L2L3[bitrateIndex];
    }
  }
  static const int kSampleRates[3][4] = {
      {44100, 48000, 32000, 0},
      {22050, 24000, 16000, 0},
      {11025, 12000, 8000, 0},
  };
  const int sampleRate =
      kSampleRates[version == 1 ? 0 : (version == 2 ? 1 : 2)]
                  [sampleRateIndex];
  if (bitrate <= 0 || sampleRate <= 0) {
    return false;
  }
  int samplesPerFrame = 0;
  int frameSize = 0;
  if (layer == 1) {
    samplesPerFrame = 384;
    frameSize = (12 * bitrate * 1000 / sampleRate + padding) * 4;
  } else if (layer == 2) {
    samplesPerFrame = 1152;
    frameSize = 144 * bitrate * 1000 / sampleRate + padding;
  } else {
    samplesPerFrame = version == 1 ? 1152 : 576;
    frameSize = (version == 1 ? 144 : 72) * bitrate * 1000 / sampleRate +
                padding;
  }
  if (frameSize < 24 || frameSize > 65536 || samplesPerFrame <= 0) {
    return false;
  }
  info.bitrateKbps = bitrate;
  info.sampleRate = sampleRate;
  info.samplesPerFrame = samplesPerFrame;
  info.frameSize = frameSize;
  info.channels = channelMode == 3 ? 1 : 2;
  info.version = version;
  info.layer = layer;
  return true;
}

void ReadMp3DurationMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 4) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  const std::uint64_t audioStart = Id3v2EndOffset(path, fileSize);
  if (audioStart >= fileSize) {
    return;
  }
  std::uint64_t audioEnd = fileSize;
  if (fileSize >= audioStart + 128) {
    std::string tail;
    if (ReadFileAt(path, fileSize - 128, 128, tail) && tail.size() == 128 &&
        tail.compare(0, 3, "TAG") == 0) {
      audioEnd = fileSize - 128;
    }
  }
  if (audioStart >= audioEnd) {
    return;
  }
  const std::uint64_t probeSize =
      std::min<std::uint64_t>(audioEnd - audioStart, 256u * 1024u);
  std::string head;
  if (!ReadFileAt(path, audioStart, probeSize, head) || head.size() < 4) {
    return;
  }
  const std::size_t searchLimit =
      std::min<std::size_t>(head.size() - 3, 64u * 1024u);
  for (std::size_t index = 0; index < searchLimit; ++index) {
    Mp3FrameInfo frame;
    if (!ParseMp3FrameHeader(ReadU32BE(head, index), frame)) {
      continue;
    }
    if (index + static_cast<std::size_t>(frame.frameSize) > head.size()) {
      continue;  // Truncated first frame.
    }
    if (index + static_cast<std::size_t>(frame.frameSize) + 4 <=
        head.size()) {
      Mp3FrameInfo next;
      if (!ParseMp3FrameHeader(
              ReadU32BE(head, index + static_cast<std::size_t>(frame.frameSize)),
              next) ||
          next.version != frame.version || next.layer != frame.layer ||
          next.sampleRate != frame.sampleRate) {
        continue;
      }
    }
    double duration = 0.0;
    bool hasVbrFrames = false;
    std::uint32_t vbrFrames = 0;
    const std::size_t sideInfo =
        frame.version == 1 ? (frame.channels == 1 ? 17u : 32u)
                           : (frame.channels == 1 ? 9u : 17u);
    const std::size_t xingOffset = index + 4 + sideInfo;
    if (xingOffset + 8 <= head.size() &&
        (head.compare(xingOffset, 4, "Xing") == 0 ||
         head.compare(xingOffset, 4, "Info") == 0)) {
      const std::uint32_t flags = ReadU32BE(head, xingOffset + 4);
      if ((flags & 0x01u) != 0 && xingOffset + 12 <= head.size()) {
        vbrFrames = ReadU32BE(head, xingOffset + 8);
        hasVbrFrames = vbrFrames > 0;
      }
    }
    if (!hasVbrFrames && index + 36 + 18 <= head.size() &&
        head.compare(index + 36, 4, "VBRI") == 0) {
      vbrFrames = ReadU32BE(head, index + 36 + 14);
      hasVbrFrames = vbrFrames > 0;
    }
    if (hasVbrFrames) {
      duration = static_cast<double>(vbrFrames) *
                 static_cast<double>(frame.samplesPerFrame) /
                 static_cast<double>(frame.sampleRate);
    } else {
      const std::uint64_t frameOffset = audioStart + index;
      if (audioEnd > frameOffset) {
        duration = static_cast<double>(audioEnd - frameOffset) * 8.0 /
                   (static_cast<double>(frame.bitrateKbps) * 1000.0);
      }
    }
    if (duration > 0.0 && duration < 1e9) {
      out.duration = duration;
      out.codec = "mp3";
    }
    return;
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

std::string CompactUtcFromUnixSeconds(std::int64_t seconds) {
  if (seconds < 0 || seconds > 253402300799LL) {
    return {};
  }
  const std::time_t value = static_cast<std::time_t>(seconds);
  std::tm time{};
#ifdef _WIN32
  if (gmtime_s(&time, &value) != 0) {
    return {};
  }
#else
  if (gmtime_r(&value, &time) == nullptr) {
    return {};
  }
#endif
  char buffer[24];
  std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d%02d%02d%02d",
                time.tm_year + 1900, time.tm_mon + 1, time.tm_mday,
                time.tm_hour, time.tm_min, time.tm_sec);
  return buffer;
}

// MP4/MOV movie times are seconds since 1904-01-01T00:00:00Z.
std::string CompactUtcFromMp4Time(std::uint64_t value) {
  constexpr std::int64_t kMp4EpochToUnix = 2082844800LL;
  if (value == 0 || value < static_cast<std::uint64_t>(kMp4EpochToUnix)) {
    return {};
  }
  return CompactUtcFromUnixSeconds(
      static_cast<std::int64_t>(value - kMp4EpochToUnix));
}

void ParseMp4Mvhd(std::string_view payload, double& durationSeconds,
                  std::string& created, std::string& modified) {
  if (payload.size() < 4) {
    return;
  }
  const unsigned char version = static_cast<unsigned char>(payload[0]);
  std::uint32_t timescale = 0;
  std::uint64_t duration = 0;
  std::uint64_t creation = 0;
  std::uint64_t modification = 0;
  if (version == 1) {
    if (payload.size() < 32) {
      return;
    }
    creation = ReadU64BE(payload, 4);
    modification = ReadU64BE(payload, 12);
    timescale = ReadU32BE(payload, 20);
    duration = ReadU64BE(payload, 24);
  } else {
    if (payload.size() < 20) {
      return;
    }
    creation = ReadU32BE(payload, 4);
    modification = ReadU32BE(payload, 8);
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
  created = CompactUtcFromMp4Time(creation);
  modified = CompactUtcFromMp4Time(modification);
}

struct Mp4MetadataTags {
  std::string title;
  std::string artist;
  std::string album;
  std::string track;
  std::string year;
  std::string description;
  std::string copyright;
};

bool Mp4BoxTypeIs(std::string_view type, const char* name) {
  return type.size() == 4 && std::memcmp(type.data(), name, 4) == 0;
}

std::string DecodeMp4DataValue(std::string_view payload) {
  if (payload.size() < 8) {
    return {};
  }
  const std::uint32_t dataType = ReadU32BE(payload, 0);
  const std::string_view value = payload.substr(8);
  if (value.empty()) {
    return {};
  }
  if (dataType == 2) {
    return Utf16ToUtf8(value, true);
  }
  return DecodeTextBytes(value);
}

// Decodes an iTunes 'ilst' item payload (which contains a 'data' box) or a
// QuickTime user-data text atom (2-byte length, 2-byte language, text).
std::string DecodeMp4TextPayload(std::string_view payload) {
  if (payload.empty()) {
    return {};
  }
  std::string result;
  ForEachMp4Box(payload, [&](std::string_view type, std::string_view child) {
  if (result.empty() && type == "data") {
      result = DecodeMp4DataValue(child);
    }
  });
  if (!result.empty()) {
    TrimAsciiWhitespace(result);
    return result;
  }
  if (payload.size() >= 4) {
    const std::size_t length = ReadU16BE(payload, 0);
    if (length > 0 && 4 + length <= payload.size()) {
      std::string decoded = DecodeTextBytes(payload.substr(4, length));
      TrimAsciiWhitespace(decoded);
      return decoded;
    }
  }
  std::string decoded = DecodeTextBytes(payload);
  TrimAsciiWhitespace(decoded);
  return decoded;
}

void ApplyMp4Item(std::string_view type, const std::string& value,
                  Mp4MetadataTags& tags) {
  if (value.empty()) {
    return;
  }
  if (Mp4BoxTypeIs(type, "\xA9" "nam") || Mp4BoxTypeIs(type, "titl") ||
      Mp4BoxTypeIs(type, "name")) {
    if (tags.title.empty()) {
      tags.title = value;
    }
  } else if (Mp4BoxTypeIs(type, "\xA9" "ART") ||
             Mp4BoxTypeIs(type, "auth") || Mp4BoxTypeIs(type, "perf")) {
    if (tags.artist.empty()) {
      tags.artist = value;
    }
  } else if (Mp4BoxTypeIs(type, "\xA9" "alb") ||
             Mp4BoxTypeIs(type, "alb")) {
    if (tags.album.empty()) {
      tags.album = value;
    }
  } else if (Mp4BoxTypeIs(type, "\xA9" "day") ||
             Mp4BoxTypeIs(type, "day")) {
    if (tags.year.empty()) {
      tags.year = FirstFourDigits(value);
    }
  } else if (Mp4BoxTypeIs(type, "\xA9" "cmt") ||
             Mp4BoxTypeIs(type, "cmt") || Mp4BoxTypeIs(type, "desc") ||
             Mp4BoxTypeIs(type, "ldes")) {
    if (tags.description.empty()) {
      tags.description = value;
    }
  } else if (Mp4BoxTypeIs(type, "cprt")) {
    if (tags.copyright.empty()) {
      tags.copyright = value;
    }
  }
}

void ParseMp4Ilst(std::string_view ilst, Mp4MetadataTags& tags) {
  ForEachMp4Box(ilst, [&](std::string_view type, std::string_view payload) {
    if (Mp4BoxTypeIs(type, "trkn")) {
      std::string raw;
      ForEachMp4Box(
          payload, [&](std::string_view childType, std::string_view child) {
            if (childType == "data" && raw.empty()) {
              raw.assign(child);
            }
          });
      if (raw.size() >= 14 && tags.track.empty()) {
        const std::uint16_t number = ReadU16BE(raw, 10);
        const std::uint16_t total = ReadU16BE(raw, 12);
        if (number > 0) {
          tags.track = std::to_string(number);
          if (total > 0) {
            tags.track += "/" + std::to_string(total);
          }
        }
      }
      return;
    }
    const std::string value = DecodeMp4TextPayload(payload);
    ApplyMp4Item(type, value, tags);
  });
}

void ParseMp4Meta(std::string_view meta, Mp4MetadataTags& tags) {
  const auto tryParse = [&](std::size_t skip) {
    if (meta.size() <= skip) {
      return false;
    }
    bool found = false;
    ForEachMp4Box(meta.substr(skip),
                  [&](std::string_view type, std::string_view payload) {
                    if (type == "ilst") {
                      ParseMp4Ilst(payload, tags);
                      found = true;
                    }
                  });
    return found;
  };
  // ISO 'meta' is a FullBox (4 bytes version/flags); some QuickTime writers
  // omit that prefix, so fall back to offset 0.
  if (tryParse(4)) {
    return;
  }
  tryParse(0);
}

void ParseMp4Udta(std::string_view udta, Mp4MetadataTags& tags) {
  ForEachMp4Box(udta, [&](std::string_view type, std::string_view payload) {
    if (type == "meta") {
      ParseMp4Meta(payload, tags);
    } else if (type == "ilst") {
      ParseMp4Ilst(payload, tags);
    } else {
      const std::string value = DecodeMp4TextPayload(payload);
      ApplyMp4Item(type, value, tags);
    }
  });
}

void ApplyMp4Tags(const Mp4MetadataTags& tags, MetadataInfo& out) {
  if (out.title.empty()) {
    out.title = tags.title;
  }
  if (out.artist.empty()) {
    out.artist = tags.artist;
  }
  if (out.author.empty() && !tags.artist.empty()) {
    out.author = tags.artist;
  }
  if (out.album.empty()) {
    out.album = tags.album;
  }
  if (out.track.empty()) {
    out.track = tags.track;
  }
  if (out.year.empty()) {
    out.year = tags.year;
  }
  if (out.description.empty()) {
    out.description = tags.description;
  }
  if (out.copyright.empty()) {
    out.copyright = tags.copyright;
  }
}

void ReadMp4Metadata(const FsPath& path, MetadataInfo& out) {
  std::string moov;
  if (!ReadMp4Moov(path, moov)) {
    return;
  }
  double movieDuration = 0.0;
  std::string created;
  std::string modified;
  std::vector<Mp4TrackInfo> tracks;
  Mp4MetadataTags tags;
  ForEachMp4Box(moov, [&](std::string_view type, std::string_view payload) {
    if (type == "mvhd") {
      ParseMp4Mvhd(payload, movieDuration, created, modified);
    } else if (type == "trak") {
      Mp4TrackInfo track;
      ParseMp4Trak(payload, track);
      tracks.push_back(std::move(track));
    } else if (type == "udta") {
      ParseMp4Udta(payload, tags);
    } else if (type == "meta") {
      ParseMp4Meta(payload, tags);
    }
  });
  ApplyMp4Tags(tags, out);
  if (out.created.empty() && !created.empty()) {
    out.created = created;
  }
  if (out.modified.empty() && !modified.empty()) {
    out.modified = modified;
  }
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

std::int64_t ReadEbmlInt(std::string_view payload) {
  if (payload.empty() || payload.size() > 8) {
    return 0;
  }
  const bool negative =
      (static_cast<unsigned char>(payload[0]) & 0x80) != 0;
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < payload.size(); ++index) {
    value = (value << 8) | static_cast<unsigned char>(payload[index]);
  }
  if (negative && payload.size() < 8) {
    value |= (~0ULL) << (payload.size() * 8);
  }
  std::int64_t result = 0;
  std::memcpy(&result, &value, sizeof(result));
  return result;
}

struct MatroskaInfoFields {
  double duration = 0.0;
  std::string title;
  std::string dateUtc;
};

void ParseMatroskaInfo(std::string_view data, MatroskaInfoFields& out) {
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
    } else if (id == 0x7BA9u) {
      std::string title = DecodeTextBytes(payload);
      TrimAsciiWhitespace(title);
      if (!title.empty()) {
        out.title = title;
      }
    } else if (id == 0x4461u) {
      // DateUTC: signed nanoseconds since 2001-01-01T00:00:00Z.
      if (!payload.empty() && payload.size() <= 8) {
        const std::int64_t nanoseconds = ReadEbmlInt(payload);
        if (nanoseconds > 0) {
          constexpr std::int64_t kMatroskaEpochUnix = 978307200LL;
          const std::int64_t unixSeconds =
              kMatroskaEpochUnix + nanoseconds / 1000000000LL;
          out.dateUtc = CompactUtcFromUnixSeconds(unixSeconds);
        }
      }
    }
  }
  if (hasDuration && duration > 0.0 && timestampScale > 0) {
    const double seconds =
        duration * static_cast<double>(timestampScale) / 1e9;
    if (seconds > 0.0 && seconds < 1e9) {
      out.duration = seconds;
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

struct MatroskaTagFields {
  std::string title;
  std::string artist;
  std::string album;
  std::string track;
  std::string year;
  std::string copyright;
  std::string description;
};

void ParseMatroskaSimpleTag(std::string_view payload,
                            MatroskaTagFields& tags, int depth) {
  if (depth > 2) {
    return;
  }
  std::string name;
  std::string value;
  std::size_t position = 0;
  int guard = 0;
  while (position < payload.size() && guard++ < 256) {
    std::uint32_t id = 0;
    std::uint64_t size = 0;
    bool unknown = false;
    if (!ReadEbmlIdView(payload, position, id) ||
        !ReadEbmlSizeView(payload, position, size, unknown) || unknown ||
        size > payload.size() - position) {
      break;
    }
    const std::string_view child = payload.substr(position, size);
    position += size;
    if (id == 0x45A3u) {
      name = DecodeTextBytes(child);
    } else if (id == 0x4487u) {
      value = DecodeTextBytes(child);
    } else if (id == 0x67C8u) {
      ParseMatroskaSimpleTag(child, tags, depth + 1);
    }
  }
  TrimAsciiWhitespace(name);
  TrimAsciiWhitespace(value);
  if (name.empty() || value.empty()) {
    return;
  }
  const std::string key = UpperAscii(name);
  if (key == "TITLE") {
    if (tags.title.empty()) {
      tags.title = value;
    }
  } else if (key == "ARTIST") {
    if (!tags.artist.empty()) {
      tags.artist.push_back('/');
    }
    tags.artist += value;
  } else if (key == "ALBUM") {
    if (tags.album.empty()) {
      tags.album = value;
    }
  } else if (key == "TRACKNUMBER" || key == "TRACK" ||
             key == "PART_NUMBER") {
    if (tags.track.empty()) {
      tags.track = value;
    }
  } else if (key == "DATE_RELEASED" || key == "DATE_RECORDED" ||
             key == "DATE" || key == "DATE_RELEASE") {
    if (tags.year.empty()) {
      tags.year = FirstFourDigits(value);
    }
  } else if (key == "COPYRIGHT") {
    if (tags.copyright.empty()) {
      tags.copyright = value;
    }
  } else if (key == "COMMENT" || key == "DESCRIPTION" ||
             key == "SUMMARY") {
    if (tags.description.empty()) {
      tags.description = value;
    }
  }
}

void ParseMatroskaTag(std::string_view payload, MatroskaTagFields& tags) {
  std::size_t position = 0;
  int guard = 0;
  while (position < payload.size() && guard++ < 256) {
    std::uint32_t id = 0;
    std::uint64_t size = 0;
    bool unknown = false;
    if (!ReadEbmlIdView(payload, position, id) ||
        !ReadEbmlSizeView(payload, position, size, unknown) || unknown ||
        size > payload.size() - position) {
      break;
    }
    const std::string_view child = payload.substr(position, size);
    position += size;
    if (id == 0x67C8u) {
      ParseMatroskaSimpleTag(child, tags, 0);
    }
  }
}

void ParseMatroskaTags(std::string_view data, MatroskaTagFields& tags) {
  std::size_t position = 0;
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
    const std::string_view child = data.substr(position, size);
    position += size;
    if (id == 0x7373u) {
      ParseMatroskaTag(child, tags);
    }
  }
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
  std::string tagsData;
  bool hasInfo = false;
  bool hasTracks = false;
  bool hasTags = false;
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
    } else if (childId == 0x1254C367u && !hasTags) {
      if (childUnknown || childSize == 0 || childSize > 8u * 1024u * 1024u) {
        break;
      }
      tagsData.resize(static_cast<std::size_t>(childSize));
      if (!ReadStreamExact(input, tagsData.data(), tagsData.size())) {
        break;
      }
      hasTags = true;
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
    if (hasInfo && hasTracks && hasTags) {
      break;
    }
  }
  MatroskaInfoFields infoFields;
  if (hasInfo) {
    ParseMatroskaInfo(infoData, infoFields);
  }
  if (!infoFields.title.empty()) {
    out.title = infoFields.title;
  }
  if (!infoFields.dateUtc.empty()) {
    out.created = infoFields.dateUtc;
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
  if (infoFields.duration > 0.0) {
    out.duration = infoFields.duration;
  }
  MatroskaTagFields tagFields;
  if (hasTags) {
    ParseMatroskaTags(tagsData, tagFields);
  }
  if (out.title.empty()) {
    out.title = tagFields.title;
  }
  if (out.artist.empty()) {
    out.artist = tagFields.artist;
  }
  if (out.author.empty() && !tagFields.artist.empty()) {
    out.author = tagFields.artist;
  }
  if (out.album.empty()) {
    out.album = tagFields.album;
  }
  if (out.track.empty()) {
    out.track = tagFields.track;
  }
  if (out.year.empty()) {
    out.year = tagFields.year;
  }
  if (out.copyright.empty()) {
    out.copyright = tagFields.copyright;
  }
  if (out.description.empty()) {
    out.description = tagFields.description;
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
// Images: XMP (lightweight XML proxy), IPTC-IIM, PNG iTXt/tEXt and WebP XMP
// ---------------------------------------------------------------------------

bool IsXmlSpace(char character) {
  return character == ' ' || character == '\t' || character == '\r' ||
         character == '\n';
}

std::string XmpLocalName(std::string_view name) {
  const std::size_t colon = name.rfind(':');
  return std::string(colon == std::string_view::npos ? name
                                                     : name.substr(colon + 1));
}

bool ParseSimpleDouble(std::string_view text, double& out) {
  if (text.empty()) {
    return false;
  }
  std::size_t index = 0;
  bool negative = false;
  if (text[index] == '+' || text[index] == '-') {
    negative = text[index] == '-';
    ++index;
  }
  double value = 0.0;
  bool hasDigits = false;
  while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
    value = value * 10.0 + static_cast<double>(text[index] - '0');
    ++index;
    hasDigits = true;
  }
  if (index < text.size() && text[index] == '.') {
    ++index;
    double scale = 0.1;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
      value += static_cast<double>(text[index] - '0') * scale;
      scale *= 0.1;
      ++index;
      hasDigits = true;
    }
  }
  if (!hasDigits || index != text.size()) {
    return false;
  }
  out = negative ? -value : value;
  return true;
}

void AppendXmpKeywords(std::string_view raw, std::vector<std::string>& out) {
  std::size_t start = 0;
  while (start <= raw.size()) {
    std::size_t end = raw.find_first_of(";,", start);
    if (end == std::string_view::npos) {
      end = raw.size();
    }
    std::string piece(raw.substr(start, end - start));
    TrimAsciiWhitespace(piece);
    if (!piece.empty()) {
      out.push_back(std::move(piece));
    }
    if (end >= raw.size()) {
      break;
    }
    start = end + 1;
  }
}

struct LangValue {
  std::string value;
  std::string lang;
};

struct XmpFields {
  std::vector<LangValue> title;
  std::vector<LangValue> description;
  std::vector<LangValue> rights;
  std::vector<std::string> creators;
  std::vector<std::string> subjects;
  std::string created;
  std::string modified;
  std::string taken;
  std::string make;
  std::string model;
  std::string headline;
  std::string latitude;
  std::string longitude;
  std::string latitudeRef;
  std::string longitudeRef;
};

void ApplyXmpScalar(const std::string& local, const std::string& value,
                    const std::string& lang, XmpFields& xmp) {
  if (value.empty()) {
    return;
  }
  if (local == "title") {
    xmp.title.push_back({value, lang});
  } else if (local == "creator") {
    xmp.creators.push_back(value);
  } else if (local == "description") {
    xmp.description.push_back({value, lang});
  } else if (local == "subject") {
    AppendXmpKeywords(value, xmp.subjects);
  } else if (local == "rights" || local == "Copyright") {
    xmp.rights.push_back({value, lang});
  } else if (local == "CreateDate") {
    if (xmp.created.empty()) {
      xmp.created = value;
    }
  } else if (local == "ModifyDate") {
    if (xmp.modified.empty()) {
      xmp.modified = value;
    }
  } else if (local == "DateCreated" || local == "DateTimeOriginal") {
    if (xmp.taken.empty()) {
      xmp.taken = value;
    }
  } else if (local == "GPSLatitude") {
    if (xmp.latitude.empty()) {
      xmp.latitude = value;
    }
  } else if (local == "GPSLongitude") {
    if (xmp.longitude.empty()) {
      xmp.longitude = value;
    }
  } else if (local == "GPSLatitudeRef") {
    xmp.latitudeRef = value;
  } else if (local == "GPSLongitudeRef") {
    xmp.longitudeRef = value;
  } else if (local == "Make") {
    if (xmp.make.empty()) {
      xmp.make = value;
    }
  } else if (local == "Model") {
    if (xmp.model.empty()) {
      xmp.model = value;
    }
  } else if (local == "Headline") {
    if (xmp.headline.empty()) {
      xmp.headline = value;
    }
  }
}

void ParseXmpFields(std::string_view xml, XmpFields& xmp) {
  struct XmpElement {
    std::string local;
    std::string lang;
  };
  std::vector<XmpElement> stack;
  stack.reserve(32);
  std::string text;
  std::size_t position = 0;
  int guard = 0;
  while (position < xml.size() && guard++ < 200000) {
    const std::size_t open = xml.find('<', position);
    if (open == std::string_view::npos) {
      break;
    }
    if (open > position && !stack.empty() && text.size() < 1024u * 1024u) {
      text.append(xml.substr(position, open - position));
    }
    position = open;
    if (xml.compare(position, 4, "<!--") == 0) {
      const std::size_t end = xml.find("-->", position + 4);
      if (end == std::string_view::npos) {
        break;
      }
      position = end + 3;
      continue;
    }
    if (xml.compare(position, 2, "<?") == 0) {
      const std::size_t end = xml.find("?>", position + 2);
      if (end == std::string_view::npos) {
        break;
      }
      position = end + 2;
      continue;
    }
    if (xml.compare(position, 9, "<![CDATA[") == 0) {
      const std::size_t end = xml.find("]]>", position + 9);
      if (end == std::string_view::npos) {
        break;
      }
      if (!stack.empty() && text.size() < 1024u * 1024u) {
        text.append(xml.substr(position + 9, end - position - 9));
      }
      position = end + 3;
      continue;
    }
    if (xml.compare(position, 2, "<!") == 0) {
      const std::size_t end = xml.find('>', position + 2);
      if (end == std::string_view::npos) {
        break;
      }
      position = end + 1;
      continue;
    }
    if (position + 1 < xml.size() && xml[position + 1] == '/') {
      const std::size_t end = xml.find('>', position + 2);
      if (end == std::string_view::npos) {
        break;
      }
      std::string_view nameView =
          xml.substr(position + 2, end - position - 2);
      while (!nameView.empty() && IsXmlSpace(nameView.front())) {
        nameView.remove_prefix(1);
      }
      while (!nameView.empty() && IsXmlSpace(nameView.back())) {
        nameView.remove_suffix(1);
      }
      const std::string local = XmpLocalName(nameView);
      if (!stack.empty()) {
        const XmpElement element = stack.back();
        stack.pop_back();
        std::string value = std::move(text);
        text.clear();
        TrimAsciiWhitespace(value);
        value = XmlUnescape(value);
        if (local == "li") {
          for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
            if (it->local == "title") {
              if (!value.empty()) {
                xmp.title.push_back({value, element.lang});
              }
              break;
            }
            if (it->local == "creator") {
              if (!value.empty()) {
                xmp.creators.push_back(value);
              }
              break;
            }
            if (it->local == "description") {
              if (!value.empty()) {
                xmp.description.push_back({value, element.lang});
              }
              break;
            }
            if (it->local == "subject") {
              if (!value.empty()) {
                xmp.subjects.push_back(value);
              }
              break;
            }
            if (it->local == "rights") {
              if (!value.empty()) {
                xmp.rights.push_back({value, element.lang});
              }
              break;
            }
          }
        } else {
          ApplyXmpScalar(local, value, element.lang, xmp);
        }
      }
      position = end + 1;
      continue;
    }
    // Opening tag: find the closing '>' while respecting quoted attributes.
    std::size_t cursor = position + 1;
    char quote = 0;
    while (cursor < xml.size()) {
      const char character = xml[cursor];
      if (quote != 0) {
        if (character == quote) {
          quote = 0;
        }
      } else if (character == '"' || character == '\'') {
        quote = character;
      } else if (character == '>') {
        break;
      }
      ++cursor;
    }
    if (cursor >= xml.size()) {
      break;  // Truncated tag.
    }
    const std::string_view tag =
        xml.substr(position + 1, cursor - position - 1);
    position = cursor + 1;
    std::size_t index = 0;
    while (index < tag.size() && !IsXmlSpace(tag[index]) &&
           tag[index] != '/') {
      ++index;
    }
    const std::string_view nameView = tag.substr(0, index);
    if (nameView.empty()) {
      continue;
    }
    const std::string local = XmpLocalName(nameView);
    std::string lang;
    bool selfClosing = false;
    while (index < tag.size()) {
      while (index < tag.size() && IsXmlSpace(tag[index])) {
        ++index;
      }
      if (index >= tag.size()) {
        break;
      }
      if (tag[index] == '/') {
        selfClosing = true;
        ++index;
        continue;
      }
      const std::size_t nameStart = index;
      while (index < tag.size() && !IsXmlSpace(tag[index]) &&
             tag[index] != '=' && tag[index] != '/') {
        ++index;
      }
      const std::string_view attributeName =
          tag.substr(nameStart, index - nameStart);
      while (index < tag.size() && IsXmlSpace(tag[index])) {
        ++index;
      }
      if (index >= tag.size() || tag[index] != '=') {
        while (index < tag.size() && !IsXmlSpace(tag[index])) {
          ++index;
        }
        continue;
      }
      ++index;
      while (index < tag.size() && IsXmlSpace(tag[index])) {
        ++index;
      }
      if (index >= tag.size()) {
        break;
      }
      std::string_view attributeValue;
      const char attributeQuote = tag[index];
      if (attributeQuote == '"' || attributeQuote == '\'') {
        ++index;
        const std::size_t valueStart = index;
        while (index < tag.size() && tag[index] != attributeQuote) {
          ++index;
        }
        attributeValue = tag.substr(valueStart, index - valueStart);
        if (index < tag.size()) {
          ++index;
        }
      } else {
        const std::size_t valueStart = index;
        while (index < tag.size() && !IsXmlSpace(tag[index])) {
          ++index;
        }
        attributeValue = tag.substr(valueStart, index - valueStart);
      }
      const std::string attributeLocal = XmpLocalName(attributeName);
      if (attributeLocal == "lang") {
        lang = std::string(attributeValue);
        continue;
      }
      if (attributeLocal == "about" || attributeLocal == "parseType" ||
          attributeLocal == "resource" || attributeLocal == "nodeID" ||
          attributeLocal == "ID" || attributeLocal == "xmlns") {
        continue;
      }
      ApplyXmpScalar(attributeLocal,
                     XmlUnescape(std::string(attributeValue)), lang, xmp);
    }
    if (!selfClosing) {
      stack.push_back({local, lang});
      text.clear();
      if (stack.size() > 64) {
        break;
      }
    }
  }
}

std::string ChooseLangValue(const std::vector<LangValue>& values) {
  for (const LangValue& value : values) {
    if (value.lang == "x-default" && !value.value.empty()) {
      return value.value;
    }
  }
  for (const LangValue& value : values) {
    if (!value.value.empty()) {
      return value.value;
    }
  }
  return {};
}

std::string JoinStrings(const std::vector<std::string>& values,
                        const char* separator) {
  std::string output;
  for (const std::string& value : values) {
    if (value.empty()) {
      continue;
    }
    if (!output.empty()) {
      output += separator;
    }
    output += value;
  }
  return output;
}

bool ParseXmpGps(std::string text, char positiveRef, char negativeRef,
                 const std::string& ref, double& out) {
  TrimAsciiWhitespace(text);
  std::string refText = ref;
  TrimAsciiWhitespace(refText);
  if (!text.empty()) {
    const char last =
        static_cast<char>(std::toupper(static_cast<unsigned char>(text.back())));
    if (last >= 'A' && last <= 'Z') {
      if (last == positiveRef || last == negativeRef) {
        refText.assign(1, last);
      }
      text.pop_back();
      TrimAsciiWhitespace(text);
    }
  }
  if (text.empty()) {
    return false;
  }
  double parts[3] = {0.0, 0.0, 0.0};
  int count = 0;
  std::size_t start = 0;
  while (start <= text.size() && count < 3) {
    std::size_t end = text.find(',', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    std::string piece = text.substr(start, end - start);
    TrimAsciiWhitespace(piece);
    if (!ParseSimpleDouble(piece, parts[count])) {
      return false;
    }
    ++count;
    if (end >= text.size()) {
      break;
    }
    start = end + 1;
  }
  if (count == 0) {
    return false;
  }
  double magnitude = std::fabs(parts[0]);
  if (count >= 2) {
    magnitude += parts[1] / 60.0;
  }
  if (count == 3) {
    magnitude += parts[2] / 3600.0;
  }
  bool negative = parts[0] < 0.0;
  if (!refText.empty()) {
    const char refCharacter = static_cast<char>(
        std::toupper(static_cast<unsigned char>(refText[0])));
    if (refCharacter == negativeRef) {
      negative = true;
    } else if (refCharacter == positiveRef) {
      negative = false;
    }
  }
  out = negative ? -magnitude : magnitude;
  return true;
}

void ApplyXmpFields(const XmpFields& xmp, MetadataInfo& out) {
  if (out.title.empty()) {
    const std::string title = ChooseLangValue(xmp.title);
    if (!title.empty()) {
      out.title = title;
    } else if (!xmp.headline.empty()) {
      out.title = xmp.headline;
    }
  }
  if (out.author.empty()) {
    out.author = JoinStrings(xmp.creators, "/");
  }
  if (out.description.empty()) {
    out.description = ChooseLangValue(xmp.description);
  }
  if (out.keywords.empty()) {
    out.keywords = JoinStrings(xmp.subjects, "; ");
  }
  if (out.copyright.empty()) {
    out.copyright = ChooseLangValue(xmp.rights);
  }
  if (out.created.empty()) {
    out.created = NormalizeDateDigits(xmp.created);
  }
  if (out.modified.empty()) {
    out.modified = NormalizeDateDigits(xmp.modified);
  }
  if (out.taken.empty()) {
    out.taken = NormalizeDateDigits(xmp.taken);
  }
  if (out.make.empty()) {
    out.make = xmp.make;
  }
  if (out.model.empty()) {
    out.model = xmp.model;
  }
  if (!out.has_gps && !xmp.latitude.empty() && !xmp.longitude.empty()) {
    double latitude = 0.0;
    double longitude = 0.0;
    if (ParseXmpGps(xmp.latitude, 'N', 'S', xmp.latitudeRef, latitude) &&
        ParseXmpGps(xmp.longitude, 'E', 'W', xmp.longitudeRef, longitude)) {
      SetGps(out, latitude, longitude);
    }
  }
}

void ApplyXmpPacket(std::string_view packet, MetadataInfo& out) {
  if (packet.empty() || packet.size() > 8u * 1024u * 1024u) {
    return;
  }
  XmpFields xmp;
  ParseXmpFields(packet, xmp);
  ApplyXmpFields(xmp, out);
}

// --- IPTC-IIM --------------------------------------------------------------

struct IptcFields {
  std::string title;
  std::string headline;
  std::string author;
  std::string description;
  std::vector<std::string> keywords;
  std::string copyright;
  std::string created;
};

std::string IptcDecode(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  // The IPTC CodedCharacterSet dataset (1:90) is treated as a hint only and is
  // not trusted blindly: valid UTF-8 is decoded as UTF-8 (which also covers
  // producers that declare ISO-8859-1 / ESC % @ but write UTF-8), invalid or
  // unknown byte sequences fall back to ISO-8859-1, and unknown/illegal escape
  // sequences are ignored. This never throws and never produces empty output
  // for non-empty input.
  if (IsValidUtf8(raw)) {
    return std::string(raw);
  }
  return Latin1ToUtf8(raw);
}

void ParseIptcIim(std::string_view data, IptcFields& fields) {
  std::string date;
  std::string time;
  std::string digitalDate;
  std::string digitalTime;
  std::size_t position = 0;
  int guard = 0;
  while (position + 5 <= data.size() && guard++ < 4096) {
    if (static_cast<unsigned char>(data[position]) != 0x1C) {
      ++position;
      continue;
    }
    const unsigned record = static_cast<unsigned char>(data[position + 1]);
    const unsigned dataset = static_cast<unsigned char>(data[position + 2]);
    std::uint32_t length = ReadU16BE(data, position + 3);
    std::size_t header = 5;
    if ((length & 0x8000u) != 0) {
      const unsigned lengthBytes = length & 0x7FFFu;
      if (lengthBytes == 0 || lengthBytes > 4 ||
          position + 5 + lengthBytes > data.size()) {
        break;
      }
      std::uint64_t extended = 0;
      for (unsigned index = 0; index < lengthBytes; ++index) {
        extended = (extended << 8) |
                   static_cast<unsigned char>(data[position + 5 + index]);
      }
      if (extended > data.size()) {
        break;
      }
      length = static_cast<std::uint32_t>(extended);
      header = 5 + lengthBytes;
    }
    if (position + header + length > data.size()) {
      break;
    }
    const std::string_view raw =
        data.substr(position + header, length);
    position += header + length;
    if (record == 1 && dataset == 90) {
      continue;  // Coded character set (hint only; see IptcDecode).
    }
    const std::string value = IptcDecode(raw);
    if (value.empty() || record != 2) {
      continue;
    }
    if (dataset == 5) {
      if (fields.title.empty()) {
        fields.title = value;
      }
    } else if (dataset == 105) {
      if (fields.headline.empty()) {
        fields.headline = value;
      }
    } else if (dataset == 25) {
      fields.keywords.push_back(value);
    } else if (dataset == 80) {
      if (!fields.author.empty()) {
        fields.author.push_back('/');
      }
      fields.author += value;
    } else if (dataset == 120) {
      if (fields.description.empty()) {
        fields.description = value;
      }
    } else if (dataset == 116) {
      if (fields.copyright.empty()) {
        fields.copyright = value;
      }
    } else if (dataset == 55) {
      date = value;
    } else if (dataset == 60) {
      time = value;
    } else if (dataset == 62) {
      if (digitalDate.empty()) {
        digitalDate = value;
      }
    } else if (dataset == 63) {
      if (digitalTime.empty()) {
        digitalTime = value;
      }
    }
  }
  if (!date.empty()) {
    fields.created = NormalizeDateDigits(date + time);
  } else if (!digitalDate.empty()) {
    fields.created = NormalizeDateDigits(digitalDate + digitalTime);
  }
}

void ApplyIptcFields(const IptcFields& iptc, MetadataInfo& out) {
  if (out.title.empty()) {
    if (!iptc.title.empty()) {
      out.title = iptc.title;
    } else if (!iptc.headline.empty()) {
      out.title = iptc.headline;
    }
  }
  if (out.author.empty()) {
    out.author = iptc.author;
  }
  if (out.description.empty()) {
    out.description = iptc.description;
  }
  if (out.keywords.empty()) {
    out.keywords = JoinStrings(iptc.keywords, "; ");
  }
  if (out.copyright.empty()) {
    out.copyright = iptc.copyright;
  }
  if (out.created.empty()) {
    out.created = iptc.created;
  }
}

void ApplyIptcData(std::string_view data, MetadataInfo& out) {
  if (data.empty() || data.size() > 8u * 1024u * 1024u) {
    return;
  }
  IptcFields fields;
  ParseIptcIim(data, fields);
  ApplyIptcFields(fields, out);
}

bool ExtractIptcFromPhotoshopIrb(std::string_view payload,
                                 std::string& iptc) {
  std::size_t position = 0;
  int guard = 0;
  while (position + 12 <= payload.size() && guard++ < 1024) {
    if (payload.compare(position, 4, "8BIM") != 0) {
      break;
    }
    const std::uint16_t resourceId = ReadU16BE(payload, position + 4);
    position += 6;
    if (position >= payload.size()) {
      break;
    }
    const std::size_t nameLength =
        static_cast<unsigned char>(payload[position]);
    std::size_t nameTotal = 1 + nameLength;
    if ((nameTotal & 1u) != 0) {
      ++nameTotal;
    }
    if (position + nameTotal > payload.size()) {
      break;
    }
    position += nameTotal;
    if (position + 4 > payload.size()) {
      break;
    }
    const std::uint32_t dataSize = ReadU32BE(payload, position);
    position += 4;
    if (dataSize > payload.size() - position) {
      break;
    }
    if (resourceId == 0x0404) {
      iptc.assign(payload.substr(position, dataSize));
      return true;
    }
    position += dataSize;
    if ((dataSize & 1u) != 0 && position < payload.size()) {
      ++position;
    }
  }
  return false;
}

void ReadJpegXmpIptc(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 4) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  input.seekg(0, std::ios::beg);
  unsigned char soi[2] = {0};
  if (!ReadStreamExact(input, soi, sizeof(soi)) || soi[0] != 0xFF ||
      soi[1] != 0xD8) {
    return;
  }
  std::string xmp;
  std::string iptc;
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
    const std::uint16_t segmentLength = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(lengthBytes[0]) << 8) | lengthBytes[1]);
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
    if ((marker == 0xE1 || marker == 0xED) && payloadLength > 0 &&
        payloadLength <= 65533) {
      std::string payload(payloadLength, '\0');
      if (!ReadStreamExact(input, payload.data(), payload.size())) {
        break;
      }
      if (marker == 0xE1 && xmp.empty()) {
        static const char kXmpHeader[] = "http://ns.adobe.com/xap/1.0/";
        const std::size_t headerLength = sizeof(kXmpHeader);
        if (payload.size() > headerLength &&
            payload.compare(0, headerLength, kXmpHeader, headerLength) == 0) {
          xmp = payload.substr(headerLength);
        }
      } else if (marker == 0xED && iptc.empty()) {
        static const char kPhotoshopHeader[] = "Photoshop 3.0";
        const std::size_t headerLength = sizeof(kPhotoshopHeader);
        if (payload.size() > headerLength &&
            payload.compare(0, headerLength, kPhotoshopHeader,
                            headerLength) == 0) {
          ExtractIptcFromPhotoshopIrb(
              std::string_view(payload).substr(headerLength), iptc);
        }
      }
      input.clear();
      input.seekg(payloadStart + payloadLength, std::ios::beg);
      if (!input) {
        break;
      }
    } else {
      input.clear();
      input.seekg(payloadStart + payloadLength, std::ios::beg);
      if (!input) {
        break;
      }
    }
    if (!xmp.empty() && !iptc.empty()) {
      break;
    }
  }
  if (!xmp.empty()) {
    ApplyXmpPacket(xmp, out);
  }
  if (!iptc.empty()) {
    ApplyIptcData(iptc, out);
  }
}

void ApplyPngTextItem(const std::string& keyword, const std::string& value,
                      MetadataInfo& out) {
  const std::string key = UpperAscii(keyword);
  if (key == "XML:COM.ADOBE.XMP") {
    ApplyXmpPacket(value, out);
    return;
  }
  if (value.empty()) {
    return;
  }
  if (key == "TITLE") {
    if (out.title.empty()) {
      out.title = value;
    }
  } else if (key == "AUTHOR" || key == "ARTIST") {
    if (out.author.empty()) {
      out.author = value;
    }
  } else if (key == "DESCRIPTION" || key == "COMMENT") {
    if (out.description.empty()) {
      out.description = value;
    }
  } else if (key == "COPYRIGHT") {
    if (out.copyright.empty()) {
      out.copyright = value;
    }
  } else if (key == "KEYWORDS") {
    if (out.keywords.empty()) {
      std::vector<std::string> parts;
      AppendXmpKeywords(value, parts);
      out.keywords = JoinStrings(parts, "; ");
    }
  } else if (key == "CREATION TIME") {
    if (out.created.empty()) {
      out.created = NormalizeDateDigits(value);
    }
  }
}

void ReadPngTextMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  unsigned char signature[8] = {0};
  if (!ReadStreamExact(input, signature, sizeof(signature))) {
    return;
  }
  static const unsigned char kPngSignature[8] = {0x89, 'P',  'N',  'G',
                                                 0x0D, 0x0A, 0x1A, 0x0A};
  if (std::memcmp(signature, kPngSignature, sizeof(signature)) != 0) {
    return;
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
    if (type == "IEND") {
      break;
    }
    if (type != "iTXt" && type != "tEXt" && type != "zTXt") {
      input.seekg(static_cast<std::streamoff>(length) + 4, std::ios::cur);
      if (!input) {
        break;
      }
      continue;
    }
    if (length == 0 || length > 8u * 1024u * 1024u) {
      break;
    }
    std::string payload(length, '\0');
    if (!ReadStreamExact(input, payload.data(), payload.size())) {
      break;
    }
    input.seekg(4, std::ios::cur);  // CRC (not validated).
    if (!input) {
      break;
    }
    std::string keyword;
    std::string text;
    const std::size_t keywordEnd = payload.find('\0');
    if (keywordEnd == std::string::npos) {
      continue;
    }
    keyword = payload.substr(0, keywordEnd);
    if (type == "iTXt") {
      std::size_t position = keywordEnd + 1;
      if (position + 2 > payload.size()) {
        continue;
      }
      const unsigned char compressionFlag =
          static_cast<unsigned char>(payload[position]);
      position += 2;  // compression flag + compression method
      const std::size_t languageEnd = payload.find('\0', position);
      if (languageEnd == std::string::npos) {
        continue;
      }
      position = languageEnd + 1;
      const std::size_t translatedEnd = payload.find('\0', position);
      if (translatedEnd == std::string::npos) {
        continue;
      }
      position = translatedEnd + 1;
      if (compressionFlag != 0) {
        if (compressionFlag != 1) {
          continue;
        }
        // Compressed iTXt: zlib stream with method 0; bounded inflate, corrupt
        // or oversized payloads are skipped.
        bool limitReached = false;
        std::string inflated;
        if (!InflateZlib(std::string_view(payload).substr(position),
                         4u * 1024u * 1024u, inflated, limitReached)) {
          continue;
        }
        text = DecodeTextBytes(inflated);
      } else {
        text = DecodeTextBytes(std::string_view(payload).substr(position));
      }
    } else if (type == "zTXt") {
      std::size_t position = keywordEnd + 1;
      if (position >= payload.size()) {
        continue;
      }
      const unsigned char compressionMethod =
          static_cast<unsigned char>(payload[position]);
      ++position;
      if (compressionMethod != 0) {
        continue;
      }
      bool limitReached = false;
      std::string inflated;
      if (!InflateZlib(std::string_view(payload).substr(position),
                       4u * 1024u * 1024u, inflated, limitReached)) {
        continue;
      }
      text = DecodeTextBytes(inflated);
    } else {
      text = DecodeTextBytes(
          std::string_view(payload).substr(keywordEnd + 1));
    }
    ApplyPngTextItem(keyword, text, out);
  }
}

void ReadWebpXmpMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  char header[12] = {0};
  if (!ReadStreamExact(input, header, sizeof(header)) ||
      std::memcmp(header, "RIFF", 4) != 0 ||
      std::memcmp(header + 8, "WEBP", 4) != 0) {
    return;
  }
  int guard = 0;
  while (guard++ < 4096) {
    char chunkHeader[8] = {0};
    if (!ReadStreamExact(input, chunkHeader, sizeof(chunkHeader))) {
      break;
    }
    const std::string_view chunkView(chunkHeader, sizeof(chunkHeader));
    const std::uint32_t length = ReadU32LE(chunkView, 4);
    const std::string fourcc(chunkHeader, 4);
    if (fourcc == "XMP ") {
      if (length == 0 || length > 8u * 1024u * 1024u) {
        break;
      }
      std::string payload(length, '\0');
      if (!ReadStreamExact(input, payload.data(), payload.size())) {
        break;
      }
      ApplyXmpPacket(payload, out);
      if ((length & 1u) != 0) {
        input.seekg(1, std::ios::cur);
        if (!input) {
          break;
        }
      }
    } else {
      input.seekg(static_cast<std::streamoff>(length) + (length & 1u),
                  std::ios::cur);
      if (!input) {
        break;
      }
    }
  }
}

void ReadImageTextMetadata(const FsPath& path, const std::string& extension,
                           MetadataInfo& out) {
  if (extension == ".jpg" || extension == ".jpeg") {
    ReadJpegXmpIptc(path, out);
  } else if (extension == ".png") {
    ReadPngTextMetadata(path, out);
  } else if (extension == ".webp") {
    ReadWebpXmpMetadata(path, out);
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
  std::string artist;
  std::string copyright;
  std::string description;
  std::string documentName;
  std::string xmp;
  std::string iptc;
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
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x010E)) {
    out.description = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x010D)) {
    out.documentName = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x013B)) {
    out.artist = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x8298)) {
    out.copyright = TiffAscii(tiff, *entry);
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x02BC)) {
    std::size_t length = 0;
    const std::string_view raw = TiffEntryData(tiff, *entry, length);
    if (!raw.empty() && raw.size() <= 8u * 1024u * 1024u) {
      out.xmp.assign(raw);
    }
  }
  if (const TiffEntry* entry = FindTiffEntry(ifd0, 0x83BB)) {
    std::size_t length = 0;
    const std::string_view raw = TiffEntryData(tiff, *entry, length);
    if (!raw.empty() && raw.size() <= 8u * 1024u * 1024u) {
      out.iptc.assign(raw);
    }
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
  if (out.description.empty() && !exif.description.empty()) {
    out.description = exif.description;
  }
  if (out.title.empty() && !exif.documentName.empty()) {
    out.title = exif.documentName;
  }
  if (out.author.empty() && !exif.artist.empty()) {
    out.author = exif.artist;
  }
  if (out.copyright.empty() && !exif.copyright.empty()) {
    out.copyright = exif.copyright;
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
  if (!exif.xmp.empty()) {
    ApplyXmpPacket(exif.xmp, out);
  }
  if (!exif.iptc.empty()) {
    ApplyIptcData(exif.iptc, out);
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

// ---------------------------------------------------------------------------
// HEIC/HEIF/AVIF still images (ISOBMFF)
// ---------------------------------------------------------------------------
//
// Supported:
//   * ftyp brands heic/heix/hevc/hevx/heim/heis/hevm/hevs/mif1/msf1/avif/avis
//     (major brand or any compatible brand).
//   * A top-level `meta` box with hdlr (ignored), pitm, iinf/infe (version 2
//     and 3), iloc (versions 0, 1 and 2; construction methods 0 = file offsets
//     and 1 = idat offsets), iref (cdsc references), iprp/ipco/ispe + ipma and
//     idat.
//   * EXIF: an item with item_type "Exif", resolved through iloc; the payload
//     may start with the 4-byte TIFF-header offset (ISO/IEC 23008-12), then an
//     optional "Exif\0\0" signature, then the TIFF/EXIF block. When several
//     Exif items exist, the one referenced from the primary item through a
//     `cdsc` reference is preferred, otherwise the first Exif item is used.
//   * XMP: a top-level `uuid` box with UUID BE7ACFCB-97A9-42E8-9C71-999491E3AFAC,
//     and/or a `mime` item whose content type is application/rdf+xml (or
//     application/xmp+xml), resolved through iloc.
//   * Dimensions: the ispe property associated with the primary item
//     (pitm + ipma), falling back to the first ispe property in ipco. Exif
//     pixel dimensions are used as a further fallback.
//
// Not supported (safe empty/ignored): item construction method 2 (item
// offsets), compressed items, external data references, HEIF image sequences,
// AVIF animations and grids (only the primary item is inspected), thumbnails
// and auxiliary images, and metadata stored in non-standard boxes. Limits:
// meta boxes up to 16 MiB, uuid/XMP payloads and item data up to 8 MiB, 4096
// items/extents per structure; truncated or malformed boxes stop parsing
// without throwing.

struct HeifItem {
  std::uint32_t id = 0;
  std::string type;
  std::string name;
  std::string contentType;
};

struct HeifExtent {
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
};

struct HeifLocation {
  std::uint8_t constructionMethod = 0;
  std::uint64_t baseOffset = 0;
  std::vector<HeifExtent> extents;
};

struct HeifReference {
  std::string type;
  std::uint32_t from = 0;
  std::vector<std::uint32_t> to;
};

struct HeifProperty {
  std::string type;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

struct HeifAssociation {
  std::uint32_t itemId = 0;
  std::vector<std::uint32_t> propertyIndices;
};

struct HeifMeta {
  std::vector<HeifItem> items;
  std::vector<std::pair<std::uint32_t, HeifLocation>> locations;
  std::vector<HeifReference> references;
  std::vector<HeifProperty> properties;
  std::vector<HeifAssociation> associations;
  std::vector<std::uint32_t> primaryItems;
  std::string idat;
  bool hasIdat = false;
};

bool ReadHeifUInt(std::string_view data, std::size_t& pos, std::size_t bytes,
                  std::uint64_t& out) {
  if (bytes > 8 || pos > data.size() || bytes > data.size() - pos) {
    return false;
  }
  std::uint64_t value = 0;
  for (std::size_t index = 0; index < bytes; ++index) {
    value = (value << 8) |
            static_cast<unsigned char>(data[pos + index]);
  }
  pos += bytes;
  out = value;
  return true;
}

std::string ReadHeifCString(std::string_view data, std::size_t& pos) {
  std::string value;
  while (pos < data.size() && data[pos] != '\0') {
    if (value.size() < 512) {
      value.push_back(data[pos]);
    }
    ++pos;
  }
  if (pos < data.size() && data[pos] == '\0') {
    ++pos;
  }
  return value;
}

void ParseHeifInfe(std::string_view body, HeifMeta& meta) {
  if (body.size() < 4 || meta.items.size() >= 4096) {
    return;
  }
  const int version = static_cast<unsigned char>(body[0]);
  if (version < 2) {
    return;  // Versions 0/1 carry no item_type and cannot be identified.
  }
  std::size_t pos = 4;
  HeifItem item;
  if (version == 2) {
    if (pos + 4 > body.size()) {
      return;
    }
    item.id = ReadU16BE(body, pos);
    pos += 2;
  } else {
    if (pos + 6 > body.size()) {
      return;
    }
    item.id = ReadU32BE(body, pos);
    pos += 4;
  }
  pos += 2;  // item_protection_index
  if (pos + 4 > body.size()) {
    return;
  }
  item.type.assign(body.substr(pos, 4));
  pos += 4;
  item.name = ReadHeifCString(body, pos);
  if (item.type == "mime") {
    item.contentType = ReadHeifCString(body, pos);
  }
  if (item.id != 0) {
    meta.items.push_back(std::move(item));
  }
}

void ParseHeifIinf(std::string_view body, int version, HeifMeta& meta) {
  std::size_t pos = 0;
  if (version == 0) {
    if (body.size() < 2) {
      return;
    }
    pos = 2;
  } else {
    if (body.size() < 4) {
      return;
    }
    pos = 4;
  }
  ForEachMp4Box(body.substr(pos),
                [&](std::string_view type, std::string_view payload) {
                  if (type == "infe") {
                    ParseHeifInfe(payload, meta);
                  }
                });
}

void ParseHeifIloc(std::string_view body, int version, HeifMeta& meta) {
  if (body.size() < 4) {
    return;
  }
  const std::size_t offsetSize = static_cast<unsigned char>(body[0]) >> 4;
  const std::size_t lengthSize = static_cast<unsigned char>(body[0]) & 0x0F;
  const std::size_t baseOffsetSize =
      static_cast<unsigned char>(body[1]) >> 4;
  const std::size_t indexSize =
      (version == 1 || version == 2)
          ? (static_cast<unsigned char>(body[1]) & 0x0F)
          : 0;
  if (offsetSize > 8 || lengthSize > 8 || baseOffsetSize > 8 ||
      indexSize > 8) {
    return;
  }
  std::size_t pos = 2;
  std::uint64_t itemCount = 0;
  if (version < 2) {
    if (pos + 2 > body.size()) {
      return;
    }
    itemCount = ReadU16BE(body, pos);
    pos += 2;
  } else {
    if (pos + 4 > body.size()) {
      return;
    }
    itemCount = ReadU32BE(body, pos);
    pos += 4;
  }
  if (itemCount > 4096) {
    return;
  }
  for (std::uint64_t itemIndex = 0; itemIndex < itemCount; ++itemIndex) {
    std::uint32_t itemId = 0;
    if (version < 2) {
      if (pos + 2 > body.size()) {
        return;
      }
      itemId = ReadU16BE(body, pos);
      pos += 2;
    } else {
      if (pos + 4 > body.size()) {
        return;
      }
      itemId = ReadU32BE(body, pos);
      pos += 4;
    }
    HeifLocation location;
    if (version == 1 || version == 2) {
      if (pos + 2 > body.size()) {
        return;
      }
      location.constructionMethod =
          static_cast<std::uint8_t>(ReadU16BE(body, pos) & 0x0F);
      pos += 2;
    }
    if (pos + 2 > body.size()) {
      return;
    }
    pos += 2;  // data_reference_index
    std::uint64_t baseOffset = 0;
    if (!ReadHeifUInt(body, pos, baseOffsetSize, baseOffset)) {
      return;
    }
    location.baseOffset = baseOffset;
    if (pos + 2 > body.size()) {
      return;
    }
    const std::uint16_t extentCount = ReadU16BE(body, pos);
    pos += 2;
    if (extentCount > 64) {
      return;
    }
    for (std::uint16_t extentIndex = 0; extentIndex < extentCount;
         ++extentIndex) {
      std::uint64_t ignoredIndex = 0;
      std::uint64_t offset = 0;
      std::uint64_t length = 0;
      if (version == 1 || version == 2) {
        if (!ReadHeifUInt(body, pos, indexSize, ignoredIndex)) {
          return;
        }
      }
      if (!ReadHeifUInt(body, pos, offsetSize, offset) ||
          !ReadHeifUInt(body, pos, lengthSize, length)) {
        return;
      }
      location.extents.push_back({offset, length});
    }
    if (meta.locations.size() < 4096) {
      meta.locations.emplace_back(itemId, std::move(location));
    }
  }
}

void ParseHeifIref(std::string_view body, int version, HeifMeta& meta) {
  ForEachMp4Box(body, [&](std::string_view type, std::string_view payload) {
    HeifReference reference;
    reference.type.assign(type);
    std::size_t pos = 0;
    if (version == 0) {
      if (payload.size() < 4) {
        return;
      }
      reference.from = ReadU16BE(payload, 0);
      pos = 2;
    } else {
      if (payload.size() < 6) {
        return;
      }
      reference.from = ReadU32BE(payload, 0);
      pos = 4;
    }
    if (pos + 2 > payload.size()) {
      return;
    }
    const std::uint16_t count = ReadU16BE(payload, pos);
    pos += 2;
    if (count > 256) {
      return;
    }
    for (std::uint16_t index = 0; index < count; ++index) {
      if (version == 0) {
        if (pos + 2 > payload.size()) {
          return;
        }
        reference.to.push_back(ReadU16BE(payload, pos));
        pos += 2;
      } else {
        if (pos + 4 > payload.size()) {
          return;
        }
        reference.to.push_back(ReadU32BE(payload, pos));
        pos += 4;
      }
    }
    if (meta.references.size() < 4096) {
      meta.references.push_back(std::move(reference));
    }
  });
}

void ParseHeifIprp(std::string_view body, HeifMeta& meta) {
  ForEachMp4Box(body, [&](std::string_view type, std::string_view payload) {
    if (type == "ipco") {
      ForEachMp4Box(payload, [&](std::string_view propertyType,
                                 std::string_view propertyBody) {
        if (meta.properties.size() >= 1024) {
          return;
        }
        HeifProperty property;
        property.type.assign(propertyType);
        if (propertyType == "ispe" && propertyBody.size() >= 12) {
          property.width = ReadU32BE(propertyBody, 4);
          property.height = ReadU32BE(propertyBody, 8);
        }
        meta.properties.push_back(std::move(property));
      });
      return;
    }
    if (type != "ipma" || payload.size() < 8) {
      return;
    }
    const int version = static_cast<unsigned char>(payload[0]);
    const std::uint32_t flags = ReadU32BE(payload, 0) & 0xFFFFFFu;
    const bool wideIndex = (flags & 1u) != 0;
    std::size_t pos = 4;
    const std::uint32_t entryCount = ReadU32BE(payload, pos);
    pos += 4;
    if (entryCount > 4096) {
      return;
    }
    for (std::uint32_t entry = 0; entry < entryCount; ++entry) {
      HeifAssociation association;
      if (version < 1) {
        if (pos + 2 > payload.size()) {
          return;
        }
        association.itemId = ReadU16BE(payload, pos);
        pos += 2;
      } else {
        if (pos + 4 > payload.size()) {
          return;
        }
        association.itemId = ReadU32BE(payload, pos);
        pos += 4;
      }
      if (pos >= payload.size()) {
        return;
      }
      const std::uint8_t associationCount =
          static_cast<unsigned char>(payload[pos++]);
      if (associationCount > 64) {
        return;
      }
      for (std::uint8_t index = 0; index < associationCount; ++index) {
        if (wideIndex) {
          if (pos + 2 > payload.size()) {
            return;
          }
          association.propertyIndices.push_back(ReadU16BE(payload, pos) &
                                                0x7FFFu);
          pos += 2;
        } else {
          if (pos + 1 > payload.size()) {
            return;
          }
          association.propertyIndices.push_back(
              static_cast<unsigned char>(payload[pos]) & 0x7Fu);
          ++pos;
        }
      }
      meta.associations.push_back(std::move(association));
    }
  });
}

void ParseHeifMeta(std::string_view payload, HeifMeta& meta) {
  if (payload.size() < 4) {
    return;
  }
  ForEachMp4Box(payload.substr(4),
                [&](std::string_view type, std::string_view child) {
                  const int version =
                      child.size() >= 4
                          ? static_cast<unsigned char>(child[0])
                          : 0;
                  const std::string_view body =
                      child.size() > 4 ? child.substr(4) : std::string_view();
                  if (type == "iinf") {
                    ParseHeifIinf(body, version, meta);
                  } else if (type == "iloc") {
                    ParseHeifIloc(body, version, meta);
                  } else if (type == "iref") {
                    ParseHeifIref(body, version, meta);
                  } else if (type == "iprp") {
                    ParseHeifIprp(body, meta);
                  } else if (type == "pitm") {
                    if (version == 0 && child.size() >= 6) {
                      meta.primaryItems.push_back(ReadU16BE(child, 4));
                    } else if (version != 0 && child.size() >= 8) {
                      meta.primaryItems.push_back(ReadU32BE(child, 4));
                    }
                  } else if (type == "idat") {
                    if (child.size() <= 16u * 1024u * 1024u) {
                      meta.idat.assign(child);
                      meta.hasIdat = true;
                    }
                  }
                });
}

bool ReadHeifItemData(const FsPath& path, const HeifMeta& meta,
                      std::uint32_t itemId, std::size_t maxBytes,
                      std::string& out) {
  out.clear();
  const HeifLocation* location = nullptr;
  for (const auto& entry : meta.locations) {
    if (entry.first == itemId) {
      location = &entry.second;
      break;
    }
  }
  if (location == nullptr || location->constructionMethod > 1) {
    return false;
  }
  std::uint64_t total = 0;
  for (const HeifExtent& extent : location->extents) {
    if (extent.length > maxBytes || total + extent.length > maxBytes) {
      return false;
    }
    total += extent.length;
  }
  if (total == 0) {
    return false;
  }
  for (const HeifExtent& extent : location->extents) {
    if (extent.length == 0) {
      continue;
    }
    if (extent.offset > 0xFFFFFFFFFFFFFFFFull - location->baseOffset) {
      return false;
    }
    const std::uint64_t offset = location->baseOffset + extent.offset;
    if (location->constructionMethod == 0) {
      std::string chunk;
      if (!ReadFileAt(path, offset, extent.length, chunk) ||
          chunk.size() != extent.length) {
        return false;
      }
      out += chunk;
    } else {
      if (!meta.hasIdat || offset > meta.idat.size() ||
          extent.length > meta.idat.size() - offset) {
        return false;
      }
      out.append(meta.idat, static_cast<std::size_t>(offset),
                 static_cast<std::size_t>(extent.length));
    }
  }
  return !out.empty();
}

bool ExtractHeifExifTiff(std::string_view item, std::string& tiff) {
  tiff.clear();
  std::string_view rest;
  if (item.size() >= 6 &&
      item.compare(0, 6, std::string_view("Exif\0\0", 6)) == 0) {
    // Some writers store the Exif signature at byte 0 without the leading
    // TIFF-header offset field.
    rest = item.substr(6);
  } else {
    if (item.size() < 8) {
      return false;
    }
    const std::uint32_t offset = ReadU32BE(item, 0);
    if (offset > item.size() - 4) {
      return false;
    }
    rest = item.substr(4 + offset);
    if (rest.size() >= 6 &&
        rest.compare(0, 6, std::string_view("Exif\0\0", 6)) == 0) {
      rest.remove_prefix(6);
    }
  }
  if (rest.size() < 8) {
    return false;
  }
  if (!((rest[0] == 'I' && rest[1] == 'I') ||
        (rest[0] == 'M' && rest[1] == 'M'))) {
    return false;
  }
  tiff.assign(rest);
  return true;
}

bool HeifBrandIsStillImage(std::string_view brand) {
  static const char* kBrands[] = {"heic", "heix", "hevc", "hevx", "heim",
                                  "heis", "hevm", "hevs", "mif1", "msf1",
                                  "avif", "avis"};
  for (const char* candidate : kBrands) {
    if (brand == candidate) {
      return true;
    }
  }
  return false;
}

void ReadHeifMetadata(const FsPath& path, MetadataInfo& out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff sizeOff = input.tellg();
  if (sizeOff < 8) {
    return;
  }
  const std::uint64_t fileSize = static_cast<std::uint64_t>(sizeOff);
  input.seekg(0, std::ios::beg);
  bool brandRecognized = false;
  bool hasMeta = false;
  std::string metaPayload;
  std::vector<std::string> xmpPackets;
  std::uint64_t position = 0;
  int guard = 0;
  while (position + 8 <= fileSize && guard++ < 4096) {
    input.seekg(static_cast<std::streamoff>(position), std::ios::beg);
    if (!input) {
      break;
    }
    unsigned char header[16] = {0};
    if (!ReadStreamExact(input, header, 8)) {
      break;
    }
    const std::string_view headerView(reinterpret_cast<const char*>(header),
                                      8);
    std::uint64_t size = ReadU32BE(headerView, 0);
    const std::string type(headerView.substr(4, 4));
    std::uint64_t headerSize = 8;
    if (size == 1) {
      if (!ReadStreamExact(input, header + 8, 8)) {
        break;
      }
      size = ReadU64BE(
          std::string_view(reinterpret_cast<const char*>(header) + 8, 8), 0);
      headerSize = 16;
    } else if (size == 0) {
      size = fileSize - position;
    }
    if (size < headerSize || size > fileSize - position) {
      break;
    }
    const std::uint64_t payloadSize = size - headerSize;
    if (type == "ftyp" && payloadSize >= 4 && payloadSize <= 4096) {
      std::string ftyp;
      if (ReadFileAt(path, position + headerSize, payloadSize, ftyp) &&
          ftyp.size() >= 4) {
        if (HeifBrandIsStillImage(std::string_view(ftyp).substr(0, 4))) {
          brandRecognized = true;
        }
        for (std::size_t index = 8; index + 4 <= ftyp.size(); index += 4) {
          if (HeifBrandIsStillImage(
                  std::string_view(ftyp).substr(index, 4))) {
            brandRecognized = true;
          }
        }
      }
    } else if (type == "meta" && !hasMeta && payloadSize >= 4 &&
               payloadSize <= 16u * 1024u * 1024u) {
      if (ReadFileAt(path, position + headerSize, payloadSize, metaPayload)) {
        hasMeta = true;
      }
    } else if (type == "uuid" && payloadSize >= 16 &&
               payloadSize <= 8u * 1024u * 1024u + 16) {
      std::string uuidBox;
      if (ReadFileAt(path, position + headerSize, payloadSize, uuidBox) &&
          uuidBox.size() >= 16) {
        static const unsigned char kXmpUuid[16] = {
            0xBE, 0x7A, 0xCF, 0xCB, 0x97, 0xA9, 0x42, 0xE8,
            0x9C, 0x71, 0x99, 0x94, 0x91, 0xE3, 0xAF, 0xAC};
        if (std::memcmp(uuidBox.data(), kXmpUuid, 16) == 0) {
          xmpPackets.push_back(uuidBox.substr(16));
        }
      }
    }
    position += size;
  }
  if (!brandRecognized) {
    return;
  }
  HeifMeta meta;
  if (hasMeta) {
    ParseHeifMeta(metaPayload, meta);
  }
  // Dimensions: primary item's ispe first, then the first ispe property.
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  const std::uint32_t primaryId =
      meta.primaryItems.empty() ? 0 : meta.primaryItems.front();
  bool haveDimensions = false;
  if (primaryId != 0) {
    for (const HeifAssociation& association : meta.associations) {
      if (association.itemId != primaryId) {
        continue;
      }
      for (const std::uint32_t propertyIndex :
           association.propertyIndices) {
        if (propertyIndex == 0 ||
            propertyIndex > meta.properties.size()) {
          continue;
        }
        const HeifProperty& property =
            meta.properties[propertyIndex - 1];
        if (property.type == "ispe" && property.width > 0 &&
            property.height > 0) {
          width = property.width;
          height = property.height;
          haveDimensions = true;
          break;
        }
      }
      if (haveDimensions) {
        break;
      }
    }
  }
  if (!haveDimensions) {
    for (const HeifProperty& property : meta.properties) {
      if (property.type == "ispe" && property.width > 0 &&
          property.height > 0) {
        width = property.width;
        height = property.height;
        haveDimensions = true;
        break;
      }
    }
  }
  // EXIF first, then XMP, matching the precedence used for JPEG/PNG/WebP
  // (XMP fills or overrides fields that EXIF also carries).
  const HeifItem* chosenExif = nullptr;
  if (primaryId != 0) {
    for (const HeifReference& reference : meta.references) {
      if (reference.type != "cdsc") {
        continue;
      }
      if (std::find(reference.to.begin(), reference.to.end(), primaryId) ==
          reference.to.end()) {
        continue;
      }
      for (const HeifItem& item : meta.items) {
        if (item.id == reference.from && item.type == "Exif") {
          chosenExif = &item;
          break;
        }
      }
      if (chosenExif != nullptr) {
        break;
      }
    }
  }
  if (chosenExif == nullptr) {
    for (const HeifItem& item : meta.items) {
      if (item.type == "Exif") {
        chosenExif = &item;
        break;
      }
    }
  }
  if (chosenExif != nullptr) {
    std::string exifItem;
    std::string tiff;
    if (ReadHeifItemData(path, meta, chosenExif->id, 8u * 1024u * 1024u,
                         exifItem) &&
        ExtractHeifExifTiff(exifItem, tiff)) {
      ExifInfo exif;
      if (ParseExifTiff(tiff, exif)) {
        ApplyExifInfo(exif, out);
      }
    }
  }
  for (const std::string& packet : xmpPackets) {
    ApplyXmpPacket(packet, out);
  }
  for (const HeifItem& item : meta.items) {
    if (item.type != "mime") {
      continue;
    }
    if (item.contentType != "application/rdf+xml" &&
        item.contentType != "application/xmp+xml") {
      continue;
    }
    std::string data;
    if (ReadHeifItemData(path, meta, item.id, 8u * 1024u * 1024u, data)) {
      ApplyXmpPacket(data, out);
    }
  }
  if (haveDimensions) {
    // ispe is authoritative for the container's display dimensions; EXIF
    // pixel dimensions remain a fallback when no ispe property is present.
    out.width = static_cast<int>(width);
    out.height = static_cast<int>(height);
  }
}

// ---------------------------------------------------------------------------
// Offline GPS reverse lookup (META-006 optional): small curated city table.
// ---------------------------------------------------------------------------

struct GpsPlace {
  const char* city;
  const char* region;
  const char* country;
  double latitude;
  double longitude;
};

// A deliberately small, offline subset of major cities. It is not a
// gazetteer: the nearest entry within kGpsMatchRadiusKm wins, otherwise all
// lookup fields stay empty. Names are English and no network access is used.
constexpr GpsPlace kGpsPlaces[] = {
    // China
    {"Beijing", "Beijing", "China", 39.9042, 116.4074},
    {"Shanghai", "Shanghai", "China", 31.2304, 121.4737},
    {"Tianjin", "Tianjin", "China", 39.3434, 117.3616},
    {"Chongqing", "Chongqing", "China", 29.4316, 106.9123},
    {"Guangzhou", "Guangdong", "China", 23.1291, 113.2644},
    {"Shenzhen", "Guangdong", "China", 22.5431, 114.0579},
    {"Hangzhou", "Zhejiang", "China", 30.2741, 120.1551},
    {"Nanjing", "Jiangsu", "China", 32.0603, 118.7969},
    {"Wuhan", "Hubei", "China", 30.5928, 114.3055},
    {"Chengdu", "Sichuan", "China", 30.5728, 104.0668},
    {"Xi'an", "Shaanxi", "China", 34.3416, 108.9398},
    {"Suzhou", "Jiangsu", "China", 31.2989, 120.5853},
    {"Zhengzhou", "Henan", "China", 34.7466, 113.6254},
    {"Changsha", "Hunan", "China", 28.2282, 112.9388},
    {"Shenyang", "Liaoning", "China", 41.8057, 123.4315},
    {"Qingdao", "Shandong", "China", 36.0671, 120.3826},
    {"Dalian", "Liaoning", "China", 38.9140, 121.6147},
    {"Xiamen", "Fujian", "China", 24.4798, 118.0894},
    {"Fuzhou", "Fujian", "China", 26.0745, 119.2965},
    {"Jinan", "Shandong", "China", 36.6512, 117.1201},
    {"Harbin", "Heilongjiang", "China", 45.8038, 126.5349},
    {"Changchun", "Jilin", "China", 43.8171, 125.3235},
    {"Kunming", "Yunnan", "China", 24.8801, 102.8329},
    {"Guiyang", "Guizhou", "China", 26.6470, 106.6302},
    {"Nanning", "Guangxi", "China", 22.8170, 108.3665},
    {"Haikou", "Hainan", "China", 20.0440, 110.1999},
    {"Sanya", "Hainan", "China", 18.2528, 109.5119},
    {"Lanzhou", "Gansu", "China", 36.0611, 103.8343},
    {"Xining", "Qinghai", "China", 36.6171, 101.7782},
    {"Yinchuan", "Ningxia", "China", 38.4872, 106.2309},
    {"Urumqi", "Xinjiang", "China", 43.8256, 87.6168},
    {"Lhasa", "Tibet", "China", 29.6520, 91.1721},
    {"Hohhot", "Inner Mongolia", "China", 40.8424, 111.7490},
    {"Shijiazhuang", "Hebei", "China", 38.0428, 114.5149},
    {"Taiyuan", "Shanxi", "China", 37.8706, 112.5489},
    {"Hefei", "Anhui", "China", 31.8206, 117.2272},
    {"Nanchang", "Jiangxi", "China", 28.6820, 115.8579},
    {"Ningbo", "Zhejiang", "China", 29.8683, 121.5440},
    {"Wenzhou", "Zhejiang", "China", 27.9938, 120.6994},
    {"Wuxi", "Jiangsu", "China", 31.4912, 120.3119},
    {"Changzhou", "Jiangsu", "China", 31.8107, 119.9741},
    {"Dongguan", "Guangdong", "China", 23.0207, 113.7518},
    {"Foshan", "Guangdong", "China", 23.0215, 113.1214},
    {"Zhuhai", "Guangdong", "China", 22.2707, 113.5767},
    {"Hong Kong", "Hong Kong", "China", 22.3193, 114.1694},
    {"Macau", "Macau", "China", 22.1987, 113.5439},
    {"Taipei", "Taiwan", "China", 25.0330, 121.5654},
    {"Kaohsiung", "Taiwan", "China", 22.6273, 120.3014},
    {"Taichung", "Taiwan", "China", 24.1477, 120.6736},
    // Asia
    {"Tokyo", "Tokyo", "Japan", 35.6762, 139.6503},
    {"Osaka", "Osaka", "Japan", 34.6937, 135.5023},
    {"Kyoto", "Kyoto", "Japan", 35.0116, 135.7681},
    {"Sapporo", "Hokkaido", "Japan", 43.0618, 141.3545},
    {"Fukuoka", "Fukuoka", "Japan", 33.5904, 130.4017},
    {"Seoul", "Seoul", "South Korea", 37.5665, 126.9780},
    {"Busan", "Busan", "South Korea", 35.1796, 129.0756},
    {"Pyongyang", "Pyongyang", "North Korea", 39.0392, 125.7625},
    {"Ulaanbaatar", "Ulaanbaatar", "Mongolia", 47.8864, 106.9057},
    {"Singapore", "Singapore", "Singapore", 1.3521, 103.8198},
    {"Kuala Lumpur", "Kuala Lumpur", "Malaysia", 3.1390, 101.6869},
    {"Bangkok", "Bangkok", "Thailand", 13.7563, 100.5018},
    {"Chiang Mai", "Chiang Mai", "Thailand", 18.7883, 98.9853},
    {"Phnom Penh", "Phnom Penh", "Cambodia", 11.5564, 104.9282},
    {"Vientiane", "Vientiane", "Laos", 17.9757, 102.6331},
    {"Hanoi", "Hanoi", "Vietnam", 21.0278, 105.8342},
    {"Ho Chi Minh City", "Ho Chi Minh City", "Vietnam", 10.8231, 106.6297},
    {"Da Nang", "Da Nang", "Vietnam", 16.0544, 108.2022},
    {"Manila", "Metro Manila", "Philippines", 14.5995, 120.9842},
    {"Cebu", "Cebu", "Philippines", 10.3157, 123.8854},
    {"Jakarta", "Jakarta", "Indonesia", -6.2088, 106.8456},
    {"Surabaya", "East Java", "Indonesia", -7.2575, 112.7521},
    {"Bandung", "West Java", "Indonesia", -6.9175, 107.6191},
    {"Denpasar", "Bali", "Indonesia", -8.6705, 115.2126},
    {"Yangon", "Yangon", "Myanmar", 16.8409, 96.1735},
    {"Dhaka", "Dhaka", "Bangladesh", 23.8103, 90.4125},
    {"Kolkata", "West Bengal", "India", 22.5726, 88.3639},
    {"New Delhi", "Delhi", "India", 28.6139, 77.2090},
    {"Mumbai", "Maharashtra", "India", 19.0760, 72.8777},
    {"Bengaluru", "Karnataka", "India", 12.9716, 77.5946},
    {"Chennai", "Tamil Nadu", "India", 13.0827, 80.2707},
    {"Hyderabad", "Telangana", "India", 17.3850, 78.4867},
    {"Karachi", "Sindh", "Pakistan", 24.8607, 67.0011},
    {"Lahore", "Punjab", "Pakistan", 31.5204, 74.3587},
    {"Islamabad", "Islamabad", "Pakistan", 33.6844, 73.0479},
    {"Colombo", "Western", "Sri Lanka", 6.9271, 79.8612},
    {"Kathmandu", "Bagmati", "Nepal", 27.7172, 85.3240},
    {"Dubai", "Dubai", "United Arab Emirates", 25.2048, 55.2708},
    {"Abu Dhabi", "Abu Dhabi", "United Arab Emirates", 24.4539, 54.3773},
    {"Doha", "Doha", "Qatar", 25.2854, 51.5310},
    {"Riyadh", "Riyadh", "Saudi Arabia", 24.7136, 46.6753},
    {"Jeddah", "Makkah", "Saudi Arabia", 21.4858, 39.1925},
    {"Tehran", "Tehran", "Iran", 35.6892, 51.3890},
    {"Baghdad", "Baghdad", "Iraq", 33.3152, 44.3661},
    {"Tel Aviv", "Tel Aviv", "Israel", 32.0853, 34.7818},
    {"Jerusalem", "Jerusalem", "Israel", 31.7683, 35.2137},
    {"Istanbul", "Istanbul", "Turkey", 41.0082, 28.9784},
    {"Ankara", "Ankara", "Turkey", 39.9334, 32.8597},
    {"Almaty", "Almaty", "Kazakhstan", 43.2220, 76.8512},
    {"Tashkent", "Tashkent", "Uzbekistan", 41.2995, 69.2401},
    {"Baku", "Baku", "Azerbaijan", 40.4093, 49.8671},
    {"Tbilisi", "Tbilisi", "Georgia", 41.7151, 44.8271},
    {"Yerevan", "Yerevan", "Armenia", 40.1792, 44.4991},
    // Europe
    {"London", "England", "United Kingdom", 51.5074, -0.1278},
    {"Manchester", "England", "United Kingdom", 53.4808, -2.2426},
    {"Birmingham", "England", "United Kingdom", 52.4862, -1.8904},
    {"Edinburgh", "Scotland", "United Kingdom", 55.9533, -3.1883},
    {"Dublin", "Leinster", "Ireland", 53.3498, -6.2603},
    {"Paris", "Ile-de-France", "France", 48.8566, 2.3522},
    {"Lyon", "Auvergne-Rhone-Alpes", "France", 45.7640, 4.8357},
    {"Marseille", "Provence-Alpes-Cote d'Azur", "France", 43.2965, 5.3698},
    {"Madrid", "Community of Madrid", "Spain", 40.4168, -3.7038},
    {"Barcelona", "Catalonia", "Spain", 41.3874, 2.1686},
    {"Lisbon", "Lisbon", "Portugal", 38.7223, -9.1393},
    {"Porto", "Porto", "Portugal", 41.1579, -8.6291},
    {"Rome", "Lazio", "Italy", 41.9028, 12.4964},
    {"Milan", "Lombardy", "Italy", 45.4642, 9.1900},
    {"Naples", "Campania", "Italy", 40.8518, 14.2681},
    {"Berlin", "Berlin", "Germany", 52.5200, 13.4050},
    {"Munich", "Bavaria", "Germany", 48.1351, 11.5820},
    {"Hamburg", "Hamburg", "Germany", 53.5511, 9.9937},
    {"Frankfurt", "Hesse", "Germany", 50.1109, 8.6821},
    {"Cologne", "North Rhine-Westphalia", "Germany", 50.9375, 6.9603},
    {"Amsterdam", "North Holland", "Netherlands", 52.3676, 4.9041},
    {"Rotterdam", "South Holland", "Netherlands", 51.9244, 4.4777},
    {"Brussels", "Brussels", "Belgium", 50.8503, 4.3517},
    {"Zurich", "Zurich", "Switzerland", 47.3769, 8.5417},
    {"Geneva", "Geneva", "Switzerland", 46.2044, 6.1432},
    {"Vienna", "Vienna", "Austria", 48.2082, 16.3738},
    {"Prague", "Prague", "Czechia", 50.0755, 14.4378},
    {"Warsaw", "Masovia", "Poland", 52.2297, 21.0122},
    {"Krakow", "Lesser Poland", "Poland", 50.0647, 19.9450},
    {"Budapest", "Budapest", "Hungary", 47.4979, 19.0402},
    {"Bucharest", "Bucharest", "Romania", 44.4268, 26.1025},
    {"Sofia", "Sofia", "Bulgaria", 42.6977, 23.3219},
    {"Athens", "Attica", "Greece", 37.9838, 23.7275},
    {"Thessaloniki", "Central Macedonia", "Greece", 40.6401, 22.9444},
    {"Stockholm", "Stockholm", "Sweden", 59.3293, 18.0686},
    {"Oslo", "Oslo", "Norway", 59.9139, 10.7522},
    {"Copenhagen", "Capital Region", "Denmark", 55.6761, 12.5683},
    {"Helsinki", "Uusimaa", "Finland", 60.1699, 24.9384},
    {"Reykjavik", "Capital Region", "Iceland", 64.1466, -21.9426},
    {"Moscow", "Moscow", "Russia", 55.7558, 37.6173},
    {"Saint Petersburg", "Saint Petersburg", "Russia", 59.9311, 30.3609},
    {"Kyiv", "Kyiv", "Ukraine", 50.4501, 30.5234},
    {"Minsk", "Minsk", "Belarus", 53.9006, 27.5590},
    {"Riga", "Riga", "Latvia", 56.9496, 24.1052},
    {"Vilnius", "Vilnius", "Lithuania", 54.6872, 25.2797},
    {"Tallinn", "Harju", "Estonia", 59.4370, 24.7536},
    {"Belgrade", "Belgrade", "Serbia", 44.7866, 20.4489},
    {"Zagreb", "Zagreb", "Croatia", 45.8150, 15.9819},
    {"Ljubljana", "Ljubljana", "Slovenia", 46.0569, 14.5058},
    {"Sarajevo", "Sarajevo", "Bosnia and Herzegovina", 43.8563, 18.4131},
    {"Skopje", "Skopje", "North Macedonia", 41.9981, 21.4254},
    {"Tirana", "Tirana", "Albania", 41.3275, 19.8187},
    // North America
    {"New York", "New York", "United States", 40.7128, -74.0060},
    {"Los Angeles", "California", "United States", 34.0522, -118.2437},
    {"Chicago", "Illinois", "United States", 41.8781, -87.6298},
    {"Houston", "Texas", "United States", 29.7604, -95.3698},
    {"Phoenix", "Arizona", "United States", 33.4484, -112.0740},
    {"Philadelphia", "Pennsylvania", "United States", 39.9526, -75.1652},
    {"San Antonio", "Texas", "United States", 29.4241, -98.4936},
    {"San Diego", "California", "United States", 32.7157, -117.1611},
    {"Dallas", "Texas", "United States", 32.7767, -96.7970},
    {"San Jose", "California", "United States", 37.3382, -121.8863},
    {"Austin", "Texas", "United States", 30.2672, -97.7431},
    {"San Francisco", "California", "United States", 37.7749, -122.4194},
    {"Seattle", "Washington", "United States", 47.6062, -122.3321},
    {"Denver", "Colorado", "United States", 39.7392, -104.9903},
    {"Boston", "Massachusetts", "United States", 42.3601, -71.0589},
    {"Washington", "District of Columbia", "United States", 38.9072, -77.0369},
    {"Miami", "Florida", "United States", 25.7617, -80.1918},
    {"Atlanta", "Georgia", "United States", 33.7490, -84.3880},
    {"Detroit", "Michigan", "United States", 42.3314, -83.0458},
    {"Minneapolis", "Minnesota", "United States", 44.9778, -93.2650},
    {"Portland", "Oregon", "United States", 45.5152, -122.6784},
    {"Las Vegas", "Nevada", "United States", 36.1699, -115.1398},
    {"Salt Lake City", "Utah", "United States", 40.7608, -111.8910},
    {"Honolulu", "Hawaii", "United States", 21.3069, -157.8583},
    {"Anchorage", "Alaska", "United States", 61.2181, -149.9003},
    {"Toronto", "Ontario", "Canada", 43.6532, -79.3832},
    {"Montreal", "Quebec", "Canada", 45.5017, -73.5673},
    {"Vancouver", "British Columbia", "Canada", 49.2827, -123.1207},
    {"Calgary", "Alberta", "Canada", 51.0447, -114.0719},
    {"Ottawa", "Ontario", "Canada", 45.4215, -75.6972},
    {"Edmonton", "Alberta", "Canada", 53.5461, -113.4938},
    {"Winnipeg", "Manitoba", "Canada", 49.8951, -97.1384},
    {"Quebec City", "Quebec", "Canada", 46.8139, -71.2080},
    {"Mexico City", "Mexico City", "Mexico", 19.4326, -99.1332},
    {"Guadalajara", "Jalisco", "Mexico", 20.6597, -103.3496},
    {"Monterrey", "Nuevo Leon", "Mexico", 25.6866, -100.3161},
    {"Tijuana", "Baja California", "Mexico", 32.5149, -117.0382},
    {"Havana", "Havana", "Cuba", 23.1136, -82.3666},
    {"Santo Domingo", "Distrito Nacional", "Dominican Republic", 18.4861,
     -69.9312},
    {"San Juan", "Puerto Rico", "United States", 18.4655, -66.1057},
    {"Guatemala City", "Guatemala", "Guatemala", 14.6349, -90.5069},
    {"Panama City", "Panama", "Panama", 8.9824, -79.5199},
    {"San Jose", "San Jose", "Costa Rica", 9.9281, -84.0907},
    // South America
    {"Sao Paulo", "Sao Paulo", "Brazil", -23.5505, -46.6333},
    {"Rio de Janeiro", "Rio de Janeiro", "Brazil", -22.9068, -43.1729},
    {"Brasilia", "Federal District", "Brazil", -15.7939, -47.8828},
    {"Belo Horizonte", "Minas Gerais", "Brazil", -19.9167, -43.9345},
    {"Porto Alegre", "Rio Grande do Sul", "Brazil", -30.0346, -51.2177},
    {"Salvador", "Bahia", "Brazil", -12.9777, -38.5016},
    {"Recife", "Pernambuco", "Brazil", -8.0476, -34.8770},
    {"Fortaleza", "Ceara", "Brazil", -3.7319, -38.5267},
    {"Manaus", "Amazonas", "Brazil", -3.1190, -60.0217},
    {"Buenos Aires", "Buenos Aires", "Argentina", -34.6037, -58.3816},
    {"Cordoba", "Cordoba", "Argentina", -31.4201, -64.1888},
    {"Rosario", "Santa Fe", "Argentina", -32.9442, -60.6505},
    {"Santiago", "Santiago Metropolitan", "Chile", -33.4489, -70.6693},
    {"Valparaiso", "Valparaiso", "Chile", -33.0472, -71.6127},
    {"Lima", "Lima", "Peru", -12.0464, -77.0428},
    {"Quito", "Pichincha", "Ecuador", -0.1807, -78.4678},
    {"Guayaquil", "Guayas", "Ecuador", -2.1709, -79.9224},
    {"Bogota", "Bogota", "Colombia", 4.7110, -74.0721},
    {"Medellin", "Antioquia", "Colombia", 6.2442, -75.5812},
    {"Cali", "Valle del Cauca", "Colombia", 3.4516, -76.5320},
    {"Caracas", "Caracas", "Venezuela", 10.4806, -66.9036},
    {"Montevideo", "Montevideo", "Uruguay", -34.9011, -56.1645},
    {"Asuncion", "Asuncion", "Paraguay", -25.2637, -57.5759},
    {"La Paz", "La Paz", "Bolivia", -16.4897, -68.1193},
    {"Santa Cruz", "Santa Cruz", "Bolivia", -17.7833, -63.1821},
    // Africa
    {"Cairo", "Cairo", "Egypt", 30.0444, 31.2357},
    {"Alexandria", "Alexandria", "Egypt", 31.2001, 29.9187},
    {"Casablanca", "Casablanca-Settat", "Morocco", 33.5731, -7.5898},
    {"Rabat", "Rabat-Sale-Kenitra", "Morocco", 34.0209, -6.8416},
    {"Marrakesh", "Marrakesh-Safi", "Morocco", 31.6295, -7.9811},
    {"Algiers", "Algiers", "Algeria", 36.7538, 3.0588},
    {"Tunis", "Tunis", "Tunisia", 36.8065, 10.1815},
    {"Tripoli", "Tripoli", "Libya", 32.8872, 13.1913},
    {"Lagos", "Lagos", "Nigeria", 6.5244, 3.3792},
    {"Abuja", "Federal Capital Territory", "Nigeria", 9.0765, 7.3986},
    {"Accra", "Greater Accra", "Ghana", 5.6037, -0.1870},
    {"Abidjan", "Abidjan", "Cote d'Ivoire", 5.3600, -4.0083},
    {"Dakar", "Dakar", "Senegal", 14.7167, -17.4677},
    {"Nairobi", "Nairobi", "Kenya", -1.2921, 36.8219},
    {"Mombasa", "Mombasa", "Kenya", -4.0435, 39.6682},
    {"Addis Ababa", "Addis Ababa", "Ethiopia", 8.9806, 38.7578},
    {"Kampala", "Central", "Uganda", 0.3476, 32.5825},
    {"Kigali", "Kigali", "Rwanda", -1.9441, 30.0619},
    {"Dar es Salaam", "Dar es Salaam", "Tanzania", -6.7924, 39.2083},
    {"Kinshasa", "Kinshasa", "Democratic Republic of the Congo", -4.4419,
     15.2663},
    {"Luanda", "Luanda", "Angola", -8.8390, 13.2894},
    {"Johannesburg", "Gauteng", "South Africa", -26.2041, 28.0473},
    {"Cape Town", "Western Cape", "South Africa", -33.9249, 18.4241},
    {"Durban", "KwaZulu-Natal", "South Africa", -29.8587, 31.0218},
    {"Pretoria", "Gauteng", "South Africa", -25.7479, 28.2293},
    {"Harare", "Harare", "Zimbabwe", -17.8252, 31.0335},
    {"Lusaka", "Lusaka", "Zambia", -15.3875, 28.3228},
    {"Maputo", "Maputo", "Mozambique", -25.9692, 32.5732},
    {"Antananarivo", "Analamanga", "Madagascar", -18.8792, 47.5079},
    {"Khartoum", "Khartoum", "Sudan", 15.5007, 32.5599},
    {"Port Louis", "Port Louis", "Mauritius", -20.1609, 57.5012},
    // Oceania
    {"Sydney", "New South Wales", "Australia", -33.8688, 151.2093},
    {"Melbourne", "Victoria", "Australia", -37.8136, 144.9631},
    {"Brisbane", "Queensland", "Australia", -27.4698, 153.0251},
    {"Perth", "Western Australia", "Australia", -31.9505, 115.8605},
    {"Adelaide", "South Australia", "Australia", -34.9285, 138.6007},
    {"Canberra", "Australian Capital Territory", "Australia", -35.2809,
     149.1300},
    {"Hobart", "Tasmania", "Australia", -42.8821, 147.3272},
    {"Darwin", "Northern Territory", "Australia", -12.4634, 130.8456},
    {"Gold Coast", "Queensland", "Australia", -28.0167, 153.4000},
    {"Auckland", "Auckland", "New Zealand", -36.8485, 174.7633},
    {"Wellington", "Wellington", "New Zealand", -41.2865, 174.7762},
    {"Christchurch", "Canterbury", "New Zealand", -43.5321, 172.6362},
    {"Suva", "Central", "Fiji", -18.1416, 178.4419},
    {"Port Moresby", "National Capital District", "Papua New Guinea", -9.4438,
     147.1803},
};

constexpr double kGpsMatchRadiusKm = 250.0;

double DegreesToRadians(double degrees) {
  return degrees * 3.14159265358979323846 / 180.0;
}

double HaversineKm(double latitude1, double longitude1, double latitude2,
                   double longitude2) {
  const double deltaLatitude = DegreesToRadians(latitude2 - latitude1);
  const double deltaLongitude = DegreesToRadians(longitude2 - longitude1);
  const double a =
      std::sin(deltaLatitude / 2.0) * std::sin(deltaLatitude / 2.0) +
      std::cos(DegreesToRadians(latitude1)) *
          std::cos(DegreesToRadians(latitude2)) *
          std::sin(deltaLongitude / 2.0) * std::sin(deltaLongitude / 2.0);
  const double c = 2.0 * std::atan2(std::sqrt(a),
                                    std::sqrt(std::max(0.0, 1.0 - a)));
  return 6371.0 * c;
}

void ReverseGeocodeGps(MetadataInfo& out) {
  if (!out.has_gps ||
      !ValidGpsCoordinate(out.gps_latitude, out.gps_longitude)) {
    return;
  }
  const GpsPlace* bestPlace = nullptr;
  double bestDistance = 1e18;
  for (const GpsPlace& place : kGpsPlaces) {
    const double distance =
        HaversineKm(out.gps_latitude, out.gps_longitude, place.latitude,
                    place.longitude);
    if (distance < bestDistance) {
      bestDistance = distance;
      bestPlace = &place;
    }
  }
  if (bestPlace != nullptr && bestDistance <= kGpsMatchRadiusKm) {
    out.gps_city = bestPlace->city;
    out.gps_region = bestPlace->region;
    out.gps_country = bestPlace->country;
  }
}

// Clamps every text field to 64 KiB of UTF-8 without splitting a multi-byte
// sequence, and drops trailing NULs. This bounds memory and downstream rename
// buffers even when a source file carries an oversized metadata value.
void ClampUtf8String(std::string& value, std::size_t maxBytes) {
  while (!value.empty() && value.back() == '\0') {
    value.pop_back();
  }
  if (value.size() <= maxBytes) {
    return;
  }
  std::size_t length = maxBytes;
  while (length > 0 &&
         (static_cast<unsigned char>(value[length]) & 0xC0) == 0x80) {
    --length;
  }
  value.resize(length);
}

void ClampMetadataStrings(MetadataInfo& out) {
  constexpr std::size_t kMaxTextBytes = 64u * 1024u;
  std::string* fields[] = {
      &out.title,       &out.author,      &out.subject,
      &out.description, &out.keywords,    &out.copyright,
      &out.created,     &out.modified,    &out.taken,
      &out.make,        &out.model,       &out.artist,
      &out.album,       &out.track,       &out.year,
      &out.codec,       &out.font_family, &out.font_subfamily,
      &out.font_full_name, &out.gps,      &out.gps_city,
      &out.gps_region,  &out.gps_country, &out.category,
      &out.application, &out.app_version, &out.company,
      &out.manager,     &out.last_modified_by};
  for (std::string* field : fields) {
    ClampUtf8String(*field, kMaxTextBytes);
  }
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
               extension == ".gif" || extension == ".webp") {
#ifdef _WIN32
      ReadImageMetadata(source, out);
#endif
      ReadImageExifMetadata(source, extension, out);
      ReadImageTextMetadata(source, extension, out);
      if (out.subject.empty() && !out.description.empty()) {
        out.subject = out.description;
      } else if (out.description.empty() && !out.subject.empty()) {
        out.description = out.subject;
      }
    } else if (extension == ".heic" || extension == ".heif" ||
               extension == ".avif" || extension == ".avifs") {
#ifdef _WIN32
      ReadImageMetadata(source, out);
#endif
      ReadHeifMetadata(source, out);
      if (out.subject.empty() && !out.description.empty()) {
        out.subject = out.description;
      } else if (out.description.empty() && !out.subject.empty()) {
        out.description = out.subject;
      }
    } else if (extension == ".mp3") {
      ReadId3Metadata(source, out);
      ReadMp3DurationMetadata(source, out);
    } else if (extension == ".flac") {
      ReadFlacMetadata(source, out);
    } else if (extension == ".ogg" || extension == ".oga" ||
               extension == ".opus") {
      ReadOggMetadata(source, out);
    } else if (extension == ".mp4" || extension == ".m4v" ||
               extension == ".mov" || extension == ".m4a") {
      ReadMp4Metadata(source, out);
    } else if (extension == ".mkv" || extension == ".webm") {
      ReadMatroskaMetadata(source, out);
    } else if (extension == ".ttf" || extension == ".otf" ||
               extension == ".ttc" || extension == ".otc") {
      ReadFontMetadata(source, out);
    }
    if (out.encrypted) {
      // Encrypted/password-protected sources: report the condition and leave
      // every metadata field (including filesystem date fallbacks) empty.
      const bool encrypted = out.encrypted;
      out = MetadataInfo{};
      out.encrypted = encrypted;
      return true;
    }
    FillFileTimes(source, out);
    if (out.has_gps) {
      ReverseGeocodeGps(out);
    }
    ClampMetadataStrings(out);
    return true;
  } catch (...) {
    out = MetadataInfo{};
    return false;
  }
}

}  // namespace rh
