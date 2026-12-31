<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from "vue";
import { useRoute, useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  ArrowRight,
  CircleCheck,
  CircleClose,
  Clock,
  Delete,
  Refresh,
  RefreshLeft,
  RefreshRight,
  Search,
  Tickets,
  VideoPause,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  cancelJob,
  clearJobs,
  getJob,
  listJobs,
  pauseJob,
  resumeJob,
  retryJob,
  undoJob,
  type Job,
  type JobSummary,
} from "../api";
import NameDiff from "../components/NameDiff.vue";
import RuleSummary from "../components/RuleSummary.vue";
import { t } from "../i18n";
import {
  describeCode,
  errorText,
  formatClock,
  formatDate,
  getParentPath,
  shortenId,
} from "../utils";

type FilterKey =
  | "all"
  | "active"
  | "paused"
  | "success"
  | "partial"
  | "failed"
  | "cancelled"
  | "undone";

type PriorityFilter = "all" | "high" | "normal" | "low";

const FILTERS = computed<Array<{ key: FilterKey; label: string }>>(() => [
  { key: "all", label: t("jobs.filter.all") },
  { key: "active", label: t("jobs.filter.active") },
  { key: "paused", label: t("jobs.filter.paused") },
  { key: "success", label: t("jobs.filter.success") },
  { key: "partial", label: t("jobs.filter.partial") },
  { key: "failed", label: t("jobs.filter.failed") },
  { key: "cancelled", label: t("jobs.filter.cancelled") },
  { key: "undone", label: t("jobs.filter.undone") },
]);

const PRIORITY_FILTERS = computed<Array<{ key: PriorityFilter; label: string }>>(() => [
  { key: "all", label: t("jobs.priority.all") },
  { key: "high", label: t("jobs.priority.high") },
  { key: "normal", label: t("jobs.priority.normal") },
  { key: "low", label: t("jobs.priority.low") },
]);

const route = useRoute();
const router = useRouter();

const jobs = ref<JobSummary[]>([]);
const loading = ref(false);
const loadedAt = ref<Date | null>(null);
const filter = ref<FilterKey>("all");
const priorityFilter = ref<PriorityFilter>("all");
const keyword = ref("");

const drawerOpen = ref(false);
const detailLoading = ref(false);
const detailError = ref("");
const detail = ref<Job | null>(null);
const undoing = ref(false);
const clearing = ref(false);
const activeJobId = ref("");
const actionLoading = ref<Record<string, boolean>>({});

let pollTimer: number | null = null;

function isActiveState(state: string): boolean {
  return state === "running" || state === "paused" || state === "cancelling";
}

function isCancellingState(state: string): boolean {
  return state === "cancelling";
}

function stateLabelFor(state: string): string {
  switch (state) {
    case "running":
      return t("jobs.state.running");
    case "paused":
      return t("jobs.state.paused");
    case "cancelling":
      return t("jobs.state.cancelling");
    case "cancelled":
      return t("jobs.state.cancelled");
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
    default:
      return t("jobs.state.unknown");
  }
}

function stateTypeFor(state: string): "success" | "warning" | "danger" | "info" | "accent" {
  switch (state) {
    case "running":
      return "accent";
    case "paused":
    case "cancelling":
      return "warning";
    case "cancelled":
      return "info";
    case "succeeded":
      return "success";
    case "partial":
    case "undo_partial":
      return "warning";
    case "failed":
      return "danger";
    case "undone":
      return "accent";
    default:
      return "info";
  }
}

function itemStatusLabel(status: string): string {
  switch (status) {
    case "done":
      return t("jobs.item.done");
    case "failed":
      return t("jobs.item.failed");
    case "unchanged":
      return t("jobs.item.unchanged");
    case "undone":
      return t("jobs.item.undone");
    case "undo_failed":
      return t("jobs.item.undo_failed");
    case "pending":
      return t("jobs.item.pending");
    case "skipped":
      return t("jobs.item.skipped");
    case "cancelled":
      return t("jobs.item.cancelled");
    default:
      return t("jobs.item.unknown");
  }
}

function itemStatusType(status: string): "success" | "warning" | "danger" | "info" | "accent" {
  switch (status) {
    case "done":
      return "success";
    case "unchanged":
      return "info";
    case "failed":
    case "undo_failed":
      return "danger";
    case "undone":
      return "accent";
    case "pending":
      return "warning";
    case "cancelled":
      return "info";
    case "skipped":
      return "info";
    default:
      return "info";
  }
}

function canPause(job: { state: string; control?: string }): boolean {
  return job.state === "running" && !job.control;
}

function canResume(job: { state: string; control?: string }): boolean {
  return job.state === "paused" || (job.state === "running" && job.control === "pause");
}

function canCancel(job: { state: string }): boolean {
  return isActiveState(job.state);
}

function canRetry(job: { state: string }): boolean {
  return job.state === "failed" || job.state === "cancelled" || job.state === "partial";
}

function priorityLabel(priority?: number): string {
  const value = priority ?? 0;
  if (value > 0) return t("jobs.priority.highValue", { n: value });
  if (value < 0) return t("jobs.priority.lowValue", { n: value });
  return t("jobs.priority.normalValue");
}

