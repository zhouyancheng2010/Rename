#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "renamehub/filesystem.hpp"
#include "renamehub/local_hub.hpp"
#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#endif

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

namespace {

using json = nlohmann::json;
using namespace rh;

std::string WideToUtf8Test(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(),
                      static_cast<int>(value.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

FsPath LongPath(const FsPath& path) {
  return FsPath(ToExtendedPath(path).native());
}

bool CreateDirectoryAt(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  if (CreateDirectoryW(extended.c_str(), nullptr)) {
    return true;
  }
  return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool WriteFileAt(const FsPath& path, const std::string& content) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle = CreateFileW(extended.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD written = 0;
  const bool ok =
      content.empty() ||
      (WriteFile(handle, content.data(), static_cast<DWORD>(content.size()),
                 &written, nullptr) &&
       written == content.size());
  CloseHandle(handle);
  return ok;
}

std::string ReadFileAt(const FsPath& path) {
  const std::wstring extended = ToExtendedPath(path).native();
  HANDLE handle = CreateFileW(extended.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return {};
  }
  std::string content;
  char buffer[4096];
  DWORD read = 0;
  while (ReadFile(handle, buffer, static_cast<DWORD>(sizeof(buffer)), &read,
                  nullptr) &&
         read > 0) {
    content.append(buffer, read);
  }
  CloseHandle(handle);
  return content;
}

std::wstring StreamPath(const FsPath& path, const std::wstring& stream) {
  return ToExtendedPath(path).native() + L":" + stream;
}

bool WriteStream(const FsPath& path, const std::wstring& stream,
                 const std::string& content) {
  HANDLE handle = CreateFileW(
      StreamPath(path, stream).c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD written = 0;
  const bool ok =
      WriteFile(handle, content.data(), static_cast<DWORD>(content.size()),
                &written, nullptr) &&
      written == content.size();
  CloseHandle(handle);
  return ok;
}

std::string ReadStream(const FsPath& path, const std::wstring& stream) {
  HANDLE handle = CreateFileW(
      StreamPath(path, stream).c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return {};
  }
  std::string content;
  char buffer[4096];
  DWORD read = 0;
  while (ReadFile(handle, buffer, static_cast<DWORD>(sizeof(buffer)), &read,
                  nullptr) &&
         read > 0) {
    content.append(buffer, read);
  }
  CloseHandle(handle);
  return content;
}

std::vector<std::wstring> ListStreams(const FsPath& path) {
  std::vector<std::wstring> streams;
  const std::wstring extended = ToExtendedPath(path).native();
  WIN32_FIND_STREAM_DATA data{};
  HANDLE find = FindFirstStreamW(extended.c_str(), FindStreamInfoStandard,
                                 &data, 0);
  if (find == INVALID_HANDLE_VALUE) {
    return streams;
  }
  do {
    if (data.cStreamName != nullptr &&
        wcscmp(data.cStreamName, L"::$DATA") != 0) {
      streams.emplace_back(data.cStreamName);
    }
  } while (FindNextStreamW(find, &data));
  FindClose(find);
  return streams;
}

bool SetDaclFromSddl(const FsPath& path, const wchar_t* sddl) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl, SDDL_REVISION_1, &descriptor, nullptr)) {
    return false;
  }
  BOOL present = FALSE;
  BOOL defaulted = FALSE;
  PACL dacl = nullptr;
  bool ok = false;
  if (GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted) &&
      present) {
    std::wstring target = ToExtendedPath(path).native();
    ok = SetNamedSecurityInfoW(target.data(), SE_FILE_OBJECT,
                               DACL_SECURITY_INFORMATION, nullptr, nullptr,
                               dacl, nullptr) == ERROR_SUCCESS;
  }
  LocalFree(descriptor);
  return ok;
}

std::string GetDaclSddl(const FsPath& path) {
  std::wstring target = ToExtendedPath(path).native();
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL dacl = nullptr;
  PSID owner = nullptr;
  PSID group = nullptr;
  const DWORD result = GetNamedSecurityInfoW(
      target.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, &owner,
      &group, &dacl, nullptr, &descriptor);
  if (result != ERROR_SUCCESS) {
    return {};
  }
  LPWSTR text = nullptr;
  std::string sddl;
  if (ConvertSecurityDescriptorToStringSecurityDescriptorW(
          descriptor, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text,
          nullptr)) {
    sddl = WideToUtf8Test(std::wstring(text));
    LocalFree(text);
  }
  if (descriptor != nullptr) {
    LocalFree(descriptor);
  }
  return sddl;
}

DWORD AttributesOf(const FsPath& path) {
  return GetFileAttributesW(ToExtendedPath(path).native().c_str());
}

bool SetAttributesOf(const FsPath& path, DWORD attributes) {
  return SetFileAttributesW(ToExtendedPath(path).native().c_str(),
                            attributes) != 0;
}

// Returns the actual on-disk name of an existing entry (so a case-only rename
// can be verified independently of case-insensitive path lookups).
std::wstring ActualName(const FsPath& path) {
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(ToExtendedPath(path).native().c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    return {};
  }
  FindClose(find);
  return std::wstring(data.cFileName);
}

#pragma pack(push, 1)
struct MountPointReparseBuffer {
  DWORD reparse_tag;
  WORD reparse_data_length;
  WORD reserved;
  WORD substitute_name_offset;
  WORD substitute_name_length;
  WORD print_name_offset;
  WORD print_name_length;
  WCHAR path_buffer[1];
};
#pragma pack(pop)

// Creates an NTFS junction directly (no external mklink/cmd process), so the
// test stays fast and does not depend on shell command availability.
bool CreateJunction(const FsPath& link, const FsPath& target) {
  const std::wstring linkWide = link.native();
  if (!CreateDirectoryW(linkWide.c_str(), nullptr)) {
    return false;
  }
  const std::wstring substitute = L"\\??\\" + target.native();
  const std::wstring print = target.native();
  const std::size_t substituteBytes = substitute.size() * sizeof(wchar_t);
  const std::size_t printBytes = print.size() * sizeof(wchar_t);
  const std::size_t pathBufferBytes = substituteBytes + 2 + printBytes + 2;
  std::vector<unsigned char> buffer(sizeof(MountPointReparseBuffer) -
                                        sizeof(wchar_t) + pathBufferBytes,
                                    0);
  auto* data = reinterpret_cast<MountPointReparseBuffer*>(buffer.data());
  data->reparse_tag = IO_REPARSE_TAG_MOUNT_POINT;
  data->reparse_data_length =
      static_cast<WORD>(8 + pathBufferBytes);
  data->reserved = 0;
  data->substitute_name_offset = 0;
  data->substitute_name_length = static_cast<WORD>(substituteBytes);
  data->print_name_offset = static_cast<WORD>(substituteBytes + 2);
  data->print_name_length = static_cast<WORD>(printBytes);
  std::memcpy(data->path_buffer, substitute.c_str(), substituteBytes);
  std::memcpy(reinterpret_cast<unsigned char*>(data->path_buffer) +
                  substituteBytes + 2,
              print.c_str(), printBytes);
  HANDLE handle = CreateFileW(
      linkWide.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    RemoveDirectoryW(linkWide.c_str());
    return false;
  }
  DWORD returned = 0;
  const BOOL ok = DeviceIoControl(
      handle, FSCTL_SET_REPARSE_POINT, data,
      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
  CloseHandle(handle);
  if (!ok) {
    RemoveDirectoryW(linkWide.c_str());
    return false;
  }
  return IsReparsePoint(link);
}

bool CreateFileSymlink(const FsPath& link, const FsPath& target) {
  return CreateSymbolicLinkW(link.native().c_str(), target.native().c_str(),
                             SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
}

bool CreateDirectorySymlink(const FsPath& link, const FsPath& target) {
  return CreateSymbolicLinkW(
             link.native().c_str(), target.native().c_str(),
             SYMBOLIC_LINK_FLAG_DIRECTORY |
                 SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
}

bool ParseRules(const char* text, RuleSet& rules) {
  std::string code;
  std::string message;
  return ParseRuleSet(json::parse(text), rules, code, message);
}

struct TempDirectory {
  FsPath path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-safety-" + GenerateRandomHex(8));
    CreateDirectoryAt(path);
  }

  ~TempDirectory() {
    std::string code;
    std::string message;
    if (!RemovePath(path, code, message)) {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// SAFE-007: long paths, Unicode, case-only rename
// ---------------------------------------------------------------------------

TEST_CASE("long paths beyond MAX_PATH work through the filesystem layer") {
  TempDirectory temp;
  FsPath longDir = temp.path / L"longpath";
  REQUIRE(CreateDirectoryAt(longDir));
  for (int index = 0; index < 12; ++index) {
    longDir /= L"segment-abcdefghijklmnop";
    REQUIRE(CreateDirectoryAt(longDir));
  }
  const std::string longDirUtf8 = PathToUtf8(longDir);
  REQUIRE(longDirUtf8.size() > 260);

  // Short paths stay untouched; long absolute and UNC paths get \\?\.
  CHECK(ToExtendedPath(temp.path).native() == temp.path.native());
  CHECK(ToExtendedPath(longDir).native().rfind(L"\\\\?\\", 0) == 0);
  const std::string longUnc =
      "\\\\server\\share\\" + std::string(260, 'a');
  const FsPath longUncPath = Utf8ToPath(longUnc);
  CHECK(ToExtendedPath(longUncPath).native().rfind(L"\\\\?\\UNC\\server\\share\\",
                                                   0) == 0);

  const FsPath longFile = longDir / L"报告-é-😀.txt";
  REQUIRE(WriteFileAt(longFile, "long-path-data"));
  CHECK(PathExists(longFile));
  CHECK(IsRegularFile(longFile));
  CHECK(IsDirectory(longDir));
  const std::optional<FileIdentity> before = GetFileIdentity(longFile);
  REQUIRE(before.has_value());
  CHECK(before->size == 14);

  // Directory listing and recursive scan work on the long directory.
  std::string code;
  std::string message;
  const auto page = ListDirectoryPage(longDir, 0, 10, code, message);
  REQUIRE(page.has_value());
  REQUIRE(page->entries.size() == 1);
  CHECK(page->entries[0].name == "报告-é-😀.txt");
  bool hasMore = false;
  const auto scanned = ScanDirectoryTree(longDir, false, true, false, 100,
                                         hasMore, code, message);
  REQUIRE(scanned.has_value());
  CHECK(scanned->size() == 1);
  CHECK_FALSE(hasMore);
  const auto finalPath = GetFinalPathUtf8(longDir);
  CHECK(finalPath.has_value());

  // Planner + rename on the long path.
  RuleSet rules;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"pre-"}])", rules));
  const Plan plan = BuildPlan({PathToUtf8(longFile)}, rules);
  REQUIRE(plan.items.size() == 1);
  CHECK(plan.items[0].state == PlanState::Ready);
  const FsPath longTarget = longDir / L"pre-报告-é-😀.txt";
  CHECK(plan.items[0].target == PathToUtf8(longTarget));
  REQUIRE(RenameNoReplace(longFile, longTarget, code, message));
  CHECK_FALSE(PathExists(longFile));
  CHECK(PathExists(longTarget));
  CHECK(ReadFileAt(longTarget) == "long-path-data");
  const std::optional<FileIdentity> after = GetFileIdentity(longTarget);
  REQUIRE(after.has_value());
  CHECK(SameIdentity(*before, *after));

  // Copy, move and remove on long paths.
  const FsPath longCopy = longDir / L"copy-😀.txt";
  const FsPath longMoved = longDir / L"moved-😀.txt";
  REQUIRE(CopyPathNoReplace(longTarget, longCopy, code, message));
  CHECK(ReadFileAt(longCopy) == "long-path-data");
  REQUIRE(MovePathNoReplace(longCopy, longMoved, code, message));
  CHECK_FALSE(PathExists(longCopy));
  CHECK(PathExists(longMoved));
  REQUIRE(RemovePath(longMoved, code, message));
  CHECK_FALSE(PathExists(longMoved));
  REQUIRE(RemovePath(longTarget, code, message));
  CHECK_FALSE(PathExists(longTarget));

  // Path length / encoding validation (RULE-019).
  std::string reason;
  CHECK(ValidatePathLengthUtf8("C:\\work\\a.txt", reason));
  CHECK(reason.empty());
  const std::string hugePath = "C:\\" + std::string(33000, 'a');
  CHECK_FALSE(ValidatePathLengthUtf8(hugePath, reason));
  CHECK(reason == "path_too_long");
  CHECK_FALSE(ValidatePathLengthUtf8(std::string("C:\\a\0b", 6), reason));
  CHECK(reason == "path_contains_nul");
  CHECK_FALSE(ValidatePathLengthUtf8(std::string("C:\\bad\xFF.txt"), reason));
  CHECK(reason == "invalid_utf8");
  CHECK(ValidatePathLengthUtf8(longUnc, reason));
}

TEST_CASE("Unicode Chinese and emoji names validate and rename") {
  TempDirectory temp;
  const FsPath chinese = temp.path / L"中文报告-😀-é.txt";
  const FsPath latin = temp.path / L"Straße-Übung-Ñandú.txt";
  REQUIRE(WriteFileAt(chinese, "cn"));
  REQUIRE(WriteFileAt(latin, "latin"));

  std::string code;
  std::string message;
  CHECK(ValidateFileNameUtf8("正常名称.txt", code));
  CHECK(ValidateFileNameUtf8("中文😀报告.txt", code));
  CHECK(ValidateFileNameUtf8("😀", code));

  RuleSet lower;
  REQUIRE(ParseRules(R"([{"type":"case","mode":"lower"}])", lower));
  const Plan plan = BuildPlan({PathToUtf8(latin)}, lower);
  REQUIRE(plan.items.size() == 1);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].new_name == "straße-übung-ñandú.txt");
  const FsPath latinLower = temp.path / L"straße-übung-ñandú.txt";
  REQUIRE(RenameNoReplace(latin, latinLower, code, message));
  CHECK(ActualName(latinLower) == L"straße-übung-ñandú.txt");
  CHECK(ReadFileAt(latinLower) == "latin");
  REQUIRE(RenameNoReplace(latinLower, latin, code, message));

  RuleSet prefix;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"已处理-"}])", prefix));
  const Plan chinesePlan = BuildPlan({PathToUtf8(chinese)}, prefix);
  REQUIRE(chinesePlan.items.size() == 1);
  CHECK(chinesePlan.items[0].state == PlanState::Ready);
  const FsPath chineseTarget = temp.path / L"已处理-中文报告-😀-é.txt";
  REQUIRE(RenameNoReplace(chinese, chineseTarget, code, message));
  CHECK(PathExists(chineseTarget));
  CHECK(ReadFileAt(chineseTarget) == "cn");

  // Invalid UTF-8 and UTF-16 unit length limits.
  std::string reason;
  CHECK_FALSE(ValidateFileNameUtf8(std::string("bad\xFF.txt"), reason));
  CHECK(reason == "invalid_utf8");
  CHECK_FALSE(ValidateFileNameUtf8(std::string("bad\xC3"), reason));
  CHECK(reason == "invalid_utf8");
  CHECK(ValidateFileNameUtf8(std::string(255, 'a'), reason));
  CHECK_FALSE(ValidateFileNameUtf8(std::string(256, 'a'), reason));
  CHECK(reason == "name_too_long");
  std::string emoji255;
  for (int index = 0; index < 127; ++index) {
    emoji255 += "😀";
  }
  emoji255 += "a";
  CHECK(ValidateFileNameUtf8(emoji255, reason));
  std::string emoji256;
  for (int index = 0; index < 128; ++index) {
    emoji256 += "😀";
  }
  CHECK_FALSE(ValidateFileNameUtf8(emoji256, reason));
  CHECK(reason == "name_too_long");
}

