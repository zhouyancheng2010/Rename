#include "renamehub/rules.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "renamehub/filesystem.hpp"
#include "renamehub/metadata.hpp"

namespace rh {
namespace {

constexpr const char* kDefaultStripPattern = "^[0-9]+[-_ ]+";
constexpr const char* kDefaultStripSuffixPattern = "[-_ ][0-9]+$";
constexpr const char* kDefaultDateFormat = "yyyyMMdd";
constexpr std::size_t kMaxRules = 64;
constexpr std::size_t kMaxPatternLength = 1024;
constexpr std::size_t kMaxTextLength = 512;
constexpr std::size_t kMaxTemplateLength = 512;
constexpr std::size_t kMaxDateFormatLength = 64;
constexpr std::size_t kMaxNameListLength = 4 * 1024 * 1024;
constexpr int kMaxNumberStart = 999999;
constexpr int kMaxNumberStep = 10000;
constexpr int kMaxNumberPadding = 12;
constexpr std::size_t kMaxSeedLength = 64;
constexpr int kMaxRandomLength = 64;
constexpr std::size_t kMaxDelimiterLength = 32;
constexpr std::size_t kMaxRegexFilterPatterns = 64;
constexpr std::size_t kMaxRegexFilterLength = 1024;
constexpr int kMaxSplitFieldIndex = 999;

std::atomic<std::uint64_t> g_rule_set_generation{0};

struct PinyinEntry {
  std::uint32_t code;
  const char* value;
};

#include "pinyin_data.inc"

const char* LookupPinyin(std::uint32_t code) {
  std::size_t left = 0;
  std::size_t right = kPinyinTableSize;
  while (left < right) {
    const std::size_t middle = left + (right - left) / 2;
    if (kPinyinTable[middle].code == code) {
      return kPinyinTable[middle].value;
    }
    if (kPinyinTable[middle].code < code) {
      left = middle + 1;
    } else {
      right = middle;
    }
  }
  return nullptr;
}

std::vector<std::uint32_t> DecodeUtf8Codes(const std::string& text,
                                           std::vector<std::string>& raw) {
  std::vector<std::uint32_t> codes;
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    std::uint32_t value = lead;
    std::size_t length = 1;
    if ((lead & 0xE0) == 0xC0) {
      value = lead & 0x1F;
      length = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      value = lead & 0x0F;
      length = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      value = lead & 0x07;
      length = 4;
    }
    if (index + length > text.size()) {
      length = 1;
      value = lead;
    } else {
      for (std::size_t offset = 1; offset < length; ++offset) {
        const unsigned char continuation =
            static_cast<unsigned char>(text[index + offset]);
        if ((continuation & 0xC0) != 0x80) {
          length = 1;
          value = lead;
          break;
        }
        value = (value << 6) | (continuation & 0x3F);
      }
    }
    codes.push_back(value);
    raw.push_back(text.substr(index, length));
    index += length;
  }
  return codes;
}

std::string ConvertPinyin(const std::string& input, const std::string& mode) {
  std::vector<std::string> raw;
  const std::vector<std::uint32_t> codes = DecodeUtf8Codes(input, raw);
  std::string output;
  output.reserve(input.size() * 3);
  for (std::size_t index = 0; index < codes.size(); ++index) {
    const char* pinyin = LookupPinyin(codes[index]);
    if (pinyin == nullptr) {
      output += raw[index];
      continue;
    }
    if (mode == "initials") {
      output.push_back(pinyin[0]);
    } else {
      output += pinyin;
    }
  }
  return output;
}

bool ValidateRegex(const std::string& pattern, std::string& message) {
  try {
    const std::regex compiled(pattern, std::regex::ECMAScript);
    (void)compiled;
    return true;
  } catch (const std::regex_error& error) {
    message = std::string("invalid regular expression: ") + error.what();
    return false;
  }
}

bool ReadStringField(const nlohmann::json& item, const char* key,
                     std::string& out, bool required, std::size_t max_length,
                     std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    if (required) {
      message = std::string("missing required field: ") + key;
      return false;
    }
    return true;
  }
  if (!item[key].is_string()) {
    message = std::string(key) + " must be a string";
    return false;
  }
  const std::string value = item[key].get<std::string>();
  if (required && value.empty()) {
    message = std::string(key) + " must not be empty";
    return false;
  }
  if (value.size() > max_length) {
    message = std::string(key) + " is too long";
    return false;
  }
  out = value;
  return true;
}

bool ReadEnumField(const nlohmann::json& item, const char* key,
                   const std::vector<std::string>& allowed,
                   const std::string& fallback, std::string& out,
                   std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_string()) {
    message = std::string(key) + " must be a string";
    return false;
  }
  const std::string value = item[key].get<std::string>();
  if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) {
    message = std::string(key) + " has unsupported value: " + value;
    return false;
  }
  out = value;
  return true;
}

bool ReadIntField(const nlohmann::json& item, const char* key, int minimum,
                  int maximum, int fallback, int& out, std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_number_integer() && !item[key].is_number_unsigned()) {
    message = std::string(key) + " must be an integer";
    return false;
  }
  const long long value = item[key].get<long long>();
  if (value < minimum || value > maximum) {
    message = std::string(key) + " is out of range";
    return false;
  }
  out = static_cast<int>(value);
  return true;
}

bool ReadBoolField(const nlohmann::json& item, const char* key, bool fallback,
                   bool& out, std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    out = fallback;
    return true;
  }
  if (!item[key].is_boolean()) {
    message = std::string(key) + " must be a boolean";
    return false;
  }
  out = item[key].get<bool>();
  return true;
}

bool ReadSeedField(const nlohmann::json& item, const char* key, std::string& out,
                   std::string& message) {
  if (!item.contains(key) || item[key].is_null()) {
    return true;
  }
  std::string value;
  if (item[key].is_string()) {
    value = item[key].get<std::string>();
  } else if (item[key].is_number_unsigned()) {
    value = std::to_string(item[key].get<unsigned long long>());
  } else if (item[key].is_number_integer()) {
    value = std::to_string(item[key].get<long long>());
  } else {
    message = std::string(key) + " must be a string or an integer";
    return false;
  }
  if (value.size() > kMaxSeedLength) {
    message = std::string(key) + " is too long";
    return false;
  }
  out = value;
  return true;
}

char LowerAscii(char value) {
  if (value >= 'A' && value <= 'Z') {
    return static_cast<char>(value - 'A' + 'a');
  }
  return value;
}

char UpperAscii(char value) {
  if (value >= 'a' && value <= 'z') {
    return static_cast<char>(value - 'a' + 'A');
  }
  return value;
}

