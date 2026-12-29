const localToken =
  document.querySelector<HTMLMetaElement>('meta[name="rh-token"]')?.content ?? "";

const apiBase = "/api/v1";

export class ApiError extends Error {
  status: number;
  code: string;
  data?: unknown;

  constructor(status: number, code: string, message: string, data?: unknown) {
    super(message);
    this.name = "ApiError";
    this.status = status;
    this.code = code;
    this.data = data;
  }
}

export interface Health {
  status: string;
  component: string;
  version: string;
  git_commit: string;
  db: string;
  uptime_s: number;
}

export interface DriveInfo {
  letter: string;
  root: string;
  label: string;
  filesystem: string;
  type: string;
  total_bytes: number;
  free_bytes: number;
}

export interface DirectoryEntry {
  name: string;
  path: string;
  is_directory: boolean;
  size: number;
  modified_filetime: number;
}

export interface DirectoryPage {
  path: string;
  entries: DirectoryEntry[];
  has_more: boolean;
  next_offset: number;
}

export type RuleType =
  | "strip_prefix"
  | "strip_suffix"
  | "trim"
  | "find_replace"
  | "regex_replace"
  | "add_prefix"
  | "add_suffix"
  | "case"
  | "numbering"
  | "date"
  | "template"
  | "parent_name";

export interface ApiRule {
  type: RuleType;
  pattern?: string;
  replacement?: string;
  search?: string;
  replace?: string;
  match?: "all" | "first";
  case_sensitive?: boolean;
  mode?: string;
  text?: string;
  start?: number;
  step?: number;
  padding?: number;
  separator?: string;
  position?: "prefix" | "suffix";
  format?: string;
}

export interface Filters {
  include?: string[];
  exclude?: string[];
}

export interface PlanItem {
  index: number;
  source: string;
  target: string;
  old_name: string;
  new_name: string;
  status: "ready" | "conflict" | "error" | "unchanged" | "skipped";
  code: string;
  message: string;
}

export interface PlanSummary {
  ready: number;
  conflict: number;
  error: number;
  unchanged: number;
  skipped: number;
}

export interface PlanResult {
  items: PlanItem[];
  summary: PlanSummary;
}

export interface JobItem {
  index: number;
  source: string;
  target: string;
  old_name: string;
  new_name: string;
  status: string;
  code: string;
  message: string;
}

export interface Job {
  id: string;
  created_at: string;
  state: string;
  can_undo: boolean;
  source_dir?: string;
  rules: ApiRule[];
  items: JobItem[];
  summary: Record<string, number>;
}

export interface JobSummary {
  id: string;
  created_at: string;
  state: string;
  item_count: number;
  source_dir?: string;
}

async function request<T>(path: string, init?: RequestInit): Promise<T> {
  const headers = new Headers(init?.headers);
  if (localToken && !headers.has("X-RH-Token")) {
    headers.set("X-RH-Token", localToken);
  }
  if (init?.body && !headers.has("Content-Type")) {
    headers.set("Content-Type", "application/json");
  }

  let response: Response;
  try {
    response = await fetch(apiBase + path, { ...init, headers });
  } catch {
    throw new ApiError(0, "network_error", "无法连接本机 Hub");
  }

  let payload: any;
  try {
    payload = await response.json();
  } catch {
    throw new ApiError(response.status, "invalid_response", "服务返回了无法解析的响应");
  }

  if (!response.ok || !payload?.ok) {
    throw new ApiError(
      response.status,
      String(payload?.code ?? "request_failed"),
      String(payload?.message ?? `HTTP ${response.status}`),
      payload?.data,
    );
  }
  return payload.data as T;
}

export function getHealth(): Promise<Health> {
  return request<Health>("/health");
}

export async function getDrives(): Promise<DriveInfo[]> {
  const data = await request<{ drives: DriveInfo[] }>("/drives");
  return data.drives;
}

export function listDirectory(path: string, offset = 0, limit = 200): Promise<DirectoryPage> {
  const query = new URLSearchParams({
    path,
    offset: String(offset),
    limit: String(limit),
  });
  return request<DirectoryPage>(`/fs/list?${query.toString()}`);
}

export function getHomeDirectory(): Promise<{ path: string }> {
  return request<{ path: string }>("/fs/home");
}

function requestBody(paths: string[], rules: ApiRule[], filters?: Filters) {
  const body: { paths: string[]; rules: ApiRule[]; filters?: Filters } = { paths, rules };
  if (filters && ((filters.include?.length ?? 0) > 0 || (filters.exclude?.length ?? 0) > 0)) {
    body.filters = filters;
  }
  return JSON.stringify(body);
}

export function previewChanges(
  paths: string[],
  rules: ApiRule[],
  filters?: Filters,
): Promise<PlanResult> {
  return request<PlanResult>("/preview", {
    method: "POST",
    body: requestBody(paths, rules, filters),
  });
}

export function applyChanges(paths: string[], rules: ApiRule[], filters?: Filters): Promise<Job> {
  return request<Job>("/jobs", {
    method: "POST",
    body: requestBody(paths, rules, filters),
  });
}

export async function listJobs(limit = 50): Promise<JobSummary[]> {
  const data = await request<{ jobs: JobSummary[] }>(`/jobs?limit=${limit}`);
  return data.jobs;
}

export function undoJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/undo`, {
    method: "POST",
    body: "{}",
  });
}

export function getJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}`);
}

export interface PendingSelection {
  paths: string[];
}

export function getSelection(): Promise<PendingSelection> {
  return request<PendingSelection>("/selection");
}

export function clearSelection(): Promise<{ count: number }> {
  return request<{ count: number }>("/selection/clear", {
    method: "POST",
    body: "{}",
  });
}
