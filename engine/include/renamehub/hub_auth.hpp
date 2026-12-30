#pragma once

// Header-only authentication, session and Origin/Host policy helpers for the
// Local Hub (WEB-007 / DEP-015).
//
// The Local Hub keeps its historical loopback model (per-process token embedded
// in the page + X-RH-Token header). When the user explicitly opts into LAN
// access the Hub binds a non-loopback IPv4 address and switches to a real
// login/session model:
//   * credentials (username + PBKDF2-HMAC-SHA256 password hash) live in
//     <data-dir>/lan-auth.json;
//   * the first LAN start generates a one-time password and writes it to
//     <data-dir>/lan-credentials-once.txt (deleted after the first login);
//   * sessions are HttpOnly + SameSite=Strict cookies with an absolute TTL and
//     an idle timeout;
//   * failed logins are rate limited per client IP and audited;
//   * Origin/Host/Referer checks are enforced for browser-facing requests.
//
// This file is intentionally header-only so it can be shared by main.cpp and
// the existing test targets without touching engine/CMakeLists.txt.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ws2_32.lib")
#endif

namespace rh::hubauth {

using json = nlohmann::json;

// ---------------------------------------------------------------------------
// Small string / time helpers
// ---------------------------------------------------------------------------

inline std::string AsciiLower(std::string value) {
  for (char& ch : value) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return value;
}

inline std::string TrimAscii(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end &&
         (value[begin] == ' ' || value[begin] == '\t' ||
          value[begin] == '\r' || value[begin] == '\n')) {
    ++begin;
  }
  while (end > begin &&
         (value[end - 1] == ' ' || value[end - 1] == '\t' ||
          value[end - 1] == '\r' || value[end - 1] == '\n')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

inline bool SecureEquals(const std::string& left, const std::string& right) {
  if (left.size() != right.size()) {
    return false;
  }
  unsigned char difference = 0;
  for (std::size_t index = 0; index < left.size(); ++index) {
    difference |= static_cast<unsigned char>(left[index] ^ right[index]);
  }
  return difference == 0;
}

inline std::string Iso8601Now() {
  SYSTEMTIME st{};
  GetSystemTime(&st);
  char buffer[40]{};
  std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                static_cast<unsigned>(st.wYear),
                static_cast<unsigned>(st.wMonth),
                static_cast<unsigned>(st.wDay),
                static_cast<unsigned>(st.wHour),
                static_cast<unsigned>(st.wMinute),
                static_cast<unsigned>(st.wSecond),
                static_cast<unsigned>(st.wMilliseconds));
  return std::string(buffer);
}

inline bool RandomBytes(std::vector<unsigned char>& out) {
  if (out.empty()) {
    return true;
  }
  return BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

inline std::string RandomHex(std::size_t bytes) {
  std::vector<unsigned char> buffer(bytes);
  if (!RandomBytes(buffer)) {
    return {};
  }
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes * 2);
  for (unsigned char value : buffer) {
    out.push_back(kHex[value >> 4]);
    out.push_back(kHex[value & 0x0F]);
  }
  return out;
}

inline std::string BytesToHex(const std::vector<unsigned char>& bytes) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (unsigned char value : bytes) {
    out.push_back(kHex[value >> 4]);
    out.push_back(kHex[value & 0x0F]);
  }
  return out;
}

