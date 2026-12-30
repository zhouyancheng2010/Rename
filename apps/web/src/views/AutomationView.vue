<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, reactive, ref } from "vue";
import { useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  Bell,
  Clock,
  Connection,
  Delete,
  Edit,
  Monitor,
  Plus,
  Refresh,
  Timer,
  VideoPause,
  VideoPlay,
} from "@element-plus/icons-vue";
import {
  clearAutomationEvents,
  getAutomationConfig,
  getAutomationStatus,
  listAutomationEvents,
  pauseAutomationWatch,
  resumeAutomationWatch,
  runAutomationTask,
  saveAutomationConfig,
  startAutomation,
  stopAutomation,
  type AutomationConfig,
  type AutomationEvent,
  type AutomationStatus,
  type AutomationTask,
  type AutomationWatch,
  type AutomationWebhook,
} from "../automation-api";
import { t } from "../i18n";
import { errorText, formatClock, formatDateTime } from "../utils";

type TabKey = "tasks" | "watches" | "webhooks" | "events";

interface TaskForm {
  id: string;
  name: string;
  pathsText: string;
  rulesText: string;
  scheduleKind: "interval" | "cron";
  intervalSeconds: number;
  cron: string;
  timezone: string;
  missedPolicy: "skip" | "misfire_once";
  graceSeconds: number;
  enabled: boolean;
  kind: "file" | "directory" | "mixed";
  recursive: boolean;
  priority: number;
  maxAttempts: number;
}

interface WatchForm {
  id: string;
  name: string;
  path: string;
  recursive: boolean;
  debounceMs: number;
  taskId: string;
  rulesText: string;
  eventKinds: Array<"added" | "modified" | "removed">;
  pathsMode: "events" | "task";
  selfWriteGraceMs: number;
  enabled: boolean;
}

interface WebhookForm {
  id: string;
  url: string;
  eventsText: string;
  secret: string;
  enabled: boolean;
  timeoutMs: number;
  maxRetries: number;
  retryDelayMs: number;
}

const activeTab = ref<TabKey>("tasks");
const router = useRouter();
const status = ref<AutomationStatus | null>(null);
const config = ref<AutomationConfig>({
  enabled: false,
  tasks: [],
  watches: [],
  webhooks: [],
});
const events = ref<AutomationEvent[]>([]);
const loading = ref(false);
const refreshing = ref(false);
const busy = ref(false);
const lastLoaded = ref<Date | null>(null);
const loadError = ref("");
const runLoading = ref<Record<string, boolean>>({});
const watchLoading = ref<Record<string, boolean>>({});

const taskDialogOpen = ref(false);
const taskDialogMode = ref<"create" | "edit">("create");
const taskSaving = ref(false);
const taskForm = reactive<TaskForm>({
  id: "",
  name: "",
  pathsText: "",
  rulesText: "",
  scheduleKind: "interval",
  intervalSeconds: 3600,
  cron: "0 2 * * *",
  timezone: "local",
  missedPolicy: "skip",
  graceSeconds: 60,
  enabled: true,
  kind: "file",
  recursive: true,
  priority: 0,
  maxAttempts: 1,
});

const watchDialogOpen = ref(false);
const watchDialogMode = ref<"create" | "edit">("create");
const watchSaving = ref(false);
const watchForm = reactive<WatchForm>({
  id: "",
  name: "",
  path: "",
  recursive: false,
  debounceMs: 500,
  taskId: "",
  rulesText: '[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]',
  eventKinds: ["added", "modified"],
  pathsMode: "events",
  selfWriteGraceMs: 3000,
  enabled: true,
});

const webhookDialogOpen = ref(false);
const webhookDialogMode = ref<"create" | "edit">("create");
const webhookSaving = ref(false);
const webhookForm = reactive<WebhookForm>({
  id: "",
  url: "",
  eventsText: "*",
  secret: "",
  enabled: true,
  timeoutMs: 3000,
  maxRetries: 1,
  retryDelayMs: 500,
});

let pollTimer: number | null = null;
let pollInFlight = false;

const running = computed(() => status.value?.running ?? false);
const tasks = computed<AutomationTask[]>(() => status.value?.tasks ?? config.value.tasks);
const watches = computed<AutomationWatch[]>(
  () => status.value?.watches ?? config.value.watches,
);
const webhooks = computed<AutomationWebhook[]>(
  () => status.value?.webhooks ?? config.value.webhooks,
);
const stats = computed(() => status.value?.stats ?? {});
const tickInterval = computed(() => status.value?.tick_interval_ms ?? 500);

const counts = computed(() => {
  const taskList = tasks.value;
  const watchList = watches.value;
  const webhookList = webhooks.value;
  return {
    tasks: taskList.length,
    tasksEnabled: taskList.filter((task) => task.enabled !== false).length,
    watches: watchList.length,
    watchesPaused: watchList.filter((watch) => watch.paused).length,
    webhooks: webhookList.length,
    webhooksEnabled: webhookList.filter((hook) => hook.enabled !== false).length,
  };
});

const tabs = computed(() => [
  { key: "tasks" as TabKey, label: t("auto.tab.tasks"), count: counts.value.tasks },
  { key: "watches" as TabKey, label: t("auto.tab.watches"), count: counts.value.watches },
  { key: "webhooks" as TabKey, label: t("auto.tab.webhooks"), count: counts.value.webhooks },
  { key: "events" as TabKey, label: t("auto.tab.events"), count: events.value.length },
]);

const runtimeError = computed(() => {
  const value = status.value?.last_error || loadError.value;
  return value || "";
});

function normalizeConfig(raw: AutomationConfig): AutomationConfig {
  return {
    ...raw,
    enabled: raw.enabled !== false,
    tasks: Array.isArray(raw.tasks) ? raw.tasks : [],
    watches: Array.isArray(raw.watches) ? raw.watches : [],
    webhooks: Array.isArray(raw.webhooks) ? raw.webhooks : [],
  };
}

function cloneJson<T>(value: T): T {
  return JSON.parse(JSON.stringify(value)) as T;
}

function formatMs(value?: number): string {
  if (!value || value <= 0) return "—";
  return formatDateTime(new Date(value));
}

function scheduleText(task: AutomationTask): string {
  const schedule = task.schedule;
  if (!schedule) return "—";
  if (schedule.kind === "cron") {
    return `Cron ${schedule.cron || "—"}${schedule.timezone ? ` · ${schedule.timezone}` : ""}`;
  }
  return t("auto.schedule.everySeconds", { n: schedule.interval_seconds ?? 0 });
}

function pathsSummary(paths?: string[]): string {
  const list = paths ?? [];
  if (list.length === 0) return "—";
  if (list.length === 1) return list[0];
  return t("auto.schedule.moreItems", { first: list[0], count: list.length });
}

