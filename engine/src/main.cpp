#include "httplib.h"
#include "nlohmann/json.hpp"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/version.hpp"

namespace {

using json = nlohmann::json;

std::string ReadFileText(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return {};
  }
  std::string content;
  input.seekg(0, std::ios::end);
  const std::streamoff size = input.tellg();
  if (size >= 0) {
    content.resize(static_cast<std::size_t>(size));
    input.seekg(0, std::ios::beg);
    input.read(content.data(), size);
  }
  return content;
}

std::string ReplaceAll(std::string value, const std::string& from,
                       const std::string& to) {
  if (from.empty()) {
    return value;
  }
  std::size_t position = 0;
  while ((position = value.find(from, position)) != std::string::npos) {
    value.replace(position, from.size(), to);
    position += to.size();
  }
  return value;
}

bool SecureEquals(const std::string& left, const std::string& right) {
  if (left.size() != right.size()) {
    return false;
  }
  unsigned char difference = 0;
  for (std::size_t index = 0; index < left.size(); ++index) {
    difference |= static_cast<unsigned char>(left[index] ^ right[index]);
  }
  return difference == 0;
}

void SendJson(httplib::Response& response, int status, const json& value) {
  response.status = status;
  response.set_content(value.dump(), "application/json; charset=utf-8");
  response.set_header("Cache-Control", "no-store");
}

void SendApiError(httplib::Response& response, int status,
                  const std::string& code, const std::string& message) {
  SendJson(response, status, json{{"ok", false}, {"code", code},
                                  {"message", message}});
}

bool ParseInteger(const std::string& value, int fallback, int& out) {
  if (value.empty()) {
    out = fallback;
    return true;
  }
  int parsed = 0;
  const auto result =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc() || result.ptr != value.data() + value.size()) {
    return false;
  }
  out = parsed;
  return true;
}

json ParseBodyOrError(const httplib::Request& request,
                      httplib::Response& response, bool& ok) {
  ok = false;
  json body = json::parse(request.body, nullptr, false);
  if (body.is_discarded()) {
    SendApiError(response, 400, "invalid_json",
                 "request body must be valid JSON");
    return {};
  }
  ok = true;
  return body;
}

void PrintUsage() {
  std::cout << "RenameHub Local Hub " << rh::version::kVersion << "\n"
            << "Usage: rh-hub [options]\n"
            << "  --host <loopback-address>   default 127.0.0.1\n"
            << "  --port <port>               default 18420\n"
            << "  --data-dir <path>           default LOCALAPPDATA/RenameHub/data\n"
            << "  --web-root <path>           default <exe-dir>/web\n"
            << "  --version\n"
            << "  --help\n";
}

bool IsLoopbackHost(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

std::string MimeTypeFor(const std::string& fileName) {
  if (fileName.size() >= 3 && fileName.substr(fileName.size() - 3) == ".js") {
    return "text/javascript; charset=utf-8";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".css") {
    return "text/css; charset=utf-8";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".svg") {
    return "image/svg+xml";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".ico") {
    return "image/x-icon";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".png") {
    return "image/png";
  }
  if (fileName.size() >= 4 && fileName.substr(fileName.size() - 4) == ".jpg") {
    return "image/jpeg";
  }
  if (fileName.size() >= 5 && fileName.substr(fileName.size() - 5) == ".json") {
    return "application/json; charset=utf-8";
  }
  return "application/octet-stream";
}

}  // namespace