inline bool HexToBytes(const std::string& hex,
                       std::vector<unsigned char>& out) {
  if (hex.size() % 2 != 0) {
    return false;
  }
  out.clear();
  out.reserve(hex.size() / 2);
  auto nibble = [](char ch) -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  for (std::size_t index = 0; index < hex.size(); index += 2) {
    const int high = nibble(hex[index]);
    const int low = nibble(hex[index + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    out.push_back(static_cast<unsigned char>((high << 4) | low));
  }
  return true;
}

inline bool IsHexString(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  for (char ch : value) {
    const bool digit = ch >= '0' && ch <= '9';
    const bool lower = ch >= 'a' && ch <= 'f';
    const bool upper = ch >= 'A' && ch <= 'F';
    if (!digit && !lower && !upper) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// IPv4 / host helpers
// ---------------------------------------------------------------------------

inline bool IsDigitsOnly(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  for (char ch : value) {
    if (ch < '0' || ch > '9') {
      return false;
    }
  }
  return true;
}

inline bool ParseIPv4(const std::string& value, std::uint32_t& out) {
  const std::string trimmed = TrimAscii(value);
  std::vector<std::string> parts;
  std::size_t start = 0;
  for (std::size_t cursor = 0; cursor <= trimmed.size(); ++cursor) {
    if (cursor == trimmed.size() || trimmed[cursor] == '.') {
      parts.push_back(trimmed.substr(start, cursor - start));
      start = cursor + 1;
    }
  }
  if (parts.size() != 4) {
    return false;
  }
  std::uint32_t result = 0;
  for (const std::string& part : parts) {
    if (part.empty() || part.size() > 3 || !IsDigitsOnly(part)) {
      return false;
    }
    const unsigned long number = std::strtoul(part.c_str(), nullptr, 10);
    if (number > 255) {
      return false;
    }
    result = (result << 8) | static_cast<std::uint32_t>(number);
  }
  out = result;
  return true;
}

inline bool IsLoopbackHostName(const std::string& host) {
  const std::string value = AsciiLower(TrimAscii(host));
  if (value == "localhost" || value == "::1" || value == "[::1]" ||
      value == "0:0:0:0:0:0:0:1") {
    return true;
  }
  std::uint32_t ip = 0;
  if (ParseIPv4(value, ip)) {
    return (ip >> 24) == 127;
  }
  return false;
}

inline bool IsPrivateIPv4(const std::string& host) {
  std::uint32_t ip = 0;
  if (!ParseIPv4(host, ip)) {
    return false;
  }
  const std::uint32_t first = (ip >> 24) & 0xFF;
  const std::uint32_t second = (ip >> 16) & 0xFF;
  if (first == 10) return true;
  if (first == 172 && second >= 16 && second <= 31) return true;
  if (first == 192 && second == 168) return true;
  if (first == 169 && second == 254) return true;  // link-local
  if (first == 100 && second >= 64 && second <= 127) return true;  // CGNAT
  return false;
}

inline bool IsSingleLabelOrLocalName(const std::string& host) {
  const std::string value = AsciiLower(TrimAscii(host));
  if (value.empty()) {
    return false;
  }
  if (value.find('.') == std::string::npos) {
    return true;
  }
  auto endsWith = [&](const std::string& suffix) {
    return value.size() > suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) ==
               0;
  };
  return endsWith(".local") || endsWith(".lan") || endsWith(".home.arpa");
}

inline bool IsValidLanBindAddress(const std::string& value) {
  const std::string candidate = TrimAscii(value);
  if (candidate.empty()) {
    return false;
  }
  std::uint32_t ip = 0;
  if (!ParseIPv4(candidate, ip)) {
    return false;
  }
  if (ip == 0) {
    return true;  // 0.0.0.0 = all interfaces (explicitly allowed)
  }
  const std::uint32_t first = (ip >> 24) & 0xFF;
  if (first == 127) return false;            // loopback
  if (first == 0) return false;              // 0.0.0.0/8 invalid as bind
  if (first >= 224) return false;            // multicast / reserved / broadcast
  if (ip == 0xFFFFFFFFu) return false;
  return true;
}

// Checks that an IPv4 address can be bound locally (used before a runtime
// switch to a specific LAN interface address). 0.0.0.0 is always accepted.
inline bool IsLocalIPv4Address(const std::string& value) {
  std::uint32_t ip = 0;
  if (!ParseIPv4(value, ip)) {
    return false;
  }
  if (ip == 0) {
    return true;
  }
  static std::once_flag winsockOnce;
  std::call_once(winsockOnce, []() {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  });
  SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock == INVALID_SOCKET) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(ip);
  address.sin_port = 0;
  const int result =
      bind(sock, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
  closesocket(sock);
  return result == 0;
}

// ---------------------------------------------------------------------------
// Host / Origin policy
// ---------------------------------------------------------------------------

struct HostPort {
  std::string host;
  int port = 0;
  bool hasPort = false;
  bool valid = false;
};

inline std::string FormatHostForUrl(const std::string& host) {
  if (host.find(':') != std::string::npos && host.front() != '[') {
    return "[" + host + "]";
  }
  return host;
}

inline HostPort ParseHostPort(const std::string& raw, int defaultPort) {
  HostPort result;
  const std::string value = TrimAscii(raw);
  if (value.empty()) {
    return result;
  }
  std::string host;
  std::string portText;
  if (value.front() == '[') {
    const std::size_t close = value.find(']');
    if (close == std::string::npos) {
      return result;
    }
    host = value.substr(1, close - 1);
    if (close + 1 < value.size()) {
      if (value[close + 1] != ':') {
        return result;
      }
      portText = value.substr(close + 2);
    }
  } else {
    const std::size_t colon = value.rfind(':');
    if (colon != std::string::npos && value.find(':') == colon) {
      host = value.substr(0, colon);
      portText = value.substr(colon + 1);
    } else {
      host = value;
    }
  }
  host = AsciiLower(TrimAscii(host));
  while (!host.empty() && host.back() == '.') {
    host.pop_back();
  }
  if (host.empty()) {
    return result;
  }
  result.host = host;
  if (!portText.empty()) {
    if (portText.size() > 5 || !IsDigitsOnly(portText)) {
      return result;
    }
    const int port = static_cast<int>(std::strtol(portText.c_str(), nullptr, 10));
    if (port < 1 || port > 65535) {
      return result;
    }
    result.port = port;
    result.hasPort = true;
  } else {
    result.port = defaultPort;
  }
  result.valid = true;
  return result;
}

// Normalizes "scheme://host[:port][/path...]" to "scheme://host[:port]" with
// default ports omitted and host lower-cased. Returns "" for anything that is
// not an http(s) URL / origin (including "null").
inline std::string NormalizeOrigin(const std::string& raw) {
  const std::string value = TrimAscii(raw);
  if (value.empty()) {
    return {};
  }
  const std::string lower = AsciiLower(value);
  std::string scheme;
  std::size_t offset = 0;
  if (lower.rfind("http://", 0) == 0) {
    scheme = "http";
    offset = 7;
  } else if (lower.rfind("https://", 0) == 0) {
    scheme = "https";
    offset = 8;
  } else {
    return {};
  }
  std::string authority = value.substr(offset);
  const std::size_t cut = authority.find_first_of("/?#");
  if (cut != std::string::npos) {
    authority = authority.substr(0, cut);
  }
  const int defaultPort = scheme == "https" ? 443 : 80;
  const HostPort parsed = ParseHostPort(authority, defaultPort);
  if (!parsed.valid) {
    return {};
  }
  const bool defaultPortUsed = parsed.port == defaultPort;
  std::string result = scheme + "://" + FormatHostForUrl(parsed.host);
  if (!defaultPortUsed) {
    result += ":" + std::to_string(parsed.port);
  }
  return result;
}

struct OriginPolicy {
  bool lanMode = false;
  std::string bindAddress = "127.0.0.1";
  int port = 18420;
  std::vector<std::string> allowedOrigins;  // normalized
  std::vector<std::string> allowedHosts;    // lower-case hostnames
  bool tlsProxy = false;

  bool AllowsProxyHost(const std::string& host) const {
    for (const std::string& origin : allowedOrigins) {
      const std::size_t schemeEnd = origin.find("://");
      if (schemeEnd == std::string::npos) {
        continue;
      }
      const HostPort parsed =
          ParseHostPort(origin.substr(schemeEnd + 3), 443);
      if (parsed.valid && parsed.host == host) {
        return true;
      }
    }
    for (const std::string& allowed : allowedHosts) {
      if (AsciiLower(allowed) == host) {
        return true;
      }
    }
    return false;
  }

  bool PortMatches(const HostPort& parsed) const {
    if (parsed.hasPort) {
      return parsed.port == port;
    }
    return port == 80;
  }

  bool IsAllowedHost(const std::string& hostHeader) const {
    const HostPort parsed = ParseHostPort(hostHeader, 80);
    if (!parsed.valid) {
      return false;
    }
    if (AllowsProxyHost(parsed.host)) {
      return true;
    }
    if (IsLoopbackHostName(parsed.host)) {
      return PortMatches(parsed);
    }
    if (!lanMode) {
      return false;
    }
    const std::string bind = AsciiLower(TrimAscii(bindAddress));
    if (bind != "0.0.0.0" && parsed.host == bind) {
      return PortMatches(parsed);
    }
    if (bind == "0.0.0.0" &&
        (IsPrivateIPv4(parsed.host) ||
         IsSingleLabelOrLocalName(parsed.host))) {
      return PortMatches(parsed);
    }
    return false;
  }

  bool IsAllowedOrigin(const std::string& origin,
                       const std::string& hostHeader) const {
    const std::string normalized = NormalizeOrigin(origin);
    if (normalized.empty()) {
      return false;
    }
    for (const char* loopHost : {"127.0.0.1", "localhost", "[::1]"}) {
      const std::string candidate = NormalizeOrigin(
          std::string("http://") + loopHost + ":" + std::to_string(port));
      if (!candidate.empty() && normalized == candidate) {
        return true;
      }
    }
    for (const std::string& allowed : allowedOrigins) {
      if (normalized == allowed) {
        return true;
      }
    }
    if (lanMode) {
      const HostPort host = ParseHostPort(hostHeader, 80);
      if (host.valid && IsAllowedHost(hostHeader)) {
        const std::string sameOrigin = NormalizeOrigin(
            "http://" + FormatHostForUrl(host.host) + ":" +
            std::to_string(port));
        if (!sameOrigin.empty() && normalized == sameOrigin) {
          return true;
        }
      }
    }
    return false;
  }
};

// ---------------------------------------------------------------------------
// Cookie helpers
// ---------------------------------------------------------------------------

inline bool ExtractCookieValue(const std::string& cookieHeader,
                               const std::string& name, std::string& value) {
  std::size_t start = 0;
  while (start <= cookieHeader.size()) {
    std::size_t end = cookieHeader.find(';', start);
    if (end == std::string::npos) {
      end = cookieHeader.size();
    }
    std::string pair = cookieHeader.substr(start, end - start);
    const std::size_t equals = pair.find('=');
    if (equals != std::string::npos) {
      const std::string key = TrimAscii(pair.substr(0, equals));
      if (key == name) {
        value = TrimAscii(pair.substr(equals + 1));
        return !value.empty();
      }
    }
    if (end == cookieHeader.size()) {
      break;
    }
    start = end + 1;
  }
  return false;
}

// ---------------------------------------------------------------------------
// LAN configuration file (persisted opt-in state, shared with the desktop app)
// ---------------------------------------------------------------------------

struct LanConfig {
  bool enabled = false;
  bool confirmed = false;
  std::string bindAddress;
  bool requireAuthentication = true;
  std::string updatedAt;
  std::string updatedBy;
};

inline bool IsLanConfigEffective(const LanConfig& config) {
  return config.enabled && config.confirmed && config.requireAuthentication &&
         IsValidLanBindAddress(config.bindAddress);
}

inline bool ReadLanConfigFile(const std::filesystem::path& path,
                              LanConfig& out, std::string& error) {
  out = LanConfig{};
  error.clear();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    error = "config file not found";
    return false;
  }
  std::string text((std::istreambuf_iterator<char>(input)),
                   std::istreambuf_iterator<char>());
  const json parsed = json::parse(text, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    error = "config file is not valid JSON";
    return false;
  }
  try {
    out.enabled = parsed.value("enabled", false);
    out.confirmed = parsed.value("confirmed", false);
    out.bindAddress = TrimAscii(parsed.value("bindAddress", std::string()));
    out.requireAuthentication =
        parsed.value("requireAuthentication", false);
    out.updatedAt = parsed.value("updatedAt", std::string());
    out.updatedBy = parsed.value("updatedBy", std::string());
  } catch (const std::exception&) {
    out = LanConfig{};
    error = "config file has fields with unexpected types";
    return false;
  }
  return true;
}

inline bool WriteLanConfigFile(const std::filesystem::path& path,
                               const LanConfig& config, std::string& error) {
  error.clear();
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      error = "could not create config directory: " + ec.message();
      return false;
    }
  }
  json payload = {
      {"schema", 1},
      {"enabled", config.enabled},
      {"confirmed", config.confirmed},
      {"bindAddress", config.bindAddress},
      {"requireAuthentication", config.requireAuthentication},
      {"httpsRecommended", true},
      {"updatedAt", config.updatedAt.empty() ? Iso8601Now() : config.updatedAt},
      {"updatedBy", config.updatedBy.empty() ? "rh-hub" : config.updatedBy},
      {"note",
       "Explicit LAN access opt-in. Default is OFF. When enabled the Hub binds "
       "a non-loopback IPv4 address, requires login and serves HTTP only; use "
       "a firewall and a TLS-terminating reverse proxy on untrusted networks."},
  };
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    error = "could not write config file";
    return false;
  }
  output << payload.dump(2) << "\n";
  output.close();
  return static_cast<bool>(output);
}

