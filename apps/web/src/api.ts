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
  | "parent_name"
  | "name_list"
  | "name_map"
  | "delete_position"
  | "chinese_convert"
  | "pinyin"
  | "extension"
  | "split_template"
  | "insert_at"
  | "script";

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
  // numbering/delete_position/date use prefix|suffix|only; RULE-001 insert_at
  // uses a zero-based code-point index (negative counts from the end) or the
  // string aliases "start"/"end".
  position?: "prefix" | "suffix" | "only" | number | string;
  // RULE-001 insert_at: "stem" (default) or "full".
  target?: "stem" | "full";
  format?: string;
  // RULE-010 date rule: timestamp source and time zone.
  source?: "modified" | "created" | "accessed";
  timezone?: "local" | "utc";
  seed?: string;
  counter_scope?: "global" | "parent";
  random_length?: number;
  delimiter?: string;
  trim_fields?: boolean;
  // RULE-017 restricted sandbox script. The script receives the current name
  // through whitelisted functions (name(), ext(), full(), parent(), index(),
  // ...) and must return the complete new file name. It never gets file,
  // network or process access; see engine/include/renamehub/sandbox.hpp.
  script?: string;
}

export type TargetKind = "file" | "directory" | "mixed";

export interface Filters {
  include?: string[];
  exclude?: string[];
  include_regex?: string[];
  exclude_regex?: string[];
  extensions?: string[];
  min_size?: number;
  max_size?: number;
  modified_after?: number;
  modified_before?: number;
  readonly?: boolean;
  hidden?: boolean;
  // SEL-003: maximum nesting depth relative to the source root (0 = only
  // entries directly inside the root, -1/absent = unlimited).
  max_depth?: number;
  // SEL-003: directory names or glob patterns to prune (case-insensitive).
  exclude_dirs?: string[];
  // SEL-003: absolute source root used by max_depth/exclude_dirs.
  base_dir?: string;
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

// SEL-007: non-blocking plan warning (e.g. protected_path_warning). Only
// present when there is something to warn about.
export interface PlanWarning {
  code: string;
  message: string;
  paths: string[];
}

export interface PlanResult {
  items: PlanItem[];
  summary: PlanSummary;
  warnings?: PlanWarning[];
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
  backup?: string;
}

export interface Job {
  id: string;
  created_at: string;
  updated_at?: string;
  state: string;
  can_undo: boolean;
  can_pause?: boolean;
  can_resume?: boolean;
  can_cancel?: boolean;
  can_retry?: boolean;
  priority?: number;
  control?: string;
  attempt?: number;
  max_attempts?: number;
  origin?: string;
  error?: string;
  idempotency_key?: string;
  progress?: { total: number; processed: number; percent: number };
  source_dir?: string;
  output_mode?: "inplace" | "move" | "copy";
  output_dir?: string;
  conflict_policy?: "fail" | "skip" | "suffix" | "replace";
  rules: ApiRule[];
  items: JobItem[];
  summary: Record<string, number>;
  // Present on compact control responses (pause/resume/cancel/retry): the
  // per-item array is omitted and item_count carries the total.
  item_count?: number;
  items_omitted?: boolean;
}

export interface JobSummary {
  id: string;
  created_at: string;
  updated_at?: string;
  state: string;
  item_count: number;
  source_dir?: string;
  priority?: number;
  control?: string;
  attempt?: number;
  max_attempts?: number;
  origin?: string;
  done_count?: number;
  failed_count?: number;
}

export type JobTerminalState =
  | "succeeded"
  | "partial"
  | "failed"
  | "cancelled"
  | "undone"
  | "undo_partial";

export function isTerminalJobState(state: string): state is JobTerminalState {
  return (
    state === "succeeded" ||
    state === "partial" ||
    state === "failed" ||
    state === "cancelled" ||
    state === "undone" ||
    state === "undo_partial"
  );
}

export async function request<T>(path: string, init?: RequestInit): Promise<T> {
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

export interface PathStat {
  path: string;
  name: string;
  exists: boolean;
  is_directory: boolean;
  is_file: boolean;
}

export function statPath(path: string): Promise<PathStat> {
  const query = new URLSearchParams({ path });
  return request<PathStat>(`/fs/stat?${query.toString()}`);
}

export interface ScanResult {
  path: string;
  entries: DirectoryEntry[];
  has_more: boolean;
}

export function scanDirectory(
  path: string,
  recursive: boolean,
  includeFiles: boolean,
  includeDirectories: boolean,
  limit = 5000,
  options?: { excludeDirs?: string[]; maxDepth?: number },
): Promise<ScanResult> {
  const query = new URLSearchParams({
    path,
    recursive: recursive ? "1" : "0",
    include_files: includeFiles ? "1" : "0",
    include_dirs: includeDirectories ? "1" : "0",
    limit: String(limit),
  });
  if (options?.excludeDirs && options.excludeDirs.length > 0) {
    query.set("exclude_dirs", options.excludeDirs.join(";"));
  }
  if (options?.maxDepth !== undefined && options.maxDepth >= 0) {
    query.set("max_depth", String(options.maxDepth));
  }
  return request<ScanResult>(`/fs/scan?${query.toString()}`);
}

export interface OutputOptions {
  mode: "inplace" | "move" | "copy";
  dir?: string;
  verify_hash?: boolean;
}

export interface ConflictOptions {
  policy: "fail" | "skip" | "suffix" | "replace";
  backup_dir?: string;
}

function hasFilters(filters?: Filters): boolean {
  if (!filters) return false;
  return (
    (filters.include?.length ?? 0) > 0 ||
    (filters.exclude?.length ?? 0) > 0 ||
    (filters.include_regex?.length ?? 0) > 0 ||
    (filters.exclude_regex?.length ?? 0) > 0 ||
    (filters.extensions?.length ?? 0) > 0 ||
    Boolean(filters.min_size) ||
    Boolean(filters.max_size) ||
    Boolean(filters.modified_after) ||
    Boolean(filters.modified_before) ||
    Boolean(filters.readonly) ||
    Boolean(filters.hidden) ||
    (filters.max_depth !== undefined && filters.max_depth >= 0) ||
    (filters.exclude_dirs?.length ?? 0) > 0 ||
    Boolean(filters.base_dir)
  );
}

function requestBody(
  paths: string[],
  rules: ApiRule[],
  filters?: Filters,
  kind?: TargetKind,
  output?: OutputOptions,
  conflict?: ConflictOptions,
  overrides?: Record<string, string>,
) {
  const body: {
    paths: string[];
    rules: ApiRule[];
    filters?: Filters;
    kind?: TargetKind;
    output?: OutputOptions;
    conflict?: ConflictOptions;
    overrides?: Record<string, string>;
  } = { paths, rules };
  if (hasFilters(filters)) {
    body.filters = filters;
  }
  if (kind) {
    body.kind = kind;
  }
  if (output && output.mode !== "inplace") {
    body.output = output;
  }
  if (conflict && conflict.policy !== "fail") {
    body.conflict = conflict;
  }
  if (overrides && Object.keys(overrides).length > 0) {
    body.overrides = overrides;
  }
  return JSON.stringify(body);
}

export function previewChanges(
  paths: string[],
  rules: ApiRule[],
  filters?: Filters,
  kind?: TargetKind,
  output?: OutputOptions,
  conflict?: ConflictOptions,
  overrides?: Record<string, string>,
): Promise<PlanResult> {
  return request<PlanResult>("/preview", {
    method: "POST",
    body: requestBody(paths, rules, filters, kind, output, conflict, overrides),
  });
}

export function applyChanges(
  paths: string[],
  rules: ApiRule[],
  filters?: Filters,
  kind?: TargetKind,
  output?: OutputOptions,
  conflict?: ConflictOptions,
  overrides?: Record<string, string>,
): Promise<Job> {
  // Jobs are queued on the background worker; wait for the terminal state so
  // existing callers (ToolWorkbench) keep their synchronous-style flow while
  // the rename itself can be paused/cancelled from the jobs page.
  return request<Job>("/jobs/queue", {
    method: "POST",
    body: requestBody(paths, rules, filters, kind, output, conflict, overrides),
  }).then((job) => {
    if (isTerminalJobState(job.state)) {
      return job;
    }
    return waitForJob(job.id, { timeoutMs: 15 * 60 * 1000 });
  });
}

// Queues a job and resolves as soon as it is accepted (state "running").
export function applyChangesQueued(
  paths: string[],
  rules: ApiRule[],
  filters?: Filters,
  kind?: TargetKind,
  output?: OutputOptions,
  conflict?: ConflictOptions,
  overrides?: Record<string, string>,
  options?: {
    priority?: number;
    maxAttempts?: number;
    origin?: string;
    idempotencyKey?: string;
  },
): Promise<Job> {
  const body = JSON.parse(
    requestBody(paths, rules, filters, kind, output, conflict, overrides),
  ) as Record<string, unknown>;
  if (options?.priority !== undefined) body.priority = options.priority;
  if (options?.maxAttempts !== undefined) body.max_attempts = options.maxAttempts;
  if (options?.origin) body.origin = options.origin;
  if (options?.idempotencyKey) body.idempotency_key = options.idempotencyKey;
  return request<Job>("/jobs/queue", {
    method: "POST",
    body: JSON.stringify(body),
  });
}

export interface WaitForJobOptions {
  timeoutMs?: number;
  intervalMs?: number;
  onUpdate?: (job: Job) => void;
}

// Polls a queued job until it reaches a terminal state (succeeded/partial/
// failed/cancelled/undone/undo_partial) or the timeout elapses. Transient
// polling errors are tolerated; five consecutive failures are rethrown.
export async function waitForJob(
  jobId: string,
  options: WaitForJobOptions = {},
): Promise<Job> {
  const timeoutMs = options.timeoutMs ?? 15 * 60 * 1000;
  const intervalMs = options.intervalMs ?? 150;
  const deadline = Date.now() + timeoutMs;
  let last: Job | null = null;
  let consecutiveErrors = 0;
  while (Date.now() < deadline) {
    try {
      const job = await getJob(jobId);
      last = job;
      options.onUpdate?.(job);
      consecutiveErrors = 0;
      if (isTerminalJobState(job.state)) {
        return job;
      }
    } catch (error) {
      consecutiveErrors += 1;
      if (consecutiveErrors >= 5) {
        throw error;
      }
    }
    await new Promise((resolve) => setTimeout(resolve, intervalMs));
  }
  if (last) {
    return last;
  }
  return getJob(jobId);
}

export interface JobListFilter {
  state?: string;
  priority?: number;
  minPriority?: number;
  order?: "created_desc" | "created_asc" | "priority";
  origin?: string;
}

export async function listJobs(
  limit = 50,
  filter?: JobListFilter,
): Promise<JobSummary[]> {
  const query = new URLSearchParams({ limit: String(limit) });
  if (filter?.state) query.set("state", filter.state);
  if (filter?.priority !== undefined) query.set("priority", String(filter.priority));
  if (filter?.minPriority !== undefined) {
    query.set("min_priority", String(filter.minPriority));
  }
  if (filter?.order) query.set("order", filter.order);
  if (filter?.origin) query.set("origin", filter.origin);
  const data = await request<{ jobs: JobSummary[] }>(
    `/jobs?${query.toString()}`,
  );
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

// SAFE-006 job control. Each call returns the refreshed job; pause/cancel may
// return "running"/"cancelling" while the worker finishes the current item,
// so callers should poll getJob() until the state settles.
export function pauseJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/pause`, {
    method: "POST",
    body: "{}",
  });
}

export function resumeJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/resume`, {
    method: "POST",
    body: "{}",
  });
}

export function cancelJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/cancel`, {
    method: "POST",
    body: "{}",
  });
}

export function retryJob(jobId: string): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/retry`, {
    method: "POST",
    body: "{}",
  });
}