TEST_CASE("case-only renames are planned as renames and executed on NTFS") {
  TempDirectory temp;
  const FsPath source = temp.path / L"CaseOnly.txt";
  REQUIRE(WriteFileAt(source, "case-data"));
  const std::optional<FileIdentity> before = GetFileIdentity(source);
  REQUIRE(before.has_value());

  RuleSet lower;
  REQUIRE(ParseRules(R"([{"type":"case","mode":"lower"}])", lower));
  const FsPath target = temp.path / L"caseonly.txt";

  const Plan plan = BuildPlan({PathToUtf8(source)}, lower);
  REQUIRE(plan.items.size() == 1);
  CHECK(plan.items[0].state == PlanState::Ready);
  CHECK(plan.items[0].code == "case_only_rename");
  CHECK(plan.items[0].new_name == "caseonly.txt");
  CHECK(plan.items[0].target == PathToUtf8(target));
  // On a case-insensitive volume the target "exists" as the same entry.
  CHECK(PathExists(target));
  CHECK(IsSameFile(source, target));
  CHECK(IsSameFile(PathToUtf8(source), PathToUtf8(target)));
  CHECK_FALSE(IsSameFile(source, temp.path / L"missing.txt"));

  // skip/suffix policies must not turn a case-only rename into a skip/suffix.
  ConflictOptions skip;
  skip.policy = "skip";
  const Plan skipped = BuildPlan({PathToUtf8(source)}, lower, {}, false, {},
                                 true, skip);
  REQUIRE(skipped.items.size() == 1);
  CHECK(skipped.items[0].state == PlanState::Ready);
  CHECK(skipped.items[0].code == "case_only_rename");
  ConflictOptions suffix;
  suffix.policy = "suffix";
  const Plan suffixed = BuildPlan({PathToUtf8(source)}, lower, {}, false, {},
                                  true, suffix);
  REQUIRE(suffixed.items.size() == 1);
  CHECK(suffixed.items[0].state == PlanState::Ready);
  CHECK(suffixed.items[0].new_name == "caseonly.txt");

  std::string code;
  std::string message;
  REQUIRE(RenameNoReplace(source, target, code, message));
  CHECK(ActualName(target) == L"caseonly.txt");
  CHECK(ReadFileAt(target) == "case-data");
  const std::optional<FileIdentity> after = GetFileIdentity(target);
  REQUIRE(after.has_value());
  CHECK(SameIdentity(*before, *after));
  CHECK(IsSameFile(source, target));

  // Undo restores the original casing.
  REQUIRE(RenameNoReplace(target, source, code, message));
  CHECK(ActualName(source) == L"CaseOnly.txt");
  CHECK(ReadFileAt(source) == "case-data");

  // Unicode case-only rename (Ä -> ä).
  const FsPath umlaut = temp.path / L"Ärger.txt";
  REQUIRE(WriteFileAt(umlaut, "umlaut"));
  const Plan umlautPlan = BuildPlan({PathToUtf8(umlaut)}, lower);
  REQUIRE(umlautPlan.items.size() == 1);
  CHECK(umlautPlan.items[0].state == PlanState::Ready);
  CHECK(umlautPlan.items[0].code == "case_only_rename");
  const FsPath umlautTarget = temp.path / L"ärger.txt";
  REQUIRE(RenameNoReplace(umlaut, umlautTarget, code, message));
  CHECK(ActualName(umlautTarget) == L"ärger.txt");
  CHECK(ReadFileAt(umlautTarget) == "umlaut");
  REQUIRE(RenameNoReplace(umlautTarget, umlaut, code, message));

  // A target that exists as a *different* file is still a conflict.
  const FsPath lowerA = temp.path / L"a.txt";
  const FsPath upperB = temp.path / L"B.txt";
  REQUIRE(WriteFileAt(lowerA, "A"));
  REQUIRE(WriteFileAt(upperB, "B"));
  const NameOverrides toB = {{PathToUtf8(lowerA), "b.txt"}};
  const Plan conflict = BuildPlan({PathToUtf8(lowerA)}, lower, {}, false, {},
                                  true, {}, toB);
  REQUIRE(conflict.items.size() == 1);
  CHECK(conflict.items[0].state == PlanState::Conflict);
  CHECK(conflict.items[0].code == "target_exists");

  // Two sources whose targets differ only by case collide as duplicate_target.
  const FsPath x = temp.path / L"x.txt";
  const FsPath y = temp.path / L"y.txt";
  REQUIRE(WriteFileAt(x, "x"));
  REQUIRE(WriteFileAt(y, "y"));
  RuleSet noop;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"q"}])", noop));
  const NameOverrides caseDup = {{PathToUtf8(x), "Same.txt"},
                                 {PathToUtf8(y), "same.txt"}};
  const Plan duplicate = BuildPlan({PathToUtf8(x), PathToUtf8(y)}, noop, {},
                                   false, {}, true, {}, caseDup);
  REQUIRE(duplicate.items.size() == 2);
  CHECK(duplicate.items[0].state == PlanState::Conflict);
  CHECK(duplicate.items[1].state == PlanState::Conflict);
  CHECK(duplicate.items[0].code == "duplicate_target");
  CHECK(duplicate.items[1].code == "duplicate_target");
}