function rulesCount(task: AutomationTask): number {
  const rules = (task.rules_json ?? task.rules ?? []) as unknown[];
  return Array.isArray(rules) ? rules.length : 0;
}

function eventTypeLabel(type: string): string {
  switch (type) {
    case "task.fired":
      return t("auto.event.task.fired");
    case "task.succeeded":
      return t("auto.event.task.succeeded");
    case "task.failed":
      return t("auto.event.task.failed");
    case "task.cancelled":
      return t("auto.event.task.cancelled");
    case "task.skipped":
      return t("auto.event.task.skipped");
    case "task.missed":
      return t("auto.event.task.missed");
    case "task.error":
      return t("auto.event.task.error");
    case "watch.triggered":
      return t("auto.event.watch.triggered");
    case "watch.error":
      return t("auto.event.watch.error");
    case "watch.skipped":
      return t("auto.event.watch.skipped");
    case "watch.paused":
      return t("auto.event.watch.paused");
    case "watch.resumed":
      return t("auto.event.watch.resumed");
    case "job.succeeded":
      return t("auto.event.job.succeeded");
    case "job.failed":
      return t("auto.event.job.failed");
    case "job.cancelled":
      return t("auto.event.job.cancelled");
    case "runtime.started":
      return t("auto.event.runtime.started");
    case "runtime.stopped":
      return t("auto.event.runtime.stopped");
    case "config.updated":
      return t("auto.event.config.updated");
    default:
      return type;
  }
}

function eventLevelType(level: string): "success" | "warning" | "danger" | "info" {
  if (level === "error") return "danger";
  if (level === "warning") return "warning";
  return "info";
}

function taskName(taskId?: string): string {
  if (!taskId) return "—";
  const found = tasks.value.find((task) => task.id === taskId);
  return found?.name || taskId;
}

function watchName(watchId?: string): string {
  if (!watchId) return "—";
  const found = watches.value.find((watch) => watch.id === watchId);
  return found?.name || watchId;
}

function eventTarget(event: AutomationEvent): string {
  const parts: string[] = [];
  if (event.task_id) parts.push(t("auto.target.task", { name: taskName(event.task_id) }));
  if (event.watch_id) parts.push(t("auto.target.watch", { name: watchName(event.watch_id) }));
  if (event.job_id) parts.push(t("auto.target.job", { id: event.job_id.slice(0, 8) }));
  return parts.length > 0 ? parts.join(" · ") : "—";
}

async function refresh(silent = false) {
  if (pollInFlight) return;
  pollInFlight = true;
  if (!silent) {
    refreshing.value = true;
    loading.value = true;
  }
  try {
    const [nextStatus, nextEvents, nextConfig] = await Promise.all([
      getAutomationStatus(),
      listAutomationEvents(80),
      getAutomationConfig(),
    ]);
    status.value = nextStatus;
    events.value = nextEvents;
    config.value = normalizeConfig(nextConfig);
    loadError.value = "";
    lastLoaded.value = new Date();
  } catch (error) {
    loadError.value = errorText(error);
    if (!silent) {
      ElMessage.error(loadError.value);
    }
  } finally {
    pollInFlight = false;
    refreshing.value = false;
    loading.value = false;
  }
}