int main() {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  int argc = 0;
  wchar_t** wideArguments = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (wideArguments == nullptr) {
    std::cerr << "failed to read command line arguments\n";
    return 2;
  }
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc));
  for (int index = 0; index < argc; ++index) {
    arguments.push_back(
        rh::PathToUtf8(std::filesystem::path(wideArguments[index])));
  }
  LocalFree(wideArguments);

  std::string host = "127.0.0.1";
  int port = 18420;
  std::string dataDir = rh::GetDefaultDataDirectory();
  std::string webRoot =
      rh::PathToUtf8(rh::Utf8ToPath(rh::GetExecutableDirectory()) / L"web");

  for (std::size_t index = 1; index < arguments.size(); ++index) {
    const std::string argument = arguments[index];
    if (argument == "--version") {
      std::cout << rh::version::kProductName << " " << rh::version::kVersion
                << " (" << rh::version::kGitCommit << ")\n";
      return 0;
    }
    if (argument == "--help" || argument == "-h") {
      PrintUsage();
      return 0;
    }
    if (argument == "--host" || argument == "--port" ||
        argument == "--data-dir" || argument == "--web-root") {
      if (index + 1 >= arguments.size()) {
        std::cerr << argument << " requires a value\n";
        return 2;
      }
      const std::string value = arguments[++index];
      if (argument == "--host") {
        host = value;
      } else if (argument == "--port") {
        int parsed = 0;
        if (!ParseInteger(value, 0, parsed) || parsed < 1 || parsed > 65535) {
          std::cerr << "invalid port\n";
          return 2;
        }
        port = parsed;
      } else if (argument == "--data-dir") {
        dataDir = value;
      } else {
        webRoot = value;
      }
      continue;
    }
    std::cerr << "unknown argument: " << argument << "\n";
    return 2;
  }

  if (!IsLoopbackHost(host)) {
    std::cerr << "M0 only supports loopback hosts (127.0.0.1, localhost, ::1)\n";
    return 2;
  }

  std::error_code ec;
  dataDir = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(dataDir), ec));
  webRoot = rh::PathToUtf8(std::filesystem::absolute(rh::Utf8ToPath(webRoot), ec));

  rh::LocalHub hub(dataDir);
  std::string code;
  std::string message;
  if (!hub.Init(code, message)) {
    std::cerr << "failed to initialize local hub: " << code << ": " << message
              << "\n";
    return 1;
  }

  const std::string token = rh::GenerateRandomHex(32);
  if (token.empty()) {
    std::cerr << "failed to generate local session token\n";
    return 1;
  }

  httplib::Server server;
  server.set_payload_max_length(8 * 1024 * 1024);
  server.set_post_routing_handler([](const httplib::Request&,
                                     httplib::Response& response) {
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("X-Frame-Options", "DENY");
    response.set_header("Referrer-Policy", "no-referrer");
    response.set_header(
        "Content-Security-Policy",
        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
        "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; "
        "frame-ancestors 'none'; base-uri 'self'; form-action 'self'");
  });

  auto requireAuth = [&](const httplib::Request& request,
                         httplib::Response& response) -> bool {
    const std::string supplied = request.get_header_value("X-RH-Token");
    if (supplied.empty() || !SecureEquals(supplied, token)) {
      SendApiError(response, 401, "unauthorized",
                   "missing or invalid session token");
      return false;
    }
    const std::string origin = request.get_header_value("Origin");
    if (!origin.empty()) {
      const std::string localOrigin = "http://127.0.0.1:" + std::to_string(port);
      const std::string localhostOrigin =
          "http://localhost:" + std::to_string(port);
      if (origin != localOrigin && origin != localhostOrigin) {
        SendApiError(response, 403, "origin_not_allowed",
                     "cross-origin requests are not allowed");
        return false;
      }
    }
    return true;
  };

  server.Get("/api/v1/health",
             [&](const httplib::Request&, httplib::Response& response) {
               SendJson(response, 200, hub.Health());
             });

  server.Get("/api/v1/drives", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    SendJson(response, 200, hub.Drives());
  });

  server.Get("/api/v1/fs/home", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    std::string home = rh::GetEnvUtf8("USERPROFILE");
    if (home.empty()) {
      home = rh::GetDefaultDataDirectory();
    }
    SendJson(response, 200, json{{"ok", true}, {"data", {{"path", home}}}});
  });

  server.Get("/api/v1/fs/list", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    const std::string path = request.get_param_value("path");
    int offset = 0;
    int limit = 200;
    if (!ParseInteger(request.get_param_value("offset"), 0, offset) ||
        !ParseInteger(request.get_param_value("limit"), 200, limit)) {
      SendApiError(response, 422, "invalid_query", "offset/limit must be integers");
      return;
    }
    std::string listCode;
    std::string listMessage;
    int status = 200;
    const json result =
        hub.ListDir(path, offset, limit, status, listCode, listMessage);
    SendJson(response, status, result);
  });

  server.Get("/api/v1/fs/stat", [&](const httplib::Request& request,
                                    httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    const std::string path =
        request.has_param("path") ? request.get_param_value("path") : "";
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Stat(path, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Post("/api/v1/preview", [&](const httplib::Request& request,
                                     httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    const json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Preview(body, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Post("/api/v1/attributes/time",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result = hub.TimeAttributes(body, status, errorCode,
                                                       errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/extract",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.Extract(body, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/fs/mkdir",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const json result =
                    hub.MakeFolders(body, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/jobs", [&](const httplib::Request& request,
                                  httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    bool ok = false;
    const json body = ParseBodyOrError(request, response, ok);
    if (!ok) {
      return;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Apply(body, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Get("/api/v1/jobs", [&](const httplib::Request& request,
                                 httplib::Response& response) {
    if (!requireAuth(request, response)) {
      return;
    }
    int limit = 50;
    if (!ParseInteger(request.get_param_value("limit"), 50, limit)) {
      SendApiError(response, 422, "invalid_query", "limit must be an integer");
      return;
    }
    int status = 200;
    std::string errorCode;
    std::string errorMessage;
    const json result = hub.Jobs(limit, status, errorCode, errorMessage);
    SendJson(response, status, result);
  });

  server.Get(R"(/api/v1/jobs/([0-9a-f]+))",
             [&](const httplib::Request& request, httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               int status = 200;
               std::string errorCode;
               std::string errorMessage;
               const std::string jobId = request.matches[1].str();
               const json result =
                   hub.Job(jobId, status, errorCode, errorMessage);
               SendJson(response, status, result);
             });

  server.Post(R"(/api/v1/jobs/([0-9a-f]+)/undo)",
              [&](const httplib::Request& request, httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                int status = 200;
                std::string errorCode;
                std::string errorMessage;
                const std::string jobId = request.matches[1].str();
                const json result =
                    hub.Undo(jobId, status, errorCode, errorMessage);
                SendJson(response, status, result);
              });

  server.Post("/api/v1/selection",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                bool ok = false;
                const json body = ParseBodyOrError(request, response, ok);
                if (!ok) {
                  return;
                }
                if (!body.is_object() || !body.contains("paths") ||
                    !body["paths"].is_array()) {
                  SendApiError(response, 422, "invalid_request",
                               "paths must be an array");
                  return;
                }
                if (body["paths"].size() > 1000) {
                  SendApiError(response, 422, "invalid_request",
                               "too many selected paths");
                  return;
                }
                std::vector<std::string> paths;
                paths.reserve(body["paths"].size());
                for (const auto& entry : body["paths"]) {
                  if (!entry.is_string()) {
                    SendApiError(response, 422, "invalid_request",
                                 "every selected path must be a string");
                    return;
                  }
                  const std::string value = entry.get<std::string>();
                  if (!rh::IsAbsoluteUtf8(value)) {
                    SendApiError(response, 422, "path_not_absolute",
                                 "selected paths must be absolute");
                    return;
                  }
                  paths.push_back(value);
                }
                SendJson(response, 200, hub.SetSelection(paths));
              });
  server.Get("/api/v1/selection",
             [&](const httplib::Request& request,
                 httplib::Response& response) {
               if (!requireAuth(request, response)) {
                 return;
               }
               SendJson(response, 200, hub.GetSelection());
             });
  server.Post("/api/v1/selection/clear",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                if (!requireAuth(request, response)) {
                  return;
                }
                SendJson(response, 200, hub.ClearSelection());
              });

  auto serveIndex = [&](const httplib::Request&, httplib::Response& response) {
    const std::filesystem::path indexPath =
        rh::Utf8ToPath(webRoot) / L"index.html";
    std::string html = ReadFileText(indexPath);
    if (html.empty()) {
      SendApiError(response, 404, "web_root_missing",
                   "web/index.html was not found");
      return;
    }
    html = ReplaceAll(std::move(html), "__RH_TOKEN__", token);
    response.status = 200;
    response.set_content(html, "text/html; charset=utf-8");
    response.set_header("Cache-Control", "no-store");
  };
  server.Get("/", serveIndex);
  server.Get("/index.html", serveIndex);

  auto serveStaticFile = [&](const httplib::Request& request,
                             httplib::Response& response) {
    const std::string fileName = request.path.substr(1);
    if (fileName.empty() || fileName.find("..") != std::string::npos ||
        fileName.find('/') != std::string::npos ||
        fileName.find('\\') != std::string::npos) {
      SendApiError(response, 404, "not_found", "file not found");
      return;
    }
    const std::filesystem::path filePath =
        rh::Utf8ToPath(webRoot) / rh::Utf8ToPath(fileName);
    const std::string content = ReadFileText(filePath);
    if (content.empty()) {
      SendApiError(response, 404, "not_found", "file not found");
      return;
    }
    response.status = 200;
    response.set_content(content, MimeTypeFor(fileName));
    response.set_header("Cache-Control", "no-store");
  };
  server.Get("/app.js", serveStaticFile);
  server.Get("/app.css", serveStaticFile);

  server.Get(R"(/assets/.+)",
              [&](const httplib::Request& request,
                  httplib::Response& response) {
                const std::string relative = request.path.substr(1);
                if (relative.find("..") != std::string::npos ||
                    relative.find('\\') != std::string::npos) {
                  SendApiError(response, 404, "not_found", "file not found");
                  return;
                }
                const std::filesystem::path filePath =
                    rh::Utf8ToPath(webRoot) / rh::Utf8ToPath(relative);
                const std::string content = ReadFileText(filePath);
                if (content.empty()) {
                  SendApiError(response, 404, "not_found", "file not found");
                  return;
                }
                response.status = 200;
                response.set_content(content, MimeTypeFor(relative));
                response.set_header("Cache-Control", "public, max-age=3600");
              });

  if (!std::filesystem::exists(rh::Utf8ToPath(webRoot) / L"index.html")) {
    std::cerr << "warning: " << webRoot
              << " does not contain index.html; API will still run\n";
  }

  server.set_logger([](const httplib::Request& request,
                       const httplib::Response& response) {
    std::cerr << request.method << " " << request.path << " -> "
              << response.status << "\n";
  });

  std::cout << rh::version::kProductName << " Local Hub " << rh::version::kVersion
            << " listening on http://" << host << ":" << port << "\n";
  std::cout << "web root: " << webRoot << "\n";
  std::cout << "data dir: " << dataDir << "\n";
  std::cout.flush();

  if (!server.listen(host, port)) {
    std::cerr << "failed to listen on " << host << ":" << port << "\n";
    return 1;
  }
  return 0;
}
