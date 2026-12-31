<script setup lang="ts">
import { computed, onBeforeUnmount, reactive, ref, watch } from "vue";
import { useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  CircleCheck,
  Collection,
  Delete,
  Document,
  FolderAdd,
  FolderOpened,
  Loading,
  Plus,
  Refresh,
  RefreshLeft,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  ApiError,
  collectApply,
  collectPreview,
  getDesktopPath,
  pickNativePaths,
  scanDirectory,
  statPath,
  undoJob,
  type CollectItem,
  type CollectRequest,
  type CollectResult,
  type Job,
} from "../api";
import { describeCode, errorText, stateLabel } from "../utils";
import { locale, t, type MessageKey } from "../i18n";

const router = useRouter();

/* ------------------------------- sources ------------------------------ */

interface SourceFile {
  path: string;
  name: string;
}

interface CollectRow {
  path: string;
  name: string;
  result?: CollectItem;
}

const items = ref<SourceFile[]>([]);
const pathInput = ref("");
const adding = ref(false);
const pickingDir = ref(false);
const scanTruncated = ref(0);
const dragging = ref(false);

/* ------------------------------ parameters ---------------------------- */

const groupRegex = ref("");
const groupFromPath = ref(false);
const groupCaseInsensitive = ref(false);
const groupFallback = ref<"parent" | "file">("parent");
const timeBasis = ref<"modified" | "created">("modified");
const saveMode = ref<"copy" | "move">("copy");
const outputDir = ref("");
const conflictPolicy = ref<"fail" | "skip" | "suffix" | "replace">("fail");

/* ------------------------------- preview ------------------------------ */

const preview = reactive<{
  loading: boolean;
  error: string;
  result: CollectResult | null;
}>({
  loading: false,
  error: "",
  result: null,
});

const applying = ref(false);
const undoing = ref(false);
const resultText = ref("");
const lastJob = ref<Job | null>(null);

let previewTimer: number | undefined;
let previewSeq = 0;

const resultBySource = computed(() => {
  const map = new Map<string, CollectItem>();
  for (const item of preview.result?.items ?? []) {
    map.set(item.source.toLowerCase(), item);
  }
  return map;
});

const rows = computed<CollectRow[]>(() =>
  items.value.map((entry) => ({
    path: entry.path,
    name: entry.name,
    result: resultBySource.value.get(entry.path.toLowerCase()),
  })),
);

const timeColumnLabel = computed(() =>
  timeBasis.value === "created" ? t("wb.time.created") : t("wb.time.modified"),
);

const primaryLabel = computed(() => {
  const summary = preview.result?.summary;
  if (summary && summary.ready > 0 && summary.conflict === 0 && summary.error === 0) {
    return t("collect.primaryReady", { n: summary.ready });
  }
  return t("collect.primary");
});

const primaryDisabled = computed(() => items.value.length === 0 || applying.value || adding.value);

function pendingStatusLabel(): string {
  if (!outputDir.value.trim()) return t("tool.pending.preview");
  if (preview.error) return t("tool.pending.previewFailed");
  if (preview.loading) return t("tool.pending.calculating");
  return t("tool.pending.preview");
}

function pendingStatusClass(): string {
  return preview.error && outputDir.value.trim() ? "is-danger" : "is-muted";
}

function pendingStatusReason(): string {
  if (!outputDir.value.trim()) return t("tool.pending.noDir");
  if (preview.error) return t("tool.pending.checkAbove");
  return t("tool.pending.waiting");
}

const footerHint = computed(() =>
  saveMode.value === "move" ? t("collect.footer.move") : t("collect.footer.copy"),
);

/* ------------------------------ helpers ------------------------------- */

function baseName(path: string): string {
  const trimmed = path.replace(/[\\/]+$/, "");
  const index = Math.max(trimmed.lastIndexOf("\\"), trimmed.lastIndexOf("/"));
  return index >= 0 ? trimmed.slice(index + 1) : trimmed;
}

function pathKey(path: string): string {
  return path.replace(/[\\/]+$/, "").toLowerCase();
}

function addItems(additions: SourceFile[]): number {
  const known = new Set(items.value.map((item) => pathKey(item.path)));
  let added = 0;
  for (const addition of additions) {
    const key = pathKey(addition.path);
    if (!addition.path || known.has(key)) continue;
    known.add(key);
    items.value.push(addition);
    added += 1;
  }
  if (added > 0) {
    resultText.value = "";
    lastJob.value = null;
  }
  return added;
}

function removeItem(path: string) {
  items.value = items.value.filter((item) => pathKey(item.path) !== pathKey(path));
  resultText.value = "";
  lastJob.value = null;
}

function clearItems() {
  window.clearTimeout(previewTimer);
  previewSeq += 1;
  items.value = [];
  pathInput.value = "";
  scanTruncated.value = 0;
  resultText.value = "";
  lastJob.value = null;
  preview.loading = false;
  preview.error = "";
  preview.result = null;
}