async function handleStart() {
  busy.value = true;
  try {
    status.value = await startAutomation();
    ElMessage.success(t("auto.runtime.started"));
    await refresh(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    busy.value = false;
  }
}

async function handleStop() {
  busy.value = true;
  try {
    status.value = await stopAutomation();
    ElMessage.success(t("auto.runtime.stopped"));
    await refresh(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    busy.value = false;
  }
}

async function persistConfig(next: AutomationConfig, successMessage: string): Promise<boolean> {
  try {
    const result = await saveAutomationConfig(next);
    status.value = result.status;
    config.value = normalizeConfig(await getAutomationConfig());
    ElMessage.success(successMessage);
    await refresh(true);
    return true;
  } catch (error) {
    ElMessage.error(errorText(error));
    return false;
  }
}

async function toggleTaskEnabled(task: AutomationTask, enabled: boolean) {
  const next = cloneJson(config.value);
  const target = next.tasks.find((item) => item.id === task.id);
  if (!target) return;
  target.enabled = enabled;
  await persistConfig(
    next,
    enabled
      ? t("auto.task.enabled", { name: task.name || task.id })
      : t("auto.task.disabled", { name: task.name || task.id }),
  );
}

async function toggleWatchEnabled(watch: AutomationWatch, enabled: boolean) {
  const next = cloneJson(config.value);
  const target = next.watches.find((item) => item.id === watch.id);
  if (!target) return;
  target.enabled = enabled;
  await persistConfig(
    next,
    enabled
      ? t("auto.watch.enabled", { name: watch.name || watch.id })
      : t("auto.watch.disabled", { name: watch.name || watch.id }),
  );
}

async function toggleWebhookEnabled(hook: AutomationWebhook, enabled: boolean) {
  const next = cloneJson(config.value);
  const target = next.webhooks.find((item) => item.id === hook.id);
  if (!target) return;
  target.enabled = enabled;
  await persistConfig(
    next,
    enabled
      ? t("auto.webhook.enabled", { id: hook.id })
      : t("auto.webhook.disabled", { id: hook.id }),
  );
}

async function runTask(task: AutomationTask) {
  if (runLoading.value[task.id]) return;
  runLoading.value = { ...runLoading.value, [task.id]: true };
  try {
    const result = await runAutomationTask(task.id, 15000);
    const label = task.name || task.id;
    if (result.completed) {
      if (result.state === "succeeded") {
        ElMessage.success(t("auto.task.run.success", { name: label, done: result.done }));
      } else if (result.state === "cancelled") {
        ElMessage.warning(
          t("auto.task.run.cancelled", {
            name: label,
            done: result.done,
            cancelled: result.cancelled,
          }),
        );
      } else {
        ElMessage.warning(
          t("auto.task.run.partial", {
            name: label,
            done: result.done,
            failed: result.failed,
          }),
        );
      }
    } else {
      ElMessage.info(
        t("auto.task.run.triggered", { name: label, job: result.job_id.slice(0, 8) }),
      );
    }
    await refresh(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    const next = { ...runLoading.value };
    delete next[task.id];
    runLoading.value = next;
  }
}

async function toggleWatchPause(watch: AutomationWatch) {
  if (watchLoading.value[watch.id]) return;
  watchLoading.value = { ...watchLoading.value, [watch.id]: true };
  try {
    const nextStatus = watch.paused
      ? await resumeAutomationWatch(watch.id)
      : await pauseAutomationWatch(watch.id);
    status.value = nextStatus;
    ElMessage.success(
      watch.paused
        ? t("auto.watch.resumed", { name: watch.name || watch.id })
        : t("auto.watch.paused", { name: watch.name || watch.id }),
    );
    await refresh(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    const next = { ...watchLoading.value };
    delete next[watch.id];
    watchLoading.value = next;
  }
}

async function deleteTask(task: AutomationTask) {
  try {
    await ElMessageBox.confirm(
      t("auto.task.delete.message", { name: task.name || task.id }),
      t("auto.task.delete.title"),
      {
        confirmButtonText: t("auto.confirm.delete"),
        cancelButtonText: t("auto.confirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.tasks = next.tasks.filter((item) => item.id !== task.id);
  const usedBy = next.watches.filter((watch) => watch.task_id === task.id);
  if (usedBy.length > 0) {
    ElMessage.warning(t("auto.task.delete.usedBy", { n: usedBy.length }));
    return;
  }
  await persistConfig(next, t("auto.task.deleted", { name: task.name || task.id }));
}

async function deleteWatch(watch: AutomationWatch) {
  try {
    await ElMessageBox.confirm(
      t("auto.watch.delete.message", { name: watch.name || watch.id, path: watch.path }),
      t("auto.watch.delete.title"),
      {
        confirmButtonText: t("auto.confirm.delete"),
        cancelButtonText: t("auto.confirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.watches = next.watches.filter((item) => item.id !== watch.id);
  await persistConfig(next, t("auto.watch.deleted", { name: watch.name || watch.id }));
}

async function deleteWebhook(hook: AutomationWebhook) {
  try {
    await ElMessageBox.confirm(
      t("auto.webhook.delete.message", { id: hook.id, url: hook.url }),
      t("auto.webhook.delete.title"),
      {
        confirmButtonText: t("auto.confirm.delete"),
        cancelButtonText: t("auto.confirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.webhooks = next.webhooks.filter((item) => item.id !== hook.id);
  await persistConfig(next, t("auto.webhook.deleted", { id: hook.id }));
}

// ---------------------------------------------------------------------------
// Task dialog
// ---------------------------------------------------------------------------

function resetTaskForm() {
  taskForm.id = `task-${Date.now().toString(36)}`;
  taskForm.name = "";
  taskForm.pathsText = "";
  taskForm.rulesText = '[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]';
  taskForm.scheduleKind = "interval";
  taskForm.intervalSeconds = 3600;
  taskForm.cron = "0 2 * * *";
  taskForm.timezone = "local";
  taskForm.missedPolicy = "skip";
  taskForm.graceSeconds = 60;
  taskForm.enabled = true;
  taskForm.kind = "file";
  taskForm.recursive = true;
  taskForm.priority = 0;
  taskForm.maxAttempts = 1;
}

function openCreateTask() {
  resetTaskForm();
  taskDialogMode.value = "create";
  taskDialogOpen.value = true;
}

function openEditTask(task: AutomationTask) {
  const source = config.value.tasks.find((item) => item.id === task.id) ?? task;
  taskForm.id = source.id;
  taskForm.name = source.name ?? "";
  taskForm.pathsText = (source.paths ?? []).join("\n");
  const rules = (source.rules_json ?? source.rules ?? []) as unknown[];
  taskForm.rulesText = JSON.stringify(rules, null, 2);
  const schedule = source.schedule;
  taskForm.scheduleKind = schedule?.kind === "cron" ? "cron" : "interval";
  taskForm.intervalSeconds = schedule?.interval_seconds ?? 3600;
  taskForm.cron = schedule?.cron ?? "0 2 * * *";
  taskForm.timezone = schedule?.timezone ?? "local";
  taskForm.missedPolicy = source.missed_policy === "misfire_once" ? "misfire_once" : "skip";
  taskForm.graceSeconds = source.misfire_grace_seconds ?? 60;
  taskForm.enabled = source.enabled !== false;
  taskForm.kind = source.kind ?? "file";
  taskForm.recursive = source.recursive !== false;
  taskForm.priority = source.priority ?? 0;
  taskForm.maxAttempts = source.max_attempts ?? 1;
  taskDialogMode.value = "edit";
  taskDialogOpen.value = true;
}

async function saveTask() {
  const id = taskForm.id.trim();
  if (!id) {
    ElMessage.warning(t("auto.task.idRequired"));
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning(t("auto.task.idInvalid"));
    return;
  }
  const paths = taskForm.pathsText
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0);
  if (paths.length === 0) {
    ElMessage.warning(t("auto.task.pathsRequired"));
    return;
  }
  let rules: unknown;
  try {
    rules = JSON.parse(taskForm.rulesText || "[]");
  } catch {
    ElMessage.error(t("auto.rules.invalidJson"));
    return;
  }
  if (!Array.isArray(rules)) {
    ElMessage.error(t("auto.rules.mustBeArray"));
    return;
  }
  if (taskForm.scheduleKind === "interval" && taskForm.intervalSeconds <= 0) {
    ElMessage.warning(t("auto.task.intervalInvalid"));
    return;
  }
  if (taskForm.scheduleKind === "cron" && !taskForm.cron.trim()) {
    ElMessage.warning(t("auto.task.cronRequired"));
    return;
  }
  const next = cloneJson(config.value);
  const existing = next.tasks.find((item) => item.id === id);
  if (taskDialogMode.value === "create" && existing) {
    ElMessage.warning(t("auto.task.idExists", { id }));
    return;
  }
  const schedule: AutomationTask["schedule"] =
    taskForm.scheduleKind === "cron"
      ? { kind: "cron", cron: taskForm.cron.trim(), timezone: taskForm.timezone.trim() || "local" }
      : {
          kind: "interval",
          interval_seconds: Math.max(1, Math.round(taskForm.intervalSeconds)),
          timezone: taskForm.timezone.trim() || "local",
        };
  const updated: AutomationTask = {
    ...(existing ?? {}),
    id,
    name: taskForm.name.trim() || id,
    paths,
    rules_json: rules as unknown[],
    schedule,
    missed_policy: taskForm.missedPolicy,
    misfire_grace_seconds: Math.max(0, Math.round(taskForm.graceSeconds)),
    enabled: taskForm.enabled,
    kind: taskForm.kind,
    recursive: taskForm.recursive,
    priority: Math.round(taskForm.priority),
    max_attempts: Math.max(1, Math.round(taskForm.maxAttempts)),
  };
  if (existing) {
    next.tasks = next.tasks.map((item) => (item.id === id ? updated : item));
  } else {
    next.tasks = [...next.tasks, updated];
  }
  taskSaving.value = true;
  const saved = await persistConfig(
    next,
    taskDialogMode.value === "create"
      ? t("auto.task.created", { name: updated.name || id })
      : t("auto.task.saved", { name: updated.name || id }),
  );
  taskSaving.value = false;
  if (saved) {
    taskDialogOpen.value = false;
  }
}

// ---------------------------------------------------------------------------
// Watch dialog
// ---------------------------------------------------------------------------

function resetWatchForm() {
  watchForm.id = `watch-${Date.now().toString(36)}`;
  watchForm.name = "";
  watchForm.path = "";
  watchForm.recursive = false;
  watchForm.debounceMs = 500;
  watchForm.taskId = "";
  watchForm.rulesText = '[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]';
  watchForm.eventKinds = ["added", "modified"];
  watchForm.pathsMode = "events";
  watchForm.selfWriteGraceMs = 3000;
  watchForm.enabled = true;
}

function openCreateWatch() {
  resetWatchForm();
  watchDialogMode.value = "create";
  watchDialogOpen.value = true;
}

function openEditWatch(watch: AutomationWatch) {
  const source = config.value.watches.find((item) => item.id === watch.id) ?? watch;
  watchForm.id = source.id;
  watchForm.name = source.name ?? "";
  watchForm.path = source.path ?? "";
  watchForm.recursive = source.recursive === true;
  watchForm.debounceMs = source.debounce_ms ?? 500;
  watchForm.taskId = source.task_id ?? "";
  const rules = (source.rules_json ?? []) as unknown[];
  watchForm.rulesText = JSON.stringify(rules.length > 0 ? rules : [], null, 2);
  const kinds = (source.event_kinds ?? ["added", "modified"]) as Array<"added" | "modified" | "removed">;
  watchForm.eventKinds = kinds.length > 0 ? [...kinds] : ["added", "modified"];
  watchForm.pathsMode = source.paths_mode === "task" ? "task" : "events";
  watchForm.selfWriteGraceMs = source.self_write_grace_ms ?? 3000;
  watchForm.enabled = source.enabled !== false;
  watchDialogMode.value = "edit";
  watchDialogOpen.value = true;
}

async function saveWatch() {
  const id = watchForm.id.trim();
  if (!id) {
    ElMessage.warning(t("auto.watch.idRequired"));
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning(t("auto.watch.idInvalid"));
    return;
  }
  const path = watchForm.path.trim();
  if (!path) {
    ElMessage.warning(t("auto.watch.pathRequired"));
    return;
  }
  if (!/^[A-Za-z]:[\\/]/.test(path) && !path.startsWith("\\\\")) {
    ElMessage.warning(t("auto.watch.pathNotAbsolute"));
    return;
  }
  if (watchForm.eventKinds.length === 0) {
    ElMessage.warning(t("auto.watch.eventsRequired"));
    return;
  }
  let rules: unknown[] = [];
  if (!watchForm.taskId) {
    try {
      const parsed = JSON.parse(watchForm.rulesText || "[]");
      if (!Array.isArray(parsed)) {
        throw new Error("rules");
      }
      rules = parsed as unknown[];
    } catch {
      ElMessage.error(t("auto.watch.rulesInvalid"));
      return;
    }
  }
  const next = cloneJson(config.value);
  const existing = next.watches.find((item) => item.id === id);
  if (watchDialogMode.value === "create" && existing) {
    ElMessage.warning(t("auto.watch.idExists", { id }));
    return;
  }
  const updated: AutomationWatch = {
    ...(existing ?? {}),
    id,
    name: watchForm.name.trim() || id,
    path,
    recursive: watchForm.recursive,
    debounce_ms: Math.max(0, Math.round(watchForm.debounceMs)),
    enabled: watchForm.enabled,
    event_kinds: [...watchForm.eventKinds],
    paths_mode: watchForm.pathsMode,
    self_write_grace_ms: Math.max(0, Math.round(watchForm.selfWriteGraceMs)),
    rules_json: watchForm.taskId ? [] : rules,
  };
  if (watchForm.taskId) {
    updated.task_id = watchForm.taskId;
  } else {
    delete updated.task_id;
  }
  if (existing) {
    next.watches = next.watches.map((item) => (item.id === id ? updated : item));
  } else {
    next.watches = [...next.watches, updated];
  }
  watchSaving.value = true;
  const saved = await persistConfig(
    next,
    watchDialogMode.value === "create"
      ? t("auto.watch.created", { name: updated.name || id })
      : t("auto.watch.saved", { name: updated.name || id }),
  );
  watchSaving.value = false;
  if (saved) {
    watchDialogOpen.value = false;
  }
}

// ---------------------------------------------------------------------------
// Webhook dialog
// ---------------------------------------------------------------------------

function resetWebhookForm() {
  webhookForm.id = `hook-${Date.now().toString(36)}`;
  webhookForm.url = "";
  webhookForm.eventsText = "*";
  webhookForm.secret = "";
  webhookForm.enabled = true;
  webhookForm.timeoutMs = 3000;
  webhookForm.maxRetries = 1;
  webhookForm.retryDelayMs = 500;
}

function openCreateWebhook() {
  resetWebhookForm();
  webhookDialogMode.value = "create";
  webhookDialogOpen.value = true;
}

function openEditWebhook(hook: AutomationWebhook) {
  const source = config.value.webhooks.find((item) => item.id === hook.id) ?? hook;
  webhookForm.id = source.id;
  webhookForm.url = source.url ?? "";
  const list = source.events ?? ["*"];
  webhookForm.eventsText = list.length > 0 ? list.join(", ") : "*";
  webhookForm.secret = source.secret ?? "";
  webhookForm.enabled = source.enabled !== false;
  webhookForm.timeoutMs = source.timeout_ms ?? 3000;
  webhookForm.maxRetries = source.max_retries ?? 1;
  webhookForm.retryDelayMs = source.retry_delay_ms ?? 500;
  webhookDialogMode.value = "edit";
  webhookDialogOpen.value = true;
}

async function saveWebhook() {
  const id = webhookForm.id.trim();
  if (!id) {
    ElMessage.warning(t("auto.webhook.idRequired"));
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning(t("auto.webhook.idInvalid"));
    return;
  }
  const url = webhookForm.url.trim();
  if (!/^https?:\/\/.+/i.test(url)) {
    ElMessage.warning(t("auto.webhook.urlInvalid"));
    return;
  }
  const events = webhookForm.eventsText
    .split(/[,\s]+/)
    .map((item) => item.trim())
    .filter((item) => item.length > 0);
  const next = cloneJson(config.value);
  const existing = next.webhooks.find((item) => item.id === id);
  if (webhookDialogMode.value === "create" && existing) {
    ElMessage.warning(t("auto.webhook.idExists", { id }));
    return;
  }
  const updated: AutomationWebhook = {
    ...(existing ?? {}),
    id,
    url,
    enabled: webhookForm.enabled,
    events: events.length > 0 ? events : ["*"],
    timeout_ms: Math.max(100, Math.round(webhookForm.timeoutMs)),
    max_retries: Math.max(0, Math.round(webhookForm.maxRetries)),
    retry_delay_ms: Math.max(0, Math.round(webhookForm.retryDelayMs)),
  };
  if (webhookForm.secret) {
    updated.secret = webhookForm.secret;
  } else {
    delete updated.secret;
  }
  if (existing) {
    next.webhooks = next.webhooks.map((item) => (item.id === id ? updated : item));
  } else {
    next.webhooks = [...next.webhooks, updated];
  }
  webhookSaving.value = true;
  const saved = await persistConfig(
    next,
    webhookDialogMode.value === "create"
      ? t("auto.webhook.created", { id: updated.id })
      : t("auto.webhook.saved", { id: updated.id }),
  );
  webhookSaving.value = false;
  if (saved) {
    webhookDialogOpen.value = false;
  }
}

async function clearEvents() {
  if (events.value.length === 0) return;
  try {
    await ElMessageBox.confirm(
      t("auto.events.clear.message"),
      t("auto.events.clear.title"),
      {
        confirmButtonText: t("auto.events.clear.ok"),
        cancelButtonText: t("auto.confirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  try {
    await clearAutomationEvents();
    events.value = [];
    ElMessage.success(t("auto.events.cleared"));
    await refresh(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  }
}

function goJobs() {
  void router.push({ name: "jobs" });
}

onMounted(async () => {
  await refresh();
  pollTimer = window.setInterval(() => {
    void refresh(true);
  }, 2000);
});

onBeforeUnmount(() => {
  if (pollTimer !== null) {
    window.clearInterval(pollTimer);
    pollTimer = null;
  }
});
</script>

<template>
  <div class="automation-page">
    <div class="stat-grid">
      <div class="stat-card" :class="running ? 'is-green' : 'is-red'">
        <div class="stat-top">
          <span class="stat-label">{{ t("auto.stat.runtime") }}</span>
          <span class="stat-icon"><el-icon><Connection /></el-icon></span>
        </div>
        <div class="stat-value stat-text">
          {{ running ? t("auto.stat.running") : t("auto.stat.stopped") }}
        </div>
        <div class="stat-foot">
          {{
            running
              ? t("auto.stat.tick", { ms: tickInterval, count: status?.tick_count ?? 0 })
              : t("auto.stat.stoppedFoot")
          }}
        </div>
      </div>
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">{{ t("auto.stat.tasks") }}</span>
          <span class="stat-icon"><el-icon><Timer /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.tasks }}<small>{{ t("auto.unit") }}</small></div>
        <div class="stat-foot">
          {{
            t("auto.stat.tasksFoot", {
              enabled: counts.tasksEnabled,
              fired: stats.tasks_fired ?? 0,
            })
          }}
        </div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">{{ t("auto.stat.watches") }}</span>
          <span class="stat-icon"><el-icon><Monitor /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.watches }}<small>{{ t("auto.unit") }}</small></div>
        <div class="stat-foot">
          {{
            t("auto.stat.watchesFoot", {
              paused: counts.watchesPaused,
              triggered: stats.watches_triggered ?? 0,
            })
          }}
        </div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">{{ t("auto.stat.webhooks") }}</span>
          <span class="stat-icon"><el-icon><Bell /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.webhooks }}<small>{{ t("auto.unit") }}</small></div>
        <div class="stat-foot">
          {{
            t("auto.stat.webhooksFoot", {
              sent: stats.webhook_sent ?? 0,
              failed: stats.webhook_failed ?? 0,
            })
          }}
        </div>
      </div>
    </div>

    <section class="rh-card automation-card">
      <div class="rh-card-head">
        <div>
          <div class="rh-eyebrow">{{ t("auto.eyebrow") }}</div>
          <h3 class="rh-card-title">{{ t("auto.title") }}</h3>
          <p class="rh-card-sub">
            {{ lastLoaded ? t("auto.refreshed", { time: formatClock(lastLoaded) }) : t("auto.loading") }}
            · {{ t("auto.storageHint") }}
          </p>
        </div>
        <div class="automation-tools">
          <el-button :icon="Refresh" :loading="refreshing" @click="refresh()">
            {{ t("auto.refresh") }}
          </el-button>
          <el-button
            v-if="!running"
            type="primary"
            :icon="VideoPlay"
            :loading="busy"
            @click="handleStart"
          >
            {{ t("auto.start") }}
          </el-button>
          <el-button v-else type="danger" plain :icon="VideoPause" :loading="busy" @click="handleStop">
            {{ t("auto.stop") }}
          </el-button>
        </div>
      </div>

      <el-alert
        v-if="runtimeError"
        class="automation-alert"
        type="warning"
        :closable="false"
        show-icon
        :title="runtimeError"
      />

      <div class="filter-row">
        <div class="filter-tabs" role="tablist">
          <button
            v-for="tab in tabs"
            :key="tab.key"
            type="button"
            class="filter-tab"
            :class="{ 'is-active': activeTab === tab.key }"
            role="tab"
            :aria-selected="activeTab === tab.key"
            @click="activeTab = tab.key"
          >
            {{ tab.label }}
            <span class="filter-count">{{ tab.count }}</span>
          </button>
        </div>
        <span class="filter-result">
          {{ running ? t("auto.hint.running") : t("auto.hint.stopped") }}
        </span>
      </div>

      <!-- 定时任务 -->
      <template v-if="activeTab === 'tasks'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            {{ t("auto.tasks.hint") }}
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateTask">
            {{ t("auto.tasks.new") }}
          </el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="tasks"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column :label="t('auto.col.task')" min-width="210">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.name || row.id }}</strong>
                  <span class="mono sub-line">
                    {{ row.id }} · {{ t("auto.task.rulesCount", { n: rulesCount(row) }) }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.inputPaths')" min-width="220">
              <template #default="{ row }">
                <span class="path-text" :title="(row.paths || []).join('\n')">{{ pathsSummary(row.paths) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.schedule')" min-width="150">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ scheduleText(row) }}</span>
                  <span class="sub-line">
                    {{
                      t("auto.missedPolicy.label", {
                        policy:
                          row.missed_policy === "misfire_once"
                            ? t("auto.missedPolicy.misfireOnce")
                            : t("auto.missedPolicy.skip"),
                      })
                    }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.nextRun')" width="160">
              <template #default="{ row }">
                <span class="muted">{{ formatMs(row.next_run_ms) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.lastRun')" width="160">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="muted">{{ formatMs(row.last_fired_ms) }}</span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">
                    {{ t("auto.count.total", { n: row.fire_count ?? 0 }) }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.enabled')" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleTaskEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.actions')" width="220" align="right">
              <template #default="{ row }">
                <el-button
                  text
                  type="primary"
                  :icon="VideoPlay"
                  :loading="runLoading[row.id] === true"
                  @click="runTask(row)"
                >
                  {{ t("auto.action.runNow") }}
                </el-button>
                <el-button text :icon="Edit" @click="openEditTask(row)">
                  {{ t("auto.action.edit") }}
                </el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteTask(row)">
                  {{ t("auto.action.delete") }}
                </el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Timer /></el-icon></span>
                <strong>{{ t("auto.tasks.empty.title") }}</strong>
                <p>{{ t("auto.tasks.empty.body") }}</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateTask">
                  {{ t("auto.tasks.new") }}
                </el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- 目录监视 -->
      <template v-else-if="activeTab === 'watches'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            {{ t("auto.watches.hint") }}
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateWatch">
            {{ t("auto.watches.new") }}
          </el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="watches"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column :label="t('auto.col.watch')" min-width="190">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.name || row.id }}</strong>
                  <span class="mono sub-line">{{ row.id }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.dir')" min-width="220">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="path-text" :title="row.path">{{ row.path }}</span>
                  <span class="sub-line">
                    {{ row.recursive ? t("auto.watch.recursive") : t("auto.watch.currentOnly") }}
                    · {{ t("auto.watch.debounce", { ms: row.debounce_ms ?? 0 }) }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.triggerTask')" min-width="150">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ row.task_id ? taskName(row.task_id) : t("auto.watch.inlineRules") }}</span>
                  <span class="sub-line">
                    {{
                      (row.event_kinds || ["added", "modified"])
                        .map((kind: string) =>
                          kind === "added"
                            ? t("auto.kind.added")
                            : kind === "modified"
                              ? t("auto.kind.modified")
                              : t("auto.kind.removed"),
                        )
                        .join("/")
                    }}
                    · {{ row.paths_mode === "task" ? t("auto.watch.taskAllPaths") : t("auto.watch.eventPaths") }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.status')" width="110">
              <template #default="{ row }">
                <span v-if="row.paused" class="status-tag is-warning">
                  {{ t("auto.watch.status.paused") }}
                </span>
                <span v-else-if="row.enabled === false" class="status-tag is-info">
                  {{ t("auto.watch.status.disabled") }}
                </span>
                <span v-else class="status-tag is-accent">
                  {{ t("auto.watch.status.watching") }}
                </span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.lastTrigger')" width="170">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="muted">{{ formatMs(row.last_trigger_ms) }}</span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">
                    {{ t("auto.count.total", { n: row.trigger_count ?? 0 }) }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.enabled')" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleWatchEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.actions')" width="210" align="right">
              <template #default="{ row }">
                <el-button
                  text
                  :type="row.paused ? 'primary' : 'warning'"
                  :icon="row.paused ? VideoPlay : VideoPause"
                  :loading="watchLoading[row.id] === true"
                  @click="toggleWatchPause(row)"
                >
                  {{ row.paused ? t("auto.action.resume") : t("auto.action.pause") }}
                </el-button>
                <el-button text :icon="Edit" @click="openEditWatch(row)">
                  {{ t("auto.action.edit") }}
                </el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteWatch(row)">
                  {{ t("auto.action.delete") }}
                </el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Monitor /></el-icon></span>
                <strong>{{ t("auto.watches.empty.title") }}</strong>
                <p>{{ t("auto.watches.empty.body") }}</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateWatch">
                  {{ t("auto.watches.new") }}
                </el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- Webhook -->
      <template v-else-if="activeTab === 'webhooks'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            {{ t("auto.webhooks.hint") }}
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateWebhook">
            {{ t("auto.webhooks.new") }}
          </el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="webhooks"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column :label="t('auto.stat.webhooks')" min-width="180">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.id }}</strong>
                  <span class="path-text" :title="row.url">{{ row.url }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.subscribe')" min-width="180">
              <template #default="{ row }">
                <span class="path-text">{{ (row.events || ["*"]).join(", ") }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.signRetry')" min-width="140">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ row.has_secret ? t("auto.webhook.hasSecret") : t("auto.webhook.noSecret") }}</span>
                  <span class="sub-line">
                    {{
                      t("auto.webhook.timeoutRetry", {
                        timeout: row.timeout_ms ?? 3000,
                        retries: row.max_retries ?? 0,
                      })
                    }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.delivery')" width="130">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>
                    {{ t("auto.webhook.delivery", { sent: row.sent ?? 0, failed: row.failed ?? 0 }) }}
                  </span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">
                    {{
                      row.last_status
                        ? t("auto.webhook.lastStatus", { status: row.last_status })
                        : t("auto.webhook.neverDelivered")
                    }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.enabled')" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleWebhookEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.actions')" width="140" align="right">
              <template #default="{ row }">
                <el-button text :icon="Edit" @click="openEditWebhook(row)">
                  {{ t("auto.action.edit") }}
                </el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteWebhook(row)">
                  {{ t("auto.action.delete") }}
                </el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Bell /></el-icon></span>
                <strong>{{ t("auto.webhooks.empty.title") }}</strong>
                <p>{{ t("auto.webhooks.empty.body") }}</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateWebhook">
                  {{ t("auto.webhooks.new") }}
                </el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- 事件记录 -->
      <template v-else>
        <div class="tab-toolbar">
          <div class="tab-hint">
            {{ t("auto.events.hint", { n: events.length }) }}
          </div>
          <div class="toolbar-actions">
            <el-button :icon="Refresh" :loading="refreshing" @click="refresh()">
              {{ t("auto.refresh") }}
            </el-button>
            <el-button :icon="Delete" :disabled="events.length === 0" @click="clearEvents">
              {{ t("auto.events.clear") }}
            </el-button>
          </div>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="events"
            row-key="id"
            class="rh-table automation-table events-table"
            max-height="430"
          >
            <el-table-column :label="t('auto.col.time')" width="170">
              <template #default="{ row }">
                <span class="muted">{{ formatDateTime(row.time) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.level')" width="90">
              <template #default="{ row }">
                <span class="status-tag" :class="`is-${eventLevelType(row.level)}`">
                  {{
                    row.level === "error"
                      ? t("auto.level.error")
                      : row.level === "warning"
                        ? t("auto.level.warning")
                        : t("auto.level.info")
                  }}
                </span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.event')" width="120">
              <template #default="{ row }">
                <span class="event-type">{{ eventTypeLabel(row.type) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.content')" min-width="260">
              <template #default="{ row }">
                <span class="event-message" :title="row.message">{{ row.message }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.related')" min-width="190">
              <template #default="{ row }">
                <span class="path-text">{{ eventTarget(row) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('auto.col.actions')" width="100" align="right">
              <template #default="{ row }">
                <el-button v-if="row.job_id" text type="primary" @click="goJobs">
                  {{ t("auto.link.jobs") }}
                </el-button>
                <span v-else class="faint">—</span>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Clock /></el-icon></span>
                <strong>{{ t("auto.events.empty.title") }}</strong>
                <p>{{ t("auto.events.empty.body") }}</p>
                <el-button type="primary" plain :icon="VideoPlay" :disabled="running" @click="handleStart">
                  {{ t("auto.events.start") }}
                </el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>
    </section>

    <!-- 定时任务对话框 -->
    <el-dialog
      v-model="taskDialogOpen"
      :title="taskDialogMode === 'create' ? t('auto.taskDialog.create') : t('auto.taskDialog.edit')"
      width="720px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.taskId") }}</span>
            <el-input
              v-model="taskForm.id"
              :disabled="taskDialogMode === 'edit'"
              :placeholder="t('auto.placeholder.taskId')"
            />
            <span class="form-hint">{{ t("auto.hint.taskId") }}</span>
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.name") }}</span>
            <el-input v-model="taskForm.name" :placeholder="t('auto.placeholder.taskName')" />
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">{{ t("auto.field.paths") }}</span>
          <el-input
            v-model="taskForm.pathsText"
            type="textarea"
            :rows="3"
            placeholder="D:\data\inbox&#10;D:\data\report.pdf"
          />
        </label>
        <label class="form-field">
          <span class="form-label">{{ t("auto.field.rulesJson") }}</span>
          <el-input
            v-model="taskForm.rulesText"
            type="textarea"
            :rows="4"
            class="mono-input"
            placeholder='[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]'
          />
          <span class="form-hint">{{ t("auto.hint.rulesJson") }}</span>
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.scheduleKind") }}</span>
            <el-select v-model="taskForm.scheduleKind" class="full-width">
              <el-option :label="t('auto.option.interval')" value="interval" />
              <el-option :label="t('auto.option.cron')" value="cron" />
            </el-select>
          </label>
          <label v-if="taskForm.scheduleKind === 'interval'" class="form-field">
            <span class="form-label">{{ t("auto.field.interval") }}</span>
            <el-input-number v-model="taskForm.intervalSeconds" :min="1" :max="31536000" controls-position="right" class="full-width" />
          </label>
          <label v-else class="form-field">
            <span class="form-label">{{ t("auto.field.cron") }}</span>
            <el-input v-model="taskForm.cron" placeholder="0 2 * * *" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.timezone") }}</span>
            <el-input v-model="taskForm.timezone" placeholder="local / UTC / UTC+8" />
          </label>
        </div>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.missedPolicy") }}</span>
            <el-select v-model="taskForm.missedPolicy" class="full-width">
              <el-option :label="t('auto.option.skip')" value="skip" />
              <el-option :label="t('auto.option.misfireOnce')" value="misfire_once" />
            </el-select>
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.grace") }}</span>
            <el-input-number v-model="taskForm.graceSeconds" :min="0" :max="86400" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.kind") }}</span>
            <el-select v-model="taskForm.kind" class="full-width">
              <el-option :label="t('auto.option.fileOnly')" value="file" />
              <el-option :label="t('auto.option.dirOnly')" value="directory" />
              <el-option :label="t('auto.option.mixed')" value="mixed" />
            </el-select>
          </label>
        </div>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.priority") }}</span>
            <el-input-number v-model="taskForm.priority" :min="-100000" :max="100000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.maxAttempts") }}</span>
            <el-input-number v-model="taskForm.maxAttempts" :min="1" :max="10" controls-position="right" class="full-width" />
          </label>
          <div class="form-field form-switches">
            <label class="switch-line">
              <el-switch v-model="taskForm.enabled" />
              <span>{{ t("auto.field.enableTask") }}</span>
            </label>
            <label class="switch-line">
              <el-switch v-model="taskForm.recursive" />
              <span>{{ t("auto.field.recursiveExpand") }}</span>
            </label>
          </div>
        </div>
      </div>
      <template #footer>
        <el-button @click="taskDialogOpen = false">{{ t("auto.action.cancel") }}</el-button>
        <el-button type="primary" :loading="taskSaving" @click="saveTask">
          {{ t("auto.action.saveTask") }}
        </el-button>
      </template>
    </el-dialog>

    <!-- 目录监视对话框 -->
    <el-dialog
      v-model="watchDialogOpen"
      :title="watchDialogMode === 'create' ? t('auto.watchDialog.create') : t('auto.watchDialog.edit')"
      width="720px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.watchId") }}</span>
            <el-input
              v-model="watchForm.id"
              :disabled="watchDialogMode === 'edit'"
              :placeholder="t('auto.placeholder.watchId')"
            />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.name") }}</span>
            <el-input v-model="watchForm.name" :placeholder="t('auto.placeholder.watchName')" />
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">{{ t("auto.field.watchPath") }}</span>
          <el-input v-model="watchForm.path" placeholder="D:\data\inbox" />
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.triggerTask") }}</span>
            <el-select
              v-model="watchForm.taskId"
              class="full-width"
              clearable
              :placeholder="t('auto.placeholder.triggerTask')"
            >
              <el-option :label="t('auto.option.inlineRules')" value="" />
              <el-option
                v-for="task in tasks"
                :key="task.id"
                :label="t('auto.option.taskLabel', { name: task.name || task.id, id: task.id })"
                :value="task.id"
              />
            </el-select>
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.debounce") }}</span>
            <el-input-number v-model="watchForm.debounceMs" :min="0" :max="600000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.selfWriteGrace") }}</span>
            <el-input-number v-model="watchForm.selfWriteGraceMs" :min="0" :max="600000" controls-position="right" class="full-width" />
          </label>
        </div>
        <div class="form-grid two">
          <div class="form-field">
            <span class="form-label">{{ t("auto.field.eventKinds") }}</span>
            <div class="check-row">
              <el-checkbox v-model="watchForm.eventKinds" value="added">
                {{ t("auto.kind.added") }}
              </el-checkbox>
              <el-checkbox v-model="watchForm.eventKinds" value="modified">
                {{ t("auto.kind.modified") }}
              </el-checkbox>
            </div>
            <span class="form-hint">{{ t("auto.hint.eventKinds") }}</span>
          </div>
          <div class="form-field">
            <span class="form-label">{{ t("auto.field.pathsMode") }}</span>
            <el-select v-model="watchForm.pathsMode" class="full-width">
              <el-option :label="t('auto.option.pathsEvents')" value="events" />
              <el-option :label="t('auto.option.pathsTask')" value="task" />
            </el-select>
            <span class="form-hint">{{ t("auto.hint.pathsMode") }}</span>
          </div>
        </div>
        <label v-if="!watchForm.taskId" class="form-field">
          <span class="form-label">{{ t("auto.field.inlineRules") }}</span>
          <el-input
            v-model="watchForm.rulesText"
            type="textarea"
            :rows="4"
            class="mono-input"
            placeholder='[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]'
          />
        </label>
        <div class="form-field form-switches">
          <label class="switch-line">
            <el-switch v-model="watchForm.enabled" />
            <span>{{ t("auto.field.enableWatch") }}</span>
          </label>
          <label class="switch-line">
            <el-switch v-model="watchForm.recursive" />
            <span>{{ t("auto.field.recursiveWatch") }}</span>
          </label>
        </div>
      </div>
      <template #footer>
        <el-button @click="watchDialogOpen = false">{{ t("auto.action.cancel") }}</el-button>
        <el-button type="primary" :loading="watchSaving" @click="saveWatch">
          {{ t("auto.action.saveWatch") }}
        </el-button>
      </template>
    </el-dialog>

    <!-- Webhook 对话框 -->
    <el-dialog
      v-model="webhookDialogOpen"
      :title="
        webhookDialogMode === 'create' ? t('auto.webhookDialog.create') : t('auto.webhookDialog.edit')
      "
      width="680px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.webhookId") }}</span>
            <el-input
              v-model="webhookForm.id"
              :disabled="webhookDialogMode === 'edit'"
              :placeholder="t('auto.placeholder.webhookId')"
            />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.subscribe") }}</span>
            <el-input v-model="webhookForm.eventsText" placeholder="task.fired, task.failed, watch.triggered" />
            <span class="form-hint">{{ t("auto.hint.subscribe") }}</span>
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">{{ t("auto.field.webhookUrl") }}</span>
          <el-input v-model="webhookForm.url" placeholder="http://127.0.0.1:9000/hooks/renamehub" />
          <span class="form-hint">{{ t("auto.hint.webhookUrl") }}</span>
        </label>
        <label class="form-field">
          <span class="form-label">{{ t("auto.field.secret") }}</span>
          <el-input
            v-model="webhookForm.secret"
            type="password"
            show-password
            :placeholder="t('auto.placeholder.secret')"
          />
          <span class="form-hint">{{ t("auto.hint.secret") }}</span>
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.timeout") }}</span>
            <el-input-number v-model="webhookForm.timeoutMs" :min="100" :max="30000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.maxRetries") }}</span>
            <el-input-number v-model="webhookForm.maxRetries" :min="0" :max="5" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">{{ t("auto.field.retryDelay") }}</span>
            <el-input-number v-model="webhookForm.retryDelayMs" :min="0" :max="10000" controls-position="right" class="full-width" />
          </label>
        </div>
        <div class="form-field form-switches">
          <label class="switch-line">
            <el-switch v-model="webhookForm.enabled" />
            <span>{{ t("auto.field.enableWebhook") }}</span>
          </label>
        </div>
      </div>
      <template #footer>
        <el-button @click="webhookDialogOpen = false">{{ t("auto.action.cancel") }}</el-button>
        <el-button type="primary" :loading="webhookSaving" @click="saveWebhook">
          {{ t("auto.action.saveWebhook") }}
        </el-button>
      </template>
    </el-dialog>
  </div>
</template>

<style scoped>
.automation-page {
  display: flex;
  flex-direction: column;
  gap: 18px;
}

.automation-card {
  min-width: 0;
}

.automation-tools {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-shrink: 0;
}

.automation-alert {
  margin-bottom: 12px;
}

.stat-text {
  font-size: 21px;
  letter-spacing: -0.3px;
}

.filter-row {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-bottom: 12px;
}

.filter-tabs {
  display: inline-flex;
  align-items: center;
  gap: 2px;
  padding: 3px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 10px;
}

.filter-tab {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  height: 28px;
  padding: 0 10px;
  color: var(--rh-muted);
  font: inherit;
  font-size: 12px;
  font-weight: 550;
  cursor: pointer;
  background: transparent;
  border: 0;
  border-radius: 7px;
  transition: all 0.16s ease;
}

.filter-tab:hover {
  color: var(--rh-ink);
}

.filter-tab.is-active {
  color: var(--rh-ink);
  font-weight: 600;
  background: var(--rh-surface);
  box-shadow: 0 1px 2px rgba(16, 24, 40, 0.08), 0 4px 10px -6px rgba(16, 24, 40, 0.2);
}

.filter-count {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-width: 17px;
  height: 17px;
  padding: 0 4px;
  color: var(--rh-muted);
  font-size: 10px;
  font-weight: 600;
  font-variant-numeric: tabular-nums;
  background: var(--rh-surface-3);
  border-radius: 999px;
}

.filter-tab.is-active .filter-count {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
}

.filter-result {
  color: var(--rh-faint);
  font-size: 11.5px;
}

.tab-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-bottom: 10px;
}

.tab-hint {
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.toolbar-actions {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-shrink: 0;
}

.table-shell {
  min-width: 0;
}

.automation-table :deep(.el-table__row) {
  cursor: default;
}

.name-cell {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.name-cell strong {
  overflow: hidden;
  color: var(--rh-ink);
  font-weight: 600;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.sub-line {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.path-text {
  display: block;
  overflow: hidden;
  color: var(--rh-ink-2);
  font-size: 12px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.error-line {
  overflow: hidden;
  color: var(--rh-danger, #dc2626);
  font-size: 11px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.event-type {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
}

.event-message {
  display: block;
  overflow: hidden;
  color: var(--rh-ink-2);
  font-size: 12px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.automation-empty {
  padding: 42px 18px;
}

.dialog-form {
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.form-grid {
  display: grid;
  gap: 12px;
}

.form-grid.two {
  grid-template-columns: repeat(2, minmax(0, 1fr));
}

.form-grid.three {
  grid-template-columns: repeat(3, minmax(0, 1fr));
}

.form-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  min-width: 0;
}

.form-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 600;
}

.form-hint {
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.5;
}

.form-switches {
  justify-content: center;
  gap: 8px;
}

.switch-line {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  color: var(--rh-ink-2);
  font-size: 12px;
  cursor: pointer;
}

.check-row {
  display: flex;
  align-items: center;
  gap: 6px;
  min-height: 32px;
}

.full-width {
  width: 100%;
}

.mono-input :deep(textarea) {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 12px;
  line-height: 1.55;
}

@media (max-width: 1180px) {
  .automation-tools {
    flex-direction: column;
    align-items: stretch;
  }

  .form-grid.three {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .tab-toolbar {
    flex-direction: column;
    align-items: flex-start;
  }
}
</style>
