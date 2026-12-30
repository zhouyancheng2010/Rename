<script setup lang="ts">
import { computed, onBeforeUnmount, reactive, ref, watch } from "vue";
import { useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  CircleCheck,
  Delete,
  Document,
  Filter,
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
  applyChanges,
  getDesktopPath,
  pickNativePaths,
  previewChanges,
  scanDirectory,
  statPath,
  undoJob,
  type ConflictOptions,
  type Job,
  type OutputOptions,
  type PlanItem,
  type PlanResult,
} from "../api";
import { describeCode, errorText, stateLabel } from "../utils";

const router = useRouter();

/* ------------------------------- sources ------------------------------ */

interface SourceFile {
  path: string;
  name: string;
}

interface FlattenRow {
  path: string;
  name: string;
  plan?: PlanItem;
  index: number;
}

const items = ref<SourceFile[]>([]);
const pathInput = ref("");
const adding = ref(false);
const pickingDir = ref(false);
const scanTruncated = ref(0);
const dragging = ref(false);

/* ------------------------------ parameters ---------------------------- */

const saveMode = ref<"copy" | "move">("copy");
const outputDir = ref("");
const conflictPolicy = ref<"fail" | "skip" | "suffix" | "replace">("fail");

/* ------------------------------- preview ------------------------------ */

