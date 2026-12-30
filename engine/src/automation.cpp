#include "renamehub/automation.hpp"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <limits>
#include <string>
#include <utility>

#include "renamehub/filesystem.hpp"

namespace rh {
namespace {

constexpr std::int64_t kFileTimeUnixEpoch = 116444736000000000LL;  // 100ns ticks
constexpr int kCronHorizonDays = 366 * 8 + 2;
constexpr std::int64_t kMaxCountedOccurrences = 100000;
constexpr int kSecondsPerHour = 3600;
constexpr int kSecondsPerMinute = 60;

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------

char LowerAsciiChar(char ch) {
  if (ch >= 'A' && ch <= 'Z') {
    return static_cast<char>(ch - 'A' + 'a');
  }
  return ch;
}

bool IsAllDigits(const std::string& text) {
  if (text.empty()) {
    return false;
  }
  for (char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
  }
  return true;
}

bool ContainsWildcard(const std::string& text) {
  return text.find('*') != std::string::npos ||
         text.find('?') != std::string::npos;
}

bool GlobMatchImpl(const std::string& pattern, const std::string& text) {
  std::size_t p = 0;
  std::size_t t = 0;
  std::size_t star = std::string::npos;
  std::size_t star_match = 0;
  while (t < text.size()) {
    if (p < pattern.size() && pattern[p] == '*') {
      star = p;
      ++p;
      star_match = t;
      continue;
    }
    if (p < pattern.size() &&
        (pattern[p] == '?' ||
         LowerAsciiChar(pattern[p]) == LowerAsciiChar(text[t]))) {
      ++p;
      ++t;
      continue;
    }
    if (star != std::string::npos) {
      p = star + 1;
      ++star_match;
      t = star_match;
      continue;
    }
    return false;
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

// ---------------------------------------------------------------------------
// Windows path helpers
// ---------------------------------------------------------------------------

FsPath NormalizeFsPath(const FsPath& path, const FsPath& base) {
  if (path.empty()) {
    return base.empty() ? FsPath() : base;
  }
  FsPath combined = path;
  if (!combined.is_absolute() && !base.empty()) {
    combined = base / combined;
  }
  std::error_code ec;
  FsPath absolute = std::filesystem::absolute(combined, ec);
  if (ec) {
    absolute = combined;
  }
  FsPath normalized = absolute.lexically_normal();
  std::wstring text = normalized.wstring();
  for (wchar_t& ch : text) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  while (text.size() > 3 && (text.back() == L'\\' || text.back() == L'/')) {
    text.pop_back();
  }
  return FsPath(text);
}

bool WidePathWithin(const std::wstring& path, const std::wstring& root) {
  if (root.empty() || path.size() < root.size()) {
    return false;
  }
  if (CompareStringOrdinal(path.c_str(), static_cast<int>(root.size()),
                           root.c_str(), static_cast<int>(root.size()),
                           TRUE) != CSTR_EQUAL) {
    return false;
  }
  if (path.size() == root.size()) {
    return true;
  }
  if (root.back() == L'\\' || root.back() == L'/') {
    return true;  // drive or UNC root
  }
  const wchar_t next = path[root.size()];
  return next == L'\\' || next == L'/';
}

// ---------------------------------------------------------------------------
// Cron parsing
// ---------------------------------------------------------------------------

struct CronFields {
  std::uint64_t minutes = 0;
  std::uint64_t hours = 0;
  std::uint64_t days_of_month = 0;
  std::uint64_t months = 0;
  std::uint64_t days_of_week = 0;
  bool dom_restricted = false;
  bool dow_restricted = false;
};

bool ParseCronField(const std::string& token, int min_value, int max_value,
                    bool day_of_week, bool& restricted, std::uint64_t& bits,
                    std::string& message) {
  if (token.empty()) {
    message = "empty cron field";
    return false;
  }
  restricted = token != "*";
  bits = 0;
  std::size_t pos = 0;
  while (true) {
    const std::size_t comma = token.find(',', pos);
    const std::string part =
        token.substr(pos, comma == std::string::npos ? std::string::npos
                                                     : comma - pos);
    if (part.empty()) {
      message = "empty cron list item";
      return false;
    }
    std::string range = part;
    int step = 1;
    const std::size_t slash = part.find('/');
    if (slash != std::string::npos) {
      range = part.substr(0, slash);
      const std::string step_text = part.substr(slash + 1);
      if (!IsAllDigits(step_text) || step_text.size() > 6) {
        message = "invalid cron step '" + step_text + "'";
        return false;
      }
      step = 0;
      for (char ch : step_text) {
        step = step * 10 + (ch - '0');
      }
      if (step <= 0) {
        message = "cron step must be positive";
        return false;
      }
    }
    int from = 0;
    int to = 0;
    if (range == "*") {
      from = min_value;
      to = max_value;
    } else {
      const std::size_t dash = range.find('-');
      if (dash != std::string::npos) {
        const std::string left = range.substr(0, dash);
        const std::string right = range.substr(dash + 1);
        if (!IsAllDigits(left) || !IsAllDigits(right) || left.size() > 4 ||
            right.size() > 4) {
          message = "invalid cron range '" + range + "'";
          return false;
        }
        from = std::stoi(left);
        to = std::stoi(right);
        if (from > to) {
          message = "cron range start exceeds end: '" + range + "'";
          return false;
        }
      } else {
        if (!IsAllDigits(range) || range.size() > 4) {
          message = "invalid cron value '" + range + "'";
          return false;
        }
        from = std::stoi(range);
        to = slash != std::string::npos ? max_value : from;
      }
    }
    if (from < min_value || from > max_value || to < min_value ||
        to > max_value) {
      message = "cron value out of range [" + std::to_string(min_value) + "," +
                std::to_string(max_value) + "]: '" + part + "'";
      return false;
    }
    for (int value = from; value <= to; value += step) {
      const int normalized = (day_of_week && value == 7) ? 0 : value;
      bits |= (std::uint64_t{1} << normalized);
    }
    if (comma == std::string::npos) {
      break;
    }
    pos = comma + 1;
  }
  return true;
}

bool ParseCronExpression(const std::string& expression, CronFields& fields,
                         std::string& message) {
  std::vector<std::string> tokens;
  std::size_t index = 0;
  while (index < expression.size()) {
    while (index < expression.size() &&
           (expression[index] == ' ' || expression[index] == '\t')) {
      ++index;
    }
    if (index >= expression.size()) {
      break;
    }
    const std::size_t start = index;
    while (index < expression.size() && expression[index] != ' ' &&
           expression[index] != '\t') {
      ++index;
    }
    tokens.push_back(expression.substr(start, index - start));
  }
  if (tokens.size() != 5) {
    message =
        "cron expression must have 5 fields (minute hour day-of-month month "
        "day-of-week)";
    return false;
  }
  CronFields parsed;
  bool ignored = false;
  std::string field_message;
  if (!ParseCronField(tokens[0], 0, 59, false, ignored, parsed.minutes,
                      field_message) ||
      !ParseCronField(tokens[1], 0, 23, false, ignored, parsed.hours,
                      field_message) ||
      !ParseCronField(tokens[2], 1, 31, false, parsed.dom_restricted,
                      parsed.days_of_month, field_message) ||
      !ParseCronField(tokens[3], 1, 12, false, ignored, parsed.months,
                      field_message) ||
      !ParseCronField(tokens[4], 0, 7, true, parsed.dow_restricted,
                      parsed.days_of_week, field_message)) {
    message = field_message;
    return false;
  }
  fields = parsed;
  return true;
}

// ---------------------------------------------------------------------------
// Time zones and calendar arithmetic
// ---------------------------------------------------------------------------

struct ZoneInfo {
  bool local = true;
  int offset_seconds = 0;
};

bool ParseTimezone(const std::string& text, ZoneInfo& zone,
                   std::string& message) {
  std::string value = LowerAscii(text);
  while (!value.empty() &&
         (value.front() == ' ' || value.front() == '\t')) {
    value.erase(value.begin());
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.pop_back();
  }
  zone = ZoneInfo{};
  if (value.empty() || value == "local") {
    zone.local = true;
    return true;
  }
  if (value == "utc" || value == "gmt" || value == "z") {
    zone.local = false;
    zone.offset_seconds = 0;
    return true;
  }
  std::string rest = value;
  if (rest.rfind("utc", 0) == 0) {
    rest = rest.substr(3);
  } else if (rest.rfind("gmt", 0) == 0) {
    rest = rest.substr(3);
  }
  if (rest.empty()) {
    zone.local = false;
    zone.offset_seconds = 0;
    return true;
  }
  if (rest[0] != '+' && rest[0] != '-') {
    message = "unsupported timezone '" + text +
              "'; use local, UTC, or UTC+HH:MM";
    return false;
  }
  const int sign = rest[0] == '+' ? 1 : -1;
  const std::string digits = rest.substr(1);
  int hours = 0;
  int minutes = 0;
  const std::size_t colon = digits.find(':');
  if (colon != std::string::npos) {
    const std::string hour_text = digits.substr(0, colon);
    const std::string minute_text = digits.substr(colon + 1);
    if (!IsAllDigits(hour_text) || hour_text.size() > 2 ||
        !IsAllDigits(minute_text) || minute_text.size() != 2) {
      message = "invalid timezone offset '" + text + "'";
      return false;
    }
    hours = std::stoi(hour_text);
    minutes = std::stoi(minute_text);
  } else if (digits.size() == 1 || digits.size() == 2) {
    if (!IsAllDigits(digits)) {
      message = "invalid timezone offset '" + text + "'";
      return false;
    }
    hours = std::stoi(digits);
  } else if (digits.size() == 3 || digits.size() == 4) {
    if (!IsAllDigits(digits)) {
      message = "invalid timezone offset '" + text + "'";
      return false;
    }
    if (digits.size() == 3) {
      hours = digits[0] - '0';
      minutes = (digits[1] - '0') * 10 + (digits[2] - '0');
    } else {
      hours = (digits[0] - '0') * 10 + (digits[1] - '0');
      minutes = (digits[2] - '0') * 10 + (digits[3] - '0');
    }
  } else {
    message = "invalid timezone offset '" + text + "'";
    return false;
  }
  if (hours > 14 || minutes > 59 || (hours == 14 && minutes > 0)) {
    message = "timezone offset out of range in '" + text + "'";
    return false;
  }
  zone.local = false;
  zone.offset_seconds =
      sign * (hours * kSecondsPerHour + minutes * kSecondsPerMinute);
  return true;
}

struct CivilTime {
  int year = 1970;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  int second = 0;
};

// Howard Hinnant's civil-date algorithms (proleptic Gregorian, 1970-01-01 = 0).
std::int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2 ? 1 : 0;
  const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy =
      (153U * (month + (month > 2 ? static_cast<unsigned>(-3) : 9U)) + 2U) /
          5U +
      day - 1U;
  const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

void CivilFromDays(std::int64_t days, int& year, unsigned& month,
                   unsigned& day) {
  days += 719468;
  const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(days - era * 146097);
  const unsigned yoe =
      (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
  const int y = static_cast<int>(yoe) + static_cast<int>(era * 400);
  const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
  const unsigned mp = (5U * doy + 2U) / 153U;
  day = doy - (153U * mp + 2U) / 5U + 1U;
  month = mp + (mp < 10U ? 3U : static_cast<unsigned>(-9));
  year = y + (month <= 2U ? 1 : 0);
}

// 0 = Sunday ... 6 = Saturday; 1970-01-01 was a Thursday (4).
int WeekdayFromDays(std::int64_t days) {
  const std::int64_t value = (days + 4) % 7;
  return static_cast<int>(value < 0 ? value + 7 : value);
}

bool DecomposeEpoch(std::int64_t epoch_seconds, const ZoneInfo& zone,
                    CivilTime& out) {
  std::tm tm{};
  if (zone.local) {
    const std::time_t time = static_cast<std::time_t>(epoch_seconds);
    if (localtime_s(&tm, &time) != 0) {
      return false;
    }
  } else {
    const std::time_t time =
        static_cast<std::time_t>(epoch_seconds + zone.offset_seconds);
    if (gmtime_s(&tm, &time) != 0) {
      return false;
    }
  }
  out.year = tm.tm_year + 1900;
  out.month = tm.tm_mon + 1;
  out.day = tm.tm_mday;
  out.hour = tm.tm_hour;
  out.minute = tm.tm_min;
  out.second = tm.tm_sec;
  return true;
}

bool ComposeEpoch(const CivilTime& civil, const ZoneInfo& zone,
                  std::int64_t& out) {
  std::tm tm{};
  tm.tm_year = civil.year - 1900;
  tm.tm_mon = civil.month - 1;
  tm.tm_mday = civil.day;
  tm.tm_hour = civil.hour;
  tm.tm_min = civil.minute;
  tm.tm_sec = civil.second;
  if (zone.local) {
    tm.tm_isdst = -1;
    const std::time_t time = std::mktime(&tm);
    if (time == static_cast<std::time_t>(-1)) {
      return false;
    }
    out = static_cast<std::int64_t>(time);
    return true;
  }
  tm.tm_isdst = 0;
  const std::time_t time = _mkgmtime(&tm);
  if (time == static_cast<std::time_t>(-1)) {
    return false;
  }
  out = static_cast<std::int64_t>(time) - zone.offset_seconds;
  return true;
}

std::int64_t CountOccurrences(const Schedule& schedule, TimePoint first,
                              TimePoint now) {
  const std::int64_t first_seconds = ToEpochSeconds(first);
  const std::int64_t now_seconds = ToEpochSeconds(now);
  if (now_seconds < first_seconds) {
    return 0;
  }
  if (schedule.kind == ScheduleKind::Interval) {
    const std::int64_t interval =
        schedule.interval_seconds > 0 ? schedule.interval_seconds : 1;
    return (now_seconds - first_seconds) / interval + 1;
  }
  std::int64_t count = 1;
  TimePoint cursor = first;
  while (count < kMaxCountedOccurrences) {
    const auto next = NextRunAfter(schedule, cursor, nullptr);
    if (!next.has_value() || *next > now) {
      break;
    }
    ++count;
    cursor = *next;
  }
  return count;
}

// ---------------------------------------------------------------------------
// Watch filter helpers
// ---------------------------------------------------------------------------

struct PreparedWatch {
  FsPath root;
  std::vector<std::string> path_rules;  // normalised absolute paths or globs
  std::vector<std::string> name_globs;  // built-in temp + custom name globs
};

PreparedWatch PrepareWatch(const WatchSpec& spec) {
  PreparedWatch prepared;
  prepared.root = NormalizeFsPath(Utf8ToPath(spec.path), FsPath());
  for (const auto& rule : spec.ignore_paths) {
    if (rule.empty()) {
      continue;
    }
    if (ContainsWildcard(rule)) {
      prepared.path_rules.push_back(rule);
    } else {
      prepared.path_rules.push_back(
          PathToUtf8(NormalizeFsPath(Utf8ToPath(rule), prepared.root)));
    }
  }
  for (const auto& rule : spec.exclude_dirs) {
    if (rule.empty()) {
      continue;
    }
    if (ContainsWildcard(rule)) {
      prepared.path_rules.push_back(rule);
    } else {
      prepared.path_rules.push_back(
          PathToUtf8(NormalizeFsPath(Utf8ToPath(rule), prepared.root)));
    }
  }
  for (const auto& pattern : BuiltinTempPatterns()) {
    prepared.name_globs.push_back(pattern);
  }
  for (const auto& pattern : spec.ignore_patterns) {
    if (!pattern.empty()) {
      prepared.name_globs.push_back(pattern);
    }
  }
  return prepared;
}

bool RuleMatchesPath(const std::string& rule, const FsPath& normalized_path,
                     const std::string& utf8_path) {
  if (ContainsWildcard(rule)) {
    const std::string name = PathToUtf8(normalized_path.filename());
    return MatchGlob(rule, utf8_path) || MatchGlob(rule, name);
  }
  const std::wstring rule_wide = Utf8ToPath(rule).wstring();
  return WidePathWithin(normalized_path.wstring(), rule_wide);
}

bool ExcludedByPathRules(const PreparedWatch& prepared, const FsPath& path,
                         const std::string& utf8_path) {
  for (const auto& rule : prepared.path_rules) {
    if (RuleMatchesPath(rule, path, utf8_path)) {
      return true;
    }
  }
  return false;
}

bool IgnoredFileName(const PreparedWatch& prepared, const std::string& name) {
  for (const auto& pattern : prepared.name_globs) {
    if (MatchGlob(pattern, name)) {
      return true;
    }
  }
  return false;
}

void ScanDirectory(const PreparedWatch& prepared, const FsPath& directory,
                   bool recursive, Snapshot& out) {
  std::error_code ec;
  std::filesystem::directory_iterator iterator(
      directory, std::filesystem::directory_options::skip_permission_denied,
      ec);
  if (ec) {
    return;
  }
  const std::filesystem::directory_iterator end;
  for (; iterator != end; iterator.increment(ec)) {
    if (ec) {
      break;
    }
    const FsPath& path = iterator->path();
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
      continue;
    }
    const DWORD attributes = data.dwFileAttributes;
    if ((attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
      continue;
    }
    // Never follow reparse points: avoids loops and escaping the watched tree.
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      continue;
    }
    const std::string utf8 = PathToUtf8(path);
    if (ExcludedByPathRules(prepared, path, utf8)) {
      continue;
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      if (recursive) {
        ScanDirectory(prepared, path, recursive, out);
      }
      continue;
    }
    if (IgnoredFileName(prepared, PathToUtf8(path.filename()))) {
      continue;
    }
    FileStamp stamp;
    stamp.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
                 data.nFileSizeLow;
    const std::uint64_t file_time =
        (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
        data.ftLastWriteTime.dwLowDateTime;
    stamp.mtime_ms =
        static_cast<std::int64_t>(static_cast<std::int64_t>(file_time) -
                                  kFileTimeUnixEpoch) /
        10000;
    out[utf8] = stamp;
  }
}

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------

using json = nlohmann::json;

bool JsonGetString(const json& object, const char* key, std::string& out,
                   bool required, std::string& message) {
  if (!object.contains(key) || object[key].is_null()) {
    if (required) {
      message = std::string("missing required string field '") + key + "'";
      return false;
    }
    return true;
  }
  if (!object[key].is_string()) {
    message = std::string("field '") + key + "' must be a string";
    return false;
  }
  out = object[key].get<std::string>();
  return true;
}

bool JsonGetBool(const json& object, const char* key, bool& out,
                 std::string& message) {
  if (!object.contains(key) || object[key].is_null()) {
    return true;
  }
  if (!object[key].is_boolean()) {
    message = std::string("field '") + key + "' must be a boolean";
    return false;
  }
  out = object[key].get<bool>();
  return true;
}

bool JsonGetInt64(const json& object, const char* key, std::int64_t& out,
                  std::string& message) {
  if (!object.contains(key) || object[key].is_null()) {
    return true;
  }
  const json& value = object[key];
  if (value.is_number_unsigned()) {
    const std::uint64_t raw = value.get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max())) {
      message = std::string("field '") + key + "' is out of range";
      return false;
    }
    out = static_cast<std::int64_t>(raw);
    return true;
  }
  if (value.is_number_integer()) {
    out = value.get<std::int64_t>();
    return true;
  }
  message = std::string("field '") + key + "' must be an integer";
  return false;
}

bool JsonGetStringArray(const json& object, const char* key,
                        std::vector<std::string>& out,
                        std::string& message) {
  if (!object.contains(key) || object[key].is_null()) {
    return true;
  }
  if (!object[key].is_array()) {
    message = std::string("field '") + key + "' must be an array of strings";
    return false;
  }
  for (const auto& item : object[key]) {
    if (!item.is_string()) {
      message = std::string("field '") + key + "' must be an array of strings";
      return false;
    }
    out.push_back(item.get<std::string>());
  }
  return true;
}

json StampToJson(const FileStamp& stamp) {
  json value;
  value["size"] = stamp.size;
  value["mtime_ms"] = stamp.mtime_ms;
  return value;
}

bool ReadStamp(const json& value, FileStamp& out, std::string& message) {
  if (!value.is_object()) {
    message = "file stamp must be an object";
    return false;
  }
  if (!value.contains("size") || !value.contains("mtime_ms")) {
    message = "file stamp requires size and mtime_ms";
    return false;
  }
  std::int64_t size = 0;
  if (!JsonGetInt64(value, "size", size, message)) {
    return false;
  }
  if (size < 0) {
    message = "file stamp size must not be negative";
    return false;
  }
  out.size = static_cast<std::uint64_t>(size);
  if (!JsonGetInt64(value, "mtime_ms", out.mtime_ms, message)) {
    return false;
  }
  return true;
}

std::string NormalizePolicyText(std::string value) {
  value = LowerAscii(value);
  for (char& ch : value) {
    if (ch == '-') {
      ch = '_';
    }
  }
  return value;
}

}  // namespace

// ===========================================================================
// Time helpers
// ===========================================================================

std::int64_t ToEpochSeconds(TimePoint time) {
  return std::chrono::duration_cast<std::chrono::seconds>(
             time.time_since_epoch())
      .count();
}

std::int64_t ToEpochMillis(TimePoint time) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             time.time_since_epoch())
      .count();
}

