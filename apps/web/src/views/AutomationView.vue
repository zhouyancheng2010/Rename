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
import { errorText } from "../utils";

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
  { key: "tasks" as TabKey, label: "定时任务", count: counts.value.tasks },
  { key: "watches" as TabKey, label: "目录监视", count: counts.value.watches },
  { key: "webhooks" as TabKey, label: "Webhook", count: counts.value.webhooks },
  { key: "events" as TabKey, label: "事件记录", count: events.value.length },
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
  return new Date(value).toLocaleString("zh-CN", { hour12: false });
}

function formatDateTime(value?: string): string {
  if (!value) return "—";
  const parsed = new Date(value);
  if (Number.isNaN(parsed.getTime())) return value;
  return parsed.toLocaleString("zh-CN", { hour12: false });
}

function scheduleText(task: AutomationTask): string {
  const schedule = task.schedule;
  if (!schedule) return "—";
  if (schedule.kind === "cron") {
    return `Cron ${schedule.cron || "—"}${schedule.timezone ? ` · ${schedule.timezone}` : ""}`;
  }
  return `每 ${schedule.interval_seconds ?? 0} 秒`;
}

function pathsSummary(paths?: string[]): string {
  const list = paths ?? [];
  if (list.length === 0) return "—";
  if (list.length === 1) return list[0];
  return `${list[0]} 等 ${list.length} 项`;
}

function rulesCount(task: AutomationTask): number {
  const rules = (task.rules_json ?? task.rules ?? []) as unknown[];
  return Array.isArray(rules) ? rules.length : 0;
}