bool IsAsciiAlpha(char value) {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool IsAsciiDigit(char value) { return value >= '0' && value <= '9'; }

bool IsAsciiAlnum(char value) {
  return IsAsciiAlpha(value) || IsAsciiDigit(value);
}

std::string LowerAsciiString(const std::string& input) {
  std::string result = input;
  std::transform(result.begin(), result.end(), result.begin(), LowerAscii);
  return result;
}

std::string ReplaceText(const std::string& input, const std::string& search,
                        const std::string& replacement, bool replace_all,
                        bool case_sensitive) {
  if (search.empty()) {
    return input;
  }
  const std::string haystack =
      case_sensitive ? input : LowerAsciiString(input);
  const std::string needle =
      case_sensitive ? search : LowerAsciiString(search);
  std::string output;
  output.reserve(input.size());
  std::size_t position = 0;
  while (true) {
    const std::size_t found = haystack.find(needle, position);
    if (found == std::string::npos) {
      output.append(input, position, std::string::npos);
      break;
    }
    output.append(input, position, found - position);
    output.append(replacement);
    position = found + needle.size();
    if (!replace_all) {
      output.append(input, position, std::string::npos);
      break;
    }
  }
  return output;
}

std::string ConvertCase(const std::string& input, const std::string& mode) {
  if (mode == "lower") {
    return LowerAsciiString(input);
  }
  if (mode == "upper") {
    std::string result = input;
    std::transform(result.begin(), result.end(), result.begin(), UpperAscii);
    return result;
  }
  if (mode == "capitalize") {
    std::string result = input;
    for (char& value : result) {
      if (IsAsciiAlpha(value)) {
        value = UpperAscii(value);
        break;
      }
      if (IsAsciiAlnum(value)) {
        break;
      }
    }
    return result;
  }
  // title: uppercase the first alphanumeric of every word, lowercase the rest.
  std::string result = input;
  bool new_word = true;
  for (char& value : result) {
    if (IsAsciiAlnum(value)) {
      value = new_word ? UpperAscii(value) : LowerAscii(value);
      new_word = false;
    } else {
      new_word = true;
    }
  }
  return result;
}

bool IsAsciiSpace(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' ||
         value == '\f' || value == '\v';
}

std::string TrimAscii(const std::string& input, const std::string& mode) {
  std::size_t begin = 0;
  std::size_t end = input.size();
  if (mode == "both" || mode == "start") {
    while (begin < end && IsAsciiSpace(input[begin])) {
      ++begin;
    }
  }
  if (mode == "both" || mode == "end") {
    while (end > begin && IsAsciiSpace(input[end - 1])) {
      --end;
    }
  }
  return input.substr(begin, end - begin);
}

std::string FormatNumber(int value, int padding) {
  std::string digits = std::to_string(value);
  if (padding > 0 && digits.size() < static_cast<std::size_t>(padding)) {
    digits.insert(0, static_cast<std::size_t>(padding) - digits.size(), '0');
  }
  return digits;
}

std::string TwoDigits(int value) {
  char buffer[8];
  std::snprintf(buffer, sizeof(buffer), "%02d", value);
  return std::string(buffer);
}

std::string FourDigits(int value) {
  char buffer[12];
  std::snprintf(buffer, sizeof(buffer), "%04d", value);
  return std::string(buffer);
}

std::string FormatDateTime(const std::tm& time, const std::string& format) {
  std::string output;
  output.reserve(format.size() + 8);
  for (std::size_t index = 0; index < format.size();) {
    if (format.compare(index, 4, "yyyy") == 0) {
      output += FourDigits(time.tm_year + 1900);
      index += 4;
    } else if (format.compare(index, 2, "yy") == 0) {
      output += TwoDigits((time.tm_year + 1900) % 100);
      index += 2;
    } else if (format.compare(index, 2, "MM") == 0) {
      output += TwoDigits(time.tm_mon + 1);
      index += 2;
    } else if (format.compare(index, 2, "dd") == 0) {
      output += TwoDigits(time.tm_mday);
      index += 2;
    } else if (format.compare(index, 2, "HH") == 0) {
      output += TwoDigits(time.tm_hour);
      index += 2;
    } else if (format.compare(index, 2, "mm") == 0) {
      output += TwoDigits(time.tm_min);
      index += 2;
    } else if (format.compare(index, 2, "ss") == 0) {
      output += TwoDigits(time.tm_sec);
      index += 2;
    } else {
      output += format[index];
      ++index;
    }
  }
  return output;
}

bool ValidateDateFormat(const std::string& format, std::string& message) {
  if (format.size() > kMaxDateFormatLength) {
    message = "date format is too long";
    return false;
  }
  if (format.find('{') != std::string::npos ||
      format.find('}') != std::string::npos) {
    message = "date format must not contain braces";
    return false;
  }
  return true;
}

std::string FormatMetaDate(const std::string& compact,
                           const std::string& format) {
  if (compact.size() < 8) {
    return compact;
  }
  std::tm time{};
  try {
    time.tm_year = std::stoi(compact.substr(0, 4)) - 1900;
    time.tm_mon = std::stoi(compact.substr(4, 2)) - 1;
    time.tm_mday = std::stoi(compact.substr(6, 2));
    if (compact.size() >= 14) {
      time.tm_hour = std::stoi(compact.substr(8, 2));
      time.tm_min = std::stoi(compact.substr(10, 2));
      time.tm_sec = std::stoi(compact.substr(12, 2));
    }
  } catch (...) {
    return compact;
  }
  return FormatDateTime(time, format.empty() ? "yyyyMMdd" : format);
}

std::string ResolveMetaField(const MetadataInfo& info, const std::string& field,
                             const std::string& format) {
  const auto formatDouble = [](double value, int decimals) {
    if (value <= 0.0) {
      return std::string();
    }
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    std::string output = buffer;
    while (!output.empty() && output.back() == '0') {
      output.pop_back();
    }
    if (!output.empty() && output.back() == '.') {
      output.pop_back();
    }
    return output;
  };
  if (field == "title") return info.title;
  if (field == "author") return info.author;
  if (field == "subject") return info.subject;
  if (field == "make") return info.make;
  if (field == "model") return info.model;
  if (field == "artist") return info.artist;
  if (field == "album") return info.album;
  if (field == "track") return info.track;
  if (field == "year") return info.year;
  if (field == "duration") return formatDouble(info.duration, 2);
  if (field == "codec") return info.codec;
  if (field == "frame_rate") return formatDouble(info.frame_rate, 3);
  if (field == "font_family") return info.font_family;
  if (field == "font_subfamily") return info.font_subfamily;
  if (field == "font_full_name") return info.font_full_name;
  if (field == "gps") return info.gps;
  if (field == "gps_latitude") {
    return info.has_gps ? formatDouble(info.gps_latitude, 6) : std::string();
  }
  if (field == "gps_longitude") {
    return info.has_gps ? formatDouble(info.gps_longitude, 6) : std::string();
  }
  if (field == "created") return FormatMetaDate(info.created, format);
  if (field == "modified") return FormatMetaDate(info.modified, format);
  if (field == "taken") return FormatMetaDate(info.taken, format);
  if (field == "width") {
    return info.width > 0 ? std::to_string(info.width) : std::string();
  }
  if (field == "height") {
    return info.height > 0 ? std::to_string(info.height) : std::string();
  }
  return {};
}

bool GetModifiedLocalTime(const std::filesystem::path& source, std::tm& out) {
  out = std::tm{};
#ifdef _WIN32
  const std::optional<FileIdentity> identity = GetFileIdentity(source);
  if (!identity.has_value()) {
    return false;
  }
  ULARGE_INTEGER value;
  value.QuadPart =
      static_cast<ULONGLONG>(identity->last_write_filetime);
  FILETIME fileTime;
  fileTime.dwLowDateTime = value.LowPart;
  fileTime.dwHighDateTime = value.HighPart;
  FILETIME localTime;
  if (!FileTimeToLocalFileTime(&fileTime, &localTime)) {
    return false;
  }
  SYSTEMTIME systemTime;
  if (!FileTimeToSystemTime(&localTime, &systemTime)) {
    return false;
  }
  out.tm_year = static_cast<int>(systemTime.wYear) - 1900;
  out.tm_mon = static_cast<int>(systemTime.wMonth) - 1;
  out.tm_mday = static_cast<int>(systemTime.wDay);
  out.tm_hour = static_cast<int>(systemTime.wHour);
  out.tm_min = static_cast<int>(systemTime.wMinute);
  out.tm_sec = static_cast<int>(systemTime.wSecond);
  out.tm_isdst = -1;
  return true;
#else
  std::error_code error;
  const auto fileTime = std::filesystem::last_write_time(source, error);
  if (error) {
    return false;
  }
  const auto systemTime =
      std::chrono::time_point_cast<std::chrono::system_clock::duration>(
          fileTime - std::filesystem::file_time_type::clock::now() +
          std::chrono::system_clock::now());
  const std::time_t seconds = std::chrono::system_clock::to_time_t(systemTime);
  std::tm local{};
#ifdef _MSC_VER
  if (localtime_s(&local, &seconds) != 0) {
    return false;
  }
#else
  if (localtime_r(&seconds, &local) == nullptr) {
    return false;
  }
#endif
  out = local;
  return true;
#endif
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  for (std::size_t index = 0; index <= text.size(); ++index) {
    if (index == text.size() || text[index] == '\n') {
      std::string line = text.substr(start, index - start);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      lines.push_back(std::move(line));
      start = index + 1;
    }
  }
  return lines;
}

std::string TrimSpaces(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && IsAsciiSpace(value[begin])) {
    ++begin;
  }
  while (end > begin && IsAsciiSpace(value[end - 1])) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string AlphaNumber(int number) {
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

std::uint64_t SeedState(const std::string& seed, std::size_t item_index) {
  std::uint64_t state =
      0x9e3779b97f4a7c15ULL ^ (static_cast<std::uint64_t>(item_index) + 1) *
                                   0xbf58476d1ce4e5b9ULL;
  if (!seed.empty()) {
    // FNV-1a over the seed, then mix so nearby seeds diverge immediately.
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : seed) {
      hash ^= byte;
      hash *= 1099511628211ULL;
    }
    state ^= hash;
    state += 0x9e3779b97f4a7c15ULL;
    state = (state ^ (state >> 30)) * 0xbf58476d1ce4e5b9ULL;
    state = (state ^ (state >> 27)) * 0x94d049bb133111ebULL;
    state ^= state >> 31;
  }
  return state;
}

std::string RandomToken(std::size_t item_index, int length,
                        const std::string& seed) {
  if (length <= 0) {
    length = 6;
  }
  if (length > kMaxRandomLength) {
    length = kMaxRandomLength;
  }
  static const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  std::uint64_t state = SeedState(seed, item_index);
  std::string token;
  token.reserve(static_cast<std::size_t>(length));
  for (int index = 0; index < length; ++index) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    token.push_back(kAlphabet[state % (sizeof(kAlphabet) - 1)]);
  }
  return token;
}