TEST_CASE("LocalHub applies and undoes a case-only rename end to end") {
  TempDirectory temp;
  const FsPath folder = temp.path / L"case-hub";
  REQUIRE(CreateDirectoryAt(folder));
  REQUIRE(WriteFileAt(folder / L"CaseOnly.txt", "hub-case"));

  LocalHub hub(PathToUtf8(temp.path / L"data"));
  std::string code;
  std::string message;
  REQUIRE(hub.Init(code, message));

  nlohmann::json request;
  request["paths"] = nlohmann::json::array({PathToUtf8(folder / L"CaseOnly.txt")});
  request["rules"] = nlohmann::json::parse(R"([{"type":"case","mode":"lower"}])");
  request["kind"] = "file";

  int status = 200;
  const nlohmann::json planned = hub.Preview(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(planned["ok"].get<bool>());
  CHECK(planned["data"]["items"][0]["code"] == "case_only_rename");
  CHECK(planned["data"]["items"][0]["new_name"] == "caseonly.txt");

  const nlohmann::json applied = hub.Apply(request, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(applied["ok"].get<bool>());
  CHECK(applied["data"]["state"] == "succeeded");
  CHECK(ActualName(folder / L"caseonly.txt") == L"caseonly.txt");
  CHECK(ReadFileAt(folder / L"caseonly.txt") == "hub-case");

  const std::string jobId = applied["data"]["id"].get<std::string>();
  const nlohmann::json undone = hub.Undo(jobId, status, code, message);
  REQUIRE(status == 200);
  REQUIRE(undone["ok"].get<bool>());
  CHECK(ActualName(folder / L"CaseOnly.txt") == L"CaseOnly.txt");
  CHECK(ReadFileAt(folder / L"CaseOnly.txt") == "hub-case");
}

// ---------------------------------------------------------------------------
// SAFE-007: junctions and symbolic links
// ---------------------------------------------------------------------------

TEST_CASE("junctions are renamed in place but never followed or copied") {
  TempDirectory temp;
  const FsPath realDir = temp.path / L"real";
  REQUIRE(CreateDirectoryAt(realDir));
  const FsPath inside = realDir / L"inside.txt";
  REQUIRE(WriteFileAt(inside, "inside-data"));
  const FsPath junction = temp.path / L"junction";
  if (!CreateJunction(junction, realDir)) {
    MESSAGE("SKIP: could not create a directory junction (mklink /J failed)");
    return;
  }
  REQUIRE(IsReparsePoint(junction));
  CHECK(IsDirectory(junction));
  CHECK(PathExists(junction));

  std::string code;
  std::string message;
  // Copy must refuse to follow/duplicate a reparse point.
  const FsPath copyTarget = temp.path / L"junction-copy";
  CHECK_FALSE(CopyPathNoReplace(junction, copyTarget, code, message));
  CHECK(code == "reparse_point_unsupported");
  CHECK_FALSE(PathExists(copyTarget));
  CHECK(ReadFileAt(inside) == "inside-data");

  // Same-volume move renames the link itself; the target data stays put.
  const FsPath junctionMoved = temp.path / L"junction-moved";
  REQUIRE(MovePathNoReplace(junction, junctionMoved, code, message));
  CHECK(IsReparsePoint(junctionMoved));
  CHECK_FALSE(PathExists(junction));
  CHECK(PathExists(inside));
  CHECK(ReadFileAt(inside) == "inside-data");
  REQUIRE(MovePathNoReplace(junctionMoved, junction, code, message));

  // Removing a junction removes only the link, never the target contents.
  const FsPath removable = temp.path / L"junction-remove";
  REQUIRE(CreateJunction(removable, realDir));
  REQUIRE(RemovePath(removable, code, message));
  CHECK_FALSE(PathExists(removable));
  CHECK(PathExists(inside));
  CHECK(ReadFileAt(inside) == "inside-data");

  // Copying a directory that contains a junction fails explicitly and cleans
  // up the partial copy.
  const FsPath container = temp.path / L"container";
  REQUIRE(CreateDirectoryAt(container));
  REQUIRE(WriteFileAt(container / L"plain.txt", "plain"));
  REQUIRE(CreateJunction(container / L"nested-link", realDir));
  const FsPath containerCopy = temp.path / L"container-copy";
  CHECK_FALSE(CopyPathNoReplace(container, containerCopy, code, message));
  CHECK(code == "reparse_point_unsupported");
  CHECK_FALSE(PathExists(containerCopy));
  CHECK(ReadFileAt(container / L"plain.txt") == "plain");

  // Planner: copy refuses; in-place rename and same-volume move are allowed.
  RuleSet rules;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"renamed-"}])", rules));
  const FsPath outDir = temp.path / L"out";
  REQUIRE(CreateDirectoryAt(outDir));
  OutputOptions copyOut;
  copyOut.mode = "copy";
  copyOut.dir = PathToUtf8(outDir);
  const Plan copyPlan =
      BuildPlan({PathToUtf8(junction)}, rules, {}, true, copyOut);
  REQUIRE(copyPlan.items.size() == 1);
  CHECK(copyPlan.items[0].state == PlanState::Error);
  CHECK(copyPlan.items[0].code == "reparse_point_unsupported");

  const Plan renamePlan = BuildPlan({PathToUtf8(junction)}, rules, {}, true);
  REQUIRE(renamePlan.items.size() == 1);
  CHECK(renamePlan.items[0].state == PlanState::Ready);

  OutputOptions moveOut;
  moveOut.mode = "move";
  moveOut.dir = PathToUtf8(outDir);
  const Plan movePlan =
      BuildPlan({PathToUtf8(junction)}, rules, {}, true, moveOut);
  REQUIRE(movePlan.items.size() == 1);
  CHECK(movePlan.items[0].state == PlanState::Ready);

  // Output directory that physically sits inside the source through a
  // junction is rejected even though the lexical paths look unrelated.
  const FsPath realOut = realDir / L"out";
  REQUIRE(CreateDirectoryAt(realOut));
  const FsPath alias = temp.path / L"alias";
  REQUIRE(CreateJunction(alias, realDir));
  OutputOptions insideOut;
  insideOut.mode = "copy";
  insideOut.dir = PathToUtf8(alias / L"out");
  const Plan insidePlan =
      BuildPlan({PathToUtf8(realDir)}, rules, {}, true, insideOut);
  REQUIRE(insidePlan.items.size() == 1);
  CHECK(insidePlan.items[0].state == PlanState::Error);
  CHECK(insidePlan.items[0].code == "output_inside_source");

  // Recursive scan skips reparse points and terminates even with a loop.
  const FsPath loopContainer = temp.path / L"loop-container";
  REQUIRE(CreateDirectoryAt(loopContainer));
  REQUIRE(WriteFileAt(loopContainer / L"plain.txt", "plain"));
  REQUIRE(CreateJunction(loopContainer / L"loop", loopContainer));
  bool hasMore = false;
  const auto scanned = ScanDirectoryTree(loopContainer, true, true, false,
                                         100, hasMore, code, message);
  REQUIRE(scanned.has_value());
  CHECK_FALSE(hasMore);
  CHECK(scanned->size() == 1);
  CHECK(scanned->at(0).name == "plain.txt");
}