function itemNote(row: { code: string; message: string }): string {
  // Queue-specific wording overrides the shared dictionary for job items.
  if (row.code === "job_cancelled") return t("jobs.note.jobCancelled");
  if (row.code === "interrupted") return t("jobs.note.interrupted");
  return describeCode(row.code, row.message);
}

function originLabel(origin?: string): string {
  if (!origin || origin === "manual") return "";
  if (origin.startsWith("task:")) return t("jobs.origin.task", { id: origin.slice(5) });
  if (origin.startsWith("watch:")) return t("jobs.origin.watch", { id: origin.slice(6) });
  return origin;
}

const hasActive = computed(() => jobs.value.some((job) => isActiveState(job.state)));

const counts = computed(() => {
  const result = {
    total: jobs.value.length,
    active: 0,
    paused: 0,
    success: 0,
    partial: 0,
    failed: 0,
    cancelled: 0,
    undone: 0,
  };
  for (const job of jobs.value) {
    if (job.state === "running" || job.state === "cancelling") result.active += 1;
    else if (job.state === "paused") result.paused += 1;
    else if (job.state === "succeeded") result.success += 1;
    else if (job.state === "undone") result.undone += 1;
    else if (job.state === "partial" || job.state === "undo_partial") result.partial += 1;
    else if (job.state === "failed") result.failed += 1;
    else if (job.state === "cancelled") result.cancelled += 1;
  }
  return result;
});

// Control endpoints (pause/resume/cancel/retry) return the compact job view:
// metadata, progress and counts without the per-item array. The full item
// list is fetched lazily through GET /jobs/{id} when the drawer needs it.
const detailItemCount = computed(() => {
  const job = detail.value;
  if (!job) return 0;
  return job.item_count ?? job.items?.length ?? job.progress?.total ?? 0;
});

const detailStats = computed(() => {
  const job = detail.value;
  if (!job) return [];
  const summary = job.summary || {};
  const entries = [
    { key: "done", label: t("jobs.detail.stat.done"), value: summary.done ?? 0 },
    { key: "unchanged", label: t("jobs.detail.stat.unchanged"), value: summary.unchanged ?? 0 },
    { key: "failed", label: t("jobs.detail.stat.failed"), value: summary.failed ?? 0 },
    { key: "cancelled", label: t("jobs.detail.stat.cancelled"), value: summary.cancelled ?? 0 },
    { key: "pending", label: t("jobs.detail.stat.pending"), value: summary.pending ?? 0 },
    { key: "undone", label: t("jobs.detail.stat.undone"), value: summary.undone ?? 0 },
    { key: "undo_failed", label: t("jobs.detail.stat.undo_failed"), value: summary.undo_failed ?? 0 },
    { key: "skipped", label: t("jobs.detail.stat.skipped"), value: summary.skipped ?? 0 },
  ].filter((entry) => entry.value > 0);
  return entries.length > 0
    ? entries
    : [{ key: "total", label: t("jobs.detail.stat.total"), value: detailItemCount.value }];
});

const detailSourceDir = computed(() => {
  const job = detail.value;
  if (!job) return "";
  if (job.source_dir) return job.source_dir;
  const first = job.items?.[0]?.source || "";
  return first ? getParentPath(first) || "" : "";
});

const detailProgress = computed(() => {
  const job = detail.value;
  if (!job) return { total: 0, processed: 0, percent: 0 };
  if (job.progress) return job.progress;
  const summary = job.summary || {};
  const total = job.items?.length ?? 0;
  const processed =
    (summary.done ?? 0) +
    (summary.failed ?? 0) +
    (summary.unchanged ?? 0) +
    (summary.skipped ?? 0) +
    (summary.cancelled ?? 0) +
    (summary.undone ?? 0) +
    (summary.undo_failed ?? 0);
  const bounded = total > 0 ? Math.min(processed, total) : 0;
  return { total, processed: bounded, percent: total > 0 ? Math.round((bounded * 100) / total) : 0 };
});

const detailMeta = computed(() => {
  const job = detail.value;
  if (!job) return [];
  const entries: Array<{ label: string; value: string }> = [];
  entries.push({ label: t("jobs.meta.priority"), value: priorityLabel(job.priority) });
  if (job.origin && job.origin !== "manual") {
    entries.push({ label: t("jobs.meta.origin"), value: originLabel(job.origin) });
  }
  entries.push({
    label: t("jobs.meta.attempts"),
    value: `${job.attempt ?? 0} / ${job.max_attempts ?? 1}`,
  });
  if (job.updated_at) {
    entries.push({ label: t("jobs.meta.updated"), value: formatDate(job.updated_at) });
  }
  return entries;
});

