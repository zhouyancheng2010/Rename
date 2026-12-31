import { ApiError } from "./api";
import type { PlanItem } from "./api";
import { locale, t, type MessageKey } from "./i18n";

// Error/status codes are translated through the `code.<code>` keys in i18n.ts.
// Unknown codes fall back to the message supplied by the Hub (or the raw code),
// preserving the previous behaviour while keeping the UI bilingual.
export function describeCode(code: string, fallback?: string): string {
  if (!code) {
    return fallback || t("utils.operationFailed");
  }
  const key = `code.${code}` as MessageKey;
  const translated = t(key);
  if (translated !== key) {
    return translated;
  }
  return fallback ?? code;
}

export function errorText(error: unknown): string {
  if (error instanceof ApiError) {
    if (error.code === "invalid_target_name" && error.message) {
      return t("utils.invalidTargetName", { detail: describeCode(error.message) });
    }
    if ((error.code === "invalid_rules" || error.code === "invalid_rule") && error.message) {
      return t("utils.invalidRule", { detail: error.message });
    }
    if (error.code === "invalid_filters" && error.message) {
      return t("utils.invalidFilters", { detail: error.message });
    }
    // RULE-016: imported name tables report a stable code plus a detail
    // message (line number, duplicate key, ...). Show both so the user can
    // find the offending row in the imported file.
    if (
      (error.code.startsWith("name_map_") ||
        error.code.startsWith("name_list_") ||
        error.code.startsWith("name_import_")) &&
      error.message
    ) {
      return t("utils.invalidImport", {
        reason: describeCode(error.code),
        detail: error.message,
      });
    }
    return describeCode(error.code, error.message);
  }
  if (error instanceof Error) {
    return error.message;
  }
  return t("utils.operationFailed");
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

function dateLocale(): string {
  return locale.value === "en" ? "en-US" : "zh-CN";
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
  const formatter = new Intl.DateTimeFormat(dateLocale(), {
    year: "numeric",
    month: "2-digit",
    day: "2-digit",
    hour: "2-digit",
    minute: "2-digit",
    hour12: false,
  });
  return formatter.format(date);
}

/** Formats a Date as a locale-aware local clock time (hh:mm:ss). */
export function formatClock(date: Date): string {
  return date.toLocaleTimeString(dateLocale(), { hour12: false });
}

/** Formats a Date / timestamp / ISO string as a locale-aware local date-time. */
export function formatDateTime(value: string | number | Date): string {
  if (typeof value === "string" && !value) {
    return "—";
  }
  const date = value instanceof Date ? value : new Date(value);
  if (Number.isNaN(date.getTime())) {
    return typeof value === "string" ? value : "—";
  }
  return date.toLocaleString(dateLocale(), { hour12: false });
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
      return t("plan.status.ready");
    case "conflict":
      return t("plan.status.conflict");
    case "error":
      return t("plan.status.error");
    case "unchanged":
      return t("plan.status.unchanged");
    case "skipped":
      return t("plan.status.skipped");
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
      return t("jobs.state.running");
    case "succeeded":
      return t("jobs.state.succeeded");
    case "partial":
      return t("jobs.state.partial");
    case "failed":
      return t("jobs.state.failed");
    case "undone":
      return t("jobs.state.undone");
    case "undo_partial":
      return t("jobs.state.undo_partial");
    case "paused":
      return t("jobs.state.paused");
    case "cancelling":
      return t("jobs.state.cancelling");
    case "cancelled":
      return t("jobs.state.cancelled");
    default:
      return state || t("jobs.state.unknown");
  }
}

export function stateType(state: string): "success" | "warning" | "danger" | "info" {
  switch (state) {
    case "succeeded":
      return "success";
    case "partial":
    case "paused":
    case "cancelling":
      return "warning";
    case "failed":
    case "undo_partial":
      return "danger";
    case "undone":
    case "running":
    case "cancelled":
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