// ---------------------------------------------------------------------------
// Password hashing (PBKDF2-HMAC-SHA256 via Windows CNG)
// ---------------------------------------------------------------------------

inline bool Pbkdf2Sha256(const std::string& password,
                         const std::vector<unsigned char>& salt,
                         int iterations, std::vector<unsigned char>& out,
                         std::string& error) {
  error.clear();
  if (iterations < 1) {
    error = "invalid PBKDF2 iteration count";
    return false;
  }
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  const NTSTATUS openStatus = BCryptOpenAlgorithmProvider(
      &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
      BCRYPT_ALG_HANDLE_HMAC_FLAG);
  if (openStatus < 0 || algorithm == nullptr) {
    error = "could not open SHA-256 provider";
    return false;
  }
  out.assign(32, 0);
  const NTSTATUS deriveStatus = BCryptDeriveKeyPBKDF2(
      algorithm, reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
      static_cast<ULONG>(password.size()),
      salt.empty() ? nullptr : const_cast<PUCHAR>(salt.data()),
      static_cast<ULONG>(salt.size()), static_cast<ULONGLONG>(iterations),
      out.data(), static_cast<ULONG>(out.size()), 0);
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (deriveStatus < 0) {
    out.clear();
    error = "PBKDF2 derivation failed";
    return false;
  }
  return true;
}