TEST_CASE("symbolic links are never followed by copy, move or remove") {
  TempDirectory temp;
  const FsPath target = temp.path / L"target.txt";
  REQUIRE(WriteFileAt(target, "target-data"));
  const FsPath link = temp.path / L"link.txt";
  if (!CreateFileSymlink(link, target)) {
    MESSAGE(
        "SKIP: symbolic link creation was denied (needs administrator or "
        "Developer Mode); symlink cases are covered only by junction tests");
    return;
  }
  REQUIRE(IsReparsePoint(link));
  CHECK(IsRegularFile(link));

  // Identity snapshots the link entry itself rather than its target.
  const std::optional<FileIdentity> linkIdentity = GetFileIdentity(link);
  const std::optional<FileIdentity> targetIdentity = GetFileIdentity(target);
  REQUIRE(linkIdentity.has_value());
  REQUIRE(targetIdentity.has_value());
  CHECK_FALSE(IsSameFile(link, target));
  CHECK(SameIdentity(*linkIdentity, *targetIdentity) == false);

  std::string code;
  std::string message;
  const FsPath linkCopy = temp.path / L"link-copy.txt";
  CHECK_FALSE(CopyPathNoReplace(link, linkCopy, code, message));
  CHECK(code == "reparse_point_unsupported");
  CHECK_FALSE(PathExists(linkCopy));
  CHECK(ReadFileAt(target) == "target-data");

  // Renaming the link moves only the link; the target stays untouched.
  const FsPath renamedLink = temp.path / L"link-renamed.txt";
  REQUIRE(RenameNoReplace(link, renamedLink, code, message));
  CHECK(PathExists(renamedLink));
  CHECK_FALSE(PathExists(link));
  CHECK(ReadFileAt(target) == "target-data");
  REQUIRE(RemovePath(renamedLink, code, message));
  CHECK_FALSE(PathExists(renamedLink));
  CHECK(PathExists(target));
  CHECK(ReadFileAt(target) == "target-data");

  // Dangling symlink: still detected as a reparse point and removable as a
  // link without touching the missing target.
  const FsPath dangling = temp.path / L"dangling.txt";
  REQUIRE(CreateFileSymlink(dangling, temp.path / L"missing.txt"));
  CHECK(IsReparsePoint(dangling));
  CHECK(PathExists(dangling));
  CHECK(GetFileIdentity(dangling).has_value());
  CHECK_FALSE(CopyPathNoReplace(dangling, temp.path / L"dangling-copy.txt", code,
                                message));
  CHECK(code == "reparse_point_unsupported");
  REQUIRE(RemovePath(dangling, code, message));
  CHECK_FALSE(PathExists(dangling));
  CHECK_FALSE(PathExists(temp.path / L"missing.txt"));

  // Self-referential symlink must not loop or hang.
  const FsPath loop = temp.path / L"self-loop.txt";
  REQUIRE(CreateFileSymlink(loop, loop));
  CHECK(IsReparsePoint(loop));
  CHECK(PathExists(loop));
  CHECK(GetFileIdentity(loop).has_value());
  CHECK_FALSE(CopyPathNoReplace(loop, temp.path / L"loop-copy.txt", code,
                                message));
  CHECK(code == "reparse_point_unsupported");
  REQUIRE(RemovePath(loop, code, message));
  CHECK_FALSE(PathExists(loop));

  // Planner: in-place rename is allowed, copy is refused.
  RuleSet rules;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"renamed-"}])", rules));
  const FsPath plannerLink = temp.path / L"planner-link.txt";
  REQUIRE(CreateFileSymlink(plannerLink, target));
  const Plan copyPlan = BuildPlan({PathToUtf8(plannerLink)}, rules, {}, false,
                                  OutputOptions{"copy", PathToUtf8(temp.path)});
  REQUIRE(copyPlan.items.size() == 1);
  CHECK(copyPlan.items[0].state == PlanState::Error);
  CHECK(copyPlan.items[0].code == "reparse_point_unsupported");
  const Plan renamePlan = BuildPlan({PathToUtf8(plannerLink)}, rules);
  REQUIRE(renamePlan.items.size() == 1);
  CHECK(renamePlan.items[0].state == PlanState::Ready);
  REQUIRE(RemovePath(plannerLink, code, message));

  // Directory symlinks (when the environment allows creating them).
  const FsPath realDir = temp.path / L"real-dir";
  REQUIRE(CreateDirectoryAt(realDir));
  REQUIRE(WriteFileAt(realDir / L"inside.txt", "inside"));
  const FsPath dirLink = temp.path / L"dir-link";
  if (CreateDirectorySymlink(dirLink, realDir)) {
    CHECK(IsReparsePoint(dirLink));
    CHECK_FALSE(CopyPathNoReplace(dirLink, temp.path / L"dir-link-copy", code,
                                  message));
    CHECK(code == "reparse_point_unsupported");
    REQUIRE(RemovePath(dirLink, code, message));
    CHECK(PathExists(realDir / L"inside.txt"));
  } else {
    MESSAGE("SKIP: directory symbolic link creation was denied; junctions "
            "cover the directory reparse-point path");
  }
}