TimePoint FromEpochSeconds(std::int64_t seconds) {
  return TimePoint(std::chrono::seconds(seconds));
}

TimePoint FromEpochMillis(std::int64_t millis) {
  return TimePoint(std::chrono::milliseconds(millis));
}

// ===========================================================================
// AUTO-002: schedules
// ===========================================================================

bool ValidateSchedule(const Schedule& schedule, std::string& code,
                      std::string& message) {
  ZoneInfo zone;
  if (!ParseTimezone(schedule.timezone, zone, message)) {
    code = "invalid_timezone";
    return false;
  }
  if (schedule.kind == ScheduleKind::Interval) {
    if (schedule.interval_seconds <= 0) {
      code = "invalid_interval";
      message = "interval_seconds must be positive";
      return false;
    }
    return true;
  }
  if (schedule.kind == ScheduleKind::Cron) {
    CronFields fields;
    if (!ParseCronExpression(schedule.cron, fields, message)) {
      code = "invalid_cron";
      return false;
    }
    return true;
  }
  code = "invalid_schedule";
  message = "unsupported schedule kind";
  return false;
}

std::optional<TimePoint> NextRunAfter(const Schedule& schedule,
                                      TimePoint after,
                                      std::string* error) {
  auto fail = [&](const std::string& code) -> std::optional<TimePoint> {
    if (error != nullptr) {
      *error = code;
    }
    return std::nullopt;
  };
  std::string code;
  std::string message;
  if (!ValidateSchedule(schedule, code, message)) {
    return fail(code);
  }
  const std::int64_t after_seconds = ToEpochSeconds(after);
  if (schedule.kind == ScheduleKind::Interval) {
    if (after_seconds >
        std::numeric_limits<std::int64_t>::max() - schedule.interval_seconds) {
      return fail("no_next_run");
    }
    return FromEpochSeconds(after_seconds + schedule.interval_seconds);
  }
  CronFields fields;
  if (!ParseCronExpression(schedule.cron, fields, message)) {
    return fail("invalid_cron");
  }
  ZoneInfo zone;
  if (!ParseTimezone(schedule.timezone, zone, message)) {
    return fail("invalid_timezone");
  }
  CivilTime start;
  if (!DecomposeEpoch(after_seconds, zone, start)) {
    return fail("no_next_run");
  }
  const std::int64_t start_days =
      DaysFromCivil(start.year, static_cast<unsigned>(start.month),
                    static_cast<unsigned>(start.day));
  for (int offset = 0; offset <= kCronHorizonDays; ++offset) {
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    CivilFromDays(start_days + offset, year, month, day);
    if (((fields.months >> month) & 1ULL) == 0) {
      continue;
    }
    const int weekday = WeekdayFromDays(start_days + offset);
    const bool dom_match = ((fields.days_of_month >> day) & 1ULL) != 0;
    const bool dow_match = ((fields.days_of_week >> weekday) & 1ULL) != 0;
    bool day_match = true;
    if (fields.dom_restricted && fields.dow_restricted) {
      day_match = dom_match || dow_match;
    } else if (fields.dom_restricted) {
      day_match = dom_match;
    } else if (fields.dow_restricted) {
      day_match = dow_match;
    }
    if (!day_match) {
      continue;
    }
    for (int hour = 0; hour < 24; ++hour) {
      if (((fields.hours >> hour) & 1ULL) == 0) {
        continue;
      }
      for (int minute = 0; minute < 60; ++minute) {
        if (((fields.minutes >> minute) & 1ULL) == 0) {
          continue;
        }
        CivilTime candidate;
        candidate.year = year;
        candidate.month = static_cast<int>(month);
        candidate.day = static_cast<int>(day);
        candidate.hour = hour;
        candidate.minute = minute;
        candidate.second = 0;
        std::int64_t epoch = 0;
        if (!ComposeEpoch(candidate, zone, epoch)) {
          continue;
        }
        if (epoch <= after_seconds) {
          continue;
        }
        CivilTime check;
        if (!DecomposeEpoch(epoch, zone, check)) {
          continue;
        }
        // Skip local wall-clock times that do not exist (DST spring-forward).
        if (check.year != candidate.year || check.month != candidate.month ||
            check.day != candidate.day || check.hour != hour ||
            check.minute != minute) {
          continue;
        }
        return FromEpochSeconds(epoch);
      }
    }
  }
  return fail("no_next_run");
}