inline std::string GeneratePassword() {
  static const char kAlphabet[] =
      "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
  constexpr std::size_t kAlphabetSize = sizeof(kAlphabet) - 1;
  constexpr std::size_t kPasswordLength = 20;
  std::vector<unsigned char> random(kPasswordLength * 2 + 8);
  if (!RandomBytes(random)) {
    return {};
  }
  std::string password;
  password.reserve(kPasswordLength + 4);
  std::size_t cursor = 0;
  while (password.size() < kPasswordLength) {
    if (cursor >= random.size()) {
      if (!RandomBytes(random)) {
        return {};
      }
      cursor = 0;
    }
    const unsigned int byte = random[cursor++];
    if (byte >= 256 - (256 % kAlphabetSize)) {
      continue;  // reject to avoid modulo bias
    }
    if (password.size() > 0 && password.size() % 5 == 0) {
      password.push_back('-');
    }
    password.push_back(kAlphabet[byte % kAlphabetSize]);
  }
  return password;
}

// ---------------------------------------------------------------------------
// Audit log
// ---------------------------------------------------------------------------

class AuditLog {
 public:
  void Init(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = path;
  }

  void Write(const std::string& event, const std::string& clientIp,
             const std::string& user, const std::string& method,
             const std::string& path, const std::string& detail = "") {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path_.empty()) {
      return;
    }
    std::error_code ec;
    if (path_.has_parent_path()) {
      std::filesystem::create_directories(path_.parent_path(), ec);
    }
    json entry = {
        {"timestamp", Iso8601Now()},
        {"event", event},
        {"client_ip", clientIp},
        {"user", user},
        {"method", method},
        {"path", path},
        {"detail", detail},
    };
    std::ofstream output(path_, std::ios::binary | std::ios::app);
    if (!output) {
      return;
    }
    output << entry.dump() << "\n";
  }

 private:
  std::mutex mutex_;
  std::filesystem::path path_;
};