export function setJobPriority(jobId: string, priority: number): Promise<Job> {
  return request<Job>(`/jobs/${encodeURIComponent(jobId)}/priority`, {
    method: "POST",
    body: JSON.stringify({ priority }),
  });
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

export function clearJobs(): Promise<{ deleted: number; skipped_active?: number }> {
  return request<{ deleted: number; skipped_active?: number }>("/jobs", {
    method: "DELETE",
  });
}

// Opens the native Windows file/folder picker through the local Hub. Returns
// null when the picker is unavailable so the caller can fall back to the
// in-app browser.
export async function pickNativePaths(
  mode: "file" | "folder",
  multiple = true,
): Promise<string[] | null> {
  try {
    const data = await request<{ paths: string[] }>("/dialog/pick", {
      method: "POST",
      body: JSON.stringify({ mode, multiple }),
    });
    return data.paths ?? [];
  } catch {
    return null;
  }
}

export interface TimeAttributeItem {
  path: string;
  name: string;
  exists: boolean;
  is_directory?: boolean;
  created?: string;
  accessed?: string;
  modified?: string;
  readonly?: boolean;
  hidden?: boolean;
  error?: string;
}

export interface TimeAttributeRequest {
  paths: string[];
  preview?: boolean;
  set_created?: boolean;
  set_accessed?: boolean;
  set_modified?: boolean;
  created?: string;
  accessed?: string;
  modified?: string;
  readonly?: "unchanged" | "on" | "off";
  hidden?: "unchanged" | "on" | "off";
}

export function timeAttributes(requestBody: TimeAttributeRequest): Promise<
  | { items: TimeAttributeItem[]; count: number }
  | { updated: number; failed: { path: string; message: string }[] }
> {
  return request("/attributes/time", {
    method: "POST",
    body: JSON.stringify(requestBody),
  });
}

export interface ExtractRequest {
  paths: string[];
  include_extension: boolean;
  include_path: boolean;
  include_created: boolean;
  include_modified: boolean;
  kind?: "file" | "folder";
  output_dir: string;
  file_name: string;
  format?: string;
  // SEL-003: exclude_dirs/max_depth/base_dir applied to the exported list.
  filters?: Filters;
}

export interface ExtractResult {
  file: string;
  count: number;
  columns: string[];
  filtered?: number;
}

export function extractNames(body: ExtractRequest): Promise<ExtractResult> {
  return request<ExtractResult>("/extract", {
    method: "POST",
    body: JSON.stringify(body),
  });
}

export interface MakeFoldersRequest {
  parent: string;
  name: string;
  kind?: "folder" | "file";
  count: number;
  start?: number;
  step?: number;
  padding?: number;
  separator?: string;
  position?: "prefix" | "suffix";
  only_number?: boolean;
  mode?: "number" | "alpha" | "random" | "time";
  format?: string;
  dry_run?: boolean;
}

export interface MakeFoldersResult {
  parent: string;
  kind?: "folder" | "file";
  names?: { name: string; exists: boolean }[];
  created?: string[];
  existing?: string[];
}

export function makeFolders(body: MakeFoldersRequest): Promise<MakeFoldersResult> {
  return request<MakeFoldersResult>("/fs/mkdir", {
    method: "POST",
    body: JSON.stringify(body),
  });
}

export interface CollectRequest {
  paths: string[];
  rules?: ApiRule[];
  group_regex?: string;
  group_from_path?: boolean;
  group_case_insensitive?: boolean;
  group_fallback?: "parent" | "file";
  time_basis?: "modified" | "created";
  output?: OutputOptions;
  conflict?: ConflictOptions;
}

export interface CollectItem {
  index: number;
  source: string;
  group: string;
  selected: boolean;
  is_latest: boolean;
  modified: number;
  created: number;
  modified_iso?: string;
  created_iso?: string;
  time_value?: number;
  time_iso: string;
  time_fallback: boolean;
  tie_break: boolean;
  new_name: string;
  target: string;
  status: "ready" | "conflict" | "error" | "skipped";
  code: string;
  reason: string;
  replace_existing: boolean;
}

export interface CollectSummary {
  groups: number;
  selected: number;
  skipped: number;
  ready: number;
  conflict: number;
  error: number;
  tied_groups: number;
  replace: number;
}

export interface CollectResult {
  ok: boolean;
  dry_run: boolean;
  time_basis: "modified" | "created";
  group_regex: string;
  items: CollectItem[];
  summary: CollectSummary;
  job?: Job;
}

export function collectPreview(body: CollectRequest): Promise<CollectResult> {
  return request<CollectResult>("/collect/preview", {
    method: "POST",
    body: JSON.stringify(body),
  });
}

export function collectApply(body: CollectRequest): Promise<CollectResult> {
  return request<CollectResult>("/collect/apply", {
    method: "POST",
    body: JSON.stringify(body),
  });
}

declare global {
  interface Window {
    renamehubDesktop?: {
      isDesktop?: boolean;
      openPath?: (target: string) => Promise<string>;
      getPathForFile?: (file: File) => string;
      openFolder?: (target: string) => Promise<string>;
      pickFiles?: () => Promise<string[]>;
      pickFolders?: () => Promise<string[]>;
    };
  }
}

export function getDesktopPath(file: File): string {
  try {
    return window.renamehubDesktop?.getPathForFile?.(file) ?? "";
  } catch {
    return "";
  }
}