const filteredJobs = computed(() => {
  const term = keyword.value.trim().toLowerCase();
  return jobs.value.filter((job) => {
    if (filter.value === "active" && job.state !== "running" && job.state !== "cancelling") {
      return false;
    }
    if (filter.value === "paused" && job.state !== "paused") return false;
    if (filter.value === "success" && job.state !== "succeeded") return false;
    if (filter.value === "undone" && job.state !== "undone") return false;
    if (filter.value === "partial" && job.state !== "partial" && job.state !== "undo_partial") {
      return false;
    }
    if (filter.value === "failed" && job.state !== "failed") return false;
    if (filter.value === "cancelled" && job.state !== "cancelled") return false;
    const priority = job.priority ?? 0;
    if (priorityFilter.value === "high" && priority < 1) return false;
    if (priorityFilter.value === "normal" && priority !== 0) return false;
    if (priorityFilter.value === "low" && priority >= 0) return false;
    if (term) {
      const haystack = `${job.id} ${job.source_dir || ""} ${job.origin || ""}`.toLowerCase();
      if (!haystack.includes(term)) return false;
    }
    return true;
  });
});

async function loadJobs(silent = false) {
  if (!silent) {
    loading.value = true;
  }
  try {
    jobs.value = await listJobs(100);
    loadedAt.value = new Date();
    if (drawerOpen.value && activeJobId.value) {
      const current = detail.value;
      if (silent || !current || current.id !== activeJobId.value || isActiveState(current.state)) {
        await loadDetail(activeJobId.value, true);
      }
    }
  } catch (error) {
    if (!silent) {
      ElMessage.error(errorText(error));
    }
  } finally {
    loading.value = false;
  }
}