// ---------------------------------------------------------------------------
// Authentication / session manager
// ---------------------------------------------------------------------------

enum class LoginResult {
  Ok,
  InvalidCredentials,
  Locked,
  Error,
};

class AuthManager {
 public:
  struct Options {
    std::filesystem::path dataDir;
    int sessionTtlSeconds = 8 * 3600;
    int idleTimeoutSeconds = 2 * 3600;
    int maxFailures = 5;
    int failureWindowSeconds = 300;
    int lockoutSeconds = 300;
    int pbkdf2Iterations = 120000;
  };

  AuthManager() = default;

  // Never fails because of a corrupt lan-auth.json in loopback mode: the error
  // is recorded and only LAN operations (EnsureBootstrap/Login) fail closed.
  bool Init(const Options& options, std::string& error) {
    error.clear();
    options_ = options;
    audit_.Init(AuditPath());
    std::error_code ec;
    std::filesystem::create_directories(options_.dataDir / "logs", ec);
    if (ec) {
      error = "could not create data directory: " + ec.message();
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    LoadCredentialsLocked();
    return true;
  }

  const Options& options() const { return options_; }
  std::filesystem::path CredentialsPath() const {
    return options_.dataDir / "lan-auth.json";
  }
  std::filesystem::path OnceCredentialsPath() const {
    return options_.dataDir / "lan-credentials-once.txt";
  }
  std::filesystem::path AuditPath() const {
    return options_.dataDir / "logs" / "hub-audit.log";
  }

  bool HasCredentials() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return credentialsLoaded_;
  }