const preview = reactive<{
  loading: boolean;
  error: string;
  result: PlanResult | null;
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

const planBySource = computed(() => {
  const map = new Map<string, PlanItem>();
  for (const item of preview.result?.items ?? []) {
    map.set(item.source.toLowerCase(), item);
  }
  return map;
});

const rows = computed<FlattenRow[]>(() =>
  items.value.map((entry, index) => ({
    path: entry.path,
    name: entry.name,
    plan: planBySource.value.get(entry.path.toLowerCase()),
    index,
  })),
);

const primaryLabel = computed(() => {
  const summary = preview.result?.summary;
  if (summary && summary.ready > 0 && summary.conflict === 0 && summary.error === 0) {
    return `展平 ${summary.ready} 个文件`;
  }
  return "执行展平";
});

const primaryDisabled = computed(() => items.value.length === 0 || applying.value || adding.value);

const actionLabel = computed(() => (saveMode.value === "move" ? "移动" : "复制"));

const footerHint = computed(() =>
  saveMode.value === "move"
    ? "把文件从原位置移动到输出目录并展平（不保留原子文件夹层级）；执行后可在任务记录中撤销。"
    : "原文件保持不变，在输出目录生成一份展平后的副本；撤销本次会删除这些副本。",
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

const PLAN_CODE_TEXT: Record<string, string> = {
  ready: "目标路径可用",
  target_suffixed: "目标已存在，已自动加序号",
  target_exists_replace: "目标已存在，执行前备份并替换",
  target_exists_skipped: "目标已存在，按冲突策略跳过",
  unchanged: "文件已在目标目录且名称相同，无需处理",
  duplicate_target: "多个文件会落到同一个目标名称",
  output_inside_source: "输出目录不能位于要移动的文件夹内部",
  target_parent_missing: "目标父目录不存在",
  output_dir_invalid: "输出目录不可用",
  not_found: "文件不存在或已被移除",
  unsupported_source: "不支持的源文件类型",
  identity_failed: "无法读取文件信息",
};

function planReason(plan: PlanItem): string {
  const mapped = PLAN_CODE_TEXT[plan.code];
  if (mapped) return mapped;
  if (!plan.code) return plan.status === "ready" ? "目标路径可用" : "—";
  return describeCode(plan.code, plan.message) || plan.message || "—";
}

function planStatusLabel(plan: PlanItem): string {
  switch (plan.status) {
    case "ready":
      if (plan.code === "target_suffixed") return "自动加序号";
      if (plan.code === "target_exists_replace") return "将替换";
      return "可展平";
    case "conflict":
      return "冲突";
    case "error":
      return "错误";
    case "unchanged":
      return "无需处理";
    case "skipped":
      return "已跳过";
    default:
      return "待预览";
  }
}

function planStatusClass(plan: PlanItem): string {
  switch (plan.status) {
    case "ready":
      return plan.code === "target_exists_replace" ? "is-warning" : "is-success";
    case "conflict":
      return "is-warning";
    case "error":
      return "is-danger";
    case "unchanged":
    case "skipped":
      return "is-muted";
    default:
      return "is-muted";
  }
}

function pendingStatusLabel(): string {
  if (!outputDir.value.trim()) return "待预览";
  if (preview.error) return "预览失败";
  if (preview.loading) return "计算中";
  return "待预览";
}

function pendingStatusClass(): string {
  return preview.error && outputDir.value.trim() ? "is-danger" : "is-muted";
}

function pendingStatusReason(): string {
  if (!outputDir.value.trim()) return "请先填写输出目录";
  if (preview.error) return "请查看上方提示后重试";
  return "等待预览结果…";
}

function rowClass(row: FlattenRow): string {
  if (row.plan) return `row-${row.plan.status}`;
  return "row-pending";
}

function previewError(error: unknown): string {
  if (error instanceof ApiError) {
    const mapping: Record<string, string> = {
      output_dir_missing: "输出目录不存在，请先创建或重新选择",
      output_dir_invalid: "输出目录无效，请填写已存在的绝对路径",
      invalid_output: "保存设置无效：移动/复制时需填写已存在的绝对路径输出目录",
      invalid_conflict: "冲突处理设置无效",
      invalid_filters: "筛选条件无效",
      no_items: "没有可处理的文件",
      plan_blocked: "预览结果存在冲突或错误，无法执行；请检查列表后重试",
      busy: "另一项文件操作正在进行，请稍后重试",
      too_many_sources: "文件数量超过上限（100000 项），请分批处理",
      output_inside_source: "输出目录不能位于要移动的文件夹内部",
    };
    if (mapping[error.code]) return mapping[error.code];
  }
  return errorText(error);
}

/* ------------------------------- adding ------------------------------- */

type AddHint = "file" | "folder" | "auto";

async function expandFolder(folder: string): Promise<SourceFile[]> {
  const result = await scanDirectory(folder, true, true, false, 5000);
  if (result.has_more) {
    scanTruncated.value += 1;
    ElMessage.warning(`文件夹「${baseName(folder)}」内容超过 5000 项，仅添加了前 5000 项`);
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
          ElMessage.info(`文件夹「${baseName(path)}」中没有可展平的文件`);
        }
        additions.push(...files);
      } catch (error) {
        ElMessage.warning(`无法扫描文件夹「${baseName(path)}」：${errorText(error)}`);
      }
      continue;
    }
    try {
      const stat = await statPath(path);
      if (!stat.exists) {
        ElMessage.warning(`路径不存在：${path}`);
        continue;
      }
      if (stat.is_directory) {
        const files = await expandFolder(path);
        if (files.length === 0) {
          ElMessage.info(`文件夹「${baseName(path)}」中没有可展平的文件`);
        }
        additions.push(...files);
      } else {
        additions.push({ path, name: stat.name || baseName(path) });
      }
    } catch (error) {
      ElMessage.warning(`无法读取路径「${path}」：${errorText(error)}`);
    }
  }
  const added = addItems(additions);
  if (additions.length > 0 && added === 0) {
    ElMessage.info("所选文件已在列表中");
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
      ElMessage.warning("系统选择框不可用，请在路径输入框中填写完整路径后点击“添加路径”");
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
    ElMessage.warning("请输入文件或文件夹的完整路径");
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
      ElMessage.warning("系统选择框不可用，请直接填写已存在的输出目录完整路径");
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
    ElMessage.warning("浏览器无法读取拖入文件的完整路径，请使用桌面端或点击“添加”按钮选择");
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

function outputOption(): OutputOptions {
  return { mode: saveMode.value, dir: outputDir.value.trim() };
}

function conflictOption(): ConflictOptions | undefined {
  return conflictPolicy.value === "fail" ? undefined : { policy: conflictPolicy.value };
}

function schedulePreview(delay = 300) {
  window.clearTimeout(previewTimer);
  previewTimer = window.setTimeout(() => {
    void runPreview();
  }, delay);
}

async function runPreview(): Promise<PlanResult | null> {
  const seq = ++previewSeq;
  if (items.value.length === 0) {
    preview.loading = false;
    preview.error = "";
    preview.result = null;
    return null;
  }
  if (!outputDir.value.trim()) {
    preview.loading = false;
    preview.error = "请先填写输出目录（移动/复制都需要已存在的目标目录）";
    preview.result = null;
    return null;
  }
  preview.loading = true;
  preview.error = "";
  try {
    const result = await previewChanges(
      items.value.map((item) => item.path),
      [],
      undefined,
      "file",
      outputOption(),
      conflictOption(),
    );
    if (seq !== previewSeq) return null;
    preview.result = result;
    return result;
  } catch (error) {
    if (seq !== previewSeq) return null;
    preview.result = null;
    preview.error = previewError(error);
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

async function executeFlatten() {
  if (applying.value || adding.value) return;
  if (items.value.length === 0) {
    ElMessage.warning("请先添加要展平的文件或文件夹");
    return;
  }
  if (!outputDir.value.trim()) {
    ElMessage.warning("请先填写输出目录（需为已存在的绝对路径）");
    return;
  }
  window.clearTimeout(previewTimer);
  const result = await runPreview();
  if (!result) {
    if (preview.error) {
      ElMessage.warning(preview.error);
    } else if (preview.loading) {
      ElMessage.info("预览正在更新，请稍候再试");
    }
    return;
  }
  const summary = result.summary;
  if (summary.conflict > 0 || summary.error > 0) {
    ElMessage.warning(`存在 ${summary.conflict} 项冲突、${summary.error} 项错误，请先调整冲突策略或移除问题文件`);
    return;
  }
  if (summary.ready === 0) {
    ElMessage.info("当前没有可展平的文件（可能已在目标目录或被跳过）");
    return;
  }
  const modeLabel = actionLabel.value;
  const dir = outputDir.value.trim();
  const message =
    `将把 ${summary.ready} 个文件${modeLabel}并展平到：${dir}。` +
    `${saveMode.value === "move" ? "原位置的文件将不再保留；" : "原文件保持不变；"}` +
    "执行后可撤销，是否继续？";
  try {
    await ElMessageBox.confirm(message, "确认展平整理", {
      confirmButtonText: `确认${modeLabel}`,
      cancelButtonText: "再检查一下",
      type: "warning",
      distinguishCancelAndClose: true,
    });
  } catch {
    return;
  }
  applying.value = true;
  try {
    const job = await applyChanges(
      items.value.map((item) => item.path),
      [],
      undefined,
      "file",
      outputOption(),
      conflictOption(),
    );
    lastJob.value = job;
    if (job.state === "succeeded") {
      resultText.value = `已展平 ${job.summary.done ?? 0} 个文件${job.summary.unchanged ? `，${job.summary.unchanged} 项无需处理` : ""}`;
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
      resultText.value = `部分完成：成功 ${job.summary.done ?? 0} 项，失败 ${job.summary.failed ?? 0} 项`;
      ElMessage.warning(resultText.value);
      schedulePreview(0);
    } else {
      resultText.value = `任务${stateLabel(job.state)}：成功 ${job.summary.done ?? 0} 项，失败 ${job.summary.failed ?? 0} 项`;
      ElMessage.error(resultText.value);
      schedulePreview(0);
    }
  } catch (error) {
    if (error instanceof ApiError && error.code === "plan_blocked") {
      const data = error.data as PlanResult | undefined;
      if (data && Array.isArray(data.items)) {
        preview.result = data;
        preview.error = "";
      }
      ElMessage.warning("预览结果已变化（出现冲突或错误），已阻止执行；请检查列表后重试");
      schedulePreview(0);
    } else {
      ElMessage.error(previewError(error));
    }
  } finally {
    applying.value = false;
  }
}

async function undoLast() {
  if (!lastJob.value || undoing.value) return;
  const undoMode = lastJob.value.output_mode || "copy";
  const undoMessage =
    undoMode === "copy"
      ? "撤销会删除本次复制到目标目录的文件，原文件保持不变。是否继续？"
      : "撤销会把本次移动的文件移回原位置并恢复原目录结构；若原位置已被占用则无法恢复。是否继续？";
  try {
    await ElMessageBox.confirm(undoMessage, "确认撤销", {
      confirmButtonText: "撤销本次",
      cancelButtonText: "取消",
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
      resultText.value = "部分项目未能撤销，请到任务记录查看详情";
      ElMessage.warning(resultText.value);
    } else {
      resultText.value =
        undoMode === "copy" ? "已删除本次展平到目标目录的文件" : "已撤销本次展平，文件已回到原位置";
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
  saveMode.value = "copy";
  outputDir.value = "";
  conflictPolicy.value = "fail";
  ElMessage.success("已重置展平设置");
}

/* ------------------------------- watchers ----------------------------- */

watch([items, saveMode, outputDir, conflictPolicy], () => schedulePreview(), { deep: true });

onBeforeUnmount(() => {
  window.clearTimeout(previewTimer);
  previewSeq += 1;
});
</script>

<template>
  <div class="tool-page flatten-page">
    <div class="tool-body">
      <section class="tool-center">
        <div class="center-head">
          <div class="center-title">
            <h1>展平整理 <span class="count">{{ items.length }}</span></h1>
            <span class="center-sub">递归扫描文件夹，把文件展平到同一输出目录</span>
          </div>
          <div class="center-actions">
            <el-tooltip content="清空列表" placement="bottom">
              <el-button
                :icon="Delete"
                :disabled="items.length === 0 || applying"
                aria-label="清空列表"
                @click="clearItems"
              />
            </el-tooltip>
            <el-tooltip content="选择文件" placement="bottom">
              <el-button :icon="Plus" :loading="adding" :disabled="applying" @click="pickPaths('file')">
                添加文件
              </el-button>
            </el-tooltip>
            <el-tooltip content="递归扫描文件夹并展开其中全部文件（上限 5000 项）" placement="bottom">
              <el-button :icon="FolderAdd" :loading="adding" :disabled="applying" @click="pickPaths('folder')">
                添加文件夹
              </el-button>
            </el-tooltip>
            <el-button
              type="primary"
              :icon="VideoPlay"
              :loading="applying"
              :disabled="primaryDisabled"
              @click="executeFlatten"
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
              placeholder="输入完整路径，按 Enter 添加；每行一个"
              :disabled="adding || applying"
            />
          </div>
          <el-button
            :icon="Plus"
            :loading="adding"
            :disabled="applying || !pathInput.trim()"
            @click="addPathInput"
          >
            添加路径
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
            撤销本次
          </el-button>
          <el-button v-if="lastJob" size="small" text @click="goJob">任务详情</el-button>
          <button type="button" class="banner-close" aria-label="关闭提示" @click="resultText = ''">×</button>
        </div>

        <div v-if="scanTruncated > 0" class="warn-banner">
          <el-icon><Warning /></el-icon>
          <span>
            有 {{ scanTruncated }} 个文件夹超过 5000 项扫描上限，仅添加了前 5000 项，展平结果可能不完整；请分批处理后重试。
          </span>
        </div>

        <div v-if="items.length > 0" class="live-bar" :class="{ 'is-loading': preview.loading }">
          <div class="preview-summary">
            <span class="summary-pill is-info">共 {{ items.length }} 个文件</span>
            <template v-if="preview.result">
              <span class="summary-pill is-ready">{{ preview.result.summary.ready }} 可展平</span>
              <span class="summary-pill is-muted">{{ preview.result.summary.unchanged }} 未变化</span>
              <span class="summary-pill is-muted">{{ preview.result.summary.skipped }} 跳过</span>
              <span
                class="summary-pill"
                :class="preview.result.summary.conflict > 0 ? 'is-conflict' : 'is-muted'"
              >
                {{ preview.result.summary.conflict }} 冲突
              </span>
              <span
                class="summary-pill"
                :class="preview.result.summary.error > 0 ? 'is-error' : 'is-muted'"
              >
                {{ preview.result.summary.error }} 错误
              </span>
            </template>
            <span v-if="preview.loading" class="live-loading">
              <el-icon class="is-loading"><Loading /></el-icon>正在计算预览…
            </span>
            <button type="button" class="link-btn" :disabled="preview.loading" @click="refreshPreview">
              刷新预览
            </button>
          </div>
          <div v-if="preview.result" class="live-hint">
            空规则：保持原文件名，仅改变所在目录 · 方式：{{ saveMode === "copy" ? "复制" : "移动" }}到
            {{ outputDir.trim() || "—" }} · 冲突策略：{{
              conflictPolicy === "fail"
                ? "默认失败（不覆盖）"
                : conflictPolicy === "skip"
                  ? "跳过已存在"
                  : conflictPolicy === "suffix"
                    ? "自动加序号"
                    : "备份后替换"
            }}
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
            <span class="empty-art"><el-icon><Filter /></el-icon></span>
            <strong>点击添加文件夹或文件</strong>
            <p>
              递归扫描文件夹中的全部文件（子文件夹上限 5000 项），把它们展平到同一个输出目录；支持移动或复制，执行前会实时预览新名称、目标路径与冲突。
            </p>
            <div class="empty-actions">
              <el-button type="primary" plain :icon="FolderAdd" :loading="adding" @click="pickPaths('folder')">
                添加文件夹
              </el-button>
              <el-button type="primary" plain :icon="Plus" :loading="adding" @click="pickPaths('file')">
                添加文件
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
            <div class="batch-row is-head flatten-row">
              <span class="col-index">#</span>
              <span class="col-old">原名称 / 原路径</span>
              <span class="col-new">新名称 / 目标路径</span>
              <span class="col-status">状态 / 原因</span>
              <span class="col-action">操作</span>
            </div>
            <div v-for="row in rows" :key="row.path" class="batch-row flatten-row" :class="rowClass(row)">
              <span class="col-index">{{ row.index + 1 }}</span>
              <span class="col-old" data-label="原名称 / 原路径" :title="row.path">
                <el-icon class="row-icon"><Document /></el-icon>
                <span class="old-copy">
                  <span class="name-text" :title="row.name">{{ row.plan?.old_name || row.name }}</span>
                  <span class="name-sub" :title="row.path">{{ row.path }}</span>
                </span>
              </span>
              <span class="col-new" data-label="新名称 / 目标路径">
                <template v-if="row.plan">
                  <span
                    class="new-text"
                    :class="{
                      'is-muted': row.plan.status !== 'ready',
                      'is-warning': row.plan.status === 'conflict',
                      'is-danger': row.plan.status === 'error',
                    }"
                    :title="row.plan.new_name || row.name"
                  >
                    {{ row.plan.new_name || row.name }}
                  </span>
                  <span class="name-sub target-sub" :title="row.plan.target || ''">
                    {{ row.plan.target || "—" }}
                  </span>
                </template>
                <template v-else>
                  <span class="new-text is-muted">—</span>
                  <span class="name-sub target-sub">{{ pendingStatusReason() }}</span>
                </template>
              </span>
              <span class="col-status" data-label="状态">
                <template v-if="row.plan">
                  <span class="status-tag" :class="planStatusClass(row.plan)">{{ planStatusLabel(row.plan) }}</span>
                  <span class="status-reason" :title="planReason(row.plan)">{{ planReason(row.plan) }}</span>
                </template>
                <template v-else>
                  <span class="status-tag" :class="pendingStatusClass()">
                    {{ pendingStatusLabel() }}
                  </span>
                  <span class="status-reason">{{ pendingStatusReason() }}</span>
                </template>
              </span>
              <span class="col-action">
                <el-tooltip content="从列表移除" placement="top">
                  <button
                    type="button"
                    class="row-remove"
                    aria-label="从列表移除"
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
            <el-icon><Filter /></el-icon>
            <span>展平设置</span>
          </div>
          <el-tooltip content="重置展平设置" placement="bottom">
            <button type="button" class="panel-reset" aria-label="重置展平设置" @click="resetSettings">
              <el-icon><Refresh /></el-icon>
            </button>
          </el-tooltip>
        </div>

        <div class="panel-scroll">
          <div class="panel-section">
            <p class="p-hint">
              展平会递归展开所选文件夹中的全部文件（仅为文件，不含空文件夹本身），并保持原文件名直接放入输出目录；同一子文件夹内外的同名文件会落到同一目标名，由冲突策略处理。
            </p>
            <div class="p-field">
              <label class="p-label" for="flattenOutputDir">输出目录</label>
              <div class="save-dir-row">
                <el-input
                  id="flattenOutputDir"
                  v-model="outputDir"
                  placeholder="选择或填写已存在的目标目录"
                  clearable
                />
                <el-button :icon="FolderOpened" :loading="pickingDir" :disabled="applying" @click="pickOutputDir">
                  选择
                </el-button>
              </div>
              <p class="p-hint">需填写已存在的绝对路径；所有文件都会直接放到这一层目录下。</p>
            </div>
            <div class="p-field">
              <label class="p-label" for="flattenSaveMode">保存方式</label>
              <el-select id="flattenSaveMode" v-model="saveMode" class="full-select">
                <el-option label="复制到输出目录（原文件保留）" value="copy" />
                <el-option label="移动到输出目录（原位置移除）" value="move" />
              </el-select>
            </div>
            <div class="p-field">
              <label class="p-label" for="flattenConflict">冲突策略</label>
              <el-select id="flattenConflict" v-model="conflictPolicy" class="full-select">
                <el-option label="默认失败（不覆盖）" value="fail" />
                <el-option label="跳过已存在" value="skip" />
                <el-option label="自动加序号" value="suffix" />
                <el-option label="备份后替换" value="replace" />
              </el-select>
              <p v-if="conflictPolicy === 'replace'" class="p-hint is-warning">
                <el-icon><Warning /></el-icon>
                目标已存在时会先把目标备份到数据目录 backups/&lt;任务号&gt;，撤销时可恢复。
              </p>
              <p v-else class="p-hint">
                不同子文件夹中存在同名文件时会落到同一目标；默认“失败”不会覆盖任何文件，并会在预览中标注冲突。
              </p>
            </div>
          </div>
        </div>

        <div class="panel-footer">
          <p class="p-hint">{{ footerHint }}</p>
          <p class="p-hint">
            提示：扫描上限为每个文件夹 5000 项；超出时列表上方会出现截断提示，请分批添加文件夹。
          </p>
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

.flatten-row {
  grid-template-columns:
    28px minmax(132px, 1.1fr) minmax(140px, 1.2fr)
    minmax(104px, 0.9fr) 30px;
  min-width: 486px;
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

.batch-row.row-error {
  background: var(--rh-danger-soft);
}

.batch-row.row-conflict {
  background: var(--rh-warning-soft);
}

.batch-row.row-skipped,
.batch-row.row-unchanged {
  background: var(--rh-surface-2);
}

.batch-row.row-skipped .name-text,
.batch-row.row-unchanged .name-text {
  color: var(--rh-faint);
  font-weight: 400;
}

.batch-row.row-skipped:hover,
.batch-row.row-unchanged:hover,
.batch-row.row-error:hover,
.batch-row.row-conflict:hover {
  background: var(--rh-row-hover);
}

.col-index {
  color: var(--rh-faint);
  font-size: 11.5px;
  font-variant-numeric: tabular-nums;
  text-align: right;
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

.col-new {
  min-width: 0;
}

.col-new .new-text {
  display: block;
  overflow: hidden;
  color: var(--rh-accent-strong);
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-new .new-text.is-muted {
  color: var(--rh-faint);
  font-weight: 500;
}

.col-new .new-text.is-warning {
  color: var(--rh-warning-ink);
}

.col-new .new-text.is-danger {
  color: var(--rh-danger-ink);
}

.col-new .target-sub {
  display: block;
  margin-top: 1px;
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
  gap: 12px;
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

.p-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  min-width: 0;
}

.full-select {
  width: 100%;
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

.panel-footer {
  display: flex;
  flex-direction: column;
  gap: 6px;
  flex-shrink: 0;
  padding: 10px 14px 12px;
  background: var(--rh-surface-2);
  border-top: 1px solid var(--rh-border-soft);
  border-radius: 0 0 8px 8px;
}

@media (max-width: 1180px) {
  .tool-panel {
    width: 316px;
  }

  .center-sub {
    display: none;
  }

  .flatten-row {
    grid-template-columns:
      26px minmax(110px, 1.05fr) minmax(118px, 1.15fr)
      minmax(96px, 0.9fr) 30px;
    min-width: 432px;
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

  .flatten-row {
    display: block;
    position: relative;
    min-width: 0;
    padding: 10px 36px 10px 12px;
  }

  .flatten-row > * {
    display: block;
    margin-bottom: 3px;
  }

  .flatten-row > .col-index {
    display: none;
  }

  .flatten-row > [data-label]::before {
    margin-right: 4px;
    color: var(--rh-faint);
    font-size: 10.5px;
    content: attr(data-label) "：";
  }

  .col-old {
    display: flex;
    align-items: flex-start;
    gap: 5px;
  }

  .col-old .row-icon {
    margin-top: 2px;
  }

  .col-status .status-tag {
    margin-bottom: 2px;
  }

  .col-status .status-reason {
    display: block;
  }

  .name-text,
  .name-sub,
  .col-new .new-text,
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