async function clearAllJobs() {
  if (jobs.value.length === 0) {
    return;
  }
  try {
    await ElMessageBox.confirm(
      t("jobs.clearConfirm.message", { n: jobs.value.length }),
      t("jobs.clearConfirm.title"),
      {
        confirmButtonText: t("jobs.clearConfirm.ok"),
        cancelButtonText: t("jobs.clearConfirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  clearing.value = true;
  try {
    const result = await clearJobs();
    jobs.value = [];
    detail.value = null;
    drawerOpen.value = false;
    if (route.query.job) {
      void router.replace({ name: "jobs" });
    }
    if ((result.skipped_active ?? 0) > 0) {
      ElMessage.warning(
        t("jobs.clearedWithActive", {
          deleted: result.deleted,
          skipped: result.skipped_active ?? 0,
        }),
      );
    } else {
      ElMessage.success(t("jobs.cleared", { n: result.deleted }));
    }
    await loadJobs(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    clearing.value = false;
  }
}

async function loadDetail(jobId: string, silent = false) {
  if (!jobId) {
    return;
  }
  if (!silent) {
    detailLoading.value = true;
    detailError.value = "";
  }
  try {
    detail.value = await getJob(jobId);
    detailError.value = "";
  } catch (error) {
    if (!silent) {
      detail.value = null;
      detailError.value = errorText(error);
    }
  } finally {
    detailLoading.value = false;
  }
}

async function openDetail(job: JobSummary | string) {
  const jobId = typeof job === "string" ? job : job.id;
  activeJobId.value = jobId;
  drawerOpen.value = true;
  detail.value = null;
  await loadDetail(jobId);
  if (route.query.job !== jobId) {
    void router.replace({ name: "jobs", query: { job: jobId } });
  }
}

function closeDrawer() {
  drawerOpen.value = false;
  if (route.query.job) {
    void router.replace({ name: "jobs" });
  }
}

async function undoCurrent() {
  if (!detail.value || !detail.value.can_undo) {
    return;
  }
  try {
    await ElMessageBox.confirm(
      t("jobs.undoConfirm.message", {
        n: detail.value.summary?.done ?? detail.value.items.filter((item) => item.status === "done").length,
      }),
      t("jobs.undoConfirm.title"),
      {
        confirmButtonText: t("jobs.undoConfirm.ok"),
        cancelButtonText: t("jobs.undoConfirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(detail.value.id);
    detail.value = job;
    if (job.state === "undone") {
      ElMessage.success(t("jobs.undoDone"));
    } else if (job.state === "undo_partial") {
      ElMessage.warning(t("jobs.undoPartial"));
    }
    await loadJobs(true);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

async function copyText(value: string, label: string) {
  try {
    await navigator.clipboard.writeText(value);
    ElMessage.success(t("jobs.copied", { label }));
  } catch {
    ElMessage.warning(t("jobs.copyFailed"));
  }
}

function setActionLoading(jobId: string, value: boolean) {
  const next = { ...actionLoading.value };
  if (value) {
    next[jobId] = true;
  } else {
    delete next[jobId];
  }
  actionLoading.value = next;
}

async function afterJobAction(job: Job, message: string, level: "success" | "warning" | "info" = "success") {
  if (level === "warning") ElMessage.warning(message);
  else if (level === "info") ElMessage.info(message);
  else ElMessage.success(message);
  if (detail.value && detail.value.id === job.id) {
    if (job.items_omitted) {
      // Keep the rows already loaded in the drawer and refresh the full job in
      // the background; the compact response still carries the new state and
      // counts, so the header/stats update immediately.
      detail.value = { ...detail.value, ...job, items: detail.value.items };
      void loadDetail(job.id, true);
    } else {
      detail.value = job;
    }
  }
  await loadJobs(true);
}

async function pauseCurrent(job: JobSummary | Job) {
  setActionLoading(job.id, true);
  try {
    const updated = await pauseJob(job.id);
    if (updated.state === "paused") {
      await afterJobAction(updated, t("jobs.pause.done"));
    } else {
      await afterJobAction(updated, t("jobs.pause.requested"), "info");
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    setActionLoading(job.id, false);
  }
}

async function resumeCurrent(job: JobSummary | Job) {
  setActionLoading(job.id, true);
  try {
    const updated = await resumeJob(job.id);
    await afterJobAction(updated, t("jobs.resume.done"));
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    setActionLoading(job.id, false);
  }
}

async function cancelCurrent(job: JobSummary | Job) {
  try {
    await ElMessageBox.confirm(
      t("jobs.cancel.message"),
      t("jobs.cancel.title"),
      {
        confirmButtonText: t("jobs.cancel.ok"),
        cancelButtonText: t("jobs.cancel.keep"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  setActionLoading(job.id, true);
  try {
    const updated = await cancelJob(job.id);
    if (updated.state === "cancelled") {
      await afterJobAction(updated, t("jobs.cancel.done"));
    } else if (updated.state === "cancelling") {
      await afterJobAction(updated, t("jobs.cancel.requested"), "info");
    } else {
      await afterJobAction(
        updated,
        t("jobs.cancel.finished", { state: stateLabelFor(updated.state) }),
        "warning",
      );
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    setActionLoading(job.id, false);
  }
}

async function retryCurrent(job: JobSummary | Job) {
  setActionLoading(job.id, true);
  try {
    const updated = await retryJob(job.id);
    await afterJobAction(updated, t("jobs.retry.done"));
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    setActionLoading(job.id, false);
  }
}

function goWorkbench() {
  void router.push({ name: "files" });
}

function goAutomation() {
  void router.push({ name: "automation" });
}

function startPolling() {
  if (pollTimer !== null) return;
  pollTimer = window.setInterval(() => {
    const detailActive = detail.value ? isActiveState(detail.value.state) : false;
    if (hasActive.value || detailActive) {
      void loadJobs(true);
    }
  }, 1500);
}

onMounted(async () => {
  await loadJobs();
  const jobId = typeof route.query.job === "string" ? route.query.job : "";
  if (jobId) {
    await openDetail(jobId);
  }
  startPolling();
});

onBeforeUnmount(() => {
  if (pollTimer !== null) {
    window.clearInterval(pollTimer);
    pollTimer = null;
  }
});
</script>

<template>
  <div class="jobs-page">
    <div class="stat-grid">
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">{{ t("jobs.stat.total") }}</span>
          <span class="stat-icon"><el-icon><Tickets /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.total }}<small>{{ t("jobs.unit") }}</small></div>
        <div class="stat-foot">{{ t("jobs.stat.totalFoot") }}</div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">{{ t("jobs.stat.success") }}</span>
          <span class="stat-icon"><el-icon><CircleCheck /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.success }}<small>{{ t("jobs.unit") }}</small></div>
        <div class="stat-foot">{{ t("jobs.stat.successFoot") }}</div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">{{ t("jobs.stat.partial") }}</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.partial }}<small>{{ t("jobs.unit") }}</small></div>
        <div class="stat-foot">{{ t("jobs.stat.partialFoot") }}</div>
      </div>
      <div class="stat-card is-red">
        <div class="stat-top">
          <span class="stat-label">{{ t("jobs.stat.failed") }}</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.failed }}<small>{{ t("jobs.unit") }}</small></div>
        <div class="stat-foot">{{ t("jobs.stat.failedFoot") }}</div>
      </div>
    </div>

    <section class="rh-card jobs-card">
      <div class="rh-card-head">
        <div>
          <div class="rh-eyebrow">{{ t("jobs.eyebrow") }}</div>
          <h3 class="rh-card-title">{{ t("jobs.listTitle") }}</h3>
          <p class="rh-card-sub">
            {{
              loadedAt
                ? t("jobs.refreshed", { time: formatClock(loadedAt) })
                : t("jobs.refreshing")
            }}
            · {{ t("jobs.listHint") }}
            <span v-if="hasActive" class="live-hint">
              · {{ t("jobs.live.active", { n: counts.active }) }}
            </span>
            <span v-else-if="counts.paused > 0" class="live-hint">
              · {{ t("jobs.live.paused", { n: counts.paused }) }}
            </span>
          </p>
        </div>
        <div class="jobs-tools">
          <el-input
            v-model="keyword"
            class="jobs-search"
            :placeholder="t('jobs.searchPlaceholder')"
            clearable
            :prefix-icon="Search"
          />
          <el-select
            v-model="priorityFilter"
            class="priority-select"
            :aria-label="t('jobs.aria.priorityFilter')"
          >
            <el-option
              v-for="item in PRIORITY_FILTERS"
              :key="item.key"
              :label="item.label"
              :value="item.key"
            />
          </el-select>
          <el-button :icon="Refresh" :loading="loading" @click="loadJobs()">
            {{ t("jobs.refresh") }}
          </el-button>
          <el-button
            :icon="Delete"
            :loading="clearing"
            :disabled="jobs.length === 0"
            @click="clearAllJobs"
          >
            {{ t("jobs.clear") }}
          </el-button>
        </div>
      </div>

      <div class="filter-row">
        <div class="filter-tabs" role="tablist">
          <button
            v-for="item in FILTERS"
            :key="item.key"
            type="button"
            class="filter-tab"
            :class="{ 'is-active': filter === item.key }"
            role="tab"
            :aria-selected="filter === item.key"
            @click="filter = item.key"
          >
            {{ item.label }}
            <span class="filter-count">
              {{
                item.key === "all"
                  ? counts.total
                  : item.key === "active"
                    ? counts.active
                    : item.key === "paused"
                      ? counts.paused
                      : item.key === "success"
                        ? counts.success
                        : item.key === "partial"
                          ? counts.partial
                          : item.key === "failed"
                            ? counts.failed
                            : item.key === "cancelled"
                              ? counts.cancelled
                              : counts.undone
              }}
            </span>
          </button>
        </div>
        <span class="filter-result">{{ t("jobs.filter.count", { n: filteredJobs.length }) }}</span>
      </div>

      <div class="table-shell">
        <el-table
          v-loading="loading"
          :data="filteredJobs"
          class="rh-table jobs-table"
          height="446"
          @row-click="openDetail"
        >
          <el-table-column :label="t('jobs.col.task')" width="230">
            <template #default="{ row }">
              <div class="job-id-cell">
                <span class="mono job-id">{{ shortenId(row.id) }}</span>
                <span class="job-dir" :title="row.source_dir || ''">{{ row.source_dir || "—" }}</span>
                <span v-if="row.origin && row.origin !== 'manual'" class="origin-chip">
                  {{ originLabel(row.origin) }}
                </span>
              </div>
            </template>
          </el-table-column>
          <el-table-column :label="t('jobs.col.status')" width="128">
            <template #default="{ row }">
              <span class="status-tag" :class="`is-${stateTypeFor(row.state)}`">
                {{ stateLabelFor(row.state) }}
              </span>
            </template>
          </el-table-column>
          <el-table-column :label="t('jobs.col.files')" width="108">
            <template #default="{ row }">
              <div class="file-progress">
                <span class="file-count">{{ row.done_count ?? 0 }} / {{ row.item_count }}</span>
                <span v-if="isActiveState(row.state)" class="progress-mini">
                  <span
                    class="progress-mini-fill"
                    :style="{
                      width: `${row.item_count > 0 ? Math.min(100, Math.round(((row.done_count ?? 0) * 100) / row.item_count)) : 0}%`,
                    }"
                  ></span>
                </span>
              </div>
            </template>
          </el-table-column>
          <el-table-column :label="t('jobs.col.priority')" width="88">
            <template #default="{ row }">
              <span class="priority-text" :class="{ 'is-high': (row.priority ?? 0) > 0 }">
                {{ priorityLabel(row.priority) }}
              </span>
            </template>
          </el-table-column>
          <el-table-column :label="t('jobs.col.created')" min-width="150">
            <template #default="{ row }">
              <span class="muted">{{ formatDate(row.created_at) }}</span>
            </template>
          </el-table-column>
          <el-table-column :label="t('jobs.col.actions')" width="196" align="right">
            <template #default="{ row }">
              <div class="row-actions" @click.stop>
                <el-button
                  v-if="canPause(row)"
                  text
                  circle
                  :icon="VideoPause"
                  :loading="actionLoading[row.id] === true"
                  :title="t('jobs.action.pause')"
                  :aria-label="t('jobs.action.pause')"
                  @click="pauseCurrent(row)"
                />
                <el-button
                  v-if="canResume(row)"
                  text
                  circle
                  type="primary"
                  :icon="VideoPlay"
                  :loading="actionLoading[row.id] === true"
                  :title="t('jobs.action.resume')"
                  :aria-label="t('jobs.action.resume')"
                  @click="resumeCurrent(row)"
                />
                <el-button
                  v-if="canCancel(row)"
                  text
                  circle
                  type="danger"
                  :icon="CircleClose"
                  :loading="actionLoading[row.id] === true || isCancellingState(row.state)"
                  :title="t('jobs.action.cancel')"
                  :aria-label="t('jobs.action.cancel')"
                  @click="cancelCurrent(row)"
                />
                <el-button
                  v-if="canRetry(row)"
                  text
                  circle
                  type="warning"
                  :icon="RefreshRight"
                  :loading="actionLoading[row.id] === true"
                  :title="t('jobs.action.retry')"
                  :aria-label="t('jobs.action.retryAria')"
                  @click="retryCurrent(row)"
                />
                <el-button text type="primary" @click="openDetail(row)">
                  {{ t("jobs.col.detail") }}
                  <el-icon class="el-icon--right"><ArrowRight /></el-icon>
                </el-button>
              </div>
            </template>
          </el-table-column>
          <template #empty>
            <div class="empty-state jobs-empty">
              <span class="empty-art">
                <el-icon><Clock /></el-icon>
              </span>
              <strong>{{ jobs.length === 0 ? t("jobs.empty.title") : t("jobs.empty.filtered") }}</strong>
              <p v-if="jobs.length === 0">
                {{ t("jobs.empty.body") }}
              </p>
              <p v-else>{{ t("jobs.empty.bodyFiltered") }}</p>
              <div class="empty-actions">
                <el-button v-if="jobs.length === 0" type="primary" plain @click="goWorkbench">
                  {{ t("jobs.empty.action") }}
                </el-button>
                <el-button v-if="jobs.length === 0" plain @click="goAutomation">
                  {{ t("jobs.empty.actionAutomation") }}
                </el-button>
              </div>
            </div>
          </template>
        </el-table>
      </div>
    </section>

    <el-drawer
      v-model="drawerOpen"
      size="680px"
      :with-header="false"
      class="job-drawer"
      @closed="closeDrawer"
    >
      <div class="drawer-head">
        <div>
          <div class="rh-eyebrow">{{ t("jobs.detail.eyebrow") }}</div>
          <div class="drawer-title">
            <span>{{ t("jobs.detail.title") }}</span>
            <span class="mono drawer-short-id">{{ shortenId(activeJobId) }}</span>
            <span v-if="detail" class="status-tag" :class="`is-${stateTypeFor(detail.state)}`">
              {{ stateLabelFor(detail.state) }}
            </span>
            <span v-if="detail && detail.control" class="control-hint">
              {{
                detail.control === "pause"
                  ? t("jobs.control.pause")
                  : detail.control === "cancel"
                    ? t("jobs.control.cancel")
                    : detail.control
              }}
            </span>
          </div>
          <p v-if="detail" class="drawer-sub">
            {{ t("jobs.detail.created", { time: formatDate(detail.created_at), count: detailItemCount }) }}
            <span class="drawer-full-id mono" :title="activeJobId"> · {{ activeJobId }}</span>
          </p>
          <p v-if="detailMeta.length > 0" class="drawer-meta">
            <span v-for="meta in detailMeta" :key="meta.label" class="meta-chip">
              <span class="meta-label">{{ meta.label }}</span>
              <span class="meta-value">{{ meta.value }}</span>
            </span>
          </p>
          <p v-if="detail && detail.error" class="drawer-error-line">
            <el-icon><Warning /></el-icon>
            <span>{{ detail.error }}</span>
          </p>
          <p v-if="detailSourceDir" class="drawer-path">
            <span class="drawer-path-label">{{ t("jobs.detail.sourceDir") }}</span>
            <span class="drawer-path-value" :title="detailSourceDir">{{ detailSourceDir }}</span>
            <button type="button" class="btn-link" @click="copyText(detailSourceDir, t('jobs.detail.sourceDir'))">
              {{ t("jobs.detail.copy") }}
            </button>
          </p>
          <p v-if="detail && detail.output_mode && detail.output_mode !== 'inplace'" class="drawer-path">
            <span class="drawer-path-label">
              {{ detail.output_mode === "move" ? t("jobs.detail.moveTo") : t("jobs.detail.copyTo") }}
            </span>
            <span class="drawer-path-value" :title="detail.output_dir">{{ detail.output_dir }}</span>
            <button type="button" class="btn-link" @click="copyText(detail.output_dir || '', t('jobs.detail.copyTo'))">
              {{ t("jobs.detail.copy") }}
            </button>
          </p>
          <p v-if="detail && detail.conflict_policy && detail.conflict_policy !== 'fail'" class="drawer-path">
            <span class="drawer-path-label">{{ t("jobs.detail.conflict") }}</span>
            <span class="drawer-path-value">
              {{
                detail.conflict_policy === "skip"
                  ? t("jobs.conflict.skip")
                  : detail.conflict_policy === "suffix"
                    ? t("jobs.conflict.suffix")
                    : t("jobs.conflict.replace")
              }}
            </span>
          </p>
        </div>
        <button
          type="button"
          class="icon-button"
          :aria-label="t('jobs.aria.close')"
          @click="drawerOpen = false"
        >
          <el-icon><CircleClose /></el-icon>
        </button>
      </div>

      <div v-if="detailLoading && !detail" class="drawer-loading">
        <el-skeleton :rows="8" animated />
      </div>

      <div v-else-if="detailError" class="drawer-error">
        <el-alert type="error" :closable="false" show-icon :title="detailError" />
        <el-button @click="loadDetail(activeJobId)">{{ t("jobs.detail.reload") }}</el-button>
      </div>

      <template v-else-if="detail">
        <div v-if="isActiveState(detail.state)" class="progress-panel">
          <div class="progress-head">
            <span class="progress-label">
              {{
                detail.state === "paused"
                  ? t("jobs.progress.paused")
                  : detail.state === "cancelling"
                    ? t("jobs.progress.cancelling")
                    : t("jobs.progress.running")
              }}
            </span>
            <span class="progress-value">{{ detailProgress.processed }} / {{ detailProgress.total }}</span>
          </div>
          <div class="progress-track">
            <div class="progress-fill" :style="{ width: `${detailProgress.percent}%` }"></div>
          </div>
        </div>

        <div class="detail-stats">
          <div v-for="stat in detailStats" :key="stat.key" class="detail-stat" :class="`is-${stat.key}`">
            <span class="detail-stat-value">{{ stat.value }}</span>
            <span class="detail-stat-label">{{ stat.label }}</span>
          </div>
        </div>

        <div class="detail-section">
          <div class="section-label">{{ t("jobs.detail.rules") }}</div>
          <div v-if="detail.rules.length === 0" class="muted detail-rule-empty">{{ t("jobs.detail.noRules") }}</div>
          <div v-else class="detail-rules">
            <span v-for="(rule, index) in detail.rules" :key="index" class="rule-chip">
              <span class="rule-chip-index">{{ index + 1 }}</span>
              <RuleSummary :rule="rule" />
            </span>
          </div>
        </div>

        <div class="detail-section">
          <div class="section-label">{{ t("jobs.detail.items") }}</div>
          <div class="table-shell">
            <el-table :data="detail.items" row-key="index" class="rh-table detail-table" max-height="330">
              <el-table-column :label="t('jobs.detail.original')" min-width="150">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" variant="old" />
                </template>
              </el-table-column>
              <el-table-column :label="t('jobs.detail.newName')" min-width="180">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" />
                </template>
              </el-table-column>
              <el-table-column :label="t('jobs.detail.status')" width="98">
                <template #default="{ row }">
                  <span class="status-tag" :class="`is-${itemStatusType(row.status)}`">
                    {{ itemStatusLabel(row.status) }}
                  </span>
                </template>
              </el-table-column>
              <el-table-column :label="t('jobs.detail.note')" min-width="120">
                <template #default="{ row }">
                  <span v-if="row.code" class="muted detail-code" :title="row.code">{{ itemNote(row) }}</span>
                  <span v-else class="faint">—</span>
                </template>
              </el-table-column>
            </el-table>
          </div>
        </div>

        <div class="drawer-actions">
          <el-button @click="drawerOpen = false">{{ t("jobs.detail.close") }}</el-button>
          <div class="spacer"></div>
          <template v-if="isActiveState(detail.state)">
            <el-button
              v-if="canPause(detail)"
              :icon="VideoPause"
              :loading="actionLoading[detail.id] === true"
              @click="pauseCurrent(detail)"
            >
              {{ t("jobs.action.pauseShort") }}
            </el-button>
            <el-button
              v-if="canResume(detail)"
              type="primary"
              plain
              :icon="VideoPlay"
              :loading="actionLoading[detail.id] === true"
              @click="resumeCurrent(detail)"
            >
              {{ t("jobs.action.resumeShort") }}
            </el-button>
            <el-button
              v-if="canCancel(detail)"
              type="danger"
              plain
              :icon="CircleClose"
              :loading="actionLoading[detail.id] === true || isCancellingState(detail.state)"
              @click="cancelCurrent(detail)"
            >
              {{ t("jobs.action.cancelShort") }}
            </el-button>
          </template>
          <el-button
            v-if="canRetry(detail)"
            type="warning"
            plain
            :icon="RefreshRight"
            :loading="actionLoading[detail.id] === true"
            @click="retryCurrent(detail)"
          >
            {{ t("jobs.action.retryUnfinished") }}
          </el-button>
          <el-button
            v-if="detail.can_undo"
            type="primary"
            :icon="RefreshLeft"
            :loading="undoing"
            @click="undoCurrent"
          >
            {{ t("jobs.detail.undo") }}
          </el-button>
          <span v-else-if="!isActiveState(detail.state)" class="undo-hint">
            <el-icon><CircleCheck /></el-icon>
            {{ detail.state === "undone" ? t("jobs.detail.undone") : t("jobs.detail.noUndo") }}
          </span>
        </div>
      </template>
    </el-drawer>
  </div>
</template>

<style scoped>
.jobs-page {
  display: flex;
  flex-direction: column;
  gap: 18px;
}

.jobs-card {
  min-width: 0;
}

.jobs-tools {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-shrink: 0;
}

.jobs-search {
  width: 180px;
}

.priority-select {
  width: 132px;
}

.live-hint {
  color: var(--rh-accent-strong);
  font-weight: 550;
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
  flex-wrap: wrap;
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
  padding: 0 9px;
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
  flex-shrink: 0;
  color: var(--rh-faint);
  font-size: 11.5px;
}

.job-id {
  color: var(--rh-ink-2);
  font-weight: 550;
}

.job-id-cell {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.job-dir {
  display: block;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 12px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.origin-chip {
  align-self: flex-start;
  max-width: 100%;
  padding: 1px 6px;
  overflow: hidden;
  color: var(--rh-accent-strong);
  font-size: 10px;
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
  background: var(--rh-accent-soft);
  border-radius: 5px;
}

.file-progress {
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.file-count {
  color: var(--rh-ink-2);
  font-weight: 600;
  font-variant-numeric: tabular-nums;
}

.progress-mini {
  display: block;
  width: 58px;
  height: 3px;
  overflow: hidden;
  background: var(--rh-surface-3);
  border-radius: 999px;
}

.progress-mini-fill {
  display: block;
  height: 100%;
  background: var(--rh-accent);
  border-radius: 999px;
  transition: width 0.3s ease;
}

.priority-text {
  color: var(--rh-muted);
  font-size: 12px;
  font-variant-numeric: tabular-nums;
}

.priority-text.is-high {
  color: var(--rh-accent-strong);
  font-weight: 600;
}

.row-actions {
  display: inline-flex;
  align-items: center;
  gap: 1px;
  justify-content: flex-end;
}

.row-actions :deep(.el-button + .el-button) {
  margin-left: 0;
}

.jobs-table :deep(.el-table__row) {
  cursor: pointer;
}

.jobs-empty {
  padding: 48px 18px;
}

.empty-actions {
  display: flex;
  gap: 8px;
  justify-content: center;
}

/* Drawer */

.drawer-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 14px;
  margin-bottom: 18px;
}

.drawer-title {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 9px;
  color: var(--rh-ink);
  font-size: 15px;
  font-weight: 650;
  letter-spacing: -0.2px;
  word-break: break-all;
}

.drawer-short-id {
  color: var(--rh-muted);
  font-size: 12px;
  font-weight: 500;
}

.drawer-full-id {
  color: var(--rh-faint);
  font-size: 10.5px;
  word-break: break-all;
}

.control-hint {
  color: var(--rh-warning, #b45309);
  font-size: 11px;
  font-weight: 550;
}

.drawer-sub {
  margin: 5px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.drawer-meta {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
  margin: 9px 0 0;
}

.meta-chip {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  padding: 2px 8px;
  font-size: 11px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.meta-label {
  color: var(--rh-faint);
}

.meta-value {
  color: var(--rh-ink-2);
  font-weight: 550;
}

.drawer-error-line {
  display: flex;
  align-items: center;
  gap: 6px;
  margin: 9px 0 0;
  padding: 6px 9px;
  color: var(--rh-danger, #dc2626);
  font-size: 11.5px;
  background: var(--rh-danger-soft, rgba(220, 38, 38, 0.08));
  border: 1px solid rgba(220, 38, 38, 0.18);
  border-radius: 6px;
}

.drawer-path {
  display: flex;
  align-items: center;
  gap: 8px;
  margin: 8px 0 0;
  padding: 7px 10px;
  color: var(--rh-muted);
  font-size: 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.drawer-path-label {
  flex-shrink: 0;
  color: var(--rh-faint);
}

.drawer-path-value {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  color: var(--rh-ink-2);
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.drawer-path .btn-link {
  flex-shrink: 0;
  height: 24px;
  padding: 0 6px;
  color: var(--rh-accent);
  font-size: 11.5px;
  background: transparent;
  border: 0;
  border-radius: 4px;
}

.drawer-path .btn-link:hover {
  background: var(--rh-accent-soft);
}

.drawer-loading {
  padding: 6px 2px;
}

.drawer-error {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 12px;
}

.progress-panel {
  padding: 10px 12px;
  margin-bottom: 14px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.progress-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 7px;
  font-size: 11.5px;
}

.progress-label {
  color: var(--rh-ink-2);
  font-weight: 550;
}

.progress-value {
  color: var(--rh-muted);
  font-variant-numeric: tabular-nums;
}

.progress-track {
  height: 6px;
  overflow: hidden;
  background: var(--rh-surface-3);
  border-radius: 999px;
}

.progress-fill {
  height: 100%;
  background: linear-gradient(90deg, var(--rh-accent), var(--rh-accent-strong, var(--rh-accent)));
  border-radius: 999px;
  transition: width 0.3s ease;
}

.detail-stats {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(86px, 1fr));
  gap: 8px;
  margin-bottom: 18px;
}

.detail-stat {
  display: flex;
  flex-direction: column;
  gap: 2px;
  padding: 10px 8px;
  text-align: center;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.detail-stat-value {
  color: var(--rh-ink);
  font-size: 19px;
  font-weight: 700;
  font-variant-numeric: tabular-nums;
  line-height: 1.15;
}

.detail-stat-label {
  color: var(--rh-muted);
  font-size: 10.5px;
}

.detail-section {
  margin-bottom: 18px;
}

.detail-rules {
  display: flex;
  flex-wrap: wrap;
  gap: 7px;
}

.rule-chip {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  min-height: 28px;
  padding: 3px 9px;
  color: var(--rh-ink-2);
  font-size: 11.5px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.rule-chip-index {
  display: inline-grid;
  place-items: center;
  width: 17px;
  height: 17px;
  color: var(--rh-accent-strong);
  font-size: 9.5px;
  font-weight: 700;
  background: var(--rh-accent-soft);
  border-radius: 5px;
}

.rule-chip .code-chip {
  height: 20px;
}

.detail-rule-empty {
  font-size: 12px;
}

.detail-code {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 11px;
}

.drawer-actions {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 8px;
  padding-top: 16px;
  margin-top: 4px;
  border-top: 1px solid var(--rh-border-soft);
}

.undo-hint {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.undo-hint .el-icon {
  color: var(--rh-success);
}

@media (max-width: 1180px) {
  .jobs-tools {
    flex-direction: column;
    align-items: stretch;
  }

  .jobs-search,
  .priority-select {
    width: 100%;
  }
}
</style>