std::optional<TimePoint> ComputeNextRun(const Task& task, TimePoint after,
                                        std::string* error) {
  auto fail = [&](const std::string& code) -> std::optional<TimePoint> {
    if (error != nullptr) {
      *error = code;
    }
    return std::nullopt;
  };
  std::string code;
  std::string message;
  if (!ValidateSchedule(task.schedule, code, message)) {
    return fail(code);
  }
  if (task.schedule.kind == ScheduleKind::Cron) {
    return NextRunAfter(task.schedule, after, error);
  }
  const std::int64_t interval = task.schedule.interval_seconds;
  const std::int64_t after_seconds = ToEpochSeconds(after);
  std::optional<std::int64_t> anchor;
  if (task.next_run.has_value()) {
    anchor = ToEpochSeconds(*task.next_run);
  } else if (task.last_run.has_value()) {
    anchor = ToEpochSeconds(*task.last_run) + interval;
  }
  if (!anchor.has_value()) {
    if (after_seconds >
        std::numeric_limits<std::int64_t>::max() - interval) {
      return fail("no_next_run");
    }
    return FromEpochSeconds(after_seconds + interval);
  }
  if (*anchor > after_seconds) {
    return FromEpochSeconds(*anchor);
  }
  const std::int64_t difference = after_seconds - *anchor;
  const std::int64_t steps = difference / interval + 1;
  if (steps >
      (std::numeric_limits<std::int64_t>::max() - *anchor) / interval) {
    return fail("no_next_run");
  }
  return FromEpochSeconds(*anchor + steps * interval);
}