// ---------------------------------------------------------------------------
// SAFE-007: ADS and ACL preservation / degradation
// ---------------------------------------------------------------------------

TEST_CASE("copy preserves alternate data streams and ACLs") {
  TempDirectory temp;
  const FsPath source = temp.path / L"src.txt";
  REQUIRE(WriteFileAt(source, "acl-ads-data"));
  REQUIRE(WriteStream(source, L"secret", "stream-secret"));
  REQUIRE(WriteStream(source, L"meta", "stream-meta"));
  const std::vector<std::wstring> sourceStreams = ListStreams(source);
  REQUIRE(sourceStreams.size() == 2);

  // Give the source an explicit, recognisable DACL (Everyone read + admins and
  // SYSTEM full control so the test can still manipulate the file).
  const wchar_t* sddl =
      L"D:(A;;GR;;;WD)(A;;GA;;;BA)(A;;GA;;;SY)";
  REQUIRE(SetDaclFromSddl(source, sddl));
  REQUIRE(GetDaclSddl(source).find(";;;WD)") != std::string::npos);

  const FsPath target = temp.path / L"dst.txt";
  std::string code;
  std::string message;
  TransferReport report;
  REQUIRE(CopyPathNoReplace(source, target, code, message, &report));
  CHECK(report.acl_supported);
  CHECK(report.acl_preserved);
  CHECK(report.ads_supported);
  CHECK(report.ads_preserved);
  CHECK(ReadFileAt(target) == "acl-ads-data");
  CHECK(ReadStream(target, L"secret") == "stream-secret");
  CHECK(ReadStream(target, L"meta") == "stream-meta");
  const std::vector<std::wstring> targetStreams = ListStreams(target);
  CHECK(targetStreams.size() == 2);
  // The explicit Everyone ACE must have been copied; inherited ACEs from the
  // temp directory do not contain WD.
  const std::string targetDacl = GetDaclSddl(target);
  CHECK(targetDacl.find(";;;WD)") != std::string::npos);
  CHECK(RemovePath(target, code, message));

  // Read-only + ADS + ACL together: CopyFileW sets the read-only attribute, the
  // ADS copy is verified/corrected, and undo can still remove the copy.
  const FsPath readOnly = temp.path / L"ro-source.txt";
  REQUIRE(WriteFileAt(readOnly, "ro-data"));
  REQUIRE(WriteStream(readOnly, L"rostream", "ro-stream"));
  REQUIRE(SetDaclFromSddl(readOnly, sddl));
  REQUIRE(SetAttributesOf(readOnly, FILE_ATTRIBUTE_READONLY));
  const FsPath readOnlyCopy = temp.path / L"ro-copy.txt";
  TransferReport roReport;
  REQUIRE(CopyPathNoReplace(readOnly, readOnlyCopy, code, message, &roReport));
  CHECK(roReport.ads_preserved);
  CHECK(roReport.acl_preserved);
  CHECK((AttributesOf(readOnlyCopy) & FILE_ATTRIBUTE_READONLY) != 0);
  CHECK(ReadStream(readOnlyCopy, L"rostream") == "ro-stream");
  CHECK(GetDaclSddl(readOnlyCopy).find(";;;WD)") != std::string::npos);
  REQUIRE(RemovePath(readOnlyCopy, code, message));
  CHECK_FALSE(PathExists(readOnlyCopy));
  CHECK(PathExists(readOnly));
}