std::string GenerateUuidV4(const std::string& seed, std::size_t item_index) {
  std::uint64_t state = SeedState(seed, item_index);
  const auto next = [&state]() {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t value = state;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
  };
  unsigned char bytes[16];
  for (int word = 0; word < 2; ++word) {
    const std::uint64_t value = next();
    for (int offset = 0; offset < 8; ++offset) {
      bytes[word * 8 + offset] =
          static_cast<unsigned char>((value >> (offset * 8)) & 0xFF);
    }
  }
  // RFC 4122 version 4 and variant 10xx.
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
  static const char kHex[] = "0123456789abcdef";
  std::string text;
  text.reserve(36);
  for (int index = 0; index < 16; ++index) {
    if (index == 4 || index == 6 || index == 8 || index == 10) {
      text.push_back('-');
    }
    text.push_back(kHex[bytes[index] >> 4]);
    text.push_back(kHex[bytes[index] & 0x0F]);
  }
  return text;
}

std::string CurrentLocalTimeText(const std::string& format) {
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
  return FormatDateTime(local, format.empty() ? "yyyyMMddHHmmss" : format);
}

std::string MapChinese(const std::string& text, bool toSimplified) {
#ifdef _WIN32
  if (text.empty()) {
    return text;
  }
  const DWORD flags =
      toSimplified ? LCMAP_SIMPLIFIED_CHINESE : LCMAP_TRADITIONAL_CHINESE;
  const int wideLength =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                          nullptr, 0);
  if (wideLength <= 0) {
    return text;
  }
  std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      wide.data(), wideLength);
  std::wstring mapped(wide.size() * 2 + 8, L'\0');
  const int mappedLength = LCMapStringEx(
      LOCALE_NAME_INVARIANT, flags, wide.data(), wideLength, mapped.data(),
      static_cast<int>(mapped.size()), nullptr, nullptr, 0);
  if (mappedLength <= 0) {
    return text;
  }
  const int utf8Length =
      WideCharToMultiByte(CP_UTF8, 0, mapped.data(), mappedLength, nullptr, 0,
                          nullptr, nullptr);
  if (utf8Length <= 0) {
    return text;
  }
  std::string result(static_cast<std::size_t>(utf8Length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, mapped.data(), mappedLength, result.data(),
                      utf8Length, nullptr, nullptr);
  return result;
#else
  (void)toSimplified;
  return text;
#endif
}

std::string NormalizeExtension(const std::string& value) {
  std::string extension = TrimSpaces(value);
  while (!extension.empty() && extension.front() == '.') {
    extension.erase(extension.begin());
  }
  return extension;
}

struct TemplateToken {
  bool variable = false;
  std::string literal;
  std::string name;
  std::string argument;
};

bool IsDigits(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  for (const char character : value) {
    if (!IsAsciiDigit(character)) {
      return false;
    }
  }
  return true;
}

struct CounterSpec {
  bool parent = false;
  int padding = 0;
};

bool ParsePaddingText(const std::string& text, int& padding, std::string& message,
                      const char* label) {
  if (text.empty()) {
    padding = 0;
    return true;
  }
  if (!IsDigits(text)) {
    message = std::string(label) + " must be a number";
    return false;
  }
  int value = 0;
  for (const char digit : text) {
    value = value * 10 + (digit - '0');
    if (value > 12) {
      break;
    }
  }
  if (value < 1 || value > 12) {
    message = std::string(label) + " must be between 1 and 12";
    return false;
  }
  padding = value;
  return true;
}

// {counter}, {counter:3}, {counter:parent}, {counter:parent:3} and the
// explicit {counter:global[:3]} spelling.
bool ParseCounterSpec(const std::string& argument, CounterSpec& spec,
                      std::string& message) {
  spec = CounterSpec{};
  if (argument.empty() || argument == "global") {
    return true;
  }
  if (argument == "parent") {
    spec.parent = true;
    return true;
  }
  std::string mode = "global";
  std::string paddingText = argument;
  const std::size_t colon = argument.find(':');
  if (colon != std::string::npos) {
    mode = argument.substr(0, colon);
    paddingText = argument.substr(colon + 1);
    if (mode != "global" && mode != "parent") {
      message = "counter scope must be global or parent";
      return false;
    }
    if (paddingText.empty()) {
      message = "counter padding must be a number";
      return false;
    }
  }
  spec.parent = mode == "parent";
  return ParsePaddingText(paddingText, spec.padding, message, "counter padding");
}