AdvanceResult Advance(Task& task, TimePoint now) {
  AdvanceResult result;
  if (!task.enabled) {
    result.next_run = task.next_run;
    return result;
  }
  std::string code;
  std::string message;
  if (!ValidateSchedule(task.schedule, code, message)) {
    result.ok = false;
    result.code = code;
    result.message = message;
    result.next_run = task.next_run;
    return result;
  }
  if (!task.next_run.has_value()) {
    std::string error;
    const auto next = ComputeNextRun(task, now, &error);
    if (!next.has_value()) {
      result.ok = false;
      result.code = error.empty() ? "no_next_run" : error;
      result.message = "cannot compute next run";
      return result;
    }
    task.next_run = *next;
    result.initialized = true;
    result.next_run = task.next_run;
    return result;
  }
  if (*task.next_run > now) {
    result.next_run = task.next_run;
    return result;
  }

  const TimePoint scheduled = *task.next_run;
  result.due = true;
  result.scheduled_for = scheduled;

  std::string error;
  const auto next = ComputeNextRun(task, now, &error);
  if (!next.has_value()) {
    result.ok = false;
    result.code = error.empty() ? "no_next_run" : error;
    result.message = "cannot compute next run";
    return result;
  }

  const std::int64_t grace = std::max<std::int64_t>(0, task.misfire_grace_seconds);
  const bool beyond_grace = (now - scheduled) > std::chrono::seconds(grace);
  const std::int64_t due_count = CountOccurrences(task.schedule, scheduled, now);

  if (!beyond_grace) {
    result.fired = true;
    result.missed = false;
    result.skipped_occurrences = 0;
    task.last_run = now;
  } else {
    result.missed = true;
    if (task.missed_policy == MissedPolicy::MisfireOnce) {
      result.fired = true;
      result.skipped_occurrences = due_count > 0 ? due_count - 1 : 0;
      task.last_run = now;
    } else {
      result.fired = false;
      result.skipped_occurrences = due_count;
    }
  }
  task.next_run = *next;
  result.next_run = task.next_run;
  return result;
}

std::vector<std::string> DueTasks(const std::vector<Task>& tasks,
                                  TimePoint now) {
  std::vector<std::string> due;
  for (const auto& task : tasks) {
    Task copy = task;
    const AdvanceResult result = Advance(copy, now);
    if (result.ok && result.fired) {
      due.push_back(task.id);
    }
  }
  return due;
}

// ===========================================================================
// Task JSON
// ===========================================================================

json ScheduleToJson(const Schedule& schedule) {
  json value;
  if (schedule.kind == ScheduleKind::Interval) {
    value["kind"] = "interval";
    value["interval_seconds"] = schedule.interval_seconds;
  } else {
    value["kind"] = "cron";
    value["cron"] = schedule.cron;
  }
  value["timezone"] = schedule.timezone;
  return value;
}

