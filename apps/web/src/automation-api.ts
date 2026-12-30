import { request } from "./api";

// Types for the local automation runtime (AUTO-002/003/004/006).
// GET /api/v1/automation/config returns the editable configuration (including
// webhook secrets); GET /api/v1/automation/status returns runtime state with
// secrets redacted.

export interface AutomationTask {
  id: string;
  name?: string;
  paths: string[];
  rules_json?: unknown[];
  rules?: unknown[];
  output?: Record<string, unknown>;
  conflict?: Record<string, unknown>;
  schedule: {
    kind: "interval" | "cron";
    interval_seconds?: number;
    cron?: string;
    timezone?: string;
  };
  missed_policy?: "skip" | "misfire_once";
  misfire_grace_seconds?: number;
  enabled?: boolean;
  kind?: "file" | "directory" | "mixed";
  recursive?: boolean;
  priority?: number;
  max_attempts?: number;
  // Runtime fields (returned by config/status; preserved by the server).
  last_run?: number;
  next_run?: number;
  last_run_ms?: number;
  next_run_ms?: number;
  last_error?: string;
  last_job_id?: string;
  last_fired_ms?: number;
  fire_count?: number;
}

export interface AutomationWatch {
  id: string;
  name?: string;
  path: string;
  recursive?: boolean;
  debounce_ms?: number;
  enabled?: boolean;
  ignore_paths?: string[];
  exclude_dirs?: string[];
  ignore_patterns?: string[];
  task_id?: string;
  rules_json?: unknown[];
  output?: Record<string, unknown>;
  conflict?: Record<string, unknown>;
  kind?: "file" | "directory" | "mixed";
  event_kinds?: Array<"added" | "modified" | "removed">;
  paths_mode?: "events" | "task";
  self_write_grace_ms?: number;
  max_paths_per_trigger?: number;
  priority?: number;
  max_attempts?: number;
  paused?: boolean;
  // Runtime fields.
  last_error?: string;
  last_event_ms?: number;
  last_trigger_ms?: number;
  last_job_id?: string;
  trigger_count?: number;
  pending_events?: number;
}

export interface AutomationWebhook {
  id: string;
  url: string;
  enabled?: boolean;
  events?: string[];
  secret?: string;
  timeout_ms?: number;
  max_retries?: number;
  retry_delay_ms?: number;
  // Runtime fields (status only).
  has_secret?: boolean;
  sent?: number;
  failed?: number;
  last_status?: number;
  last_error?: string;
  last_delivery_ms?: number;
}

export interface AutomationEvent {
  id: string;
  seq?: number;
  type: string;
  level: "info" | "warning" | "error" | string;
  time: string;
  timestamp_ms: number;
  message: string;
  task_id?: string;
  watch_id?: string;
  job_id?: string;
  data?: Record<string, unknown>;
}

export interface AutomationStats {
  tasks_fired?: number;
  tasks_skipped?: number;
  tasks_missed?: number;
  task_errors?: number;
  watches_triggered?: number;
  watch_errors?: number;
  jobs_submitted?: number;
  jobs_succeeded?: number;
  jobs_failed?: number;
  jobs_cancelled?: number;
  webhook_sent?: number;
  webhook_failed?: number;
  manual_runs?: number;
  [key: string]: number | undefined;
}

export interface AutomationConfig {
  version?: number;
  enabled: boolean;
  tick_interval_ms?: number;
  notifications?: { max_entries?: number };
  tasks: AutomationTask[];
  watches: AutomationWatch[];
  webhooks: AutomationWebhook[];
}

export interface AutomationTrackedJob {
  job_id: string;
  origin?: string;
  task_id?: string;
  watch_id?: string;
  trigger?: string;
  submitted_ms?: number;
}

export interface AutomationStatus {
  running: boolean;
  enabled: boolean;
  config_exists?: boolean;
  config_loaded?: boolean;
  config_path?: string;
  state_path?: string;
  tick_interval_ms?: number;
  started_at_ms?: number;
  last_tick_ms?: number;
  tick_count?: number;
  config_updated_ms?: number;
  last_error?: string;
  runtime_error?: string;
  load_error?: string;
  tasks: AutomationTask[];
  watches: AutomationWatch[];
  webhooks: AutomationWebhook[];
  tracked_jobs?: AutomationTrackedJob[];
  stats?: AutomationStats;
  recent_events?: AutomationEvent[];
  events_total?: number;
}

export interface AutomationRunResult {
  triggered: boolean;
  task_id: string;
  job_id: string;
  state: string;
  total: number;
  done: number;
  failed: number;
  cancelled: number;
  completed: boolean;
}

export interface SaveAutomationConfigResult {
  saved: boolean;
  status: AutomationStatus;
}

export function getAutomationStatus(): Promise<AutomationStatus> {
  return request<AutomationStatus>("/automation/status");
}

export function getAutomationConfig(): Promise<AutomationConfig> {
  return request<AutomationConfig>("/automation/config");
}

export function saveAutomationConfig(
  config: AutomationConfig,
): Promise<SaveAutomationConfigResult> {
  return request<SaveAutomationConfigResult>("/automation/config", {
    method: "PUT",
    body: JSON.stringify(config),
  });
}

export function startAutomation(): Promise<AutomationStatus> {
  return request<AutomationStatus>("/automation/start", {
    method: "POST",
    body: "{}",
  });
}

export function stopAutomation(): Promise<AutomationStatus> {
  return request<AutomationStatus>("/automation/stop", {
    method: "POST",
    body: "{}",
  });
}

export function runAutomationTask(
  taskId: string,
  waitMs = 15000,
): Promise<AutomationRunResult> {
  return request<AutomationRunResult>("/automation/run", {
    method: "POST",
    body: JSON.stringify({ task_id: taskId, wait_ms: waitMs }),
  });
}

export function listAutomationEvents(limit = 50): Promise<AutomationEvent[]> {
  return request<{ events: AutomationEvent[] }>(
    `/automation/events?limit=${encodeURIComponent(String(limit))}`,
  ).then((data) => data.events ?? []);
}

export function clearAutomationEvents(): Promise<{ cleared: boolean }> {
  return request<{ cleared: boolean }>("/automation/events", {
    method: "DELETE",
  });
}

export function pauseAutomationWatch(watchId: string): Promise<AutomationStatus> {
  return request<AutomationStatus>(
    `/automation/watches/${encodeURIComponent(watchId)}/pause`,
    { method: "POST", body: "{}" },
  );
}

export function resumeAutomationWatch(watchId: string): Promise<AutomationStatus> {
  return request<AutomationStatus>(
    `/automation/watches/${encodeURIComponent(watchId)}/resume`,
    { method: "POST", body: "{}" },
  );
}