bool ParseTemplate(const std::string& text,
                   std::vector<TemplateToken>& tokens,
                   std::string& message) {
  tokens.clear();
  std::string literal;
  std::size_t index = 0;
  while (index < text.size()) {
    const char character = text[index];
    if (character == '{') {
      if (!literal.empty()) {
        TemplateToken token;
        token.literal = literal;
        tokens.push_back(std::move(token));
        literal.clear();
      }
      const std::size_t close = text.find('}', index + 1);
      if (close == std::string::npos) {
        message = "unclosed template variable";
        return false;
      }
      const std::string expression = text.substr(index + 1, close - index - 1);
      if (expression.empty()) {
        message = "empty template variable";
        return false;
      }
      const std::size_t colon = expression.find(':');
      TemplateToken token;
      token.variable = true;
      token.name = expression.substr(0, colon);
      if (colon != std::string::npos) {
        token.argument = expression.substr(colon + 1);
      }
      if (token.name == "name" || token.name == "ext" ||
          token.name == "parent" || token.name == "size" ||
          token.name == "ancestor" || token.name == "depth" ||
          token.name == "relpath") {
        if (!token.argument.empty()) {
          message = "template variable " + token.name +
                    " does not take an argument";
          return false;
        }
      } else if (token.name == "index") {
        if (!token.argument.empty()) {
          if (!IsDigits(token.argument)) {
            message = "index padding must be a number";
            return false;
          }
          int padding = 0;
          for (const char digit : token.argument) {
            padding = padding * 10 + (digit - '0');
            if (padding > 12) {
              break;
            }
          }
          if (padding < 1 || padding > 12) {
            message = "index padding must be between 1 and 12";
            return false;
          }
        }
      } else if (token.name == "date") {
        if (!token.argument.empty()) {
          std::string dateMessage;
          if (!ValidateDateFormat(token.argument, dateMessage)) {
            message = dateMessage;
            return false;
          }
        }
      } else if (token.name == "pinyin") {
        if (!token.argument.empty() && token.argument != "full" &&
            token.argument != "initials") {
          message = "pinyin argument must be full or initials";
          return false;
        }
      } else if (token.name == "counter") {
        CounterSpec spec;
        if (!ParseCounterSpec(token.argument, spec, message)) {
          return false;
        }
      } else if (token.name == "uuid") {
        if (token.argument.size() > kMaxSeedLength) {
          message = "uuid seed is too long";
          return false;
        }
      } else if (token.name == "meta") {
        const std::size_t metaColon = token.argument.find(':');
        const std::string head =
            metaColon == std::string::npos
                ? token.argument
                : token.argument.substr(0, metaColon);
        const std::size_t metaBar = head.find('|');
        const std::string field =
            metaBar == std::string::npos ? head : head.substr(0, metaBar);
        static const char* kMetaFields[] = {
            "title", "author", "subject", "created", "modified",
            "taken", "make",   "model",   "width",   "height",
            "artist", "album", "track",   "year",    "duration",
            "codec",  "frame_rate", "font_family", "font_subfamily",
            "font_full_name", "gps", "gps_latitude", "gps_longitude"};
        bool known = false;
        for (const char* candidate : kMetaFields) {
          if (field == candidate) {
            known = true;
            break;
          }
        }
        if (!known) {
          message = "unknown metadata field: " + field;
          return false;
        }
        if (metaColon != std::string::npos) {
          std::string dateMessage;
          if (!ValidateDateFormat(token.argument.substr(metaColon + 1),
                                  dateMessage)) {
            message = dateMessage;
            return false;
          }
        }
      } else {
        message = "unknown template variable: {" + expression + "}";
        return false;
      }
      tokens.push_back(std::move(token));
      index = close + 1;
    } else if (character == '}') {
      message = "unexpected '}' in template";
      return false;
    } else {
      literal += character;
      ++index;
    }
  }
  if (!literal.empty()) {
    TemplateToken token;
    token.literal = literal;
    tokens.push_back(std::move(token));
  }
  return true;
}

bool ValidateTemplate(const std::string& text, std::string& message) {
  std::vector<TemplateToken> tokens;
  return ParseTemplate(text, tokens, message);
}

bool ValidateSplitTemplate(const std::string& text, std::string& message) {
  if (text.size() > kMaxTemplateLength) {
    message = "split template is too long";
    return false;
  }
  bool sawField = false;
  std::size_t index = 0;
  while (index < text.size()) {
    const char character = text[index];
    if (character == '{') {
      const std::size_t close = text.find('}', index + 1);
      if (close == std::string::npos) {
        message = "unclosed field variable";
        return false;
      }
      const std::string expression = text.substr(index + 1, close - index - 1);
      if (!IsDigits(expression)) {
        message = "split template fields must look like {0}, {1}, ...";
        return false;
      }
      int field = 0;
      for (const char digit : expression) {
        field = field * 10 + (digit - '0');
        if (field > kMaxSplitFieldIndex) {
          break;
        }
      }
      if (field > kMaxSplitFieldIndex) {
        message = "split template field index is too large";
        return false;
      }
      sawField = true;
      index = close + 1;
    } else if (character == '}') {
      message = "unexpected '}' in split template";
      return false;
    } else {
      ++index;
    }
  }
  if (!sawField) {
    message = "split template must reference at least one field";
    return false;
  }
  return true;
}

std::vector<std::string> SplitLiteral(const std::string& input,
                                      const std::string& delimiter) {
  std::vector<std::string> fields;
  if (delimiter.empty()) {
    fields.push_back(input);
    return fields;
  }
  std::size_t start = 0;
  while (true) {
    const std::size_t found = input.find(delimiter, start);
    if (found == std::string::npos) {
      fields.push_back(input.substr(start));
      break;
    }
    fields.push_back(input.substr(start, found - start));
    start = found + delimiter.size();
  }
  return fields;
}

std::vector<std::string> PathComponents(const std::filesystem::path& path) {
  // Split lexically instead of relying on std::filesystem::path iteration so
  // UNC share roots behave consistently across standard library versions.
  std::string text = PathToUtf8(path.lexically_normal());
  std::replace(text.begin(), text.end(), '\\', '/');
  // Strip extended-length prefixes: \\?\C:\... and \\?\UNC\server\share\...
  if (text.rfind("//?/", 0) == 0) {
    text.erase(0, 4);
    if (text.rfind("UNC/", 0) == 0 || text.rfind("unc/", 0) == 0) {
      text = "//" + text.substr(4);
    }
  }
  if (text.rfind("//", 0) == 0) {
    // UNC path: skip the server and share components.
    std::size_t position = 2;
    for (int skip = 0; skip < 2; ++skip) {
      const std::size_t separator = text.find('/', position);
      if (separator == std::string::npos) {
        position = text.size();
        break;
      }
      position = separator + 1;
    }
    text.erase(0, position);
  } else if (text.size() >= 2 && text[1] == ':') {
    text.erase(0, 2);
    while (!text.empty() && text.front() == '/') {
      text.erase(text.begin());
    }
  } else {
    while (!text.empty() && text.front() == '/') {
      text.erase(text.begin());
    }
  }
  std::vector<std::string> components;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t end = text.find('/', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    const std::string part = text.substr(start, end - start);
    if (!part.empty() && part != ".") {
      if (part == "..") {
        if (!components.empty()) {
          components.pop_back();
        }
      } else {
        components.push_back(part);
      }
    }
    if (end == text.size()) {
      break;
    }
    start = end + 1;
  }
  return components;
}

bool PathComponentEquals(const std::string& left, const std::string& right) {
#ifdef _WIN32
  return LowerAsciiString(left) == LowerAsciiString(right);
#else
  return left == right;
#endif
}

std::string SanitizePathComponent(const std::string& value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char character : value) {
    if (character < 32 || character == '<' || character == '>' ||
        character == ':' || character == '"' || character == '/' ||
        character == '\\' || character == '|' || character == '?' ||
        character == '*') {
      result.push_back('_');
    } else {
      result.push_back(static_cast<char>(character));
    }
  }
  return result;
}

struct RelativeDirInfo {
  std::string relpath;
  int depth = 0;
};

RelativeDirInfo ComputeRelativeDirInfo(const std::filesystem::path& source,
                                       const std::string& base_dir) {
  std::vector<std::string> parts = PathComponents(source.parent_path());
  if (!base_dir.empty()) {
    const std::vector<std::string> base_parts =
        PathComponents(Utf8ToPath(base_dir));
    if (!base_parts.empty() && base_parts.size() <= parts.size()) {
      bool matches = true;
      for (std::size_t index = 0; index < base_parts.size(); ++index) {
        if (!PathComponentEquals(base_parts[index], parts[index])) {
          matches = false;
          break;
        }
      }
      if (matches) {
        parts.erase(parts.begin(),
                    parts.begin() + static_cast<std::ptrdiff_t>(base_parts.size()));
      }
    }
  }
  RelativeDirInfo info;
  info.depth = static_cast<int>(parts.size());
  for (const std::string& part : parts) {
    const std::string safe = SanitizePathComponent(part);
    if (safe.empty()) {
      continue;
    }
    if (!info.relpath.empty()) {
      info.relpath.push_back('_');
    }
    info.relpath += safe;
  }
  return info;
}

