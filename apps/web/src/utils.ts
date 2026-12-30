import { ApiError } from "./api";
import type { PlanItem } from "./api";

const CODE_TEXT: Record<string, string> = {
  target_exists: "目标名称已存在，默认不会覆盖",
  target_exists_skipped: "目标已存在，按冲突策略跳过",
  target_exists_replace: "目标已存在，执行前会备份并替换",
  target_suffixed: "目标已存在，已自动加序号",
  name_list_exhausted: "导入的名称数量不足，无法继续对应",
  backup_failed: "备份目标文件失败，未执行替换",
  undo_backup_missing: "备份文件已不存在，无法恢复被替换的原文件",
  undo_backup_target_exists: "目标路径被占用，无法恢复备份",
  invalid_conflict: "冲突处理设置无效",
  duplicate_target: "多个源文件会改成同一个名称",
  path_not_absolute: "必须使用绝对路径",
  path_empty: "路径不能为空",
  not_found: "文件或目录不存在",
  unsupported_directory: "当前验证版本暂不支持目录改名",
  unsupported_source: "不支持的源文件类型",
  invalid_target_name: "目标名称不合法",
  empty_name: "名称不能为空",
  reserved_name: "使用了 Windows 保留名称",
  illegal_character: "名称包含非法字符",
  trailing_space_or_dot: "名称不能以空格或点结尾",
  name_too_long: "名称过长",
  invalid_utf8: "名称编码无效",
  parent_name_unavailable: "无法取得父目录名，根目录下的文件不适用",
  invalid_rule: "规则格式无效",
  invalid_rules: "规则列表无效",
  invalid_filters: "文件筛选条件无效",
  invalid_template: "模板格式无效",
  date_unavailable: "无法读取文件修改时间",
  metadata_unavailable: "无法读取文件元数据",
  filtered_out: "未匹配文件筛选条件，已跳过",
  unsupported_rule: "不支持的规则类型",
  invalid_request: "请求内容无效",
  invalid_json: "JSON 格式无效",
  source_changed: "文件在预览后发生了变化",
  source_not_found: "源文件已不存在",
  access_denied: "没有权限访问该路径",
  file_in_use: "文件正在被占用",
  rename_failed: "重命名失败",
  identity_failed: "无法读取文件身份",
  source_invalid: "源文件路径无效",
  invalid_path: "路径无效",
  no_items: "没有可处理的文件",
  plan_blocked: "预览存在冲突或错误，不能执行",
  not_a_directory: "输入的路径不是文件夹",
  list_failed: "读取目录失败",
  unauthorized: "本地会话已失效，请刷新页面",
  invalid_query: "查询参数无效",
  internal_error: "服务内部发生错误",
  network_error: "无法连接本机 Hub",
  job_not_found: "任务不存在",
  nothing_to_undo: "该任务没有可以撤销的操作",
  undo_target_missing: "已改名的文件已不存在",
  undo_target_changed: "文件在改名后又发生了变化",
  undo_source_exists: "原路径已被其他文件占用",
  unchanged: "名称不会发生变化",
  db_error: "本地任务存储异常",
  random_failed: "无法创建任务编号",
  hash_mismatch: "复制后 SHA-256 校验不一致，已删除副本",
  interrupted: "任务被中断，该项未执行；已成功项仍可撤销",
  busy: "另一项改名/撤销操作正在进行，请稍后重试",
  no_attribute: "请至少选择一项要修改的时间或属性",
  invalid_time: "时间格式无效",
  invalid_output: "保存方式设置无效",
  output_dir_missing: "目标目录不存在",
  output_inside_source: "目标目录不能位于被移动/复制的文件夹内部",
  output_dir_invalid: "目标目录无效",
  invalid_overrides: "逐项修改内容无效",
  mkdir_failed: "创建文件夹失败",
  create_failed: "创建文件失败",
  parent_missing: "父目录不存在",
  scan_failed: "扫描目录失败",
  picker_failed: "无法打开系统选择框",
  regex_timeout: "正则表达式执行超时，请简化规则或缩短文件名",
  regex_too_complex: "正则表达式过于复杂，请简化后重试",
  regex_input_too_long: "文件名过长，无法执行正则匹配",
  path_too_long: "路径超过系统长度限制",
  reparse_point_unsupported: "不支持重解析点（符号链接/联接）目标",
  case_only_rename: "仅修改大小写",
};