bool ScheduleFromJson(const json& value, Schedule& out, std::string& code,
                      std::string& message) {
  code = "invalid_schedule";
  Schedule schedule;
  if (value.is_string()) {
    schedule.kind = ScheduleKind::Cron;
    schedule.cron = value.get<std::string>();
    if (!ValidateSchedule(schedule, code, message)) {
      return false;
    }
    out = schedule;
    return true;
  }
  if (!value.is_object()) {
    message = "schedule must be an object or a cron string";
    return false;
  }
  std::string kind;
  if (value.contains("kind") && !value["kind"].is_null()) {
    if (!value["kind"].is_string()) {
      message = "field 'kind' must be a string";
      return false;
    }
    kind = LowerAscii(value["kind"].get<std::string>());
  } else if (value.contains("cron") || value.contains("expression")) {
    kind = "cron";
  } else if (value.contains("interval_seconds") ||
             value.contains("interval_minutes") ||
             value.contains("interval_count")) {
    kind = "interval";
  } else {
    message = "schedule kind is required";
    return false;
  }
  if (kind == "cron") {
    schedule.kind = ScheduleKind::Cron;
    if (value.contains("cron") && !value["cron"].is_null()) {
      if (!JsonGetString(value, "cron", schedule.cron, true, message)) {
        code = "invalid_cron";
        return false;
      }
    } else if (value.contains("expression") && !value["expression"].is_null()) {
      if (!JsonGetString(value, "expression", schedule.cron, true, message)) {
        code = "invalid_cron";
        return false;
      }
    } else {
      code = "invalid_cron";
      message = "cron schedule requires a 'cron' expression";
      return false;
    }
    if (!JsonGetString(value, "timezone", schedule.timezone, false, message)) {
      code = "invalid_timezone";
      return false;
    }
  } else if (kind == "interval") {
    schedule.kind = ScheduleKind::Interval;
    std::int64_t seconds = 0;
    if (value.contains("interval_seconds") &&
        !value["interval_seconds"].is_null()) {
      if (!JsonGetInt64(value, "interval_seconds", seconds, message)) {
        code = "invalid_interval";
        return false;
      }
    } else if (value.contains("interval_minutes") &&
               !value["interval_minutes"].is_null()) {
      std::int64_t minutes = 0;
      if (!JsonGetInt64(value, "interval_minutes", minutes, message)) {
        code = "invalid_interval";
        return false;
      }
      if (minutes <= 0 ||
          minutes > std::numeric_limits<std::int64_t>::max() / 60) {
        code = "invalid_interval";
        message = "interval_minutes is out of range";
        return false;
      }
      seconds = minutes * 60;
    } else if (value.contains("interval_count") &&
               !value["interval_count"].is_null()) {
      std::int64_t count = 0;
      if (!JsonGetInt64(value, "interval_count", count, message)) {
        code = "invalid_interval";
        return false;
      }
      std::string unit = "seconds";
      if (!JsonGetString(value, "interval_unit", unit, false, message)) {
        code = "invalid_interval";
        return false;
      }
      unit = LowerAscii(unit);
      std::int64_t multiplier = 0;
      if (unit == "s" || unit == "sec" || unit == "second" ||
          unit == "seconds") {
        multiplier = 1;
      } else if (unit == "m" || unit == "min" || unit == "minute" ||
                 unit == "minutes") {
        multiplier = 60;
      } else {
        code = "invalid_interval";
        message = "unsupported interval_unit '" + unit + "'";
        return false;
      }
      if (count <= 0 ||
          count > std::numeric_limits<std::int64_t>::max() / multiplier) {
        code = "invalid_interval";
        message = "interval_count is out of range";
        return false;
      }
      seconds = count * multiplier;
    } else {
      code = "invalid_interval";
      message =
          "interval schedule requires interval_seconds, interval_minutes, or "
          "interval_count + interval_unit";
      return false;
    }
    schedule.interval_seconds = seconds;
    if (!JsonGetString(value, "timezone", schedule.timezone, false, message)) {
      code = "invalid_timezone";
      return false;
    }
  } else {
    message = "unsupported schedule kind '" + kind + "'";
    return false;
  }
  if (!ValidateSchedule(schedule, code, message)) {
    return false;
  }
  out = schedule;
  code.clear();
  message.clear();
  return true;
}

json TaskToJson(const Task& task) {
  json value;
  value["id"] = task.id;
  value["name"] = task.name;
  value["paths"] = task.paths;
  value["rules_json"] = task.rules;
  value["output"] = task.output;
  value["conflict"] = task.conflict;
  value["schedule"] = ScheduleToJson(task.schedule);
  value["missed_policy"] =
      task.missed_policy == MissedPolicy::MisfireOnce ? "misfire_once" : "skip";
  value["misfire_grace_seconds"] = task.misfire_grace_seconds;
  value["enabled"] = task.enabled;
  if (task.last_run.has_value()) {
    value["last_run"] = ToEpochSeconds(*task.last_run);
  }
  if (task.next_run.has_value()) {
    value["next_run"] = ToEpochSeconds(*task.next_run);
  }
  return value;
}

bool TaskFromJson(const json& value, Task& out, std::string& code,
                  std::string& message) {
  code = "invalid_task";
  if (!value.is_object()) {
    message = "task must be an object";
    return false;
  }
  Task task;
  if (!JsonGetString(value, "id", task.id, true, message)) {
    return false;
  }
  if (task.id.empty()) {
    message = "task id must not be empty";
    return false;
  }
  if (!JsonGetString(value, "name", task.name, false, message)) {
    return false;
  }
  if (value.contains("paths") && !value["paths"].is_null()) {
    if (!value["paths"].is_array()) {
      message = "field 'paths' must be an array of strings";
      return false;
    }
    for (const auto& item : value["paths"]) {
      if (!item.is_string()) {
        message = "field 'paths' must be an array of strings";
        return false;
      }
      const std::string path = item.get<std::string>();
      if (path.empty()) {
        message = "task paths must not contain empty strings";
        return false;
      }
      task.paths.push_back(path);
    }
  } else if (value.contains("path") && !value["path"].is_null()) {
    if (!value["path"].is_string()) {
      message = "field 'path' must be a string";
      return false;
    }
    const std::string path = value["path"].get<std::string>();
    if (!path.empty()) {
      task.paths.push_back(path);
    }
  }
  const json* rules = nullptr;
  if (value.contains("rules_json") && !value["rules_json"].is_null()) {
    rules = &value["rules_json"];
  } else if (value.contains("rules") && !value["rules"].is_null()) {
    rules = &value["rules"];
  }
  if (rules != nullptr) {
    if (!rules->is_array()) {
      message = "field 'rules_json' must be a JSON array";
      return false;
    }
    task.rules = *rules;
  }
  if (value.contains("output") && !value["output"].is_null()) {
    if (!value["output"].is_object()) {
      message = "field 'output' must be a JSON object";
      return false;
    }
    task.output = value["output"];
  }
  if (value.contains("conflict") && !value["conflict"].is_null()) {
    if (!value["conflict"].is_object()) {
      message = "field 'conflict' must be a JSON object";
      return false;
    }
    task.conflict = value["conflict"];
  }
  if (!value.contains("schedule") || value["schedule"].is_null()) {
    message = "field 'schedule' is required";
    return false;
  }
  if (!ScheduleFromJson(value["schedule"], task.schedule, code, message)) {
    return false;
  }
  std::string policy = "skip";
  if (!JsonGetString(value, "missed_policy", policy, false, message)) {
    code = "invalid_task";
    return false;
  }
  const std::string normalized_policy = NormalizePolicyText(policy);
  if (normalized_policy == "skip") {
    task.missed_policy = MissedPolicy::Skip;
  } else if (normalized_policy == "misfire_once") {
    task.missed_policy = MissedPolicy::MisfireOnce;
  } else {
    code = "invalid_task";
    message = "unsupported missed_policy '" + policy + "'";
    return false;
  }
  if (!JsonGetInt64(value, "misfire_grace_seconds",
                    task.misfire_grace_seconds, message)) {
    code = "invalid_task";
    return false;
  }
  if (task.misfire_grace_seconds < 0) {
    code = "invalid_task";
    message = "misfire_grace_seconds must not be negative";
    return false;
  }
  if (!JsonGetBool(value, "enabled", task.enabled, message)) {
    code = "invalid_task";
    return false;
  }
  auto read_time = [&](const char* key,
                       std::optional<TimePoint>& target) -> bool {
    if (!value.contains(key) || value[key].is_null()) {
      return true;
    }
    if (!value[key].is_number_integer() && !value[key].is_number_unsigned()) {
      code = "invalid_task";
      message = std::string("field '") + key +
                "' must be Unix epoch seconds (integer)";
      return false;
    }
    std::int64_t seconds = 0;
    if (!JsonGetInt64(value, key, seconds, message)) {
      code = "invalid_task";
      return false;
    }
    target = FromEpochSeconds(seconds);
    return true;
  };
  if (!read_time("last_run", task.last_run) ||
      !read_time("next_run", task.next_run)) {
    return false;
  }
  out = std::move(task);
  code.clear();
  message.clear();
  return true;
}