std::string ParentCounterKey(const std::filesystem::path& source) {
  std::string key = PathToUtf8(source.parent_path().lexically_normal());
  while (key.size() > 3 && (key.back() == '\\' || key.back() == '/')) {
    key.pop_back();
  }
#ifdef _WIN32
  key = LowerAsciiString(key);
#endif
  return key;
}

struct ParentCounterState {
  bool active = false;
  const RuleSet* rules = nullptr;
  std::uint64_t generation = 0;
  std::size_t last_index = 0;
  std::unordered_map<std::string, std::size_t> counters;
};

thread_local ParentCounterState g_parent_counter_state;

bool TemplateUsesParentCounter(const std::string& text) {
  std::vector<TemplateToken> tokens;
  std::string parseMessage;
  if (!ParseTemplate(text, tokens, parseMessage)) {
    return false;
  }
  for (const TemplateToken& token : tokens) {
    if (!token.variable || token.name != "counter") {
      continue;
    }
    CounterSpec spec;
    std::string specMessage;
    if (ParseCounterSpec(token.argument, spec, specMessage) && spec.parent) {
      return true;
    }
  }
  return false;
}

bool RuleSetUsesParentCounters(const RuleSet& rules) {
  for (const RuleOp& op : rules.ops) {
    if (op.type == "numbering" && op.counter_scope == "parent" &&
        (op.mode.empty() || op.mode == "number" || op.mode == "alpha")) {
      return true;
    }
    if (op.type == "template" &&
        op.text.find("counter") != std::string::npos &&
        TemplateUsesParentCounter(op.text)) {
      return true;
    }
  }
  return false;
}

void PrepareParentCounterState(const RuleSet& rules, std::size_t item_index) {
  ParentCounterState& state = g_parent_counter_state;
  const bool same_rules =
      state.generation == rules.generation &&
      (rules.generation != 0 || state.rules == &rules);
  const bool new_batch = !state.active || !same_rules || item_index == 0 ||
                         item_index <= state.last_index;
  if (new_batch) {
    state.active = true;
    state.rules = &rules;
    state.generation = rules.generation;
    state.counters.clear();
  }
  state.last_index = item_index;
}

std::size_t NextParentCounter(std::size_t op_index, const char* kind,
                              const std::filesystem::path& source) {
  ParentCounterState& state = g_parent_counter_state;
  const std::string key = std::string(kind) + ":" + std::to_string(op_index) +
                          ":" + ParentCounterKey(source);
  return state.counters[key]++;
}

}  // namespace