export function describeCode(code: string, fallback?: string): string {
  if (!code) {
    return fallback || "操作失败";
  }
  return CODE_TEXT[code] ?? fallback ?? code;
}

export function errorText(error: unknown): string {
  if (error instanceof ApiError) {
    if (error.code === "invalid_target_name" && error.message) {
      return `目标名称不合法：${describeCode(error.message)}`;
    }
    if ((error.code === "invalid_rules" || error.code === "invalid_rule") && error.message) {
      return `规则无效：${error.message}`;
    }
    if (error.code === "invalid_filters" && error.message) {
      return `文件筛选无效：${error.message}`;
    }
    return describeCode(error.code, error.message);
  }
  if (error instanceof Error) {
    return error.message;
  }
  return "操作失败";
}

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) {
    return "0 B";
  }
  const units = ["B", "KB", "MB", "GB", "TB"];
  let value = bytes;
  let index = 0;
  while (value >= 1024 && index < units.length - 1) {
    value /= 1024;
    index += 1;
  }
  return `${value.toFixed(index === 0 ? 0 : 1)} ${units[index]}`;
}

export function formatFileTime(filetime: number): string {
  if (!Number.isFinite(filetime) || filetime <= 0) {
    return "—";
  }
  const millis = filetime / 10000 - 11644473600000;
  return formatDate(new Date(millis).toISOString());
}

export function formatDate(value: string): string {
  if (!value) {
    return "—";
  }
  const date = new Date(value);
  if (Number.isNaN(date.getTime())) {
    return "—";
  }
  const formatter = new Intl.DateTimeFormat("zh-CN", {
    year: "numeric",
    month: "2-digit",
    day: "2-digit",
    hour: "2-digit",
    minute: "2-digit",
    hour12: false,
  });
  return formatter.format(date);
}

export function shortenId(id: string): string {
  if (!id) {
    return "—";
  }
  return id.length > 10 ? `${id.slice(0, 8)}…` : id;
}

export function planStatusLabel(status: PlanItem["status"]): string {
  switch (status) {
    case "ready":
      return "可执行";
    case "conflict":
      return "冲突";
    case "error":
      return "错误";
    case "unchanged":
      return "未变化";
    case "skipped":
      return "已过滤";
  }
}

export function planStatusType(
  status: PlanItem["status"],
): "success" | "warning" | "danger" | "info" {
  switch (status) {
    case "ready":
      return "success";
    case "conflict":
      return "warning";
    case "error":
      return "danger";
    case "unchanged":
      return "info";
    case "skipped":
      return "info";
  }
}

export function stateLabel(state: string): string {
  switch (state) {
    case "running":
      return "执行中";
    case "succeeded":
      return "执行成功";
    case "partial":
      return "部分成功";
    case "failed":
      return "执行失败";
    case "undone":
      return "已撤销";
    case "undo_partial":
      return "撤销部分失败";
    default:
      return state || "未知";
  }
}

export function stateType(state: string): "success" | "warning" | "danger" | "info" {
  switch (state) {
    case "succeeded":
      return "success";
    case "partial":
      return "warning";
    case "failed":
    case "undo_partial":
      return "danger";
    case "undone":
    case "running":
      return "info";
    default:
      return "info";
  }
}

export function driveRootOf(path: string): string | null {
  const match = /^([A-Za-z]:)[\\/]?/.exec(path);
  return match ? `${match[1].toUpperCase()}\\` : null;
}

export function getParentPath(current: string): string | null {
  if (!current) {
    return null;
  }
  const trimmed = current.replace(/[\\/]+$/, "");
  if (/^[A-Za-z]:$/.test(trimmed)) {
    return null;
  }
  if (trimmed.startsWith("\\\\")) {
    const parts = trimmed
      .slice(2)
      .split(/[\\/]/)
      .filter(Boolean);
    if (parts.length <= 2) {
      return null;
    }
    parts.pop();
    return `\\\\${parts.join("\\")}`;
  }
  const index = Math.max(trimmed.lastIndexOf("\\"), trimmed.lastIndexOf("/"));
  if (index < 0) {
    return null;
  }
  if (index === 0) {
    return trimmed.startsWith("/") ? "/" : null;
  }
  const parent = trimmed.slice(0, index);
  if (/^[A-Za-z]:$/.test(parent)) {
    return `${parent}\\`;
  }
  return parent || null;
}