// ---------------------------------------------------------------------------
// SAFE-007: read-only and locked files
// ---------------------------------------------------------------------------

TEST_CASE("read-only files rename, copy and remove; locked files report file_in_use") {
  TempDirectory temp;
  const FsPath readOnly = temp.path / L"readonly.txt";
  REQUIRE(WriteFileAt(readOnly, "ro"));
  REQUIRE(SetAttributesOf(readOnly, FILE_ATTRIBUTE_READONLY));

  std::string code;
  std::string message;
  const FsPath renamed = temp.path / L"readonly-renamed.txt";
  REQUIRE(RenameNoReplace(readOnly, renamed, code, message));
  CHECK((AttributesOf(renamed) & FILE_ATTRIBUTE_READONLY) != 0);
  CHECK(ReadFileAt(renamed) == "ro");
  REQUIRE(RenameNoReplace(renamed, readOnly, code, message));

  const FsPath copied = temp.path / L"readonly-copy.txt";
  REQUIRE(CopyPathNoReplace(readOnly, copied, code, message));
  CHECK((AttributesOf(copied) & FILE_ATTRIBUTE_READONLY) != 0);
  REQUIRE(RemovePath(copied, code, message));
  CHECK_FALSE(PathExists(copied));

  const FsPath locked = temp.path / L"locked.txt";
  REQUIRE(WriteFileAt(locked, "locked"));
  HANDLE exclusive = CreateFileW(
      LongPath(locked).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(exclusive != INVALID_HANDLE_VALUE);
  const FsPath lockedTarget = temp.path / L"locked-renamed.txt";
  CHECK_FALSE(RenameNoReplace(locked, lockedTarget, code, message));
  CHECK(code == "file_in_use");
  CHECK_FALSE(MovePathNoReplace(locked, lockedTarget, code, message));
  CHECK(code == "file_in_use");
  CHECK_FALSE(CopyPathNoReplace(locked, temp.path / L"locked-copy.txt", code,
                                message));
  CHECK(code == "file_in_use");
  CHECK_FALSE(RemovePath(locked, code, message));
  CHECK(code == "file_in_use");
  CloseHandle(exclusive);

  REQUIRE(RenameNoReplace(locked, lockedTarget, code, message));
  CHECK(PathExists(lockedTarget));
  REQUIRE(RenameNoReplace(lockedTarget, locked, code, message));

  // Opened for reading with FILE_SHARE_READ: rename/delete are blocked, copy
  // is still allowed.
  HANDLE shared = CreateFileW(
      LongPath(locked).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(shared != INVALID_HANDLE_VALUE);
  CHECK_FALSE(RenameNoReplace(locked, lockedTarget, code, message));
  CHECK(code == "file_in_use");
  const FsPath sharedCopy = temp.path / L"locked-shared-copy.txt";
  REQUIRE(CopyPathNoReplace(locked, sharedCopy, code, message));
  CHECK(ReadFileAt(sharedCopy) == "locked");
  CloseHandle(shared);
  REQUIRE(RemovePath(sharedCopy, code, message));
}

// ---------------------------------------------------------------------------
// RULE-019: reserved names, illegal characters, case conflicts
// ---------------------------------------------------------------------------

TEST_CASE("file name validation covers Windows reserved names and illegal characters") {
  std::string reason;
  const std::vector<std::string> valid = {
      "正常名称.txt", "é.txt", "😀.txt", "CONX.txt", "COM10.txt",
      "LPT10.txt",   "a b.txt", " .hidden", "a..b.txt", "name"};
  for (const std::string& name : valid) {
    CHECK_MESSAGE(ValidateFileNameUtf8(name, reason),
                  "expected valid: " << name << " -> " << reason);
  }
  const std::vector<std::string> reserved = {
      "CON",     "CON.txt", "con.tar.gz", "PRN",  "AUX",     "NUL",
      "COM1",    "COM9.log", "LPT1",      "LPT9.txt", "com1.txt"};
  for (const std::string& name : reserved) {
    CHECK_MESSAGE(!ValidateFileNameUtf8(name, reason),
                  "expected reserved: " << name);
    CHECK(reason == "reserved_name");
  }
  CHECK_FALSE(ValidateFileNameUtf8(".", reason));
  CHECK(reason == "reserved_name");
  CHECK_FALSE(ValidateFileNameUtf8("..", reason));
  CHECK(reason == "reserved_name");

  const std::vector<std::string> illegal = {
      "a<b.txt", "a>b.txt", "a:b.txt", "a\"b.txt", "a/b.txt", "a\\b.txt",
      "a|b.txt", "a?b.txt", "a*b.txt", "a\x01" "b.txt", "a\x1F" "b.txt"};
  for (const std::string& name : illegal) {
    CHECK_MESSAGE(!ValidateFileNameUtf8(name, reason),
                  "expected illegal: " << name);
    CHECK(reason == "illegal_character");
  }
  const std::vector<std::string> trailing = {"a.", "a ", "a...", "a  "};
  for (const std::string& name : trailing) {
    CHECK_FALSE(ValidateFileNameUtf8(name, reason));
    CHECK(reason == "trailing_space_or_dot");
  }
  CHECK_FALSE(ValidateFileNameUtf8("", reason));
  CHECK(reason == "empty_name");
  CHECK_FALSE(ValidateFileNameUtf8(std::string("bad\xFF.txt"), reason));
  CHECK(reason == "invalid_utf8");

  // Planner-level target validation: overrides and path length.
  TempDirectory temp;
  const FsPath file = temp.path / L"a.txt";
  REQUIRE(WriteFileAt(file, "x"));
  RuleSet rules;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"q"}])", rules));
  const auto planWithOverride = [&](const std::string& newName) {
    return BuildPlan({PathToUtf8(file)}, rules, {}, false, {}, true, {},
                     {{PathToUtf8(file), newName}});
  };
  const Plan reservedPlan = planWithOverride("CON.txt");
  REQUIRE(reservedPlan.items.size() == 1);
  CHECK(reservedPlan.items[0].state == PlanState::Error);
  CHECK(reservedPlan.items[0].code == "invalid_target_name");
  CHECK(reservedPlan.items[0].message == "reserved_name");
  const Plan illegalPlan = planWithOverride("bad:name.txt");
  CHECK(illegalPlan.items[0].state == PlanState::Error);
  CHECK(illegalPlan.items[0].code == "invalid_target_name");
  CHECK(illegalPlan.items[0].message == "illegal_character");
  const Plan longPlan = planWithOverride(std::string(256, 'x'));
  CHECK(longPlan.items[0].state == PlanState::Error);
  CHECK(longPlan.items[0].code == "invalid_target_name");
  CHECK(longPlan.items[0].message == "name_too_long");
  const Plan trailingPlan = planWithOverride("trailing.");
  CHECK(trailingPlan.items[0].state == PlanState::Error);
  CHECK(trailingPlan.items[0].message == "trailing_space_or_dot");

  // A source path beyond the NT path limit is rejected before touching the
  // filesystem (RULE-019 path length).
  const std::string hugeSource = "C:\\" + std::string(33000, 'a');
  const Plan hugePlan = BuildPlan({hugeSource}, rules);
  REQUIRE(hugePlan.items.size() == 1);
  CHECK(hugePlan.items[0].state == PlanState::Error);
  CHECK(hugePlan.items[0].code == "path_too_long");
}