bool ParseRuleSet(const nlohmann::json& rules, RuleSet& out,
                  std::string& code, std::string& message) {
  out.ops.clear();
  out.generation = ++g_rule_set_generation;
  code.clear();
  message.clear();
  if (!rules.is_array()) {
    code = "invalid_rules";
    message = "rules must be an array";
    return false;
  }
  if (rules.size() > kMaxRules) {
    code = "invalid_rules";
    message = "too many rules";
    return false;
  }
  for (std::size_t index = 0; index < rules.size(); ++index) {
    const auto& item = rules[index];
    if (!item.is_object()) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + " must be an object";
      return false;
    }
    if (!item.contains("type") || !item["type"].is_string()) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + " is missing type";
      return false;
    }
    RuleOp op;
    op.type = item["type"].get<std::string>();
    std::string field_message;
    bool ok = true;
    if (op.type == "strip_prefix") {
      op.pattern = kDefaultStripPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripPattern;
      }
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
    } else if (op.type == "strip_suffix") {
      op.pattern = kDefaultStripSuffixPattern;
      ok = ReadStringField(item, "pattern", op.pattern, false,
                           kMaxPatternLength, field_message);
      if (ok && op.pattern.empty()) {
        op.pattern = kDefaultStripSuffixPattern;
      }
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
    } else if (op.type == "parent_name") {
      // No parameters.
    } else if (op.type == "find_replace") {
      ok = ReadStringField(item, "search", op.search, true, kMaxTextLength,
                           field_message);
      if (ok) {
        ok = ReadStringField(item, "replace", op.replace, false, kMaxTextLength,
                             field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "match", {"all", "first"}, "all", op.match,
                           field_message);
      }
      if (ok) {
        ok = ReadBoolField(item, "case_sensitive", true, op.case_sensitive,
                           field_message);
      }
    } else if (op.type == "regex_replace") {
      ok = ReadStringField(item, "pattern", op.pattern, true, kMaxPatternLength,
                           field_message);
      if (ok) {
        ok = ValidateRegex(op.pattern, field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "replacement", op.replacement, false,
                             kMaxPatternLength, field_message);
      }
    } else if (op.type == "case") {
      ok = ReadEnumField(item, "mode", {"lower", "upper", "title", "capitalize"},
                         "lower", op.mode, field_message);
    } else if (op.type == "add_prefix" || op.type == "add_suffix") {
      ok = ReadStringField(item, "text", op.text, true, 256, field_message);
    } else if (op.type == "trim") {
      ok = ReadEnumField(item, "mode", {"both", "start", "end"}, "both",
                         op.mode, field_message);
    } else if (op.type == "numbering") {
      ok = ReadIntField(item, "start", 0, kMaxNumberStart, 1, op.start,
                        field_message);
      if (ok) {
        ok = ReadIntField(item, "step", 1, kMaxNumberStep, 1, op.step,
                          field_message);
      }
      if (ok) {
        ok = ReadIntField(item, "padding", 0, kMaxNumberPadding, 0, op.padding,
                          field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "separator", op.separator, false, 16,
                             field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix", "only"},
                           "prefix", op.position, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "mode",
                           {"number", "alpha", "random", "time", "uuid"},
                           "number", op.mode, field_message);
      }
      if (ok) {
        op.format = "yyyyMMddHHmmss";
        ok = ReadStringField(item, "format", op.format, false,
                             kMaxDateFormatLength, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "counter_scope", {"global", "parent"},
                           "global", op.counter_scope, field_message);
      }
      if (ok) {
        ok = ReadSeedField(item, "seed", op.seed, field_message);
      }
      if (ok) {
        ok = ReadIntField(item, "random_length", 0, kMaxRandomLength, 0,
                          op.random_length, field_message);
      }
    } else if (op.type == "name_list") {
      ok = ReadStringField(item, "text", op.text, true, kMaxNameListLength,
                           field_message);
      if (ok) {
        const std::vector<std::string> lines = SplitLines(op.text);
        bool any = false;
        for (const std::string& line : lines) {
          const std::string trimmed = TrimSpaces(line);
          if (trimmed.empty()) {
            continue;
          }
          any = true;
          std::string reason;
          if (trimmed.size() > 512 ||
              !ValidateFileNameUtf8(trimmed, reason)) {
            ok = false;
            field_message = "invalid imported name: " + trimmed;
            break;
          }
        }
        if (ok && !any) {
          ok = false;
          field_message = "name list must contain at least one name";
        }
      }
    } else if (op.type == "name_map") {
      ok = ReadStringField(item, "text", op.text, true, kMaxNameListLength,
                           field_message);
      if (ok) {
        const std::vector<std::string> lines = SplitLines(op.text);
        for (const std::string& line : lines) {
          const std::string trimmed = TrimSpaces(line);
          if (trimmed.empty()) {
            continue;
          }
          std::size_t separator = trimmed.find("=>");
          std::size_t separatorLength = 2;
          if (separator == std::string::npos) {
            separator = trimmed.find('\t');
            separatorLength = 1;
          }
          if (separator == std::string::npos) {
            ok = false;
            field_message =
                "mapping lines must use old=>new or a tab separator";
            break;
          }
          const std::string oldName =
              TrimSpaces(trimmed.substr(0, separator));
          const std::string newName =
              TrimSpaces(trimmed.substr(separator + separatorLength));
          std::string reason;
          if (oldName.empty() || newName.empty()) {
            ok = false;
            field_message = "mapping lines must not have empty names";
            break;
          }
          if (!ValidateFileNameUtf8(newName, reason)) {
            ok = false;
            field_message = "invalid mapped name: " + newName;
            break;
          }
          op.name_map.emplace_back(oldName, newName);
        }
        if (ok && op.name_map.empty()) {
          ok = false;
          field_message = "name map must contain at least one mapping";
        }
        if (ok) {
          std::sort(op.name_map.begin(), op.name_map.end(),
                    [](const auto& left, const auto& right) {
                      return left.first < right.first;
                    });
          for (std::size_t index = 1; index < op.name_map.size(); ++index) {
            if (op.name_map[index].first == op.name_map[index - 1].first) {
              ok = false;
              field_message =
                  "duplicate mapping key: " + op.name_map[index].first;
              break;
            }
          }
        }
      }
    } else if (op.type == "delete_position") {
      ok = ReadIntField(item, "start", 1, 10000, 1, op.start, field_message);
      if (ok) {
        ok = ReadIntField(item, "step", 1, 10000, 1, op.step, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix"}, "prefix",
                           op.position, field_message);
      }
    } else if (op.type == "chinese_convert") {
      ok = ReadEnumField(item, "mode", {"simplified", "traditional"},
                         "simplified", op.mode, field_message);
    } else if (op.type == "pinyin") {
      ok = ReadEnumField(item, "mode", {"full", "initials"}, "full", op.mode,
                         field_message);
    } else if (op.type == "extension") {
      ok = ReadEnumField(item, "mode", {"set", "replace"}, "set", op.mode,
                         field_message);
      if (ok) {
        ok = ReadStringField(item, "text", op.text, true, 32, field_message);
      }
      if (ok) {
        const std::string extension = NormalizeExtension(op.text);
        if (extension.empty()) {
          ok = false;
          field_message = "new extension must not be empty";
        } else {
          for (const char character : extension) {
            if (character == '\\' || character == '/' || character == ':' ||
                character == '*' || character == '?' || character == '"' ||
                character == '<' || character == '>' || character == '|') {
              ok = false;
              field_message = "new extension contains invalid characters";
              break;
            }
          }
        }
      }
    } else if (op.type == "date") {
      op.format = kDefaultDateFormat;
      ok = ReadStringField(item, "format", op.format, false,
                           kMaxDateFormatLength, field_message);
      if (ok && op.format.empty()) {
        op.format = kDefaultDateFormat;
      }
      if (ok) {
        ok = ValidateDateFormat(op.format, field_message);
      }
      if (ok) {
        ok = ReadEnumField(item, "position", {"prefix", "suffix"}, "prefix",
                           op.position, field_message);
      }
      if (ok) {
        ok = ReadStringField(item, "separator", op.separator, false, 16,
                             field_message);
      }
    } else if (op.type == "template") {
      ok = ReadStringField(item, "text", op.text, true, kMaxTemplateLength,
                           field_message);
      if (ok) {
        ok = ValidateTemplate(op.text, field_message);
      }
    } else if (op.type == "split_template") {
      ok = ReadStringField(item, "delimiter", op.delimiter, true,
                           kMaxDelimiterLength, field_message);
      if (ok) {
        ok = ReadStringField(item, "text", op.text, true, kMaxTemplateLength,
                             field_message);
      }
      if (ok) {
        ok = ValidateSplitTemplate(op.text, field_message);
      }
      if (ok) {
        ok = ReadBoolField(item, "trim_fields", false, op.trim_fields,
                           field_message);
      }
    } else {
      ok = false;
      field_message = "unsupported rule type: " + op.type;
    }
    if (!ok) {
      code = "invalid_rules";
      message = "rule at index " + std::to_string(index) + ": " + field_message;
      return false;
    }
    out.ops.push_back(std::move(op));
  }
  return true;
}

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, const RuleContext& context) {
  if (!context.has_parent_index && RuleSetUsesParentCounters(rules)) {
    PrepareParentCounterState(rules, context.item_index);
  }
  NameOutcome outcome;
  if (source.empty()) {
    outcome.code = "source_invalid";
    outcome.message = "source path is empty";
    return outcome;
  }
  const std::filesystem::path filename = source.filename();
  if (filename.empty()) {
    outcome.code = "source_invalid";
    outcome.message = "source has no file name";
    return outcome;
  }
  const std::string oldName = PathToUtf8(filename);
  const bool isDirectory = IsDirectory(source);
  // Folders are renamed as a whole name; they have no "extension" part.
  std::string stem = isDirectory ? oldName : PathToUtf8(filename.stem());
  std::string extension = isDirectory ? std::string() : PathToUtf8(filename.extension());
  for (std::size_t op_index = 0; op_index < rules.ops.size(); ++op_index) {
    const RuleOp& op = rules.ops[op_index];
    if (op.type == "strip_prefix") {
      const std::string pattern =
          op.pattern.empty() ? std::string(kDefaultStripPattern) : op.pattern;
      try {
        const std::regex expression(pattern, std::regex::ECMAScript);
        std::smatch match;
        if (std::regex_search(stem, match, expression,
                              std::regex_constants::match_continuous)) {
          stem.erase(0, match.length());
        }
      } catch (const std::regex_error& error) {
        outcome.code = "invalid_rule";
        outcome.message = error.what();
        return outcome;
      }
    } else if (op.type == "strip_suffix") {
      const std::string pattern = op.pattern.empty()
                                      ? std::string(kDefaultStripSuffixPattern)
                                      : op.pattern;
      try {
        const std::regex expression(pattern, std::regex::ECMAScript);
        std::smatch match;
        if (std::regex_search(stem, match, expression) &&
            static_cast<std::size_t>(match.position() + match.length()) ==
                stem.size()) {
          stem.erase(match.position());
        }
      } catch (const std::regex_error& error) {
        outcome.code = "invalid_rule";
        outcome.message = error.what();
        return outcome;
      }
    } else if (op.type == "parent_name") {
      const std::filesystem::path parent = source.parent_path().filename();
      if (parent.empty()) {
        outcome.code = "parent_name_unavailable";
        outcome.message = "source parent folder has no usable name";
        return outcome;
      }
      stem = PathToUtf8(parent);
    } else if (op.type == "find_replace") {
      stem = ReplaceText(stem, op.search, op.replace, op.match != "first",
                         op.case_sensitive);
    } else if (op.type == "regex_replace") {
      try {
        const std::regex expression(op.pattern, std::regex::ECMAScript);
        stem = std::regex_replace(stem, expression, op.replacement);
      } catch (const std::regex_error& error) {
        outcome.code = "invalid_rule";
        outcome.message = error.what();
        return outcome;
      }
    } else if (op.type == "case") {
      stem = ConvertCase(stem, op.mode.empty() ? "lower" : op.mode);
    } else if (op.type == "add_prefix") {
      stem = op.text + stem;
    } else if (op.type == "add_suffix") {
      stem = stem + op.text;
    } else if (op.type == "trim") {
      stem = TrimAscii(stem, op.mode.empty() ? "both" : op.mode);
    } else if (op.type == "numbering") {
      const bool scoped_parent =
          op.counter_scope == "parent" &&
          (op.mode.empty() || op.mode == "number" || op.mode == "alpha");
      std::size_t effective_index = context.item_index;
      if (scoped_parent) {
        effective_index = context.has_parent_index
                              ? context.parent_index
                              : NextParentCounter(op_index, "n", source);
      }
      const int number =
          op.start + op.step * static_cast<int>(effective_index);
      std::string token;
      if (op.mode == "alpha") {
        token = AlphaNumber(number);
      } else if (op.mode == "random") {
        const int length = op.random_length > 0
                               ? op.random_length
                               : (op.padding > 0 ? op.padding : 6);
        token = RandomToken(context.item_index, length, op.seed);
      } else if (op.mode == "uuid") {
        token = GenerateUuidV4(op.seed, context.item_index);
      } else if (op.mode == "time") {
        token = CurrentLocalTimeText(op.format);
      } else {
        token = FormatNumber(number, op.padding);
      }
      if (op.position == "only") {
        stem = token;
      } else if (op.position == "suffix") {
        stem = stem + op.separator + token;
      } else {
        stem = token + op.separator + stem;
      }
    } else if (op.type == "name_list") {
      const std::vector<std::string> lines = SplitLines(op.text);
      std::vector<std::string> names;
      names.reserve(lines.size());
      for (const std::string& line : lines) {
        const std::string trimmed = TrimSpaces(line);
        if (!trimmed.empty()) {
          names.push_back(trimmed);
        }
      }
      if (context.item_index >= names.size()) {
        outcome.code = "name_list_exhausted";
        outcome.message = "not enough names in the imported list";
        return outcome;
      }
      const std::string imported = names[context.item_index];
      const FsPath importedPath = Utf8ToPath(imported);
      const std::string importedExtension = PathToUtf8(importedPath.extension());
      if (!importedExtension.empty()) {
        stem = PathToUtf8(importedPath.stem());
        extension = importedExtension;
      } else {
        stem = imported;
      }
    } else if (op.type == "name_map") {
      const auto iterator = std::lower_bound(
          op.name_map.begin(), op.name_map.end(), oldName,
          [](const std::pair<std::string, std::string>& entry,
             const std::string& key) { return entry.first < key; });
      if (iterator != op.name_map.end() && iterator->first == oldName) {
        const std::string& mapped = iterator->second;
        if (!isDirectory) {
          const FsPath mappedPath = Utf8ToPath(mapped);
          const std::string mappedExtension =
              PathToUtf8(mappedPath.extension());
          if (!mappedExtension.empty()) {
            stem = PathToUtf8(mappedPath.stem());
            extension = mappedExtension;
          } else {
            stem = mapped;
          }
        } else {
          stem = mapped;
          extension.clear();
        }
      }
    } else if (op.type == "delete_position") {
      const std::size_t length = static_cast<std::size_t>(op.step);
      if (length > 0 && stem.size() > 0) {
        if (op.position == "suffix") {
          const std::size_t startFromEnd =
              static_cast<std::size_t>(op.start);
          if (stem.size() >= startFromEnd) {
            const std::size_t end = stem.size() - startFromEnd + 1;
            const std::size_t begin =
                end > length ? end - length : 0;
            stem.erase(begin, end - begin);
          }
        } else {
          const std::size_t begin =
              static_cast<std::size_t>(op.start) > 0
                  ? static_cast<std::size_t>(op.start) - 1
                  : 0;
          if (begin < stem.size()) {
            stem.erase(begin, std::min(length, stem.size() - begin));
          }
        }
      }
    } else if (op.type == "chinese_convert") {
      stem = MapChinese(stem, op.mode != "traditional");
    } else if (op.type == "pinyin") {
      stem = ConvertPinyin(stem, op.mode.empty() ? "full" : op.mode);
    } else if (op.type == "extension") {
      if (!isDirectory) {
        const std::string normalized = NormalizeExtension(op.text);
        extension = normalized.empty() ? std::string() : "." + normalized;
      }
    } else if (op.type == "date") {
      std::tm modified{};
      if (!GetModifiedLocalTime(source, modified)) {
        outcome.code = "date_unavailable";
        outcome.message = "could not read source modified time";
        return outcome;
      }
      const std::string value = FormatDateTime(
          modified, op.format.empty() ? kDefaultDateFormat : op.format);
      if (op.position == "suffix") {
        stem = stem + op.separator + value;
      } else {
        stem = value + op.separator + stem;
      }
    } else if (op.type == "template") {
      std::vector<TemplateToken> tokens;
      std::string templateMessage;
      if (!ParseTemplate(op.text, tokens, templateMessage)) {
        outcome.code = "invalid_rule";
        outcome.message = templateMessage;
        return outcome;
      }
      std::string rendered;
      rendered.reserve(op.text.size() + 32);
      MetadataInfo metadata;
      bool metadataLoaded = false;
      std::optional<RelativeDirInfo> relativeInfo;
      std::optional<std::size_t> parentCounterValue;
      for (const TemplateToken& token : tokens) {
        if (!token.variable) {
          rendered += token.literal;
          continue;
        }
        if (token.name == "name") {
          rendered += stem;
        } else if (token.name == "ext") {
          rendered += extension;
        } else if (token.name == "parent") {
          const std::filesystem::path parent = source.parent_path().filename();
          if (parent.empty()) {
            outcome.code = "parent_name_unavailable";
            outcome.message = "source parent folder has no usable name";
            return outcome;
          }
          rendered += PathToUtf8(parent);
        } else if (token.name == "ancestor") {
          const std::filesystem::path grandparent =
              source.parent_path().parent_path().filename();
          if (grandparent.empty()) {
            outcome.code = "ancestor_unavailable";
            outcome.message = "source grandparent folder has no usable name";
            return outcome;
          }
          rendered += PathToUtf8(grandparent);
        } else if (token.name == "depth" || token.name == "relpath") {
          if (!relativeInfo.has_value()) {
            relativeInfo = ComputeRelativeDirInfo(source, context.base_dir);
          }
          if (token.name == "depth") {
            rendered += std::to_string(relativeInfo->depth);
          } else {
            rendered += relativeInfo->relpath;
          }
        } else if (token.name == "counter") {
          CounterSpec spec;
          std::string specMessage;
          if (!ParseCounterSpec(token.argument, spec, specMessage)) {
            outcome.code = "invalid_rule";
            outcome.message = specMessage;
            return outcome;
          }
          std::size_t ordinal = context.item_index;
          if (spec.parent) {
            if (context.has_parent_index) {
              ordinal = context.parent_index;
            } else {
              if (!parentCounterValue.has_value()) {
                parentCounterValue = NextParentCounter(op_index, "t", source);
              }
              ordinal = *parentCounterValue;
            }
          }
          rendered += FormatNumber(static_cast<int>(ordinal + 1), spec.padding);
        } else if (token.name == "uuid") {
          rendered += GenerateUuidV4(token.argument, context.item_index);
        } else if (token.name == "index") {
          int padding = 0;
          for (const char digit : token.argument) {
            padding = padding * 10 + (digit - '0');
          }
          rendered +=
              FormatNumber(static_cast<int>(context.item_index + 1), padding);
        } else if (token.name == "date") {
          std::tm modified{};
          if (!GetModifiedLocalTime(source, modified)) {
            outcome.code = "date_unavailable";
            outcome.message = "could not read source modified time";
            return outcome;
          }
          rendered += FormatDateTime(
              modified,
              token.argument.empty() ? kDefaultDateFormat : token.argument);
        } else if (token.name == "size") {
          const std::optional<FileIdentity> identity =
              GetFileIdentity(source);
          if (!identity.has_value()) {
            outcome.code = "metadata_unavailable";
            outcome.message = "could not read source file metadata";
            return outcome;
          }
          rendered += std::to_string(identity->size);
        } else if (token.name == "pinyin") {
          rendered += ConvertPinyin(stem, token.argument == "initials"
                                              ? "initials"
                                              : "full");
        } else if (token.name == "meta") {
          std::string argument = token.argument;
          std::string format;
          const std::size_t colon = argument.find(':');
          if (colon != std::string::npos) {
            format = argument.substr(colon + 1);
            argument = argument.substr(0, colon);
          }
          std::string fallback;
          const std::size_t bar = argument.find('|');
          if (bar != std::string::npos) {
            fallback = argument.substr(bar + 1);
            argument = argument.substr(0, bar);
          }
          if (!metadataLoaded) {
            ReadMetadata(source, metadata);
            metadataLoaded = true;
          }
          std::string value = ResolveMetaField(metadata, argument, format);
          if (value.empty()) {
            value = fallback;
          }
          rendered += value;
        }
      }
      stem = rendered;
      extension.clear();
      if (stem.empty()) {
        outcome.code = "metadata_unavailable";
        outcome.message =
            "template produced an empty name; check template variables or add a fallback";
        return outcome;
      }
    } else if (op.type == "split_template") {
      const std::vector<std::string> fields = SplitLiteral(stem, op.delimiter);
      std::string rendered;
      rendered.reserve(op.text.size() + 32);
      bool sawField = false;
      std::size_t index = 0;
      while (index < op.text.size()) {
        const char character = op.text[index];
        if (character == '{') {
          const std::size_t close = op.text.find('}', index + 1);
          if (close == std::string::npos) {
            outcome.code = "invalid_rule";
            outcome.message = "unclosed field variable";
            return outcome;
          }
          const std::string expression =
              op.text.substr(index + 1, close - index - 1);
          if (!IsDigits(expression)) {
            outcome.code = "invalid_rule";
            outcome.message =
                "split template fields must look like {0}, {1}, ...";
            return outcome;
          }
          int field = 0;
          for (const char digit : expression) {
            field = field * 10 + (digit - '0');
            if (field > kMaxSplitFieldIndex) {
              break;
            }
          }
          if (field > kMaxSplitFieldIndex) {
            outcome.code = "invalid_rule";
            outcome.message = "split template field index is too large";
            return outcome;
          }
          if (field < static_cast<int>(fields.size())) {
            std::string value = fields[static_cast<std::size_t>(field)];
            if (op.trim_fields) {
              value = TrimSpaces(value);
            }
            rendered += value;
          }
          sawField = true;
          index = close + 1;
        } else if (character == '}') {
          outcome.code = "invalid_rule";
          outcome.message = "unexpected '}' in split template";
          return outcome;
        } else {
          rendered += character;
          ++index;
        }
      }
      if (!sawField) {
        outcome.code = "invalid_rule";
        outcome.message = "split template must reference at least one field";
        return outcome;
      }
      if (rendered.empty()) {
        outcome.code = "empty_result";
        outcome.message = "split template produced an empty name";
        return outcome;
      }
      stem = rendered;
    } else {
      outcome.code = "unsupported_rule";
      outcome.message = "unsupported rule type: " + op.type;
      return outcome;
    }
  }
  const std::string newName = stem + extension;
  if (newName == oldName) {
    outcome.ok = true;
    outcome.new_name = newName;
    outcome.changed = false;
    return outcome;
  }
  std::string reason;
  if (!ValidateFileNameUtf8(newName, reason)) {
    outcome.code = "invalid_target_name";
    outcome.message = reason;
    return outcome;
  }
  outcome.ok = true;
  outcome.new_name = newName;
  outcome.changed = true;
  return outcome;
}