function eventTypeLabel(type: string): string {
  switch (type) {
    case "task.fired":
      return "任务触发";
    case "task.succeeded":
      return "任务成功";
    case "task.failed":
      return "任务失败";
    case "task.cancelled":
      return "任务取消";
    case "task.skipped":
      return "任务跳过";
    case "task.missed":
      return "任务补跑";
    case "task.error":
      return "任务错误";
    case "watch.triggered":
      return "监视触发";
    case "watch.error":
      return "监视错误";
    case "watch.skipped":
      return "监视跳过";
    case "watch.paused":
      return "监视暂停";
    case "watch.resumed":
      return "监视恢复";
    case "job.succeeded":
      return "任务成功";
    case "job.failed":
      return "任务失败";
    case "job.cancelled":
      return "任务取消";
    case "runtime.started":
      return "运行时启动";
    case "runtime.stopped":
      return "运行时停止";
    case "config.updated":
      return "配置更新";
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
  if (event.task_id) parts.push(`任务 ${taskName(event.task_id)}`);
  if (event.watch_id) parts.push(`监视 ${watchName(event.watch_id)}`);
  if (event.job_id) parts.push(`任务号 ${event.job_id.slice(0, 8)}`);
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
    ElMessage.success("自动化运行时已启动");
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
    ElMessage.success("自动化运行时已停止");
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
  await persistConfig(next, enabled ? `已启用任务「${task.name || task.id}」` : `已停用任务「${task.name || task.id}」`);
}

async function toggleWatchEnabled(watch: AutomationWatch, enabled: boolean) {
  const next = cloneJson(config.value);
  const target = next.watches.find((item) => item.id === watch.id);
  if (!target) return;
  target.enabled = enabled;
  await persistConfig(next, enabled ? `已启用监视「${watch.name || watch.id}」` : `已停用监视「${watch.name || watch.id}」`);
}

async function toggleWebhookEnabled(hook: AutomationWebhook, enabled: boolean) {
  const next = cloneJson(config.value);
  const target = next.webhooks.find((item) => item.id === hook.id);
  if (!target) return;
  target.enabled = enabled;
  await persistConfig(next, enabled ? `已启用 Webhook「${hook.id}」` : `已停用 Webhook「${hook.id}」`);
}

async function runTask(task: AutomationTask) {
  if (runLoading.value[task.id]) return;
  runLoading.value = { ...runLoading.value, [task.id]: true };
  try {
    const result = await runAutomationTask(task.id, 15000);
    const label = task.name || task.id;
    if (result.completed) {
      if (result.state === "succeeded") {
        ElMessage.success(`任务「${label}」执行成功：成功 ${result.done} 项`);
      } else if (result.state === "cancelled") {
        ElMessage.warning(`任务「${label}」已取消：成功 ${result.done} 项，取消 ${result.cancelled} 项`);
      } else {
        ElMessage.warning(
          `任务「${label}」部分完成：成功 ${result.done} 项，失败 ${result.failed} 项`,
        );
      }
    } else {
      ElMessage.info(
        `任务「${label}」已触发，正在后台执行（任务号 ${result.job_id.slice(0, 8)}）`,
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
    ElMessage.success(watch.paused ? `已恢复监视「${watch.name || watch.id}」` : `已暂停监视「${watch.name || watch.id}」`);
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
      `将删除定时任务「${task.name || task.id}」。已执行的历史任务记录不会被删除。是否继续？`,
      "删除定时任务",
      { confirmButtonText: "删除", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.tasks = next.tasks.filter((item) => item.id !== task.id);
  const usedBy = next.watches.filter((watch) => watch.task_id === task.id);
  if (usedBy.length > 0) {
    ElMessage.warning(`仍有 ${usedBy.length} 个监视引用该任务，请先调整监视配置`);
    return;
  }
  await persistConfig(next, `已删除定时任务「${task.name || task.id}」`);
}

async function deleteWatch(watch: AutomationWatch) {
  try {
    await ElMessageBox.confirm(
      `将删除目录监视「${watch.name || watch.id}」（${watch.path}）。是否继续？`,
      "删除目录监视",
      { confirmButtonText: "删除", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.watches = next.watches.filter((item) => item.id !== watch.id);
  await persistConfig(next, `已删除目录监视「${watch.name || watch.id}」`);
}

async function deleteWebhook(hook: AutomationWebhook) {
  try {
    await ElMessageBox.confirm(`将删除 Webhook「${hook.id}」（${hook.url}）。是否继续？`, "删除 Webhook", {
      confirmButtonText: "删除",
      cancelButtonText: "取消",
      type: "warning",
    });
  } catch {
    return;
  }
  const next = cloneJson(config.value);
  next.webhooks = next.webhooks.filter((item) => item.id !== hook.id);
  await persistConfig(next, `已删除 Webhook「${hook.id}」`);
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
    ElMessage.warning("请填写任务 ID");
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning("任务 ID 只能包含字母、数字、下划线、点和短横线");
    return;
  }
  const paths = taskForm.pathsText
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0);
  if (paths.length === 0) {
    ElMessage.warning("请至少填写一个绝对路径（每行一个）");
    return;
  }
  let rules: unknown;
  try {
    rules = JSON.parse(taskForm.rulesText || "[]");
  } catch {
    ElMessage.error("规则 JSON 无法解析，请检查格式");
    return;
  }
  if (!Array.isArray(rules)) {
    ElMessage.error("规则必须是 JSON 数组");
    return;
  }
  if (taskForm.scheduleKind === "interval" && taskForm.intervalSeconds <= 0) {
    ElMessage.warning("间隔秒数必须大于 0");
    return;
  }
  if (taskForm.scheduleKind === "cron" && !taskForm.cron.trim()) {
    ElMessage.warning("请填写 Cron 表达式");
    return;
  }
  const next = cloneJson(config.value);
  const existing = next.tasks.find((item) => item.id === id);
  if (taskDialogMode.value === "create" && existing) {
    ElMessage.warning(`任务 ID「${id}」已存在`);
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
  const saved = await persistConfig(next, taskDialogMode.value === "create" ? `已创建任务「${updated.name}」` : `已保存任务「${updated.name}」`);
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
    ElMessage.warning("请填写监视 ID");
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning("监视 ID 只能包含字母、数字、下划线、点和短横线");
    return;
  }
  const path = watchForm.path.trim();
  if (!path) {
    ElMessage.warning("请填写要监视的目录（绝对路径）");
    return;
  }
  if (!/^[A-Za-z]:[\\/]/.test(path) && !path.startsWith("\\\\")) {
    ElMessage.warning("监视目录必须是绝对路径");
    return;
  }
  if (watchForm.eventKinds.length === 0) {
    ElMessage.warning("请至少选择一种触发事件");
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
      ElMessage.error("规则 JSON 必须是数组；或选择一个已有定时任务复用其规则");
      return;
    }
  }
  const next = cloneJson(config.value);
  const existing = next.watches.find((item) => item.id === id);
  if (watchDialogMode.value === "create" && existing) {
    ElMessage.warning(`监视 ID「${id}」已存在`);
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
  const saved = await persistConfig(next, watchDialogMode.value === "create" ? `已创建监视「${updated.name}」` : `已保存监视「${updated.name}」`);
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
    ElMessage.warning("请填写 Webhook ID");
    return;
  }
  if (!/^[A-Za-z0-9_.-]+$/.test(id)) {
    ElMessage.warning("Webhook ID 只能包含字母、数字、下划线、点和短横线");
    return;
  }
  const url = webhookForm.url.trim();
  if (!/^https?:\/\/.+/i.test(url)) {
    ElMessage.warning("Webhook 地址必须以 http:// 或 https:// 开头");
    return;
  }
  const events = webhookForm.eventsText
    .split(/[,\s]+/)
    .map((item) => item.trim())
    .filter((item) => item.length > 0);
  const next = cloneJson(config.value);
  const existing = next.webhooks.find((item) => item.id === id);
  if (webhookDialogMode.value === "create" && existing) {
    ElMessage.warning(`Webhook ID「${id}」已存在`);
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
  const saved = await persistConfig(next, webhookDialogMode.value === "create" ? `已创建 Webhook「${updated.id}」` : `已保存 Webhook「${updated.id}」`);
  webhookSaving.value = false;
  if (saved) {
    webhookDialogOpen.value = false;
  }
}

async function clearEvents() {
  if (events.value.length === 0) return;
  try {
    await ElMessageBox.confirm("将清空全部自动化事件记录（不影响任务与监视配置）。是否继续？", "清空事件记录", {
      confirmButtonText: "清空记录",
      cancelButtonText: "取消",
      type: "warning",
    });
  } catch {
    return;
  }
  try {
    await clearAutomationEvents();
    events.value = [];
    ElMessage.success("已清空事件记录");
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
          <span class="stat-label">运行状态</span>
          <span class="stat-icon"><el-icon><Connection /></el-icon></span>
        </div>
        <div class="stat-value stat-text">{{ running ? "运行中" : "已停止" }}</div>
        <div class="stat-foot">
          {{ running ? `每 ${tickInterval} ms 检查一次 · 已检查 ${status?.tick_count ?? 0} 次` : "后台调度线程未运行" }}
        </div>
      </div>
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">定时任务</span>
          <span class="stat-icon"><el-icon><Timer /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.tasks }}<small>个</small></div>
        <div class="stat-foot">已启用 {{ counts.tasksEnabled }} 个 · 累计触发 {{ stats.tasks_fired ?? 0 }} 次</div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">目录监视</span>
          <span class="stat-icon"><el-icon><Monitor /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.watches }}<small>个</small></div>
        <div class="stat-foot">已暂停 {{ counts.watchesPaused }} 个 · 累计触发 {{ stats.watches_triggered ?? 0 }} 次</div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">Webhook</span>
          <span class="stat-icon"><el-icon><Bell /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.webhooks }}<small>个</small></div>
        <div class="stat-foot">成功 {{ stats.webhook_sent ?? 0 }} 次 · 失败 {{ stats.webhook_failed ?? 0 }} 次</div>
      </div>
    </div>

    <section class="rh-card automation-card">
      <div class="rh-card-head">
        <div>
          <div class="rh-eyebrow">自动化运行时</div>
          <h3 class="rh-card-title">定时任务、目录监视与 Webhook</h3>
          <p class="rh-card-sub">
            {{ lastLoaded ? `最近刷新 ${lastLoaded.toLocaleTimeString("zh-CN", { hour12: false })}` : "正在读取自动化配置与状态" }}
            · 配置保存在数据目录 automation.json，运行状态持久化到 automation-state.json
          </p>
        </div>
        <div class="automation-tools">
          <el-button :icon="Refresh" :loading="refreshing" @click="refresh()">刷新</el-button>
          <el-button
            v-if="!running"
            type="primary"
            :icon="VideoPlay"
            :loading="busy"
            @click="handleStart"
          >
            启动
          </el-button>
          <el-button v-else type="danger" plain :icon="VideoPause" :loading="busy" @click="handleStop">
            停止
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
          {{ running ? "后台线程运行中，自动刷新每 2 秒" : "运行时已停止，可先启动再等待触发" }}
        </span>
      </div>

      <!-- 定时任务 -->
      <template v-if="activeTab === 'tasks'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            按间隔或 Cron 周期执行已保存的规则；目录路径会按递归开关展开为文件列表，失败项按 max_attempts 自动重试。
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateTask">新建定时任务</el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="tasks"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column label="任务" min-width="210">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.name || row.id }}</strong>
                  <span class="mono sub-line">{{ row.id }} · 规则 {{ rulesCount(row) }} 条</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="输入路径" min-width="220">
              <template #default="{ row }">
                <span class="path-text" :title="(row.paths || []).join('\n')">{{ pathsSummary(row.paths) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="调度" min-width="150">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ scheduleText(row) }}</span>
                  <span class="sub-line">错过策略：{{ row.missed_policy === "misfire_once" ? "补跑一次" : "跳过" }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="下次执行" width="160">
              <template #default="{ row }">
                <span class="muted">{{ formatMs(row.next_run_ms) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="上次执行" width="160">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="muted">{{ formatMs(row.last_fired_ms) }}</span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">累计 {{ row.fire_count ?? 0 }} 次</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="启用" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleTaskEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column label="操作" width="220" align="right">
              <template #default="{ row }">
                <el-button
                  text
                  type="primary"
                  :icon="VideoPlay"
                  :loading="runLoading[row.id] === true"
                  @click="runTask(row)"
                >
                  立即运行
                </el-button>
                <el-button text :icon="Edit" @click="openEditTask(row)">编辑</el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteTask(row)">删除</el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Timer /></el-icon></span>
                <strong>还没有定时任务</strong>
                <p>新建一个定时任务，按 Cron 或固定间隔自动执行已保存的改名规则；执行结果会记录在任务记录中。</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateTask">新建定时任务</el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- 目录监视 -->
      <template v-else-if="activeTab === 'watches'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            目录变化经防抖后触发关联任务；自身改名结果会进入忽略窗口以避免循环触发，暂停期间的变化不会补跑。
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateWatch">新建目录监视</el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="watches"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column label="监视" min-width="190">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.name || row.id }}</strong>
                  <span class="mono sub-line">{{ row.id }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="目录" min-width="220">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="path-text" :title="row.path">{{ row.path }}</span>
                  <span class="sub-line">
                    {{ row.recursive ? "递归子目录" : "仅当前目录" }} · 防抖 {{ row.debounce_ms ?? 0 }} ms
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="触发任务" min-width="150">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ row.task_id ? taskName(row.task_id) : "内联规则" }}</span>
                  <span class="sub-line">
                    {{ (row.event_kinds || ["added", "modified"]).map((kind: string) => kind === "added" ? "新增" : kind === "modified" ? "修改" : "删除").join("/") }}
                    · {{ row.paths_mode === "task" ? "任务全部路径" : "事件路径" }}
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="状态" width="110">
              <template #default="{ row }">
                <span v-if="row.paused" class="status-tag is-warning">已暂停</span>
                <span v-else-if="row.enabled === false" class="status-tag is-info">已停用</span>
                <span v-else class="status-tag is-accent">监视中</span>
              </template>
            </el-table-column>
            <el-table-column label="最近触发" width="170">
              <template #default="{ row }">
                <div class="name-cell">
                  <span class="muted">{{ formatMs(row.last_trigger_ms) }}</span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">累计 {{ row.trigger_count ?? 0 }} 次</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="启用" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleWatchEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column label="操作" width="210" align="right">
              <template #default="{ row }">
                <el-button
                  text
                  :type="row.paused ? 'primary' : 'warning'"
                  :icon="row.paused ? VideoPlay : VideoPause"
                  :loading="watchLoading[row.id] === true"
                  @click="toggleWatchPause(row)"
                >
                  {{ row.paused ? "恢复" : "暂停" }}
                </el-button>
                <el-button text :icon="Edit" @click="openEditWatch(row)">编辑</el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteWatch(row)">删除</el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Monitor /></el-icon></span>
                <strong>还没有目录监视</strong>
                <p>监视一个目录，在文件新增或修改并稳定后自动触发关联任务，实现入库即改名。</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateWatch">新建目录监视</el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- Webhook -->
      <template v-else-if="activeTab === 'webhooks'">
        <div class="tab-toolbar">
          <div class="tab-hint">
            任务与监视事件通过 HTTP POST 通知到外部系统；可配置事件过滤、HMAC-SHA256 签名（X-RH-Signature）与失败重试。
          </div>
          <el-button type="primary" :icon="Plus" @click="openCreateWebhook">新建 Webhook</el-button>
        </div>
        <div class="table-shell">
          <el-table
            v-loading="loading"
            :data="webhooks"
            row-key="id"
            class="rh-table automation-table"
            max-height="430"
          >
            <el-table-column label="Webhook" min-width="180">
              <template #default="{ row }">
                <div class="name-cell">
                  <strong>{{ row.id }}</strong>
                  <span class="path-text" :title="row.url">{{ row.url }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="订阅事件" min-width="180">
              <template #default="{ row }">
                <span class="path-text">{{ (row.events || ["*"]).join(", ") }}</span>
              </template>
            </el-table-column>
            <el-table-column label="签名/重试" min-width="140">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>{{ row.has_secret ? "已配置 HMAC 签名" : "未配置签名" }}</span>
                  <span class="sub-line">
                    超时 {{ row.timeout_ms ?? 3000 }} ms · 重试 {{ row.max_retries ?? 0 }} 次
                  </span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="投递" width="130">
              <template #default="{ row }">
                <div class="name-cell">
                  <span>成功 {{ row.sent ?? 0 }} · 失败 {{ row.failed ?? 0 }}</span>
                  <span v-if="row.last_error" class="error-line" :title="row.last_error">{{ row.last_error }}</span>
                  <span v-else class="sub-line">{{ row.last_status ? `最近 HTTP ${row.last_status}` : "尚未投递" }}</span>
                </div>
              </template>
            </el-table-column>
            <el-table-column label="启用" width="76" align="center">
              <template #default="{ row }">
                <el-switch
                  :model-value="row.enabled !== false"
                  @change="toggleWebhookEnabled(row, $event === true)"
                />
              </template>
            </el-table-column>
            <el-table-column label="操作" width="140" align="right">
              <template #default="{ row }">
                <el-button text :icon="Edit" @click="openEditWebhook(row)">编辑</el-button>
                <el-button text type="danger" :icon="Delete" @click="deleteWebhook(row)">删除</el-button>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Bell /></el-icon></span>
                <strong>还没有 Webhook</strong>
                <p>添加 Webhook 后，任务触发、成功、失败以及目录监视触发等事件会实时推送到你的系统。</p>
                <el-button type="primary" plain :icon="Plus" @click="openCreateWebhook">新建 Webhook</el-button>
              </div>
            </template>
          </el-table>
        </div>
      </template>

      <!-- 事件记录 -->
      <template v-else>
        <div class="tab-toolbar">
          <div class="tab-hint">
            最近 {{ events.length }} 条自动化事件（通知记录），包括调度触发、监视触发、任务结果与错误；保留条数由 notifications.max_entries 控制。
          </div>
          <div class="toolbar-actions">
            <el-button :icon="Refresh" :loading="refreshing" @click="refresh()">刷新</el-button>
            <el-button :icon="Delete" :disabled="events.length === 0" @click="clearEvents">清空事件</el-button>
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
            <el-table-column label="时间" width="170">
              <template #default="{ row }">
                <span class="muted">{{ formatDateTime(row.time) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="级别" width="90">
              <template #default="{ row }">
                <span class="status-tag" :class="`is-${eventLevelType(row.level)}`">
                  {{ row.level === "error" ? "错误" : row.level === "warning" ? "警告" : "信息" }}
                </span>
              </template>
            </el-table-column>
            <el-table-column label="事件" width="120">
              <template #default="{ row }">
                <span class="event-type">{{ eventTypeLabel(row.type) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="内容" min-width="260">
              <template #default="{ row }">
                <span class="event-message" :title="row.message">{{ row.message }}</span>
              </template>
            </el-table-column>
            <el-table-column label="关联" min-width="190">
              <template #default="{ row }">
                <span class="path-text">{{ eventTarget(row) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="操作" width="100" align="right">
              <template #default="{ row }">
                <el-button v-if="row.job_id" text type="primary" @click="goJobs">任务记录</el-button>
                <span v-else class="faint">—</span>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state automation-empty">
                <span class="empty-art"><el-icon><Clock /></el-icon></span>
                <strong>还没有自动化事件</strong>
                <p>启动运行时或立即运行一次任务后，触发、成功、失败与错误事件会出现在这里。</p>
                <el-button type="primary" plain :icon="VideoPlay" :disabled="running" @click="handleStart">
                  启动运行时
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
      :title="taskDialogMode === 'create' ? '新建定时任务' : '编辑定时任务'"
      width="720px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">任务 ID</span>
            <el-input v-model="taskForm.id" :disabled="taskDialogMode === 'edit'" placeholder="例如 daily-inbox" />
            <span class="form-hint">字母、数字、下划线、点、短横线；用于任务记录来源与事件关联。</span>
          </label>
          <label class="form-field">
            <span class="form-label">名称</span>
            <el-input v-model="taskForm.name" placeholder="例如 每日入库去前缀" />
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">输入路径（每行一个绝对路径；目录按递归开关展开为文件）</span>
          <el-input
            v-model="taskForm.pathsText"
            type="textarea"
            :rows="3"
            placeholder="D:\data\inbox&#10;D:\data\report.pdf"
          />
        </label>
        <label class="form-field">
          <span class="form-label">规则 JSON（与工作台“应用规则”结构一致）</span>
          <el-input
            v-model="taskForm.rulesText"
            type="textarea"
            :rows="4"
            class="mono-input"
            placeholder='[{"type":"strip_prefix","pattern":"^[0-9]+[-_ ]+"}]'
          />
          <span class="form-hint">支持工作台的全部 19 类规则；执行前会重新校验文件身份，冲突默认失败。</span>
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">调度方式</span>
            <el-select v-model="taskForm.scheduleKind" class="full-width">
              <el-option label="固定间隔" value="interval" />
              <el-option label="Cron 表达式" value="cron" />
            </el-select>
          </label>
          <label v-if="taskForm.scheduleKind === 'interval'" class="form-field">
            <span class="form-label">间隔（秒）</span>
            <el-input-number v-model="taskForm.intervalSeconds" :min="1" :max="31536000" controls-position="right" class="full-width" />
          </label>
          <label v-else class="form-field">
            <span class="form-label">Cron（分 时 日 月 周）</span>
            <el-input v-model="taskForm.cron" placeholder="0 2 * * *" />
          </label>
          <label class="form-field">
            <span class="form-label">时区</span>
            <el-input v-model="taskForm.timezone" placeholder="local / UTC / UTC+8" />
          </label>
        </div>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">错过策略</span>
            <el-select v-model="taskForm.missedPolicy" class="full-width">
              <el-option label="跳过（不补跑）" value="skip" />
              <el-option label="补跑一次" value="misfire_once" />
            </el-select>
          </label>
          <label class="form-field">
            <span class="form-label">宽限秒数</span>
            <el-input-number v-model="taskForm.graceSeconds" :min="0" :max="86400" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">输入类型</span>
            <el-select v-model="taskForm.kind" class="full-width">
              <el-option label="仅文件" value="file" />
              <el-option label="仅文件夹" value="directory" />
              <el-option label="文件+文件夹" value="mixed" />
            </el-select>
          </label>
        </div>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">队列优先级（高优先先执行）</span>
            <el-input-number v-model="taskForm.priority" :min="-100000" :max="100000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">失败自动重试次数（1-10）</span>
            <el-input-number v-model="taskForm.maxAttempts" :min="1" :max="10" controls-position="right" class="full-width" />
          </label>
          <div class="form-field form-switches">
            <label class="switch-line">
              <el-switch v-model="taskForm.enabled" />
              <span>启用该任务</span>
            </label>
            <label class="switch-line">
              <el-switch v-model="taskForm.recursive" />
              <span>目录递归展开</span>
            </label>
          </div>
        </div>
      </div>
      <template #footer>
        <el-button @click="taskDialogOpen = false">取消</el-button>
        <el-button type="primary" :loading="taskSaving" @click="saveTask">保存任务</el-button>
      </template>
    </el-dialog>

    <!-- 目录监视对话框 -->
    <el-dialog
      v-model="watchDialogOpen"
      :title="watchDialogMode === 'create' ? '新建目录监视' : '编辑目录监视'"
      width="720px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">监视 ID</span>
            <el-input v-model="watchForm.id" :disabled="watchDialogMode === 'edit'" placeholder="例如 inbox-watch" />
          </label>
          <label class="form-field">
            <span class="form-label">名称</span>
            <el-input v-model="watchForm.name" placeholder="例如 入库目录" />
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">监视目录（绝对路径）</span>
          <el-input v-model="watchForm.path" placeholder="D:\data\inbox" />
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">触发任务</span>
            <el-select v-model="watchForm.taskId" class="full-width" clearable placeholder="不选则使用下方内联规则">
              <el-option label="内联规则（不关联任务）" value="" />
              <el-option v-for="task in tasks" :key="task.id" :label="`${task.name || task.id}（${task.id}）`" :value="task.id" />
            </el-select>
          </label>
          <label class="form-field">
            <span class="form-label">防抖（毫秒）</span>
            <el-input-number v-model="watchForm.debounceMs" :min="0" :max="600000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">自身写入忽略窗口（毫秒）</span>
            <el-input-number v-model="watchForm.selfWriteGraceMs" :min="0" :max="600000" controls-position="right" class="full-width" />
          </label>
        </div>
        <div class="form-grid two">
          <div class="form-field">
            <span class="form-label">触发事件</span>
            <div class="check-row">
              <el-checkbox v-model="watchForm.eventKinds" value="added">新增</el-checkbox>
              <el-checkbox v-model="watchForm.eventKinds" value="modified">修改</el-checkbox>
            </div>
            <span class="form-hint">删除事件不会触发改名（没有可处理的文件）。</span>
          </div>
          <div class="form-field">
            <span class="form-label">路径来源</span>
            <el-select v-model="watchForm.pathsMode" class="full-width">
              <el-option label="仅本次变化的文件（推荐）" value="events" />
              <el-option label="关联任务的全部输入路径" value="task" />
            </el-select>
            <span class="form-hint">选择“全部输入路径”时，任一变化都会重跑任务的全部路径。</span>
          </div>
        </div>
        <label v-if="!watchForm.taskId" class="form-field">
          <span class="form-label">内联规则 JSON（未关联任务时生效）</span>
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
            <span>启用该监视</span>
          </label>
          <label class="switch-line">
            <el-switch v-model="watchForm.recursive" />
            <span>递归监视子目录</span>
          </label>
        </div>
      </div>
      <template #footer>
        <el-button @click="watchDialogOpen = false">取消</el-button>
        <el-button type="primary" :loading="watchSaving" @click="saveWatch">保存监视</el-button>
      </template>
    </el-dialog>

    <!-- Webhook 对话框 -->
    <el-dialog
      v-model="webhookDialogOpen"
      :title="webhookDialogMode === 'create' ? '新建 Webhook' : '编辑 Webhook'"
      width="680px"
      class="automation-dialog"
      append-to-body
      :close-on-click-modal="false"
    >
      <div class="dialog-form">
        <div class="form-grid two">
          <label class="form-field">
            <span class="form-label">Webhook ID</span>
            <el-input v-model="webhookForm.id" :disabled="webhookDialogMode === 'edit'" placeholder="例如 notify-oa" />
          </label>
          <label class="form-field">
            <span class="form-label">订阅事件（逗号分隔，* 表示全部）</span>
            <el-input v-model="webhookForm.eventsText" placeholder="task.fired, task.failed, watch.triggered" />
            <span class="form-hint">支持 task.* / watch.* 前缀通配，例如 task.fired、task.succeeded、task.failed、watch.triggered。</span>
          </label>
        </div>
        <label class="form-field">
          <span class="form-label">目标地址（http:// 或 https://）</span>
          <el-input v-model="webhookForm.url" placeholder="http://127.0.0.1:9000/hooks/renamehub" />
          <span class="form-hint">HTTPS 由系统 WinHTTP 校验证书；内网自签证书可能被拒绝。</span>
        </label>
        <label class="form-field">
          <span class="form-label">签名密钥（可选）</span>
          <el-input v-model="webhookForm.secret" type="password" show-password placeholder="留空则不发送 X-RH-Signature" />
          <span class="form-hint">签名算法：HMAC-SHA256(secret, X-RH-Timestamp + "." + 请求体)，头部 X-RH-Signature: sha256=&lt;hex&gt;。</span>
        </label>
        <div class="form-grid three">
          <label class="form-field">
            <span class="form-label">超时（毫秒）</span>
            <el-input-number v-model="webhookForm.timeoutMs" :min="100" :max="30000" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">失败重试次数（0-5）</span>
            <el-input-number v-model="webhookForm.maxRetries" :min="0" :max="5" controls-position="right" class="full-width" />
          </label>
          <label class="form-field">
            <span class="form-label">重试间隔（毫秒）</span>
            <el-input-number v-model="webhookForm.retryDelayMs" :min="0" :max="10000" controls-position="right" class="full-width" />
          </label>
        </div>
        <div class="form-field form-switches">
          <label class="switch-line">
            <el-switch v-model="webhookForm.enabled" />
            <span>启用该 Webhook</span>
          </label>
        </div>
      </div>
      <template #footer>
        <el-button @click="webhookDialogOpen = false">取消</el-button>
        <el-button type="primary" :loading="webhookSaving" @click="saveWebhook">保存 Webhook</el-button>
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