json TasksToJson(const std::vector<Task>& tasks) {
  json value;
  value["version"] = 1;
  value["tasks"] = json::array();
  for (const auto& task : tasks) {
    value["tasks"].push_back(TaskToJson(task));
  }
  return value;
}

bool TasksFromJson(const json& value, std::vector<Task>& out, std::string& code,
                   std::string& message) {
  code = "invalid_tasks";
  const json* array = nullptr;
  if (value.is_array()) {
    array = &value;
  } else if (value.is_object() && value.contains("tasks") &&
             value["tasks"].is_array()) {
    array = &value["tasks"];
  } else {
    message = "expected a task array or an object with a 'tasks' array";
    return false;
  }
  std::vector<Task> result;
  std::vector<std::string> ids;
  for (std::size_t index = 0; index < array->size(); ++index) {
    Task task;
    if (!TaskFromJson((*array)[index], task, code, message)) {
      message = "task[" + std::to_string(index) + "]: " + message;
      return false;
    }
    if (std::find(ids.begin(), ids.end(), task.id) != ids.end()) {
      code = "duplicate_task_id";
      message = "duplicate task id: " + task.id;
      return false;
    }
    ids.push_back(task.id);
    result.push_back(std::move(task));
  }
  out = std::move(result);
  code.clear();
  message.clear();
  return true;
}

// ===========================================================================
// AUTO-003: directory watch
// ===========================================================================

const char* WatchEventKindName(WatchEventKind kind) {
  switch (kind) {
    case WatchEventKind::Added:
      return "added";
    case WatchEventKind::Modified:
      return "modified";
    case WatchEventKind::Removed:
      return "removed";
  }
  return "unknown";
}

const std::vector<std::string>& BuiltinTempPatterns() {
  static const std::vector<std::string> patterns = {
      "~$*",       "*.tmp",     "*.temp",   "*.crdownload",
      "*.part",    "*.partial", "*.download", ".DS_Store",
      "Thumbs.db", "desktop.ini", "*.swp",  "*.swo",
      ".~lock.*",
  };
  return patterns;
}

bool MatchGlob(const std::string& pattern, const std::string& text) {
  return GlobMatchImpl(pattern, text);
}

bool IsTempFileName(const std::string& name) {
  for (const auto& pattern : BuiltinTempPatterns()) {
    if (GlobMatchImpl(pattern, name)) {
      return true;
    }
  }
  return false;
}