NameOutcome ApplyRuleSet(const std::filesystem::path& source,
                         const RuleSet& rules, std::size_t item_index) {
  RuleContext context;
  context.item_index = item_index;
  return ApplyRuleSet(source, rules, context);
}

std::vector<std::size_t> ComputeParentIndices(
    const std::vector<std::string>& sources) {
  std::vector<std::size_t> indices;
  indices.reserve(sources.size());
  std::unordered_map<std::string, std::size_t> counts;
  for (const std::string& source : sources) {
    const std::string key = ParentCounterKey(Utf8ToPath(source));
    indices.push_back(counts[key]++);
  }
  return indices;
}

std::vector<NameOutcome> ApplyRuleSetBatch(
    const std::vector<std::string>& sources, const RuleSet& rules,
    const std::string& base_dir) {
  const std::vector<std::size_t> parent_indices =
      ComputeParentIndices(sources);
  std::vector<NameOutcome> outcomes;
  outcomes.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) {
    RuleContext context;
    context.item_index = index;
    context.parent_index = parent_indices[index];
    context.has_parent_index = true;
    context.base_dir = base_dir;
    outcomes.push_back(ApplyRuleSet(Utf8ToPath(sources[index]), rules, context));
  }
  return outcomes;
}

// Wiring points for include_regex/exclude_regex (planner.hpp, planner.cpp and
// local_hub.cpp are outside the rules module and were intentionally not
// edited):
//   1. planner.hpp: add
//        std::vector<std::string> include_regex;
//        std::vector<std::string> exclude_regex;
//      to rh::Filters.
//   2. local_hub.cpp ParseRequest: after the ReadPatternList calls, invoke
//        ParseRegexFilters(filtersJson, filters.include_regex,
//                           filters.exclude_regex, filtersMessage)
//      and return invalid_filters on failure.
//   3. planner.cpp MatchesFilters: after the glob include/exclude checks,
//      invoke MatchesRegexFilters(name, filters.include_regex,
//      filters.exclude_regex, regexIncluded, message) and return false when
//      !regexIncluded. Glob include and regex include are both required when
//      present; either exclude group rejects the original file name.
bool ValidateRegexPattern(const std::string& pattern, std::string& message) {
  message.clear();
  return ValidateRegex(pattern, message);
}