function formatTime(iso: string): string {
  if (!iso) return "—";
  const date = new Date(iso);
  if (Number.isNaN(date.getTime())) return "—";
  const pad = (value: number) => String(value).padStart(2, "0");
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}`;
}

function timeTitle(item: CollectItem): string {
  const basisLabel = timeBasis.value === "created" ? t("wb.time.created") : t("wb.time.modified");
  if (!item.time_iso) return t("collect.timeUnavailable", { basis: basisLabel });
  const date = new Date(item.time_iso);
  const full = Number.isNaN(date.getTime())
    ? item.time_iso
    : date.toLocaleString(locale.value === "en" ? "en-US" : "zh-CN", { hour12: false });
  const notes = [t("collect.timeTitle.basis", { basis: basisLabel, time: full })];
  if (item.time_fallback) notes.push(t("collect.timeTitle.fallback"));
  if (item.tie_break) notes.push(t("collect.timeTitle.tieBreak"));
  return notes.join(t("collect.timeTitle.sep"));
}

const COLLECT_CODE_TEXT: Record<string, MessageKey> = {
  ready: "collect.code.ready",
  target_unchanged: "collect.code.target_unchanged",
  target_exists_skipped: "collect.code.target_exists_skipped",
  target_exists_replace: "collect.code.target_exists_replace",
  target_suffixed: "collect.code.target_suffixed",
  duplicate_target: "collect.code.duplicate_target",
  time_unavailable: "collect.code.time_unavailable",
  unsupported_directory: "collect.code.unsupported_directory",
  unsupported_source: "collect.code.unsupported_source",
  invalid_group_regex: "collect.code.invalid_group_regex",
};

function collectReason(item: CollectItem): string {
  if (item.code === "not_latest") {
    return item.reason.startsWith("same timestamp")
      ? t("collect.reason.sameTime")
      : t("collect.reason.older");
  }
  const mapped = COLLECT_CODE_TEXT[item.code];
  if (mapped) return t(mapped);
  if (!item.code) return item.reason || "—";
  return describeCode(item.code, item.reason) || item.reason || "—";
}

function collectStatusLabel(item: CollectItem): string {
  if (item.code === "not_latest") return t("collect.status.notLatest");
  if (item.code === "target_unchanged") return t("tool.status.noAction");
  if (item.code === "target_exists_skipped") return t("tool.status.skipped");
  switch (item.status) {
    case "ready":
      return item.replace_existing ? t("tool.status.replace") : t("collect.status.ready");
    case "conflict":
      return t("tool.status.conflict");
    case "error":
      return t("tool.status.error");
    case "skipped":
      return t("tool.status.skipped");
    default:
      return t("tool.pending.preview");
  }
}

function collectStatusClass(item: CollectItem): string {
  if (item.status === "ready") return item.replace_existing ? "is-warning" : "is-success";
  if (item.status === "conflict") return "is-warning";
  if (item.status === "error") return "is-danger";
  return "is-muted";
}

function rowClass(row: CollectRow): string {
  if (!row.result) return "row-pending";
  return `row-${row.result.status}`;
}

function collectError(error: unknown): string {
  if (error instanceof ApiError) {
    const mapping: Record<string, MessageKey> = {
      collect_blocked: "collect.err.collect_blocked",
      no_items: "collect.err.no_items",
      invalid_group_regex: "collect.err.invalid_group_regex",
      invalid_conflict_policy: "collect.err.invalid_conflict_policy",
      invalid_output_mode: "collect.err.invalid_output_mode",
      too_many_sources: "collect.err.too_many_sources",
      output_dir_missing: "collect.err.output_dir_missing",
      output_dir_invalid: "collect.err.output_dir_invalid",
      invalid_output: "collect.err.invalid_output",
      invalid_conflict: "collect.err.invalid_conflict",
      invalid_request: "collect.err.invalid_request",
      plan_blocked: "collect.err.plan_blocked",
      busy: "collect.err.busy",
    };
    const key = mapping[error.code];
    if (key) return t(key);
  }
  return errorText(error);
}

/* ------------------------------- adding ------------------------------- */

type AddHint = "file" | "folder" | "auto";

async function expandFolder(folder: string): Promise<SourceFile[]> {
  const result = await scanDirectory(folder, true, true, false, 5000);
  if (result.has_more) {
    scanTruncated.value += 1;
    ElMessage.warning(t("tool.msg.folderTruncated", { name: baseName(folder) }));
  }
  return result.entries
    .filter((entry) => !entry.is_directory)
    .map((entry) => ({ path: entry.path, name: entry.name || baseName(entry.path) }));
}

async function addPaths(rawPaths: string[], hint: AddHint): Promise<{ added: number; accepted: number }> {
  const additions: SourceFile[] = [];
  for (const raw of rawPaths) {
    const path = raw.trim();
    if (!path) continue;
    if (hint === "file") {
      additions.push({ path, name: baseName(path) });
      continue;
    }
    if (hint === "folder") {
      try {
        const files = await expandFolder(path);
        if (files.length === 0) {
          ElMessage.info(t("collect.msg.folderEmpty", { name: baseName(path) }));
        }
        additions.push(...files);
      } catch (error) {
        ElMessage.warning(t("tool.msg.folderScanFailed", { name: baseName(path), detail: errorText(error) }));
      }
      continue;
    }
    // Auto-detect: a single path may be a file or a folder.
    try {
      const stat = await statPath(path);
      if (!stat.exists) {
        ElMessage.warning(t("tool.msg.pathMissing", { path }));
        continue;
      }
      if (stat.is_directory) {
        const files = await expandFolder(path);
        if (files.length === 0) {
          ElMessage.info(t("collect.msg.folderEmpty", { name: baseName(path) }));
        }
        additions.push(...files);
      } else {
        additions.push({ path, name: stat.name || baseName(path) });
      }
    } catch (error) {
      ElMessage.warning(t("tool.msg.pathReadFailed", { path, detail: errorText(error) }));
    }
  }
  const added = addItems(additions);
  if (additions.length > 0 && added === 0) {
    ElMessage.info(t("collect.msg.alreadyListed"));
  }
  return { added, accepted: additions.length };
}

async function pickPaths(mode: "file" | "folder") {
  if (adding.value || applying.value) return;
  adding.value = true;
  try {
    const bridge = window.renamehubDesktop;
    let picked: string[] | null = null;
    if (mode === "file" && bridge?.pickFiles) {
      picked = (await bridge.pickFiles()) ?? [];
    } else if (mode === "folder" && bridge?.pickFolders) {
      picked = (await bridge.pickFolders()) ?? [];
    } else {
      picked = await pickNativePaths(mode, true);
    }
    if (picked === null) {
      ElMessage.warning(t("tool.msg.pickerUnavailable"));
      return;
    }
    if (picked.length === 0) return;
    await addPaths(picked, mode === "folder" ? "folder" : "file");
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    adding.value = false;
  }
}

async function addPathInput() {
  if (adding.value || applying.value) return;
  const raw = pathInput.value
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean);
  if (raw.length === 0) {
    ElMessage.warning(t("tool.msg.enterPath"));
    return;
  }
  adding.value = true;
  try {
    const outcome = await addPaths(raw, "auto");
    if (outcome.added > 0 || outcome.accepted > 0) {
      pathInput.value = "";
    }
  } finally {
    adding.value = false;
  }
}

function onPathEnter(event: KeyboardEvent) {
  if (event.isComposing) return;
  event.preventDefault();
  void addPathInput();
}

async function pickOutputDir() {
  if (pickingDir.value || applying.value) return;
  pickingDir.value = true;
  try {
    const bridge = window.renamehubDesktop;
    let picked: string[] | null = null;
    if (bridge?.pickFolders) {
      picked = (await bridge.pickFolders()) ?? [];
    } else {
      picked = await pickNativePaths("folder", false);
    }
    if (picked === null) {
      ElMessage.warning(t("tool.msg.outputPickerUnavailable"));
      return;
    }
    const dir = picked[0];
    if (dir) {
      outputDir.value = dir;
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    pickingDir.value = false;
  }
}

/* ------------------------------ drag drop ----------------------------- */

function onDragOver(event: DragEvent) {
  event.preventDefault();
  dragging.value = true;
}

function onDragLeave() {
  dragging.value = false;
}

async function onDrop(event: DragEvent) {
  event.preventDefault();
  dragging.value = false;
  if (adding.value || applying.value) return;
  const files = Array.from(event.dataTransfer?.files ?? []);
  if (files.length === 0) return;
  const paths = files.map((file) => getDesktopPath(file)).filter(Boolean);
  if (paths.length === 0) {
    ElMessage.warning(t("tool.msg.dragUnavailable"));
    return;
  }
  adding.value = true;
  try {
    await addPaths(paths, "auto");
  } finally {
    adding.value = false;
  }
}

/* ------------------------------- preview ------------------------------ */

function collectPayload(): CollectRequest {
  const body: CollectRequest = {
    paths: items.value.map((item) => item.path),
    rules: [],
    group_regex: groupRegex.value.trim(),
    group_from_path: groupFromPath.value,
    group_case_insensitive: groupCaseInsensitive.value,
    group_fallback: groupFallback.value,
    time_basis: timeBasis.value,
    output: { mode: saveMode.value, dir: outputDir.value.trim() },
  };
  if (conflictPolicy.value !== "fail") {
    body.conflict = { policy: conflictPolicy.value };
  }
  return body;
}

function schedulePreview(delay = 300) {
  window.clearTimeout(previewTimer);
  previewTimer = window.setTimeout(() => {
    void runPreview();
  }, delay);
}

async function runPreview(): Promise<CollectResult | null> {
  const seq = ++previewSeq;
  if (items.value.length === 0) {
    preview.loading = false;
    preview.error = "";
    preview.result = null;
    return null;
  }
  if (!outputDir.value.trim()) {
    preview.loading = false;
    preview.error = t("collect.err.needOutput");
    preview.result = null;
    return null;
  }
  preview.loading = true;
  preview.error = "";
  try {
    const result = await collectPreview(collectPayload());
    if (seq !== previewSeq) return null;
    preview.result = result;
    return result;
  } catch (error) {
    if (seq !== previewSeq) return null;
    preview.result = null;
    preview.error = collectError(error);
    return null;
  } finally {
    if (seq === previewSeq) preview.loading = false;
  }
}

function refreshPreview() {
  window.clearTimeout(previewTimer);
  void runPreview();
}

/* -------------------------------- apply ------------------------------- */

function handleApplyError(error: unknown) {
  if (error instanceof ApiError) {
    if (error.code === "collect_blocked") {
      const data = error.data as CollectResult | undefined;
      if (data && Array.isArray(data.items)) {
        preview.result = data;
        preview.error = "";
      }
      ElMessage.warning(t("collect.msg.blockedConflict"));
      return;
    }
    if (error.code === "no_items") {
      ElMessage.warning(t("collect.msg.noLatest"));
      return;
    }
    if (error.code === "plan_blocked") {
      ElMessage.warning(t("tool.msg.previewChanged"));
      schedulePreview(0);
      return;
    }
  }
  ElMessage.error(collectError(error));
}

async function executeCollect() {
  if (applying.value || adding.value) return;
  if (items.value.length === 0) {
    ElMessage.warning(t("collect.msg.addFirst"));
    return;
  }
  if (!outputDir.value.trim()) {
    ElMessage.warning(t("tool.msg.outputRequired"));
    return;
  }
  window.clearTimeout(previewTimer);
  const result = await runPreview();
  if (!result) {
    if (preview.error) {
      ElMessage.warning(preview.error);
    } else if (preview.loading) {
      ElMessage.info(t("tool.msg.previewUpdating"));
    }
    return;
  }
  const summary = result.summary;
  if (summary.conflict > 0 || summary.error > 0) {
    ElMessage.warning(t("collect.msg.summaryConflict", { conflict: summary.conflict, error: summary.error }));
    return;
  }
  if (summary.ready === 0) {
    ElMessage.info(t("collect.msg.nothingReady"));
    return;
  }
  const modeLower = saveMode.value === "move" ? t("tool.mode.moveLower") : t("tool.mode.copyLower");
  const dir = outputDir.value.trim();
  const message = t("collect.confirm.message", {
    groups: summary.groups,
    ready: summary.ready,
    mode: modeLower,
    dir,
    keep: saveMode.value === "move" ? t("collect.confirm.keepMove") : t("collect.confirm.keepCopy"),
  });
  try {
    await ElMessageBox.confirm(message, t("collect.confirm.title"), {
      confirmButtonText: t("collect.confirm.ok", { mode: modeLower }),
      cancelButtonText: t("tool.confirm.cancel"),
      type: "warning",
      distinguishCancelAndClose: true,
    });
  } catch {
    return;
  }
  applying.value = true;
  try {
    const applied = await collectApply(collectPayload());
    const job = applied.job;
    preview.result = applied;
    preview.error = "";
    if (!job) {
      ElMessage.warning(t("collect.msg.jobSubmittedNoRecord"));
      return;
    }
    lastJob.value = job;
    if (job.state === "succeeded") {
      const unchanged = job.summary.unchanged
        ? t("tool.result.unchanged", { n: job.summary.unchanged })
        : "";
      resultText.value =
        saveMode.value === "move"
          ? t("collect.result.successMove", { done: job.summary.done ?? 0, unchanged })
          : t("collect.result.successCopy", { done: job.summary.done ?? 0, unchanged });
      ElMessage.success(resultText.value);
      items.value = [];
      pathInput.value = "";
      scanTruncated.value = 0;
      window.clearTimeout(previewTimer);
      previewSeq += 1;
      preview.loading = false;
      preview.result = null;
      preview.error = "";
    } else if (job.state === "partial") {
      resultText.value = t("tool.result.partial", { done: job.summary.done ?? 0, failed: job.summary.failed ?? 0 });
      ElMessage.warning(resultText.value);
      schedulePreview(0);
    } else {
      resultText.value = t("tool.result.state", {
        state: stateLabel(job.state),
        done: job.summary.done ?? 0,
        failed: job.summary.failed ?? 0,
      });
      ElMessage.error(resultText.value);
      schedulePreview(0);
    }
  } catch (error) {
    handleApplyError(error);
  } finally {
    applying.value = false;
  }
}

async function undoLast() {
  if (!lastJob.value || undoing.value) return;
  const undoMode = lastJob.value.output_mode || "copy";
  const undoMessage = undoMode === "copy" ? t("collect.undo.confirmCopy") : t("collect.undo.confirmMove");
  try {
    await ElMessageBox.confirm(undoMessage, t("tool.undo.title"), {
      confirmButtonText: t("wb.action.undo"),
      cancelButtonText: t("tool.undo.cancel"),
      type: "warning",
    });
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(lastJob.value.id);
    lastJob.value = job;
    if (job.state === "undo_partial") {
      resultText.value = t("tool.undo.partial");
      ElMessage.warning(resultText.value);
    } else {
      resultText.value = undoMode === "copy" ? t("collect.undo.copyDone") : t("collect.undo.moveDone");
      ElMessage.success(resultText.value);
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

function goJob() {
  if (!lastJob.value) return;
  void router.push({ name: "jobs", query: { job: lastJob.value.id } });
}

function resetSettings() {
  groupRegex.value = "";
  groupFromPath.value = false;
  groupCaseInsensitive.value = false;
  groupFallback.value = "parent";
  timeBasis.value = "modified";
  saveMode.value = "copy";
  outputDir.value = "";
  conflictPolicy.value = "fail";
  ElMessage.success(t("collect.msg.reset"));
}

/* ------------------------------- watchers ----------------------------- */

watch(
  [
    items,
    groupRegex,
    groupFromPath,
    groupCaseInsensitive,
    groupFallback,
    timeBasis,
    saveMode,
    outputDir,
    conflictPolicy,
  ],
  () => schedulePreview(),
  { deep: true },
);

onBeforeUnmount(() => {
  window.clearTimeout(previewTimer);
  previewSeq += 1;
});
</script>

<template>
  <div class="tool-page collect-page">
    <div class="tool-body">
      <section class="tool-center">
        <div class="center-head">
          <div class="center-title">
            <h1>{{ t("collect.title") }} <span class="count">{{ items.length }}</span></h1>
            <span class="center-sub">{{ t("collect.subtitle") }}</span>
          </div>
          <div class="center-actions">
            <el-tooltip :content="t('wb.action.clear')" placement="bottom">
              <el-button
                :icon="Delete"
                :disabled="items.length === 0 || applying"
                :aria-label="t('wb.action.clear')"
                @click="clearItems"
              />
            </el-tooltip>
            <el-tooltip :content="t('collect.tip.pickFile')" placement="bottom">
              <el-button :icon="Plus" :loading="adding" :disabled="applying" @click="pickPaths('file')">
                {{ t("wb.action.addFile") }}
              </el-button>
            </el-tooltip>
            <el-tooltip :content="t('collect.tip.addFolder')" placement="bottom">
              <el-button :icon="FolderAdd" :loading="adding" :disabled="applying" @click="pickPaths('folder')">
                {{ t("wb.action.addFolder") }}
              </el-button>
            </el-tooltip>
            <el-button
              type="primary"
              :icon="VideoPlay"
              :loading="applying"
              :disabled="primaryDisabled"
              @click="executeCollect"
            >
              {{ primaryLabel }}
            </el-button>
          </div>
        </div>

        <div class="path-bar">
          <div class="path-input" @keydown.enter.exact="onPathEnter">
            <el-input
              v-model="pathInput"
              type="textarea"
              :autosize="{ minRows: 1, maxRows: 3 }"
              resize="none"
              :placeholder="t('tool.placeholder.path')"
              :disabled="adding || applying"
            />
          </div>
          <el-button
            :icon="Plus"
            :loading="adding"
            :disabled="applying || !pathInput.trim()"
            @click="addPathInput"
          >
            {{ t("tool.action.addPath") }}
          </el-button>
        </div>

        <div v-if="resultText" class="result-banner">
          <el-icon><CircleCheck /></el-icon>
          <span>{{ resultText }}</span>
          <el-button
            v-if="lastJob && lastJob.can_undo"
            size="small"
            :icon="RefreshLeft"
            :loading="undoing"
            @click="undoLast"
          >
            {{ t("wb.action.undo") }}
          </el-button>
          <el-button v-if="lastJob" size="small" text @click="goJob">{{ t("wb.action.jobDetail") }}</el-button>
          <button type="button" class="banner-close" :aria-label="t('wb.action.closeBanner')" @click="resultText = ''">×</button>
        </div>

        <div v-if="scanTruncated > 0" class="warn-banner">
          <el-icon><Warning /></el-icon>
          <span>{{ t("collect.warn.truncated", { n: scanTruncated }) }}</span>
        </div>

        <div v-if="items.length > 0" class="live-bar" :class="{ 'is-loading': preview.loading }">
          <div class="preview-summary">
            <span class="summary-pill is-info">{{ t("tool.summary.totalFiles", { n: items.length }) }}</span>
            <template v-if="preview.result">
              <span class="summary-pill is-muted">{{ t("collect.summary.groups", { n: preview.result.summary.groups }) }}</span>
              <span class="summary-pill is-info">{{ t("collect.summary.selected", { n: preview.result.summary.selected }) }}</span>
              <span class="summary-pill is-ready">{{ t("collect.summary.ready", { n: preview.result.summary.ready }) }}</span>
              <span class="summary-pill is-muted">{{ t("tool.summary.skipped", { n: preview.result.summary.skipped }) }}</span>
              <span
                class="summary-pill"
                :class="preview.result.summary.conflict > 0 ? 'is-conflict' : 'is-muted'"
              >
                {{ t("tool.summary.conflict", { n: preview.result.summary.conflict }) }}
              </span>
              <span
                class="summary-pill"
                :class="preview.result.summary.error > 0 ? 'is-error' : 'is-muted'"
              >
                {{ t("tool.summary.error", { n: preview.result.summary.error }) }}
              </span>
              <span v-if="preview.result.summary.tied_groups > 0" class="summary-pill is-conflict">
                {{ t("collect.summary.tied", { n: preview.result.summary.tied_groups }) }}
              </span>
              <span v-if="preview.result.summary.replace > 0" class="summary-pill is-conflict">
                {{ t("collect.summary.replace", { n: preview.result.summary.replace }) }}
              </span>
            </template>
            <span v-if="preview.loading" class="live-loading">
              <el-icon class="is-loading"><Loading /></el-icon>{{ t("tool.live.calculating") }}
            </span>
            <button type="button" class="link-btn" :disabled="preview.loading" @click="refreshPreview">
              {{ t("tool.action.refreshPreview") }}
            </button>
          </div>
          <div v-if="preview.result" class="live-hint">
            {{ t("collect.hint.groupRegex", { value: groupRegex.trim() || t("collect.hint.regexEmpty") }) }} ·
            {{ t("collect.hint.groupFrom", { value: groupFromPath ? t("collect.hint.groupFromPath") : t("collect.hint.groupFromName") }) }} ·
            {{ t("collect.hint.timeBasis", { value: timeBasis === "created" ? t("wb.time.created") : t("wb.time.modified") }) }} ·
            {{ t("tool.hint.mode", { mode: saveMode === "copy" ? t("tool.mode.copyLower") : t("tool.mode.moveLower"), dir: outputDir.trim() || "—" }) }}
          </div>
          <div v-if="preview.error" class="live-error">
            <el-icon><Warning /></el-icon>
            <span>{{ preview.error }}</span>
          </div>
        </div>

        <template v-if="items.length === 0">
          <div
            class="empty-zone"
            :class="{ 'is-dragging': dragging }"
            @dragover="onDragOver"
            @dragleave="onDragLeave"
            @drop="onDrop"
          >
            <span class="empty-art"><el-icon><Collection /></el-icon></span>
            <strong>{{ t("collect.empty.title") }}</strong>
            <p>{{ t("collect.empty.body") }}</p>
            <div class="empty-actions">
              <el-button type="primary" plain :icon="Plus" :loading="adding" @click="pickPaths('file')">
                {{ t("wb.action.addFile") }}
              </el-button>
              <el-button type="primary" plain :icon="FolderAdd" :loading="adding" @click="pickPaths('folder')">
                {{ t("wb.action.addFolder") }}
              </el-button>
            </div>
          </div>
        </template>

        <template v-else>
          <div
            class="batch-table"
            :class="{ 'is-dragging': dragging }"
            @dragover="onDragOver"
            @dragleave="onDragLeave"
            @drop="onDrop"
          >
            <div class="batch-row is-head collect-row">
              <span class="col-group">{{ t("collect.col.groupLatest") }}</span>
              <span class="col-old">{{ t("collect.col.old") }}</span>
              <span class="col-time">{{ timeColumnLabel }}</span>
              <span class="col-status">{{ t("tool.col.statusReason") }}</span>
              <span class="col-target">{{ t("tool.col.target") }}</span>
              <span class="col-action">{{ t("tool.col.action") }}</span>
            </div>
            <div v-for="row in rows" :key="row.path" class="batch-row collect-row" :class="rowClass(row)">
              <span class="col-group" :data-label="t('collect.col.group')">
                <template v-if="row.result">
                  <span class="group-name" :title="row.result.group || ''">{{ row.result.group || "—" }}</span>
                  <span
                    class="latest-tag"
                    :class="row.result.is_latest ? 'is-latest' : 'is-old'"
                    :title="row.result.tie_break ? t('collect.tag.tieTitle') : ''"
                  >
                    {{ row.result.is_latest ? (row.result.tie_break ? t("collect.tag.latestTie") : t("collect.tag.latest")) : t("collect.status.notLatest") }}
                  </span>
                </template>
                <template v-else>
                  <span class="group-name">—</span>
                  <span class="latest-tag is-pending">{{ t("tool.pending.preview") }}</span>
                </template>
              </span>
              <span class="col-old" :data-label="t('collect.col.old')" :title="row.path">
                <el-icon class="row-icon"><Document /></el-icon>
                <span class="old-copy">
                  <span class="name-text" :title="row.name">{{ row.name }}</span>
                  <span class="name-sub" :title="row.path">{{ row.path }}</span>
                </span>
              </span>
              <span
                class="col-time"
                :data-label="timeColumnLabel"
                :class="{ 'is-empty': !row.result?.time_iso }"
                :title="row.result ? timeTitle(row.result) : ''"
              >
                <template v-if="row.result">
                  <span class="time-text">{{ formatTime(row.result.time_iso) }}</span>
                  <span v-if="row.result.time_fallback" class="time-note">{{ t("tool.tag.fallback") }}</span>
                </template>
                <span v-else>—</span>
              </span>
              <span class="col-status" :data-label="t('tool.col.status')">
                <template v-if="row.result">
                  <span class="status-tag" :class="collectStatusClass(row.result)">
                    {{ collectStatusLabel(row.result) }}
                  </span>
                  <span class="status-reason" :title="collectReason(row.result)">{{ collectReason(row.result) }}</span>
                </template>
                <template v-else>
                  <span class="status-tag" :class="pendingStatusClass()">
                    {{ pendingStatusLabel() }}
                  </span>
                  <span class="status-reason">{{ pendingStatusReason() }}</span>
                </template>
              </span>
              <span
                class="col-target"
                :data-label="t('tool.col.target')"
                :class="{ 'is-empty': !row.result?.target }"
                :title="row.result?.target || ''"
              >
                <template v-if="row.result?.target">
                  <span class="target-name" :title="row.result.target">
                    {{ row.result.new_name || baseName(row.result.target) }}
                  </span>
                  <span class="target-path" :title="row.result.target">{{ row.result.target }}</span>
                </template>
                <template v-else>—</template>
              </span>
              <span class="col-action">
                <el-tooltip :content="t('tool.action.remove')" placement="top">
                  <button
                    type="button"
                    class="row-remove"
                    :aria-label="t('tool.action.remove')"
                    @click="removeItem(row.path)"
                  >
                    <el-icon><Delete /></el-icon>
                  </button>
                </el-tooltip>
              </span>
            </div>
          </div>
        </template>
      </section>

      <aside class="tool-panel">
        <div class="panel-head">
          <div class="panel-title">
            <el-icon><Collection /></el-icon>
            <span>{{ t("collect.settings") }}</span>
          </div>
          <el-tooltip :content="t('collect.reset')" placement="bottom">
            <button type="button" class="panel-reset" :aria-label="t('collect.reset')" @click="resetSettings">
              <el-icon><Refresh /></el-icon>
            </button>
          </el-tooltip>
        </div>

        <div class="panel-scroll">
          <div class="panel-section">
            <div class="p-field">
              <label class="p-label" for="collectRegex">{{ t("collect.field.groupRegex") }}</label>
              <el-input
                id="collectRegex"
                v-model="groupRegex"
                class="mono-input"
                :placeholder="t('collect.placeholder.groupRegex')"
                clearable
              />
              <p class="p-hint">
                {{ t("collect.hint.groupRegexLead") }}
                <code>(.*?)[-_ ]?v\d+</code> {{ t("collect.hint.groupRegexTail") }}
              </p>
            </div>

            <div class="p-grid-2">
              <div class="p-field">
                <label class="p-label" for="collectGroupFrom">{{ t("collect.field.groupFrom") }}</label>
                <el-select id="collectGroupFrom" v-model="groupFromPath" class="full-select">
                  <el-option :label="t('collect.opt.fileName')" :value="false" />
                  <el-option :label="t('collect.opt.fullPath')" :value="true" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="collectFallback">{{ t("collect.field.groupFallback") }}</label>
                <el-select id="collectFallback" v-model="groupFallback" class="full-select">
                  <el-option :label="t('collect.opt.parentFolder')" value="parent" />
                  <el-option :label="t('collect.opt.fileName')" value="file" />
                </el-select>
              </div>
            </div>

            <div class="p-field">
              <label class="p-label" for="collectTimeBasis">{{ t("collect.field.timeBasis") }}</label>
              <el-select id="collectTimeBasis" v-model="timeBasis" class="full-select">
                <el-option :label="t('collect.opt.modified')" value="modified" />
                <el-option :label="t('collect.opt.created')" value="created" />
              </el-select>
              <p class="p-hint">{{ t("collect.hint.timeBasisHelp") }}</p>
            </div>

            <label class="p-check">
              <el-checkbox v-model="groupCaseInsensitive" />
              <span>{{ t("collect.check.caseInsensitive") }}</span>
            </label>

            <p class="p-hint">{{ t("collect.hint.regexAndSource") }}</p>
          </div>
        </div>

        <div class="panel-footer">
          <div class="save-mode-row">
            <label class="p-label" for="collectSaveMode">{{ t("wb.save.mode") }}</label>
            <el-select id="collectSaveMode" v-model="saveMode" class="save-mode-select">
              <el-option :label="t('collect.opt.copyToOutput')" value="copy" />
              <el-option :label="t('collect.opt.moveToOutput')" value="move" />
            </el-select>
          </div>
          <div class="p-field">
            <label class="p-label" for="collectOutputDir">{{ t("tool.field.outputDir") }}</label>
            <div class="save-dir-row">
              <el-input
                id="collectOutputDir"
                v-model="outputDir"
                :placeholder="t('tool.placeholder.outputDir')"
                clearable
              />
              <el-button :icon="FolderOpened" :loading="pickingDir" :disabled="applying" @click="pickOutputDir">
                {{ t("wb.save.select") }}
              </el-button>
            </div>
          </div>
          <div class="save-mode-row">
            <label class="p-label" for="collectConflict">{{ t("tool.field.conflict") }}</label>
            <el-select id="collectConflict" v-model="conflictPolicy" class="save-mode-select">
              <el-option :label="t('wb.save.conflictFail')" value="fail" />
              <el-option :label="t('wb.save.conflictSkip')" value="skip" />
              <el-option :label="t('wb.save.conflictSuffix')" value="suffix" />
              <el-option :label="t('wb.save.conflictReplace')" value="replace" />
            </el-select>
          </div>
          <p v-if="conflictPolicy === 'replace'" class="p-hint is-warning">
            <el-icon><Warning /></el-icon>
            {{ t("tool.warn.backup") }}
          </p>
          <p class="p-hint">{{ footerHint }}</p>
        </div>
      </aside>
    </div>
  </div>
</template>

<style scoped>
.tool-page {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  padding: 14px 16px 16px;
  overflow: hidden;
}

.tool-body {
  display: flex;
  flex: 1;
  gap: 14px;
  min-height: 0;
}

.tool-center {
  display: flex;
  flex: 1;
  flex-direction: column;
  min-width: 0;
  min-height: 0;
  padding: 14px 16px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.center-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 8px 12px;
  padding-bottom: 12px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.center-title {
  display: flex;
  flex: 1 1 auto;
  align-items: baseline;
  gap: 10px;
  min-width: 0;
}

.center-title h1 {
  margin: 0;
  color: var(--rh-ink);
  font-size: 17px;
  font-weight: 600;
  white-space: nowrap;
}

.center-title .count {
  margin-left: 2px;
  color: var(--rh-muted);
  font-size: 14px;
  font-weight: 500;
  font-variant-numeric: tabular-nums;
}

.center-sub {
  min-width: 0;
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.center-actions {
  display: flex;
  flex-shrink: 0;
  flex-wrap: wrap;
  align-items: center;
  justify-content: flex-end;
  gap: 6px;
}

.center-actions :deep(.el-button + .el-button) {
  margin-left: 0;
}

.path-bar {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding-top: 8px;
}

.path-input {
  flex: 1;
  min-width: 0;
}

.path-input :deep(.el-textarea__inner) {
  padding: 5px 10px;
  font-size: 12px;
  line-height: 1.5;
}

.path-bar :deep(.el-button) {
  flex-shrink: 0;
  margin-left: 0;
}

.result-banner {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 8px;
  padding: 8px 12px;
  margin-top: 10px;
  color: var(--rh-success-ink);
  font-size: 12.5px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 6px;
}

.result-banner > span {
  flex: 1 1 140px;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.result-banner :deep(.el-button + .el-button) {
  margin-left: 0;
}

.banner-close {
  width: 22px;
  height: 22px;
  padding: 0;
  color: inherit;
  font-size: 15px;
  line-height: 1;
  background: transparent;
  border: 0;
  border-radius: 4px;
  cursor: pointer;
  opacity: 0.7;
}

.banner-close:hover {
  background: rgba(0, 0, 0, 0.06);
  opacity: 1;
}

.warn-banner {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding: 8px 12px;
  margin-top: 10px;
  color: var(--rh-warning-ink);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-warning-soft);
  border: 1px solid var(--rh-warning-border);
  border-radius: 6px;
}

.warn-banner .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
}

.live-bar {
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 10px 12px;
  margin-top: 10px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.live-bar.is-loading {
  border-color: var(--rh-accent-border);
}

.preview-summary {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 6px;
}

.summary-pill {
  display: inline-flex;
  align-items: center;
  height: 24px;
  padding: 0 9px;
  font-size: 11.5px;
  font-weight: 550;
  white-space: nowrap;
  border-radius: 4px;
}

.summary-pill.is-ready {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
}

.summary-pill.is-muted {
  color: var(--rh-muted);
  background: var(--rh-surface-3);
}

.summary-pill.is-info {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
}

.summary-pill.is-conflict {
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
}

.summary-pill.is-error {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.live-loading {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.link-btn {
  margin-left: auto;
  padding: 0;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.link-btn:hover {
  text-decoration: underline;
}

.link-btn:disabled {
  color: var(--rh-faint);
  cursor: default;
  text-decoration: none;
}

.live-hint {
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.5;
  overflow-wrap: anywhere;
}

.empty-zone {
  display: flex;
  flex: 1;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 8px;
  margin-top: 12px;
  padding: 40px 20px;
  color: var(--rh-muted);
  text-align: center;
  background: var(--rh-surface-2);
  border: 1px dashed var(--rh-border-strong);
  border-radius: 8px;
  transition: border-color 0.15s ease, background-color 0.15s ease;
}

.empty-zone.is-dragging,
.batch-table.is-dragging {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent);
}

.empty-art {
  display: grid;
  place-items: center;
  width: 52px;
  height: 52px;
  color: var(--rh-faint);
  font-size: 26px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 14px;
}

.empty-zone strong {
  color: var(--rh-ink-2);
  font-size: 13.5px;
  font-weight: 550;
}

.empty-zone p {
  max-width: 460px;
  margin: 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.empty-actions {
  display: flex;
  flex-wrap: wrap;
  justify-content: center;
  gap: 8px;
  margin-top: 6px;
}

.empty-actions :deep(.el-button + .el-button) {
  margin-left: 0;
}

.live-error {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding: 7px 10px;
  color: var(--rh-danger-ink);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 5px;
  overflow-wrap: anywhere;
}

.live-error .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
}

.batch-table {
  flex: 1;
  min-height: 0;
  margin-top: 12px;
  overflow-x: auto;
  overflow-y: auto;
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.batch-row {
  display: grid;
  align-items: center;
  gap: 8px;
  padding: 8px 10px;
  font-size: 12.5px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.collect-row {
  grid-template-columns:
    minmax(84px, 0.95fr) minmax(116px, 1.35fr) 104px
    minmax(100px, 1.05fr) minmax(110px, 1.25fr) 30px;
  min-width: 604px;
}

.batch-row.is-head {
  position: sticky;
  top: 0;
  z-index: 1;
  color: var(--rh-muted);
  font-size: 11.5px;
  font-weight: 500;
  background: var(--rh-surface-2);
}

.batch-row:last-child {
  border-bottom: 0;
}

.batch-row:not(.is-head):hover {
  background: var(--rh-row-hover);
}

.batch-row.is-head .col-target {
  color: var(--rh-muted);
  font-size: 11.5px;
}

.batch-row.row-error {
  background: var(--rh-danger-soft);
}

.batch-row.row-conflict {
  background: var(--rh-warning-soft);
}

.batch-row.row-skipped {
  background: var(--rh-surface-2);
}

.batch-row.row-skipped .name-text {
  color: var(--rh-faint);
  font-weight: 400;
}

.batch-row.row-skipped:hover,
.batch-row.row-error:hover,
.batch-row.row-conflict:hover {
  background: var(--rh-row-hover);
}

.col-group {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 5px;
  min-width: 0;
}

.group-name {
  min-width: 0;
  overflow: hidden;
  color: var(--rh-ink);
  font-size: 12px;
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.latest-tag {
  display: inline-flex;
  align-items: center;
  flex-shrink: 0;
  height: 19px;
  padding: 0 6px;
  font-size: 10px;
  font-weight: 550;
  white-space: nowrap;
  border-radius: 999px;
}

.latest-tag.is-latest {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
}

.latest-tag.is-old {
  color: var(--rh-muted);
  background: var(--rh-surface-3);
  border: 1px solid var(--rh-border-soft);
}

.latest-tag.is-pending {
  color: var(--rh-faint);
  background: var(--rh-surface-3);
}

.col-old {
  display: flex;
  align-items: center;
  gap: 7px;
  min-width: 0;
}

.row-icon {
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 15px;
}

.old-copy {
  display: flex;
  flex: 1;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.name-text {
  overflow: hidden;
  color: var(--rh-ink);
  font-weight: 500;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.name-sub {
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 10.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-time {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 4px;
  min-width: 0;
  color: var(--rh-muted);
  font-size: 11px;
  font-variant-numeric: tabular-nums;
}

.col-time.is-empty {
  color: var(--rh-faint);
}

.time-text {
  white-space: nowrap;
}

.time-note {
  padding: 0 4px;
  color: var(--rh-warning-ink);
  font-size: 9.5px;
  line-height: 15px;
  background: var(--rh-warning-soft);
  border-radius: 3px;
}

.col-status {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 2px;
  min-width: 0;
}

.status-tag {
  display: inline-flex;
  align-items: center;
  height: 20px;
  padding: 0 7px;
  font-size: 11px;
  font-weight: 550;
  white-space: nowrap;
  border-radius: 4px;
}

.status-tag.is-success {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
}

.status-tag.is-warning {
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
}

.status-tag.is-danger {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.status-tag.is-muted {
  color: var(--rh-muted);
  background: var(--rh-surface-3);
}

.status-reason {
  max-width: 100%;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 10.5px;
  line-height: 1.35;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-target {
  min-width: 0;
}

.col-target .target-name {
  display: block;
  overflow: hidden;
  color: var(--rh-accent-strong);
  font-size: 12px;
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-target .target-path {
  display: block;
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 10.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-target.is-empty {
  color: var(--rh-faint);
  font-size: 11px;
}

.col-action {
  text-align: right;
}

.row-remove {
  display: inline-grid;
  place-items: center;
  width: 26px;
  height: 26px;
  padding: 0;
  color: var(--rh-muted);
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.row-remove:hover {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

/* Panel */
.tool-panel {
  display: flex;
  flex-direction: column;
  width: 360px;
  flex-shrink: 0;
  min-height: 0;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.panel-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 11px 14px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.panel-title {
  display: flex;
  align-items: center;
  gap: 7px;
  color: var(--rh-ink);
  font-size: 14px;
  font-weight: 600;
}

.panel-title .el-icon {
  color: var(--rh-accent);
  font-size: 15px;
}

.panel-reset {
  display: grid;
  place-items: center;
  width: 28px;
  height: 28px;
  padding: 0;
  color: var(--rh-muted);
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.panel-reset:hover {
  color: var(--rh-ink);
  background: var(--rh-surface-3);
}

.panel-scroll {
  flex: 1;
  min-height: 0;
  padding: 12px 14px 16px;
  overflow-y: auto;
}

.panel-section {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.p-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
}

.p-hint {
  margin: 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.55;
  overflow-wrap: anywhere;
}

.p-hint code {
  padding: 1px 4px;
  color: var(--rh-code-ink);
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 10.5px;
  background: var(--rh-code-bg);
  border-radius: 3px;
}

.p-hint.is-warning {
  display: flex;
  align-items: flex-start;
  gap: 5px;
  color: var(--rh-warning-ink);
}

.p-hint.is-warning .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
}

.mono-input :deep(.el-input__inner) {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 12px;
}

.p-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  min-width: 0;
}

.p-grid-2 {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
}

.full-select {
  width: 100%;
}

.p-check {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  color: var(--rh-ink-2);
  font-size: 12px;
  cursor: pointer;
}

.panel-footer {
  display: flex;
  flex-direction: column;
  gap: 8px;
  flex-shrink: 0;
  padding: 10px 14px 12px;
  background: var(--rh-surface-2);
  border-top: 1px solid var(--rh-border-soft);
  border-radius: 0 0 8px 8px;
}

.save-mode-row {
  display: flex;
  align-items: center;
  gap: 10px;
}

.save-mode-row .p-label {
  flex-shrink: 0;
  width: 56px;
}

.save-mode-select {
  flex: 1;
  min-width: 0;
}

.save-dir-row {
  display: flex;
  gap: 6px;
}

.save-dir-row .el-input {
  flex: 1;
  min-width: 0;
}

.save-dir-row .el-button {
  flex-shrink: 0;
  margin-left: 0;
}

@media (max-width: 1180px) {
  .tool-panel {
    width: 316px;
  }

  .center-sub {
    display: none;
  }

  .collect-row {
    grid-template-columns:
      minmax(78px, 0.85fr) minmax(108px, 1.25fr) 96px
      minmax(96px, 1fr) minmax(100px, 1.15fr) 30px;
    min-width: 568px;
  }
}

@media (max-width: 900px) {
  .tool-page {
    height: auto;
    padding: 10px;
    overflow: visible;
  }

  .tool-body {
    flex-direction: column;
  }

  .tool-panel {
    width: 100%;
  }

  .tool-center {
    min-height: 320px;
  }

  .batch-table {
    max-height: 60vh;
  }
}

@media (max-width: 640px) {
  .center-head {
    align-items: flex-start;
  }

  .center-actions {
    width: 100%;
    justify-content: flex-start;
  }

  .batch-row.is-head {
    display: none;
  }

  .collect-row {
    display: block;
    position: relative;
    min-width: 0;
    padding: 10px 36px 10px 12px;
  }

  .collect-row > * {
    display: block;
    margin-bottom: 3px;
  }

  .collect-row > [data-label]::before {
    margin-right: 4px;
    color: var(--rh-faint);
    font-size: 10.5px;
    content: attr(data-label) "：";
  }

  .col-group {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 5px;
  }

  .col-group::before {
    flex-shrink: 0;
  }

  .col-old {
    display: flex;
    align-items: flex-start;
    gap: 5px;
  }

  .col-old .row-icon {
    margin-top: 2px;
  }

  .col-time {
    display: flex;
  }

  .col-status .status-tag {
    margin-bottom: 2px;
  }

  .col-status .status-reason {
    display: block;
  }

  .name-text,
  .name-sub,
  .col-target,
  .col-target .target-name,
  .col-target .target-path,
  .status-reason,
  .live-hint {
    overflow: visible;
    text-overflow: clip;
    white-space: normal;
    overflow-wrap: anywhere;
  }

  .col-action {
    position: absolute;
    top: 7px;
    right: 6px;
  }

  .batch-table {
    overflow-x: hidden;
  }

  .p-grid-2 {
    grid-template-columns: minmax(0, 1fr);
  }

  .tool-center {
    padding: 12px;
  }
}

@media (max-width: 420px) {
  .tool-center {
    padding: 10px;
  }

  .panel-footer {
    padding: 10px 10px 12px;
  }

  .panel-scroll {
    padding: 10px 10px 14px;
  }
}
</style>
