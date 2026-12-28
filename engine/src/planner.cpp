#include "renamehub/planner.hpp"

#include <algorithm>
#include <unordered_map>
#include <utility>

namespace rh {

const char* PlanStateName(PlanState state) {
  switch (state) {
    case PlanState::Ready:
      return "ready";
    case PlanState::Conflict:
      return "conflict";
    case PlanState::Error:
      return "error";
    case PlanState::Unchanged:
      return "unchanged";
  }
  return "error";
}

Plan BuildPlan(const std::vector<std::string>& sources, const RuleSet& rules) {
  Plan plan;
  plan.items.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) {
    PlanItem item;
    item.index = index;
    item.source = sources[index];
    if (item.source.empty()) {
      item.state = PlanState::Error;
      item.code = "path_empty";
      item.message = "source path is empty";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!IsAbsoluteUtf8(item.source)) {
      item.state = PlanState::Error;
      item.code = "path_not_absolute";
      item.message = "source path must be absolute";
      plan.items.push_back(std::move(item));
      continue;
    }
    const FsPath sourcePath = Utf8ToPath(item.source);
    if (!PathExists(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "not_found";
      item.message = "source path does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (IsDirectory(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "unsupported_directory";
      item.message = "directory rename is not supported in M0";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (!IsRegularFile(sourcePath)) {
      item.state = PlanState::Error;
      item.code = "unsupported_source";
      item.message = "source is not a regular file";
      plan.items.push_back(std::move(item));
      continue;
    }
    const std::optional<FileIdentity> identity = GetFileIdentity(sourcePath);
    if (!identity.has_value()) {
      item.state = PlanState::Error;
      item.code = "identity_failed";
      item.message = "could not read source file identity";
      plan.items.push_back(std::move(item));
      continue;
    }
    item.identity = *identity;
    item.has_identity = true;
    item.old_name = PathToUtf8(sourcePath.filename());

    const NameOutcome outcome = ApplyRuleSet(sourcePath, rules, index);
    if (!outcome.ok) {
      item.state = PlanState::Error;
      item.code = outcome.code.empty() ? "rule_failed" : outcome.code;
      item.message = outcome.message;
      plan.items.push_back(std::move(item));
      continue;
    }
    item.new_name = outcome.new_name;
    if (!outcome.changed) {
      item.state = PlanState::Unchanged;
      item.target = item.source;
      plan.items.push_back(std::move(item));
      continue;
    }
    const FsPath targetPath = sourcePath.parent_path() / Utf8ToPath(item.new_name);
    item.target = PathToUtf8(targetPath);
    if (!PathExists(targetPath.parent_path()) ||
        !IsDirectory(targetPath.parent_path())) {
      item.state = PlanState::Error;
      item.code = "target_parent_missing";
      item.message = "target parent directory does not exist";
      plan.items.push_back(std::move(item));
      continue;
    }
    if (PathExists(targetPath)) {
      item.state = PlanState::Conflict;
      item.code = "target_exists";
      item.message = "target already exists";
      plan.items.push_back(std::move(item));
      continue;
    }
    item.state = PlanState::Ready;
    plan.items.push_back(std::move(item));
  }

  std::unordered_map<std::string, std::vector<std::size_t>> targetBuckets;
  for (std::size_t index = 0; index < plan.items.size(); ++index) {
    if (plan.items[index].target.empty()) {
      continue;
    }
    targetBuckets[LowerAscii(plan.items[index].target)].push_back(index);
  }
  for (const auto& [target, indices] : targetBuckets) {
    (void)target;
    std::size_t readyCount = 0;
    for (const std::size_t index : indices) {
      if (plan.items[index].state == PlanState::Ready) {
        ++readyCount;
      }
    }
    if (readyCount > 1) {
      for (const std::size_t index : indices) {
        if (plan.items[index].state == PlanState::Ready) {
          plan.items[index].state = PlanState::Conflict;
          plan.items[index].code = "duplicate_target";
          plan.items[index].message =
              "multiple sources resolve to the same target";
        }
      }
    }
  }

  for (const PlanItem& item : plan.items) {
    switch (item.state) {
      case PlanState::Ready:
        ++plan.summary.ready;
        break;
      case PlanState::Conflict:
        ++plan.summary.conflict;
        break;
      case PlanState::Error:
        ++plan.summary.error;
        break;
      case PlanState::Unchanged:
        ++plan.summary.unchanged;
        break;
    }
  }
  return plan;
}

}  // namespace rh