bool ParseRegexFilters(const nlohmann::json& filters,
                       std::vector<std::string>& include_regex,
                       std::vector<std::string>& exclude_regex,
                       std::string& message) {
  include_regex.clear();
  exclude_regex.clear();
  message.clear();
  if (!filters.is_object()) {
    message = "filters must be an object";
    return false;
  }
  const auto read = [&](const char* key, std::vector<std::string>& out) {
    if (!filters.contains(key) || filters[key].is_null()) {
      return true;
    }
    const auto& value = filters[key];
    if (value.is_string()) {
      out.push_back(value.get<std::string>());
    } else if (value.is_array()) {
      for (const auto& entry : value) {
        if (!entry.is_string()) {
          message = std::string(key) + " patterns must be strings";
          return false;
        }
        out.push_back(entry.get<std::string>());
      }
    } else {
      message = std::string(key) + " must be a string or an array of strings";
      return false;
    }
    if (out.size() > kMaxRegexFilterPatterns) {
      message = std::string(key) + " has too many patterns";
      return false;
    }
    for (const std::string& pattern : out) {
      if (pattern.empty()) {
        message = std::string(key) + " pattern must not be empty";
        return false;
      }
      if (pattern.size() > kMaxRegexFilterLength) {
        message = std::string(key) + " pattern is too long";
        return false;
      }
      std::string regex_message;
      if (!ValidateRegex(pattern, regex_message)) {
        message = std::string(key) + ": " + regex_message;
        return false;
      }
    }
    return true;
  };
  if (!read("include_regex", include_regex)) {
    return false;
  }
  if (!read("exclude_regex", exclude_regex)) {
    return false;
  }
  return true;
}

bool MatchesRegexFilters(const std::string& file_name,
                         const std::vector<std::string>& include_regex,
                         const std::vector<std::string>& exclude_regex,
                         bool& included, std::string& message) {
  included = true;
  message.clear();
  try {
    if (!include_regex.empty()) {
      bool matched = false;
      for (const std::string& pattern : include_regex) {
        const std::regex expression(pattern, std::regex::ECMAScript);
        if (std::regex_search(file_name, expression)) {
          matched = true;
          break;
        }
      }
      if (!matched) {
        included = false;
        return true;
      }
    }
    for (const std::string& pattern : exclude_regex) {
      const std::regex expression(pattern, std::regex::ECMAScript);
      if (std::regex_search(file_name, expression)) {
        included = false;
        return true;
      }
    }
  } catch (const std::regex_error& error) {
    included = false;
    message = std::string("invalid regular expression: ") + error.what();
    return false;
  }
  return true;
}

}  // namespace rh