  bool SetupPending() const {
    std::error_code ec;
    return std::filesystem::exists(OnceCredentialsPath(), ec);
  }

  std::string Username() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return username_;
  }

  // Ensures credentials exist. On first use it generates a random password,
  // stores only its PBKDF2 hash in lan-auth.json and writes the plaintext once
  // to lan-credentials-once.txt. `password` is only populated when generated.
  bool EnsureBootstrap(std::string& username, std::string& password,
                       bool& generated, std::string& error) {
    error.clear();
    generated = false;
    password.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (credentialsLoaded_) {
      username = username_;
      return true;
    }
    if (!credentialsError_.empty()) {
      error = "existing lan-auth.json is invalid (" + credentialsError_ +
              "); delete it to regenerate credentials";
      return false;
    }
    const std::string newUser = "admin";
    const std::string newPassword = GeneratePassword();
    if (newPassword.empty()) {
      error = "could not generate a random password";
      return false;
    }
    std::vector<unsigned char> salt(16);
    if (!RandomBytes(salt)) {
      error = "could not generate a random salt";
      return false;
    }
    std::vector<unsigned char> hash;
    if (!Pbkdf2Sha256(newPassword, salt, options_.pbkdf2Iterations, hash,
                      error)) {
      return false;
    }
    const std::string saltHex = BytesToHex(salt);
    const std::string hashHex = BytesToHex(hash);
    const std::string now = Iso8601Now();
    json payload = {
        {"schema", 1},
        {"username", newUser},
        {"password_algorithm", "pbkdf2-hmac-sha256"},
        {"iterations", options_.pbkdf2Iterations},
        {"salt_hex", saltHex},
        {"hash_hex", hashHex},
        {"created_at", now},
        {"updated_at", now},
    };
    std::ofstream output(CredentialsPath(), std::ios::binary | std::ios::trunc);
    if (!output) {
      error = "could not write lan-auth.json";
      return false;
    }
    output << payload.dump(2) << "\n";
    output.close();
    if (!output) {
      error = "could not write lan-auth.json";
      return false;
    }
    std::ofstream once(OnceCredentialsPath(), std::ios::binary | std::ios::trunc);
    if (!once) {
      error = "could not write lan-credentials-once.txt";
      return false;
    }
    once << "RenameHub LAN access - one-time bootstrap credentials\n"
         << "username: " << newUser << "\n"
         << "password: " << newPassword << "\n\n"
         << "Sign in at the Hub address from a LAN device. The password is "
            "stored only as a PBKDF2 hash in lan-auth.json.\n"
         << "This file is deleted automatically after the first successful "
            "login; save the password before signing in.\n"
         << "If it is lost, delete lan-auth.json and lan-credentials-once.txt "
            "and restart LAN access to generate new credentials.\n";
    once.close();
    if (!once) {
      std::error_code cleanup;
      std::filesystem::remove(CredentialsPath(), cleanup);
      error = "could not write lan-credentials-once.txt";
      return false;
    }
    username_ = newUser;
    saltHex_ = saltHex;
    hashHex_ = hashHex;
    iterations_ = options_.pbkdf2Iterations;
    credentialsLoaded_ = true;
    credentialsError_.clear();
    username = newUser;
    password = newPassword;
    generated = true;
    Audit("credentials_generated", "", newUser, "", "", "once_file_written");
    return true;
  }

  LoginResult Login(const std::string& username, const std::string& password,
                    const std::string& clientIp, std::string& sessionToken,
                    int& retryAfterSeconds, std::string& error) {
    sessionToken.clear();
    retryAfterSeconds = 0;
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!credentialsLoaded_) {
      error = "LAN credentials are not initialized";
      return LoginResult::Error;
    }
    const auto now = std::chrono::steady_clock::now();
    auto& failure = failures_[clientIp];
    if (failure.lockedUntil > now) {
      retryAfterSeconds = static_cast<int>(
          std::chrono::duration_cast<std::chrono::seconds>(failure.lockedUntil -
                                                           now)
              .count());
      if (retryAfterSeconds < 1) {
        retryAfterSeconds = 1;
      }
      Audit("login_locked", clientIp, username, "POST", "/api/v1/auth/login",
            "already_locked");
      return LoginResult::Locked;
    }
    if (failure.lockedUntil.time_since_epoch().count() != 0 &&
        failure.lockedUntil <= now) {
      failure.lockedUntil = {};
      failure.failures.clear();
    }
    const std::string trimmedUser = TrimAscii(username);
    bool valid = SecureEquals(AsciiLower(trimmedUser), AsciiLower(username_));
    if (valid) {
      std::vector<unsigned char> salt;
      std::vector<unsigned char> expected;
      std::vector<unsigned char> actual;
      if (!HexToBytes(saltHex_, salt) || !HexToBytes(hashHex_, expected)) {
        error = "stored credentials are corrupt";
        return LoginResult::Error;
      }
      if (!Pbkdf2Sha256(password, salt, iterations_, actual, error)) {
        return LoginResult::Error;
      }
      valid = SecureEquals(BytesToHex(actual), BytesToHex(expected));
    }
    if (!valid) {
      failure.failures.push_back(now);
      const auto windowStart = now - std::chrono::seconds(options_.failureWindowSeconds);
      failure.failures.erase(
          std::remove_if(failure.failures.begin(), failure.failures.end(),
                         [&](const auto& stamp) { return stamp < windowStart; }),
          failure.failures.end());
      Audit("login_failure", clientIp, trimmedUser, "POST",
            "/api/v1/auth/login", "invalid_credentials");
      if (static_cast<int>(failure.failures.size()) >= options_.maxFailures) {
        failure.lockedUntil =
            now + std::chrono::seconds(options_.lockoutSeconds);
        failure.failures.clear();
        retryAfterSeconds = options_.lockoutSeconds;
        Audit("login_locked", clientIp, trimmedUser, "POST",
              "/api/v1/auth/login", "max_failures_reached");
        return LoginResult::Locked;
      }
      return LoginResult::InvalidCredentials;
    }
    failure.failures.clear();
    failure.lockedUntil = {};
    const std::string token = RandomHex(32);
    if (token.empty()) {
      error = "could not generate a session token";
      return LoginResult::Error;
    }
    Session session;
    session.username = username_;
    session.clientIp = clientIp;
    session.createdAt = now;
    session.lastSeenAt = now;
    sessions_[token] = session;
    sessionToken = token;
    Audit("login_success", clientIp, username_, "POST", "/api/v1/auth/login",
          "");
    // First successful login consumes the one-time bootstrap file.
    std::error_code ec;
    if (std::filesystem::exists(OnceCredentialsPath(), ec)) {
      std::filesystem::remove(OnceCredentialsPath(), ec);
      if (!ec) {
        Audit("credentials_consumed", clientIp, username_, "", "", "");
      }
    }
    return LoginResult::Ok;
  }

  bool ValidateSession(const std::string& token, std::string& username,
                       std::string& error) {
    error.clear();
    username.clear();
    if (token.empty()) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      const auto age = now - it->second.createdAt;
      const auto idle = now - it->second.lastSeenAt;
      if (age > std::chrono::seconds(options_.sessionTtlSeconds) ||
          idle > std::chrono::seconds(options_.idleTimeoutSeconds)) {
        Audit("session_expired", it->second.clientIp, it->second.username,
              "", "", "ttl_or_idle");
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
    auto found = sessions_.find(token);
    if (found == sessions_.end()) {
      error = "session is missing or expired";
      return false;
    }
    found->second.lastSeenAt = now;
    username = found->second.username;
    return true;
  }

  void Logout(const std::string& token) {
    if (token.empty()) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = sessions_.find(token);
    if (found != sessions_.end()) {
      Audit("logout", found->second.clientIp, found->second.username, "POST",
            "/api/v1/auth/logout", "");
      sessions_.erase(found);
    }
  }

  void InvalidateAllSessions() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!sessions_.empty()) {
      Audit("sessions_invalidated", "", "", "", "",
            "count=" + std::to_string(sessions_.size()));
      sessions_.clear();
    }
  }

  void Audit(const std::string& event, const std::string& clientIp,
             const std::string& user, const std::string& method,
             const std::string& path, const std::string& detail = "") {
    audit_.Write(event, clientIp, user, method, path, detail);
  }

 private:
  struct Session {
    std::string username;
    std::string clientIp;
    std::chrono::steady_clock::time_point createdAt;
    std::chrono::steady_clock::time_point lastSeenAt;
  };

  struct FailureState {
    std::vector<std::chrono::steady_clock::time_point> failures;
    std::chrono::steady_clock::time_point lockedUntil{};
  };

  void LoadCredentialsLocked() {
    credentialsLoaded_ = false;
    credentialsError_.clear();
    std::error_code ec;
    if (!std::filesystem::exists(CredentialsPath(), ec)) {
      return;
    }
    std::ifstream input(CredentialsPath(), std::ios::binary);
    if (!input) {
      credentialsError_ = "could not read lan-auth.json";
      return;
    }
    std::string text((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
    const json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      credentialsError_ = "lan-auth.json is not valid JSON";
      return;
    }
    std::string user;
    std::string algorithm;
    int iterations = 0;
    std::string saltHex;
    std::string hashHex;
    try {
      user = parsed.value("username", std::string());
      algorithm = parsed.value("password_algorithm", std::string());
      iterations = parsed.value("iterations", 0);
      saltHex = parsed.value("salt_hex", std::string());
      hashHex = parsed.value("hash_hex", std::string());
    } catch (const std::exception&) {
      credentialsError_ = "lan-auth.json has fields with unexpected types";
      return;
    }
    std::vector<unsigned char> salt;
    std::vector<unsigned char> hash;
    if (user.empty() || algorithm != "pbkdf2-hmac-sha256" || iterations < 1 ||
        !HexToBytes(saltHex, salt) || salt.empty() || !HexToBytes(hashHex, hash) ||
        hash.empty()) {
      credentialsError_ = "lan-auth.json is missing required fields";
      return;
    }
    username_ = user;
    saltHex_ = saltHex;
    hashHex_ = hashHex;
    iterations_ = iterations;
    credentialsLoaded_ = true;
  }

  Options options_;
  AuditLog audit_;
  mutable std::mutex mutex_;
  bool credentialsLoaded_ = false;
  std::string credentialsError_;
  std::string username_;
  std::string saltHex_;
  std::string hashHex_;
  int iterations_ = 120000;
  std::map<std::string, Session> sessions_;
  std::map<std::string, FailureState> failures_;
};

}  // namespace rh::hubauth