// ---------------------------------------------------------------------------
// SAFE-007: SMB / UNC and drive enumeration (environment-dependent)
// ---------------------------------------------------------------------------

TEST_CASE("UNC paths are recognised and remote shares are reported") {
  CHECK(IsAbsoluteUtf8("C:\\work\\a.txt"));
  CHECK(IsAbsoluteUtf8("\\\\?\\C:\\work\\a.txt"));
  CHECK(IsAbsoluteUtf8("\\\\server\\share\\dir\\a.txt"));
  CHECK_FALSE(IsAbsoluteUtf8("relative\\a.txt"));
  CHECK_FALSE(IsAbsoluteUtf8(""));

  // Long UNC paths are converted to the extended UNC form.
  const std::string longUnc =
      "\\\\server\\share\\" + std::string(260, 'a') + "\\file.txt";
  CHECK(ToExtendedPath(Utf8ToPath(longUnc))
            .native()
            .rfind(L"\\\\?\\UNC\\server\\share\\", 0) == 0);
  std::string reason;
  CHECK(ValidatePathLengthUtf8(longUnc, reason));
  // A missing UNC path fails cleanly as not_found (no write/network mutation).
  RuleSet rules;
  REQUIRE(ParseRules(R"([{"type":"add_prefix","text":"q"}])", rules));
  const Plan uncPlan =
      BuildPlan({R"(\\127.0.0.1\renamehub-missing-share\missing.txt)"}, rules);
  REQUIRE(uncPlan.items.size() == 1);
  CHECK(uncPlan.items[0].state == PlanState::Error);
  CHECK(uncPlan.items[0].code == "not_found");

  // Real SMB semantics (ACL/ADS/locking on a remote share) require a mapped
  // remote drive; report whether one is available instead of guessing.
  const std::vector<DriveInfo> drives = ListDrives();
  CHECK_FALSE(drives.empty());
  bool hasRemote = false;
  for (const DriveInfo& drive : drives) {
    if (drive.type == "remote") {
      hasRemote = true;
    }
  }
  if (!hasRemote) {
    MESSAGE("SKIP: no mapped SMB/remote drive on this host; real SMB share "
            "tests (ACL/ADS/locking over SMB) were not executed. UNC path "
            "recognition, extended-path conversion and clean not_found "
            "behaviour were verified.");
  } else {
    MESSAGE("NOTE: a remote drive is mapped, but this suite intentionally "
            "does not write to network shares; SMB write-path semantics remain "
            "a manual verification item.");
  }
}