bool IsHiddenOrSystemPath(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  const DWORD attributes = GetFileAttributesW(Utf8ToPath(path).c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  return (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
}

bool IsPathIgnored(const WatchSpec& spec, const std::string& path) {
  if (path.empty()) {
    return false;
  }
  const PreparedWatch prepared = PrepareWatch(spec);
  const FsPath normalized = NormalizeFsPath(Utf8ToPath(path), FsPath());
  const std::string utf8 = PathToUtf8(normalized);
  if (ExcludedByPathRules(prepared, normalized, utf8)) {
    return true;
  }
  return IgnoredFileName(prepared, PathToUtf8(normalized.filename()));
}

bool TakeSnapshot(const WatchSpec& spec, Snapshot& out, std::string& code,
                  std::string& message) {
  out.clear();
  if (spec.path.empty()) {
    code = "watch_path_invalid";
    message = "watch path is empty";
    return false;
  }
  const PreparedWatch prepared = PrepareWatch(spec);
  const DWORD root_attributes = GetFileAttributesW(prepared.root.c_str());
  if (root_attributes == INVALID_FILE_ATTRIBUTES) {
    code = "watch_path_unavailable";
    message = "watch path is not accessible: " + spec.path;
    return false;
  }
  if ((root_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    code = "watch_path_unavailable";
    message = "watch path is not a directory: " + spec.path;
    return false;
  }
  const std::string root_utf8 = PathToUtf8(prepared.root);
  if (ExcludedByPathRules(prepared, prepared.root, root_utf8)) {
    return true;  // the whole watched root is excluded
  }
  ScanDirectory(prepared, prepared.root, spec.recursive, out);
  return true;
}

std::vector<WatchEvent> Diff(const Snapshot& prev, const Snapshot& current,
                             TimePoint now) {
  std::vector<WatchEvent> events;
  auto prev_it = prev.begin();
  auto current_it = current.begin();
  while (prev_it != prev.end() || current_it != current.end()) {
    if (current_it == current.end() ||
        (prev_it != prev.end() && prev_it->first < current_it->first)) {
      WatchEvent event;
      event.kind = WatchEventKind::Removed;
      event.path = prev_it->first;
      event.had_before = true;
      event.before = prev_it->second;
      event.has_after = false;
      event.detected_at = now;
      events.push_back(std::move(event));
      ++prev_it;
    } else if (prev_it == prev.end() || current_it->first < prev_it->first) {
      WatchEvent event;
      event.kind = WatchEventKind::Added;
      event.path = current_it->first;
      event.had_before = false;
      event.has_after = true;
      event.after = current_it->second;
      event.detected_at = now;
      events.push_back(std::move(event));
      ++current_it;
    } else {
      if (!(prev_it->second == current_it->second)) {
        WatchEvent event;
        event.kind = WatchEventKind::Modified;
        event.path = current_it->first;
        event.had_before = true;
        event.before = prev_it->second;
        event.has_after = true;
        event.after = current_it->second;
        event.detected_at = now;
        events.push_back(std::move(event));
      }
      ++prev_it;
      ++current_it;
    }
  }
  return events;
}

std::vector<WatchEvent> Diff(const WatchSpec& spec, const Snapshot& prev,
                             const Snapshot& current, TimePoint now,
                             const std::vector<SelfWriteIgnore>& self_writes) {
  const std::int64_t now_ms = ToEpochMillis(now);
  if (spec.ignore_until_ms > 0 && now_ms <= spec.ignore_until_ms) {
    return {};
  }
  const PreparedWatch prepared = PrepareWatch(spec);
  std::vector<WatchEvent> filtered;
  for (auto& event : Diff(prev, current, now)) {
    const FsPath path = NormalizeFsPath(Utf8ToPath(event.path), FsPath());
    const std::string utf8 = PathToUtf8(path);
    if (ExcludedByPathRules(prepared, path, utf8)) {
      continue;
    }
    if (IgnoredFileName(prepared, PathToUtf8(path.filename()))) {
      continue;
    }
    bool ignored_by_self_write = false;
    for (const auto& entry : self_writes) {
      if (now_ms <= entry.until_ms && RuleMatchesPath(entry.path, path, utf8)) {
        ignored_by_self_write = true;
        break;
      }
    }
    if (ignored_by_self_write) {
      continue;
    }
    filtered.push_back(std::move(event));
  }
  return filtered;
}

json SnapshotToJson(const Snapshot& snapshot) {
  json entries = json::object();
  for (const auto& [path, stamp] : snapshot) {
    entries[path] = StampToJson(stamp);
  }
  json value;
  value["version"] = 1;
  value["entries"] = std::move(entries);
  return value;
}

bool SnapshotFromJson(const json& value, Snapshot& out, std::string& code,
                      std::string& message) {
  code = "invalid_snapshot";
  if (!value.is_object()) {
    message = "snapshot must be an object";
    return false;
  }
  const json* entries = &value;
  if (value.contains("entries")) {
    if (!value["entries"].is_object()) {
      message = "snapshot 'entries' must be an object";
      return false;
    }
    entries = &value["entries"];
  }
  Snapshot result;
  for (auto it = entries->begin(); it != entries->end(); ++it) {
    const std::string& path = it.key();
    if (path.empty()) {
      message = "snapshot path must not be empty";
      return false;
    }
    FileStamp stamp;
    if (!ReadStamp(it.value(), stamp, message)) {
      message = "snapshot entry '" + path + "': " + message;
      return false;
    }
    result[path] = stamp;
  }
  out = std::move(result);
  code.clear();
  message.clear();
  return true;
}

json WatchSpecToJson(const WatchSpec& spec) {
  json value;
  value["id"] = spec.id;
  value["path"] = spec.path;
  value["recursive"] = spec.recursive;
  value["debounce_ms"] = spec.debounce_ms;
  value["enabled"] = spec.enabled;
  value["ignore_paths"] = spec.ignore_paths;
  value["exclude_dirs"] = spec.exclude_dirs;
  value["ignore_patterns"] = spec.ignore_patterns;
  value["ignore_until_ms"] = spec.ignore_until_ms;
  return value;
}

bool WatchSpecFromJson(const json& value, WatchSpec& out, std::string& code,
                       std::string& message) {
  code = "invalid_watch_spec";
  if (!value.is_object()) {
    message = "watch spec must be an object";
    return false;
  }
  WatchSpec spec;
  if (!JsonGetString(value, "path", spec.path, true, message)) {
    return false;
  }
  if (spec.path.empty()) {
    message = "watch path must not be empty";
    return false;
  }
  if (!JsonGetString(value, "id", spec.id, false, message)) {
    return false;
  }
  if (!JsonGetBool(value, "recursive", spec.recursive, message)) {
    return false;
  }
  if (!JsonGetBool(value, "enabled", spec.enabled, message)) {
    return false;
  }
  if (!JsonGetInt64(value, "debounce_ms", spec.debounce_ms, message)) {
    return false;
  }
  if (spec.debounce_ms < 0) {
    message = "debounce_ms must not be negative";
    return false;
  }
  if (!JsonGetInt64(value, "ignore_until_ms", spec.ignore_until_ms, message)) {
    return false;
  }
  if (spec.ignore_until_ms < 0) {
    message = "ignore_until_ms must not be negative";
    return false;
  }
  if (!JsonGetStringArray(value, "ignore_paths", spec.ignore_paths, message) ||
      !JsonGetStringArray(value, "exclude_dirs", spec.exclude_dirs, message) ||
      !JsonGetStringArray(value, "ignore_patterns", spec.ignore_patterns,
                          message)) {
    return false;
  }
  out = std::move(spec);
  code.clear();
  message.clear();
  return true;
}

// ===========================================================================
// WatchEngine
// ===========================================================================

WatchEngine::WatchEngine(WatchSpec spec) : spec_(std::move(spec)) {}

void WatchEngine::Pause() {
  paused_ = true;
  needs_rebaseline_ = true;
  pending_.clear();
}

void WatchEngine::Resume() { paused_ = false; }

void WatchEngine::IgnoreSelfWrite(const std::string& path, TimePoint until) {
  if (path.empty()) {
    return;
  }
  const FsPath root = NormalizeFsPath(Utf8ToPath(spec_.path), FsPath());
  std::string normalized;
  if (ContainsWildcard(path)) {
    normalized = path;
  } else {
    normalized = PathToUtf8(NormalizeFsPath(Utf8ToPath(path), root));
  }
  const std::int64_t until_ms = ToEpochMillis(until);
  bool merged = false;
  for (auto& entry : self_writes_) {
    if (entry.path == normalized) {
      entry.until_ms = std::max(entry.until_ms, until_ms);
      merged = true;
      break;
    }
  }
  if (!merged) {
    self_writes_.push_back(SelfWriteIgnore{normalized, until_ms});
  }
  for (auto it = pending_.begin(); it != pending_.end();) {
    const FsPath fs_path = Utf8ToPath(it->first);
    if (RuleMatchesPath(normalized, fs_path, it->first)) {
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
}

void WatchEngine::IgnoreSelfWrite(const std::vector<std::string>& paths,
                                  TimePoint until) {
  for (const auto& path : paths) {
    IgnoreSelfWrite(path, until);
  }
}

void WatchEngine::IgnoreAllUntil(TimePoint until) {
  spec_.ignore_until_ms =
      std::max(spec_.ignore_until_ms, ToEpochMillis(until));
  pending_.clear();
}

bool WatchEngine::IsIgnored(const std::string& path, TimePoint now) const {
  const std::int64_t now_ms = ToEpochMillis(now);
  if (spec_.ignore_until_ms > 0 && now_ms <= spec_.ignore_until_ms) {
    return true;
  }
  if (path.empty()) {
    return false;
  }
  const PreparedWatch prepared = PrepareWatch(spec_);
  const FsPath fs_path = NormalizeFsPath(Utf8ToPath(path), FsPath());
  const std::string utf8 = PathToUtf8(fs_path);
  if (ExcludedByPathRules(prepared, fs_path, utf8)) {
    return true;
  }
  if (IgnoredFileName(prepared, PathToUtf8(fs_path.filename()))) {
    return true;
  }
  for (const auto& entry : self_writes_) {
    if (now_ms <= entry.until_ms && RuleMatchesPath(entry.path, fs_path, utf8)) {
      return true;
    }
  }
  return false;
}

std::vector<WatchEvent> WatchEngine::Tick(TimePoint now) {
  const std::int64_t now_ms = ToEpochMillis(now);
  last_tick_ = now;
  if (!spec_.enabled || paused_) {
    needs_rebaseline_ = true;
    pending_.clear();
    return {};
  }
  const PreparedWatch prepared = PrepareWatch(spec_);
  const bool global_ignore =
      spec_.ignore_until_ms > 0 && now_ms <= spec_.ignore_until_ms;

  auto prune_self_writes = [&]() {
    self_writes_.erase(
        std::remove_if(self_writes_.begin(), self_writes_.end(),
                       [now_ms](const SelfWriteIgnore& entry) {
                         return entry.until_ms < now_ms;
                       }),
        self_writes_.end());
  };
  auto ignored_event = [&](const std::string& path) -> bool {
    if (global_ignore) {
      return true;
    }
    const FsPath fs_path = Utf8ToPath(path);
    if (ExcludedByPathRules(prepared, fs_path, path)) {
      return true;
    }
    if (IgnoredFileName(prepared, PathToUtf8(fs_path.filename()))) {
      return true;
    }
    for (const auto& entry : self_writes_) {
      if (now_ms <= entry.until_ms &&
          RuleMatchesPath(entry.path, fs_path, path)) {
        return true;
      }
    }
    return false;
  };
  auto collect_due = [&]() {
    std::vector<WatchEvent> emitted;
    for (auto it = pending_.begin(); it != pending_.end();) {
      const PendingChange& change = it->second;
      if (ignored_event(change.path)) {
        it = pending_.erase(it);
        continue;
      }
      if (now_ms - change.last_seen_ms >= spec_.debounce_ms) {
        WatchEvent event;
        event.path = change.path;
        event.had_before = change.had_before;
        event.before = change.before;
        event.has_after = change.has_after;
        event.after = change.after;
        if (change.had_before && change.has_after) {
          event.kind = WatchEventKind::Modified;
        } else if (change.has_after) {
          event.kind = WatchEventKind::Added;
        } else {
          event.kind = WatchEventKind::Removed;
        }
        event.detected_at = now;
        emitted.push_back(std::move(event));
        it = pending_.erase(it);
      } else {
        ++it;
      }
    }
    return emitted;
  };

  Snapshot current;
  std::string code;
  std::string message;
  if (!TakeSnapshot(spec_, current, code, message)) {
    last_error_ = message.empty() ? code : message;
    if (needs_rebaseline_ || global_ignore) {
      return {};
    }
    const std::vector<WatchEvent> emitted = collect_due();
    prune_self_writes();
    return emitted;
  }
  last_error_.clear();
  if (needs_rebaseline_) {
    baseline_ = std::move(current);
    pending_.clear();
    needs_rebaseline_ = false;
    prune_self_writes();
    return {};
  }
  if (global_ignore) {
    baseline_ = std::move(current);
    pending_.clear();
    prune_self_writes();
    return {};
  }

  const std::vector<WatchEvent> raw = Diff(baseline_, current, now);
  for (const auto& event : raw) {
    if (ignored_event(event.path)) {
      pending_.erase(event.path);
      continue;
    }
    auto it = pending_.find(event.path);
    if (it == pending_.end()) {
      PendingChange change;
      change.path = event.path;
      change.had_before = event.had_before;
      change.before = event.before;
      change.has_after = event.has_after;
      change.after = event.after;
      change.first_seen_ms = now_ms;
      change.last_seen_ms = now_ms;
      if (change.had_before && change.has_after &&
          change.before == change.after) {
        continue;
      }
      if (!change.had_before && !change.has_after) {
        continue;
      }
      pending_.emplace(event.path, std::move(change));
    } else {
      PendingChange& change = it->second;
      change.has_after = event.has_after;
      change.after = event.after;
      change.last_seen_ms = now_ms;
      if (change.had_before && change.has_after &&
          change.before == change.after) {
        pending_.erase(it);
      } else if (!change.had_before && !change.has_after) {
        pending_.erase(it);
      }
    }
  }

  std::vector<WatchEvent> emitted = collect_due();
  baseline_ = std::move(current);
  prune_self_writes();
  return emitted;
}

json WatchEngine::ToJson() const {
  json state;
  state["version"] = 1;
  state["spec"] = WatchSpecToJson(spec_);
  state["initialized"] = !needs_rebaseline_;
  state["baseline"] = SnapshotToJson(baseline_);
  json pending = json::array();
  for (const auto& [path, change] : pending_) {
    json item;
    item["path"] = change.path;
    item["had_before"] = change.had_before;
    if (change.had_before) {
      item["before"] = StampToJson(change.before);
    }
    item["has_after"] = change.has_after;
    if (change.has_after) {
      item["after"] = StampToJson(change.after);
    }
    item["first_seen_ms"] = change.first_seen_ms;
    item["last_seen_ms"] = change.last_seen_ms;
    pending.push_back(std::move(item));
  }
  state["pending"] = std::move(pending);
  json writes = json::array();
  for (const auto& entry : self_writes_) {
    json item;
    item["path"] = entry.path;
    item["until_ms"] = entry.until_ms;
    writes.push_back(std::move(item));
  }
  state["self_writes"] = std::move(writes);
  state["paused"] = paused_;
  if (last_tick_.has_value()) {
    state["last_tick_ms"] = ToEpochMillis(*last_tick_);
  }
  return state;
}

bool WatchEngine::FromJson(const json& value, std::string& code,
                           std::string& message) {
  code = "invalid_watch_state";
  if (!value.is_object()) {
    message = "watch state must be an object";
    return false;
  }
  WatchEngine parsed;
  if (!value.contains("spec")) {
    message = "watch state is missing 'spec'";
    return false;
  }
  if (!WatchSpecFromJson(value["spec"], parsed.spec_, code, message)) {
    return false;
  }
  code = "invalid_watch_state";
  if (value.contains("baseline") && !value["baseline"].is_null()) {
    if (!SnapshotFromJson(value["baseline"], parsed.baseline_, code, message)) {
      return false;
    }
    code = "invalid_watch_state";
  }
  bool initialized = !parsed.baseline_.empty();
  if (!JsonGetBool(value, "initialized", initialized, message)) {
    return false;
  }
  parsed.needs_rebaseline_ = !initialized;
  if (!JsonGetBool(value, "paused", parsed.paused_, message)) {
    return false;
  }
  if (value.contains("pending") && !value["pending"].is_null()) {
    if (!value["pending"].is_array()) {
      message = "field 'pending' must be an array";
      return false;
    }
    for (const auto& item : value["pending"]) {
      if (!item.is_object()) {
        message = "pending entries must be objects";
        return false;
      }
      PendingChange change;
      if (!JsonGetString(item, "path", change.path, true, message)) {
        return false;
      }
      if (change.path.empty()) {
        message = "pending entry path must not be empty";
        return false;
      }
      if (!JsonGetBool(item, "had_before", change.had_before, message) ||
          !JsonGetBool(item, "has_after", change.has_after, message)) {
        return false;
      }
      if (change.had_before) {
        if (!item.contains("before")) {
          message = "pending entry with had_before requires 'before'";
          return false;
        }
        if (!ReadStamp(item["before"], change.before, message)) {
          return false;
        }
      }
      if (change.has_after) {
        if (!item.contains("after")) {
          message = "pending entry with has_after requires 'after'";
          return false;
        }
        if (!ReadStamp(item["after"], change.after, message)) {
          return false;
        }
      }
      if (!item.contains("first_seen_ms") || !item.contains("last_seen_ms")) {
        message = "pending entry requires first_seen_ms and last_seen_ms";
        return false;
      }
      if (!JsonGetInt64(item, "first_seen_ms", change.first_seen_ms, message) ||
          !JsonGetInt64(item, "last_seen_ms", change.last_seen_ms, message)) {
        return false;
      }
      if (parsed.pending_.find(change.path) != parsed.pending_.end()) {
        message = "duplicate pending path: " + change.path;
        return false;
      }
      parsed.pending_.emplace(change.path, std::move(change));
    }
  }
  if (value.contains("self_writes") && !value["self_writes"].is_null()) {
    if (!value["self_writes"].is_array()) {
      message = "field 'self_writes' must be an array";
      return false;
    }
    for (const auto& item : value["self_writes"]) {
      if (!item.is_object()) {
        message = "self-write entries must be objects";
        return false;
      }
      SelfWriteIgnore entry;
      if (!JsonGetString(item, "path", entry.path, true, message)) {
        return false;
      }
      if (entry.path.empty()) {
        message = "self-write path must not be empty";
        return false;
      }
      if (!item.contains("until_ms")) {
        message = "self-write entry requires until_ms";
        return false;
      }
      if (!JsonGetInt64(item, "until_ms", entry.until_ms, message)) {
        return false;
      }
      parsed.self_writes_.push_back(std::move(entry));
    }
  }
  if (value.contains("last_tick_ms") && !value["last_tick_ms"].is_null()) {
    std::int64_t last_tick_ms = 0;
    if (!JsonGetInt64(value, "last_tick_ms", last_tick_ms, message)) {
      return false;
    }
    parsed.last_tick_ = FromEpochMillis(last_tick_ms);
  }
  *this = std::move(parsed);
  code.clear();
  message.clear();
  return true;
}

}  // namespace rh
