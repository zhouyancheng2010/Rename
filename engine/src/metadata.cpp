#include "renamehub/metadata.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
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

}  // namespace

bool ReadMetadata(const FsPath& source, MetadataInfo& out) {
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
  }
  FillFileTimes(source, out);
  return true;
}

}  // namespace rh
