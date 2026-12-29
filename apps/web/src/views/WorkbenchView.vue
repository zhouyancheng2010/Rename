<script setup lang="ts">
import { computed, nextTick, onBeforeUnmount, onMounted, ref, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  ArrowDown,
  ArrowUp,
  CircleCheck,
  Clock,
  Delete,
  Document,
  Folder,
  FolderOpened,
  MagicStick,
  Refresh,
  RefreshLeft,
  Search,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  applyChanges,
  clearSelection as clearPendingSelection,
  getDrives,
  getHomeDirectory,
  getSelection,
  listDirectory,
  previewChanges,
  undoJob,
  type DirectoryEntry,
  type DriveInfo,
  type Filters,
  type Job,
  type PlanResult,
  type RuleType,
} from "../api";
import FileTypeIcon from "../components/FileTypeIcon.vue";
import NameDiff from "../components/NameDiff.vue";
import { findPreset, RULE_PRESETS, type PresetRule, type RulePreset } from "../presets";
import {
  createRule,
  createRuleFromApi,
  RULE_TYPE_GROUPS,
  ruleToApi,
  ruleTypeHint,
  validateRule,
  type RuleItem,
} from "../rules";
import {
  describeCode,
  driveRootOf,
  errorText,
  formatBytes,
  formatFileTime,
  getParentPath,
  planStatusLabel,
  planStatusType,
  shortenId,
  stateLabel,
} from "../utils";
import { pendingPath, pendingRuleType, workbenchPath } from "../workbenchState";

interface Crumb {
  label: string;
  path: string;
}

const route = useRoute();
const router = useRouter();

const drives = ref<DriveInfo[]>([]);
const selectedDrive = ref("");
const pathInput = ref("");
const currentPath = ref("");
const entries = ref<DirectoryEntry[]>([]);
const hasMore = ref(false);
const nextOffset = ref(0);
const filterText = ref("");

const loadingDir = ref(false);
const loadingMore = ref(false);
const previewCardRef = ref<HTMLElement | null>(null);
const viewportHeight = ref(typeof window !== "undefined" ? window.innerHeight : 900);
const fileTableHeight = computed(() => (viewportHeight.value <= 820 ? 300 : 432));
const selectedPaths = ref<string[]>([]);
const externalPaths = ref<string[]>([]);
const rules = ref<RuleItem[]>([createRule("strip_prefix")]);
const filterInclude = ref("");
const filterExclude = ref("");
const typePickerFor = ref("");
const allRuleOptions = computed(() => RULE_TYPE_GROUPS.flatMap((group) => group.options));

function ruleTypeLabel(type: RuleType): string {
  return allRuleOptions.value.find((option) => option.value === type)?.label ?? type;
}

function toggleTypePicker(ruleId: string) {
  typePickerFor.value = typePickerFor.value === ruleId ? "" : ruleId;
}

function ruleError(rule: RuleItem): string {
  return validateRule(rule) || "";
}

function ruleHasCustomParams(rule: RuleItem): boolean {
  const defaults = createRule(rule.type);
  const keys: Array<keyof RuleItem> = [
    "pattern", "replacement", "search", "replace", "match", "caseSensitive",
    "mode", "text", "start", "step", "padding", "separator", "position", "format",
  ];
  return keys.some((key) => JSON.stringify(rule[key]) !== JSON.stringify(defaults[key]));
}

async function changeRuleType(rule: RuleItem, type: RuleType) {
  if (rule.type === type) {
    typePickerFor.value = "";
    return;
  }
  if (ruleHasCustomParams(rule)) {
    try {
      await ElMessageBox.confirm(
        "更换规则类型会重置这条规则已经填写的参数，是否继续？",
        "更换规则类型",
        { confirmButtonText: "更换类型", cancelButtonText: "取消", type: "warning" },
      );
    } catch {
      return;
    }
  }
  if (rule.type !== type) {
    rule.type = type;
    const defaults = createRule(type);
    Object.assign(rule, defaults, { id: rule.id });
  }
  typePickerFor.value = "";
}

const TEMPLATE_HINTS = [
  { token: "{name}", desc: "原文件名主体" },
  { token: "{ext}", desc: "扩展名（含点）" },
  { token: "{parent}", desc: "父文件夹名" },
  { token: "{index}", desc: "序号（从 1 开始）" },
  { token: "{index:3}", desc: "补零到 3 位的序号" },
  { token: "{date}", desc: "修改日期 yyyyMMdd" },
  { token: "{date:yyyy-MM-dd}", desc: "自定义日期格式" },
  { token: "{size}", desc: "文件字节数" },
];

function insertTemplateToken(rule: RuleItem, token: string) {
  const active = document.activeElement as HTMLTextAreaElement | null;
  if (active && active.tagName === "TEXTAREA" && active.dataset.ruleId === rule.id) {
    const start = active.selectionStart ?? rule.text.length;
    const end = active.selectionEnd ?? start;
    rule.text = rule.text.slice(0, start) + token + rule.text.slice(end);
    void nextTick(() => {
      active.focus();
      const position = start + token.length;
      active.setSelectionRange(position, position);
    });
    return;
  }
  rule.text += token;
}

function splitPatterns(value: string): string[] {
  return value
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
}

function filtersToApi(): Filters | undefined {
  const include = splitPatterns(filterInclude.value);
  const exclude = splitPatterns(filterExclude.value);
  if (include.length === 0 && exclude.length === 0) {
    return undefined;
  }
  return { include, exclude };
}

const previewResult = ref<PlanResult | null>(null);
const previewLoading = ref(false);
const applying = ref(false);
const undoing = ref(false);
const lastJob = ref<Job | null>(null);
const tableRef = ref<any>(null);

function rulesFromPreset(presetRules: PresetRule[]): RuleItem[] {
  return presetRules.map((rule) => createRuleFromApi(rule));
}

let previewSequence = 0;

const filteredEntries = computed(() => {
  const keyword = filterText.value.trim().toLowerCase();
  const list = keyword
    ? entries.value.filter((entry) => entry.name.toLowerCase().includes(keyword))
    : entries.value;
  return [...list].sort((a, b) => {
    if (a.is_directory !== b.is_directory) {
      return a.is_directory ? -1 : 1;
    }
    return a.name.localeCompare(b.name, "zh-CN", { numeric: true });
  });
});

const visibleFiles = computed(() => filteredEntries.value.filter((entry) => !entry.is_directory));
const effectiveSelectedPaths = computed(() =>
  Array.from(new Set([...selectedPaths.value, ...externalPaths.value])),
);
const hiddenSelectedCount = computed(() => {
  const visible = new Set(visibleFiles.value.map((entry) => entry.path));
  return selectedPaths.value.filter((path) => !visible.has(path)).length;
});
const selectedBytes = computed(() =>
  entries.value
    .filter((entry) => effectiveSelectedPaths.value.includes(entry.path))
    .reduce((sum, entry) => sum + entry.size, 0),
);
const allVisibleSelected = computed(
  () =>
    visibleFiles.value.length > 0 &&
    visibleFiles.value.every((entry) => selectedPaths.value.includes(entry.path)),
);
const canGoUp = computed(() => getParentPath(currentPath.value) !== null);
const blockerCount = computed(() => {
  const summary = previewResult.value?.summary;
  return summary ? summary.conflict + summary.error : 0;
});

const canExecute = computed(() => {
  const summary = previewResult.value?.summary;
  return Boolean(
    summary && summary.ready > 0 && summary.conflict === 0 && summary.error === 0 && !applying.value,
  );
});

const executeLabel = computed(() => {
  const ready = previewResult.value?.summary.ready ?? 0;
  return ready > 0 ? `执行 ${ready} 项改名` : "执行改名";
});

const crumbs = computed<Crumb[]>(() => {
  const value = currentPath.value;
  if (!value) {
    return [];
  }
  if (value.startsWith("\\\\")) {
    return [{ label: value, path: value }];
  }
  const parts = value.replace(/[\\/]+$/, "").split(/[\\/]/).filter(Boolean);
  const result: Crumb[] = [];
  let accumulated = "";
  for (const part of parts) {
    if (/^[A-Za-z]:$/.test(part)) {
      accumulated = `${part}\\`;
      result.push({ label: part, path: accumulated });
    } else {
      accumulated = accumulated.endsWith("\\") ? accumulated + part : `${accumulated}\\${part}`;
      result.push({ label: part, path: accumulated });
    }
  }
  return result;
});

const previewItems = computed(() => {
  const items = previewResult.value?.items ?? [];
  const priority: Record<string, number> = { conflict: 0, error: 1, ready: 2, unchanged: 3, skipped: 4 };
  return [...items].sort((left, right) => {
    const diff = (priority[left.status] ?? 9) - (priority[right.status] ?? 9);
    return diff !== 0 ? diff : left.index - right.index;
  });
});

const previewTableHeight = computed(() => {
  const rows = previewItems.value.length;
  return Math.min(420, Math.max(180, rows * 44 + 52));
});

function invalidatePreview() {
  previewSequence += 1;
  previewResult.value = null;
}

function driveLabel(drive: DriveInfo): string {
  const kind =
    drive.type === "fixed"
      ? "本地磁盘"
      : drive.type === "removable"
        ? "可移动磁盘"
        : drive.type === "remote"
          ? "网络磁盘"
          : drive.type === "cdrom"
            ? "光盘"
            : "磁盘";
  const label = drive.label ? ` ${drive.label}` : "";
  return `${drive.letter}: ${kind}${label} · 可用 ${formatBytes(drive.free_bytes)}`;
}

function updateSelectedDrive(path: string) {
  const root = driveRootOf(path);
  if (root && drives.value.some((drive) => drive.root.toUpperCase() === root)) {
    selectedDrive.value = root;
  }
}

function isSelectable(row: DirectoryEntry): boolean {
  return !row.is_directory;
}

let selectionSyncSuppressed = false;

function handleSelectionChange(rows: DirectoryEntry[]) {
  if (selectionSyncSuppressed) {
    return;
  }
  selectedPaths.value = rows.filter((row) => !row.is_directory).map((row) => row.path);
}

function toggleFileSelection(row: DirectoryEntry) {
  if (row.is_directory) {
    return;
  }
  const alreadySelected = selectedPaths.value.includes(row.path);
  tableRef.value?.toggleRowSelection(row, !alreadySelected);
}

function toggleSelectAll() {
  if (visibleFiles.value.length === 0) {
    return;
  }
  if (allVisibleSelected.value) {
    tableRef.value?.clearSelection();
    return;
  }
  tableRef.value?.clearSelection();
  for (const entry of visibleFiles.value) {
    tableRef.value?.toggleRowSelection(entry, true);
  }
}

function clearSelection() {
  tableRef.value?.clearSelection();
  selectedPaths.value = [];
  externalPaths.value = [];
}

function clearExternalSelection() {
  externalPaths.value = [];
}

function handleFilterChange() {
  invalidatePreview();
  selectionSyncSuppressed = true;
  void nextTick(() => {
    tableRef.value?.clearSelection();
    for (const entry of visibleFiles.value) {
      if (selectedPaths.value.includes(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
      }
    }
    void nextTick(() => {
      selectionSyncSuppressed = false;
    });
  });
}

async function loadMore() {
  if (!hasMore.value || loadingMore.value) {
    return;
  }
  loadingMore.value = true;
  try {
    const data = await listDirectory(currentPath.value, nextOffset.value, 200);
    entries.value = [...entries.value, ...data.entries];
    hasMore.value = data.has_more;
    nextOffset.value = data.next_offset;
    await nextTick();
    const selected = new Set(selectedPaths.value);
    tableRef.value?.clearSelection();
    for (const entry of entries.value) {
      if (selected.has(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
      }
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    loadingMore.value = false;
  }
}

async function openDirectory(path: string) {
  const target = path.trim();
  if (!target) {
    ElMessage.warning("请输入文件夹路径");
    return;
  }
  loadingDir.value = true;
  try {
        const data = await listDirectory(target, 0, 200);
        currentPath.value = data.path;
        workbenchPath.value = data.path;
        pathInput.value = data.path;
    entries.value = data.entries;
    hasMore.value = data.has_more;
    nextOffset.value = data.next_offset;
    filterText.value = "";
    selectedPaths.value = [];
    invalidatePreview();
    updateSelectedDrive(data.path);
    await nextTick();
    tableRef.value?.clearSelection();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    loadingDir.value = false;
  }
}

async function openCurrentPath() {
  await openDirectory(pathInput.value);
}

async function refreshCurrent() {
  if (currentPath.value) {
    await openDirectory(currentPath.value);
  }
}

async function goUp() {
  const parent = getParentPath(currentPath.value);
  if (parent) {
    await openDirectory(parent);
  }
}

async function onDriveChange(value: string) {
  pathInput.value = value;
  await openDirectory(value);
}

function removeRule(index: number) {
  if (rules.value.length <= 1) {
    return;
  }
  rules.value.splice(index, 1);
}

function addRule(type: RuleType) {
  if (!allRuleOptions.value.some((option) => option.value === type)) {
    return;
  }
  rules.value.push(createRule(type));
  typePickerFor.value = "";
}

function moveRule(index: number, delta: number) {
  const target = index + delta;
  if (target < 0 || target >= rules.value.length) {
    return;
  }
  const copy = [...rules.value];
  const [rule] = copy.splice(index, 1);
  copy.splice(target, 0, rule);
  rules.value = copy;
}

async function applyPreset(preset: RulePreset) {
  try {
    await ElMessageBox.confirm(
      `套用模板“${preset.name}”会替换当前 ${rules.value.length} 条规则，是否继续？`,
      "套用模板",
      { confirmButtonText: "套用模板", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  rules.value = rulesFromPreset(preset.rules);
  typePickerFor.value = "";
  ElMessage.success(`已应用模板：${preset.name}`);
}

function rulesToApi() {
  return rules.value.map((rule) => ruleToApi(rule));
}

async function previewChangesClicked() {
  if (effectiveSelectedPaths.value.length === 0) {
    ElMessage.warning("请先勾选至少一个文件");
    return;
  }
  if (rules.value.length === 0) {
    ElMessage.warning("请至少添加一条规则");
    return;
  }
  for (let index = 0; index < rules.value.length; index += 1) {
    const problem = validateRule(rules.value[index]);
    if (problem) {
      ElMessage.warning(`第 ${index + 1} 条规则：${problem}`);
      return;
    }
  }
  const sequence = ++previewSequence;
  previewLoading.value = true;
  try {
    const result = await previewChanges(effectiveSelectedPaths.value, rulesToApi(), filtersToApi());
    if (sequence !== previewSequence) {
      return;
    }
        previewResult.value = result;
        if (result.summary.ready === 0 && result.summary.conflict === 0 && result.summary.error === 0) {
          ElMessage.info("当前选择在规则下不会产生名称变化");
        }
        await nextTick();
        previewCardRef.value?.scrollIntoView({ behavior: "smooth", block: "start" });
  } catch (error) {
    if (sequence === previewSequence) {
      ElMessage.error(errorText(error));
    }
  } finally {
    if (sequence === previewSequence) {
      previewLoading.value = false;
    }
  }
}

async function executeChanges() {
  if (!previewResult.value || !canExecute.value) {
    return;
  }
  try {
    await ElMessageBox.confirm(
      `将执行 ${previewResult.value.summary.ready} 项文件改名。执行后可在任务记录中撤销，是否继续？`,
      "确认执行改名",
      {
        confirmButtonText: "执行改名",
        cancelButtonText: "再检查一下",
        type: "warning",
        distinguishCancelAndClose: true,
      },
    );
  } catch {
    return;
  }
  const paths = [...effectiveSelectedPaths.value];
  const apiRules = rulesToApi();
  applying.value = true;
  try {
    const job = await applyChanges(paths, apiRules, filtersToApi());
    lastJob.value = job;
    if (job.state === "succeeded") {
      ElMessage.success(
        `已完成 ${job.summary.done ?? 0} 项改名${job.summary.unchanged ? `，跳过 ${job.summary.unchanged} 项未变化` : ""}`,
      );
    } else if (job.state === "partial") {
      ElMessage.warning(`部分完成：成功 ${job.summary.done ?? 0} 项，失败 ${job.summary.failed ?? 0} 项`);
    } else {
      ElMessage.error(`改名失败：${job.summary.failed ?? 0} 项`);
    }
    externalPaths.value = [];
    await refreshCurrent();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    applying.value = false;
  }
}

async function undoLast() {
  if (!lastJob.value) {
    return;
  }
  try {
    await ElMessageBox.confirm(
      "撤销会把本次已改名的文件恢复为原名；若原路径已被占用则无法恢复。是否继续？",
      "确认撤销",
      { confirmButtonText: "撤销改名", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(lastJob.value.id);
    lastJob.value = job;
    if (job.state === "undone") {
      ElMessage.success("本次改名已撤销");
    } else if (job.state === "undo_partial") {
      ElMessage.warning("部分项目未能撤销，请检查文件状态后重试");
    }
    await refreshCurrent();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

function previewRowClass({ row }: { row: PlanResult["items"][number] }): string {
  return `preview-row-${row.status}`;
}

function goJobs() {
  if (lastJob.value) {
    void router.push({ name: "jobs", query: { job: lastJob.value.id } });
  } else {
    void router.push({ name: "jobs" });
  }
}

const DRAFT_KEY = "renamehub.workbench.draft";

interface WorkbenchDraft {
  rules?: RuleItem[];
  filterInclude?: string;
  filterExclude?: string;
  path?: string;
  selectedPaths?: string[];
  externalPaths?: string[];
}

function readDraft(): WorkbenchDraft | null {
  try {
    const raw = sessionStorage.getItem(DRAFT_KEY);
    if (!raw) return null;
    const parsed = JSON.parse(raw);
    return parsed && typeof parsed === "object" ? (parsed as WorkbenchDraft) : null;
  } catch {
    return null;
  }
}

function saveDraft() {
  try {
    sessionStorage.setItem(
      DRAFT_KEY,
      JSON.stringify({
        rules: rules.value,
        filterInclude: filterInclude.value,
        filterExclude: filterExclude.value,
        path: currentPath.value,
        selectedPaths: selectedPaths.value,
        externalPaths: externalPaths.value,
      } satisfies WorkbenchDraft),
    );
  } catch {
    // Session storage may be unavailable; drafts are a convenience only.
  }
}

watch(
  rules,
  () => {
    invalidatePreview();
    saveDraft();
  },
  { deep: true },
);

watch(selectedPaths, () => {
  invalidatePreview();
  saveDraft();
});

watch(externalPaths, () => {
  invalidatePreview();
  saveDraft();
});

watch([filterInclude, filterExclude], () => {
  invalidatePreview();
  saveDraft();
});

watch(currentPath, () => {
  saveDraft();
});

async function applyPendingSelection(): Promise<boolean> {
  try {
    const pending = await getSelection();
    await clearPendingSelection();
    const paths = pending.paths ?? [];
    if (paths.length === 0) {
      return false;
    }
    externalPaths.value = paths;
    const firstParent = getParentPath(paths[0]) || drives.value[0]?.root || "";
    if (!firstParent) {
      return false;
    }
    await openDirectory(firstParent);
    await nextTick();
    for (const entry of entries.value) {
      if (entry.is_directory) {
        continue;
      }
      if (externalPaths.value.includes(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
        externalPaths.value = externalPaths.value.filter((item) => item !== entry.path);
      }
    }
    return true;
  } catch (error) {
    ElMessage.error(errorText(error));
    return false;
  }
}

watch(
  () => route.query.t,
  async () => {
    if (route.query.selection === "1") {
      await applyPendingSelection();
    }
  },
);

watch(
  () => route.query.path,
  async (value) => {
    if (typeof value === "string" && value && value !== currentPath.value) {
      await openDirectory(value);
    }
  },
);

watch(
  pendingRuleType,
  (type) => {
    if (!type) {
      return;
    }
    pendingRuleType.value = null;
    rules.value.push(createRule(type));
    typePickerFor.value = "";
    ElMessage.success(`已添加规则：${ruleTypeLabel(type)}`);
  },
  { immediate: true },
);

watch(
  pendingPath,
  async (path) => {
    if (!path) {
      return;
    }
    pendingPath.value = null;
    if (effectiveSelectedPaths.value.length > 0 || previewResult.value) {
      try {
        await ElMessageBox.confirm(
          "切换目录会清空当前选择与预览结果，是否继续？",
          "切换目录",
          { confirmButtonText: "切换目录", cancelButtonText: "取消", type: "warning" },
        );
      } catch {
        return;
      }
    }
    await openDirectory(path);
  },
  { immediate: true },
);

onMounted(async () => {
  window.addEventListener("resize", onViewportResize);
  try {
    drives.value = await getDrives();
    const draft = readDraft();
    const presetId = typeof route.query.preset === "string" ? route.query.preset : "";
    const preset = presetId ? findPreset(presetId) : undefined;
    if (preset) {
      rules.value = rulesFromPreset(preset.rules);
      ElMessage.success(`已应用模板：${preset.name}`);
    } else if (
      draft &&
      Array.isArray(draft.rules) &&
      draft.rules.length > 0 &&
      route.query.selection !== "1" &&
      !route.query.path
    ) {
      rules.value = draft.rules;
      filterInclude.value = draft.filterInclude || "";
      filterExclude.value = draft.filterExclude || "";
    }
    let handledSelection = false;
    if (route.query.selection === "1") {
      handledSelection = await applyPendingSelection();
    }
    const queryPath = typeof route.query.path === "string" ? route.query.path : "";
    const restorePath = queryPath || (!handledSelection ? draft?.path || "" : "");
    if (restorePath) {
      await openDirectory(restorePath);
    } else if (!handledSelection && !currentPath.value) {
      let initialPath = "";
      try {
        const home = await getHomeDirectory();
        initialPath = home.path || "";
      } catch {
        initialPath = "";
      }
      if (!initialPath) {
        initialPath =
          drives.value.find((drive) => drive.letter.toUpperCase() !== "C")?.root ||
          drives.value[0]?.root ||
          "";
      }
      if (!initialPath) {
        ElMessage.warning("没有发现可用磁盘");
      } else {
        await openDirectory(initialPath);
      }
    }
    if (
      restorePath &&
      draft &&
      !queryPath &&
      route.query.selection !== "1" &&
      Array.isArray(draft.selectedPaths) &&
      draft.selectedPaths.length > 0
    ) {
      await nextTick();
      const wanted = new Set(draft.selectedPaths);
      for (const entry of entries.value) {
        if (!entry.is_directory && wanted.has(entry.path)) {
          tableRef.value?.toggleRowSelection(entry, true);
          selectedPaths.value = [...selectedPaths.value, entry.path];
        }
      }
      if (Array.isArray(draft.externalPaths)) {
        externalPaths.value = draft.externalPaths;
      }
    }
    if (preset) {
      // Drop ?preset= from the URL so a refresh does not overwrite later edits.
      void router.replace({
        name: "workbench",
        query: queryPath ? { path: queryPath } : {},
      });
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  }
});

function onViewportResize() {
  viewportHeight.value = window.innerHeight;
}

onBeforeUnmount(() => {
  window.removeEventListener("resize", onViewportResize);
});
</script>

<template>
  <div class="workbench">
    <div class="workbench-grid">
      <section class="rh-card file-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">文件</h3>
            <p class="rh-card-sub">浏览本机磁盘并勾选需要重命名的文件</p>
          </div>
          <div class="file-head-pills">
            <span v-if="effectiveSelectedPaths.length > 0" class="rh-pill is-accent">
              已选 {{ effectiveSelectedPaths.length }} 个文件 · {{ formatBytes(selectedBytes) }}
            </span>
            <span v-else class="rh-pill">未选择文件</span>
          </div>
        </div>

        <div class="path-row">
          <el-select
            v-model="selectedDrive"
            class="drive-select"
            placeholder="选择磁盘"
            @change="onDriveChange"
          >
            <el-option
              v-for="drive in drives"
              :key="drive.root"
              :label="driveLabel(drive)"
              :value="drive.root"
            />
          </el-select>
          <el-input
            v-model="pathInput"
            class="path-input"
            placeholder="输入文件夹的绝对路径，例如 D:\资料\项目"
            clearable
            @keyup.enter="openCurrentPath"
          >
            <template #prefix>
              <el-icon><Folder /></el-icon>
            </template>
          </el-input>
          <el-button type="primary" @click="openCurrentPath">打开</el-button>
          <el-tooltip content="刷新当前目录" placement="top">
            <el-button :icon="Refresh" class="refresh-button" aria-label="刷新当前目录" @click="refreshCurrent" />
          </el-tooltip>
        </div>

        <div class="browser-bar">
          <div class="crumbs">
            <el-tooltip content="上一级" placement="top">
              <button
                type="button"
                class="crumb-up"
                :disabled="!canGoUp"
                aria-label="上一级"
                @click="goUp"
              >
                <el-icon><ArrowUp /></el-icon>
              </button>
            </el-tooltip>
            <template v-if="crumbs.length > 0">
              <template v-for="(crumb, index) in crumbs" :key="crumb.path">
                <span v-if="index > 0" class="crumb-sep">/</span>
                <button
                  type="button"
                  class="crumb"
                  :class="{ 'is-current': index === crumbs.length - 1 }"
                  @click="openDirectory(crumb.path)"
                >
                  {{ crumb.label }}
                </button>
              </template>
            </template>
            <span v-else class="crumb is-current">尚未打开目录</span>
          </div>
          <div class="browser-tools">
            <el-input
              v-model="filterText"
              class="filter-input"
              placeholder="筛选当前目录"
              clearable
              :prefix-icon="Search"
              @input="handleFilterChange"
            />
            <el-button text type="primary" :disabled="visibleFiles.length === 0" @click="toggleSelectAll">
              {{ allVisibleSelected ? "取消全选" : "全选文件" }}
            </el-button>
          </div>
        </div>

        <div v-if="externalPaths.length > 0" class="external-selection">
          <el-icon><FolderOpened /></el-icon>
          <span>
            已从资源管理器带入 {{ externalPaths.length }} 个文件（可跨文件夹），将与其他已选文件一起参与预览与执行。
          </span>
          <el-button text type="primary" size="small" @click="clearExternalSelection">移除</el-button>
        </div>

        <div class="table-shell file-table-shell">
          <el-table
            ref="tableRef"
            v-loading="loadingDir"
            :data="filteredEntries"
            row-key="path"
                :height="fileTableHeight"
            class="rh-table file-table"
            @selection-change="handleSelectionChange"
          >
                <el-table-column type="selection" width="42" :selectable="isSelectable" />
                <el-table-column label="名称" min-width="200">
              <template #default="{ row }">
                <button
                  type="button"
                  class="file-name"
                  :title="row.is_directory ? `打开文件夹 ${row.name}` : row.name"
                  @click="row.is_directory ? openDirectory(row.path) : toggleFileSelection(row)"
                >
                  <FileTypeIcon :name="row.name" :is-directory="row.is_directory" />
                  <span class="file-name-text">{{ row.name }}</span>
                </button>
              </template>
            </el-table-column>
                <el-table-column label="类型" width="64">
              <template #default="{ row }">
                <span class="cell-muted">{{ row.is_directory ? "文件夹" : "文件" }}</span>
              </template>
            </el-table-column>
                <el-table-column label="大小" width="76" align="right">
              <template #default="{ row }">
                <span class="cell-muted cell-num">{{ row.is_directory ? "—" : formatBytes(row.size) }}</span>
              </template>
            </el-table-column>
                <el-table-column label="修改时间" width="124">
              <template #default="{ row }">
                <span class="cell-muted cell-num">{{ formatFileTime(row.modified_filetime) }}</span>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state">
                <span class="empty-art">
                  <el-icon><Folder /></el-icon>
                </span>
                <strong>{{ filterText ? "没有匹配的文件" : "这个文件夹是空的" }}</strong>
                <p>
                  {{ filterText ? "调整筛选关键字，或清空筛选查看全部内容。" : "请选择其他磁盘或输入包含文件的路径。" }}
                </p>
              </div>
            </template>
          </el-table>
        </div>

        <div class="list-footer">
          <span>
            {{ filterText ? `筛选出 ${filteredEntries.length} 项` : `当前目录 ${entries.length} 项` }}
            <template v-if="effectiveSelectedPaths.length > 0"> · 已选 {{ effectiveSelectedPaths.length }} 个文件</template>
            <template v-if="hiddenSelectedCount > 0">（其中 {{ hiddenSelectedCount }} 项被筛选隐藏）</template>
          </span>
          <div class="list-footer-actions">
            <el-button v-if="effectiveSelectedPaths.length > 0" text type="primary" @click="clearSelection">
              清空选择
            </el-button>
            <el-button v-if="hasMore" link type="primary" :loading="loadingMore" @click="loadMore">
              加载更多
            </el-button>
          </div>
        </div>
      </section>

      <section class="rh-card rules-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">重命名规则</h3>
            <p class="rh-card-sub">按从上到下的顺序依次应用，可调整顺序或增删规则</p>
          </div>
          <el-button
            type="primary"
            :icon="VideoPlay"
            :loading="previewLoading"
            :disabled="effectiveSelectedPaths.length === 0"
            @click="previewChangesClicked"
          >
            预览改名
          </el-button>
        </div>

          <div class="rule-list">
            <div v-for="(rule, index) in rules" :key="rule.id" class="rule-card" :class="{ 'is-invalid': Boolean(ruleError(rule)) }">
              <div class="rule-rail">
                <span class="rule-index">{{ index + 1 }}</span>
                <span v-if="index < rules.length - 1" class="rule-connector"></span>
              </div>
              <div class="rule-body">
                <div class="rule-head">
                  <div class="rule-type-line">
                    <span class="rule-type-name">{{ ruleTypeLabel(rule.type) }}</span>
                    <button
                      type="button"
                      class="rule-type-toggle"
                      @click="toggleTypePicker(rule.id)"
                    >
                      {{ typePickerFor === rule.id ? "收起" : "更换类型" }}
                    </button>
                  </div>
                  <div class="rule-actions">
                    <el-tooltip content="上移" placement="top">
                      <button
                        type="button"
                        class="rule-action"
                        :disabled="index === 0"
                        aria-label="上移规则"
                        @click="moveRule(index, -1)"
                      >
                        <el-icon><ArrowUp /></el-icon>
                      </button>
                    </el-tooltip>
                    <el-tooltip content="下移" placement="top">
                      <button
                        type="button"
                        class="rule-action"
                        :disabled="index === rules.length - 1"
                        aria-label="下移规则"
                        @click="moveRule(index, 1)"
                      >
                        <el-icon><ArrowDown /></el-icon>
                      </button>
                    </el-tooltip>
                    <el-tooltip content="删除规则" placement="top">
                      <button
                        type="button"
                        class="rule-action is-danger"
                        :disabled="rules.length === 1"
                        aria-label="删除规则"
                        @click="removeRule(index)"
                      >
                        <el-icon><Delete /></el-icon>
                      </button>
                    </el-tooltip>
                  </div>
                </div>

                <div v-if="typePickerFor === rule.id" class="type-picker">
                  <div class="type-picker-note">更换类型会重置该规则的参数</div>
                  <div v-for="group in RULE_TYPE_GROUPS" :key="group.label" class="type-group">
                    <div class="type-group-label">{{ group.label }}</div>
                    <div class="type-group-grid">
                      <button
                        v-for="option in group.options"
                        :key="option.value"
                        type="button"
                        class="type-option"
                        :class="{ 'is-current': option.value === rule.type }"
                        :title="option.hint"
                        @click="changeRuleType(rule, option.value)"
                      >
                        <span class="type-option-label">{{ option.label }}</span>
                        <span class="type-option-hint">{{ option.hint }}</span>
                      </button>
                    </div>
                  </div>
                </div>

                <template v-if="rule.type === 'strip_prefix' || rule.type === 'strip_suffix'">
                  <el-input
                    v-model="rule.pattern"
                    class="pattern-input mono"
                    spellcheck="false"
                    :placeholder="rule.type === 'strip_prefix' ? '例如 ^[0-9]+[-_ ]+' : '例如 [-_ ]v[0-9]+$'"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">正则</span></template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'find_replace'">
                  <div class="field-row">
                    <el-input
                      v-model="rule.search"
                      placeholder="输入查找内容"
                      clearable
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="field-prefix">查找</span></template>
                    </el-input>
                    <el-input
                      v-model="rule.replace"
                      placeholder="输入替换内容（可留空）"
                      clearable
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="field-prefix">替换</span></template>
                    </el-input>
                  </div>
                  <div class="field-row field-row-options">
                    <el-select v-model="rule.match" class="compact-select">
                      <el-option label="全部替换" value="all" />
                      <el-option label="仅替换首个" value="first" />
                    </el-select>
                    <el-checkbox v-model="rule.caseSensitive">区分大小写</el-checkbox>
                  </div>
                </template>

                <template v-else-if="rule.type === 'regex_replace'">
                  <el-input
                    v-model="rule.pattern"
                    class="pattern-input mono"
                    spellcheck="false"
                    placeholder="例如 ^([0-9]+)-(.+)$"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">正则</span></template>
                  </el-input>
                  <el-input
                    v-model="rule.replacement"
                    class="pattern-input mono field-gap"
                    spellcheck="false"
                    placeholder="例如 $2-$1"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">替换</span></template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'case'">
                  <el-select v-model="rule.mode" class="mode-select">
                    <el-option label="全部小写" value="lower" />
                    <el-option label="全部大写" value="upper" />
                    <el-option label="标题式（每个单词首字母大写）" value="title" />
                    <el-option label="首字母大写" value="capitalize" />
                  </el-select>
                </template>

                <template v-else-if="rule.type === 'add_prefix' || rule.type === 'add_suffix'">
                  <el-input
                    v-model="rule.text"
                    placeholder="要添加的文本，例如 2026- 或 -v2"
                    clearable
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix>
                      <span class="pattern-prefix">{{ rule.type === "add_prefix" ? "前缀" : "后缀" }}</span>
                    </template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'trim'">
                  <el-select v-model="rule.mode" class="mode-select">
                    <el-option label="去除首尾空白" value="both" />
                    <el-option label="仅去除开头空白" value="start" />
                    <el-option label="仅去除结尾空白" value="end" />
                  </el-select>
                </template>

                <template v-else-if="rule.type === 'numbering'">
                  <div class="number-grid">
                    <label class="number-field">
                      <span>起始</span>
                      <el-input-number v-model="rule.start" :min="0" :max="999999" :controls="false" />
                    </label>
                    <label class="number-field">
                      <span>步长</span>
                      <el-input-number v-model="rule.step" :min="1" :max="10000" :controls="false" />
                    </label>
                    <label class="number-field">
                      <span>补零</span>
                      <el-input-number v-model="rule.padding" :min="0" :max="12" :controls="false" />
                    </label>
                    <label class="number-field">
                      <span>分隔符</span>
                      <el-input v-model="rule.separator" maxlength="16" />
                    </label>
                    <label class="number-field number-field-wide">
                      <span>位置</span>
                      <el-select v-model="rule.position">
                        <el-option label="放在名称开头" value="prefix" />
                        <el-option label="放在名称末尾" value="suffix" />
                      </el-select>
                    </label>
                  </div>
                </template>

                <template v-else-if="rule.type === 'date'">
                  <div class="date-grid">
                    <label class="number-field">
                      <span>日期格式</span>
                      <el-input v-model="rule.format" class="pattern-input mono" placeholder="yyyyMMdd" />
                    </label>
                    <label class="number-field">
                      <span>分隔符</span>
                      <el-input v-model="rule.separator" maxlength="16" />
                    </label>
                    <label class="number-field">
                      <span>位置</span>
                      <el-select v-model="rule.position">
                        <el-option label="放在名称开头" value="prefix" />
                        <el-option label="放在名称末尾" value="suffix" />
                      </el-select>
                    </label>
                  </div>
                </template>

                <template v-else-if="rule.type === 'template'">
                  <el-input
                    v-model="rule.text"
                    type="textarea"
                    :rows="2"
                    resize="none"
                    class="pattern-input mono"
                    spellcheck="false"
                    placeholder="例如 {name}-{date:yyyyMMdd}{ext}"
                    :data-rule-id="rule.id"
                  />
                  <div class="template-vars">
                    <button
                      v-for="item in TEMPLATE_HINTS"
                      :key="item.token"
                      type="button"
                      class="template-var"
                      :title="item.desc"
                      @mousedown.prevent
                      @click="insertTemplateToken(rule, item.token)"
                    >
                      {{ item.token }}
                    </button>
                  </div>
                </template>

                <div v-else class="rule-note">
                  <el-icon><Document /></el-icon>
                  保留扩展名，将文件名替换为所在文件夹的名称；适合项目归档、受控图纸等资料。
                </div>
                <p v-if="rule.type !== 'parent_name'" class="rule-hint">
                  {{ ruleTypeHint(rule.type) }}
                </p>
                <p v-if="ruleError(rule)" class="rule-error" role="alert">{{ ruleError(rule) }}</p>
              </div>
            </div>
          </div>

          <div class="filter-box">
            <div class="filter-box-head">
              <span class="filter-box-title">文件筛选（可选）</span>
              <span class="filter-box-hint">按原始文件名匹配，不匹配的文件会被跳过；多个模式用 ; 分隔</span>
            </div>
            <div class="filter-row">
              <el-input
                v-model="filterInclude"
                placeholder="例如 *.pdf;*.docx"
                clearable
              >
                <template #prefix><span class="pattern-prefix">包含</span></template>
              </el-input>
              <el-input
                v-model="filterExclude"
                placeholder="例如 ~$*;*.tmp"
                clearable
              >
                <template #prefix><span class="pattern-prefix">排除</span></template>
              </el-input>
            </div>
          </div>

          <section class="rules-palette-inline" aria-label="添加规则">
            <div class="section-label">
              <span>添加规则</span>
              <span class="section-hint">点击规则类型即可添加</span>
            </div>
            <div class="palette-grid">
              <button
                v-for="option in allRuleOptions"
                :key="option.value"
                type="button"
                class="palette-option"
                :title="option.hint"
                @click="addRule(option.value)"
              >
                <span class="palette-label">{{ option.label }}</span>
                <span class="palette-hint">{{ option.hint }}</span>
              </button>
            </div>
          </section>

          <section class="preset-box" aria-label="套用规则模板">
            <div class="section-label">
              <span>套用模板</span>
              <span class="section-hint">套用后会替换当前规则</span>
            </div>
            <div class="preset-chips">
              <button
                v-for="preset in RULE_PRESETS"
                :key="preset.id"
                type="button"
                class="preset-chip"
                :title="`${preset.scenario} · ${preset.tagline}`"
                @click="applyPreset(preset)"
              >
                {{ preset.name }}
              </button>
            </div>
          </section>
      </section>
    </div>

    <section ref="previewCardRef" class="rh-card preview-card">
      <div class="rh-card-head">
        <div>
          <h3 class="rh-card-title">预览结果</h3>
          <p class="rh-card-sub">核对每个新名称；存在冲突或错误时不会执行，执行后可在任务记录中撤销</p>
        </div>
        <div class="preview-head-actions">
          <span v-if="previewResult" class="rh-pill" :class="blockerCount > 0 ? 'is-warning' : 'is-success'">
            {{ blockerCount > 0 ? `${blockerCount} 项需处理` : `${previewResult.summary.ready} 项可执行` }}
          </span>
          <span v-else class="rh-pill">等待预览</span>
          <el-button
            v-if="previewResult"
            :icon="Refresh"
            :loading="previewLoading"
            :disabled="effectiveSelectedPaths.length === 0"
            @click="previewChangesClicked"
          >
            重新预览
          </el-button>
          <el-button
            v-if="previewResult"
            type="primary"
            :loading="applying"
            :disabled="!canExecute"
            @click="executeChanges"
          >
            {{ executeLabel }}
          </el-button>
        </div>
      </div>

          <div v-if="lastJob" class="job-result" :class="`is-${lastJob.state}`">
            <span class="job-result-icon">
              <el-icon v-if="lastJob.state === 'succeeded'"><CircleCheck /></el-icon>
              <el-icon v-else-if="lastJob.state === 'undone'"><RefreshLeft /></el-icon>
              <el-icon v-else><Warning /></el-icon>
            </span>
            <div class="job-result-copy">
              <strong>
                {{ lastJob.state === "undone" ? "改名已撤销" : `任务${stateLabel(lastJob.state)}` }}
                <span class="mono job-result-id">{{ shortenId(lastJob.id) }}</span>
              </strong>
              <span>
                成功 {{ lastJob.summary.done ?? 0 }} 项
                <template v-if="lastJob.summary.unchanged"> · 未变化 {{ lastJob.summary.unchanged }} 项</template>
                <template v-if="lastJob.summary.skipped"> · 已过滤 {{ lastJob.summary.skipped }} 项</template>
                <template v-if="lastJob.summary.failed"> · 失败 {{ lastJob.summary.failed }} 项</template>
                <template v-if="lastJob.summary.undone"> · 已撤销 {{ lastJob.summary.undone }} 项</template>
              </span>
            </div>
            <div class="job-result-actions">
              <el-button size="small" :icon="Clock" @click="goJobs">任务详情</el-button>
              <el-button
                v-if="lastJob.can_undo"
                size="small"
                type="primary"
                plain
                :icon="RefreshLeft"
                :loading="undoing"
                @click="undoLast"
              >
                撤销本次
              </el-button>
            </div>
          </div>

          <template v-if="previewResult">
            <div class="preview-summary">
              <div class="preview-tile is-ready">
                <span class="tile-value">{{ previewResult.summary.ready }}</span>
                <span class="tile-label">可执行</span>
              </div>
              <div class="preview-tile is-unchanged">
                <span class="tile-value">{{ previewResult.summary.unchanged }}</span>
                <span class="tile-label">未变化</span>
              </div>
              <div class="preview-tile is-conflict">
                <span class="tile-value">{{ previewResult.summary.conflict }}</span>
                <span class="tile-label">冲突</span>
              </div>
              <div class="preview-tile is-error">
                <span class="tile-value">{{ previewResult.summary.error }}</span>
                <span class="tile-label">错误</span>
              </div>
              <div class="preview-tile is-skipped">
                <span class="tile-value">{{ previewResult.summary.skipped }}</span>
                <span class="tile-label">已过滤</span>
              </div>
            </div>

            <el-alert
              v-if="blockerCount > 0"
              class="preview-alert"
              type="warning"
              :closable="false"
              show-icon
              :title="`存在 ${blockerCount} 项冲突或错误，执行已禁用`"
              description="请调整规则或取消勾选有问题的文件，然后重新预览。"
            />

            <div class="table-shell preview-table-shell">
              <el-table
                :data="previewItems"
                row-key="index"
                :height="previewTableHeight"
                class="rh-table preview-table"
                :row-class-name="previewRowClass"
              >
                <el-table-column label="原文件名" min-width="150">
                  <template #default="{ row }">
                    <NameDiff :old-name="row.old_name" :new-name="row.new_name" variant="old" />
                  </template>
                </el-table-column>
                <el-table-column label="新文件名（变更高亮）" min-width="170">
                  <template #default="{ row }">
                    <NameDiff :old-name="row.old_name" :new-name="row.new_name" />
                  </template>
                </el-table-column>
                <el-table-column label="说明" min-width="170">
                  <template #default="{ row }">
                    <span v-if="row.code" class="status-reason" :title="row.message">
                      {{ describeCode(row.code, row.message) }}
                    </span>
                    <span v-else class="cell-muted">—</span>
                  </template>
                </el-table-column>
                <el-table-column label="状态" width="92">
                  <template #default="{ row }">
                    <el-tooltip
                      :disabled="!row.code"
                      :content="row.code ? describeCode(row.code, row.message) : ''"
                      placement="top"
                    >
                      <span class="status-tag" :class="`is-${planStatusType(row.status)}`">
                        {{ planStatusLabel(row.status) }}
                      </span>
                    </el-tooltip>
                  </template>
                </el-table-column>
              </el-table>
            </div>

          </template>

          <div v-else class="empty-state preview-empty">
            <span class="empty-art"><el-icon><MagicStick /></el-icon></span>
            <strong>还没有预览结果</strong>
            <p>勾选文件并配置规则后点击“预览改名”，这里会显示每个文件的新名称与冲突情况。</p>
          </div>
    </section>
  </div>
</template>

<style scoped>
.workbench {
  display: flex;
  flex-direction: column;
  gap: 16px;
}

.workbench-grid {
  display: grid;
  grid-template-columns: minmax(0, 1.35fr) minmax(0, 1fr);
  gap: 16px;
  align-items: start;
}

.file-card,
.rules-card,
.preview-card {
  min-width: 0;
}

.file-head-pills {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-shrink: 0;
}

.path-row {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-bottom: 10px;
}

.drive-select {
  display: none;
  width: 214px;
  flex-shrink: 0;
}

.path-input {
  flex: 1;
  min-width: 140px;
}

.refresh-button {
  flex-shrink: 0;
}

.browser-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-bottom: 10px;
}

.crumbs {
  display: flex;
  align-items: center;
  gap: 1px;
  min-width: 0;
  overflow: hidden;
}

.crumb-up {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  margin-right: 4px;
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 14px;
  cursor: pointer;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 7px;
  transition: all 0.16s ease;
}

.crumb-up:hover:not(:disabled) {
  color: var(--rh-accent);
  border-color: var(--rh-accent-border);
  background: var(--rh-accent-soft);
}

.crumb-up:disabled {
  cursor: not-allowed;
  opacity: 0.45;
}

.crumb {
  max-width: 150px;
  padding: 4px 6px;
  overflow: hidden;
  color: var(--rh-muted);
  font: inherit;
  font-size: 12px;
  text-overflow: ellipsis;
  white-space: nowrap;
  cursor: pointer;
  background: transparent;
  border: 0;
  border-radius: 6px;
}

.crumb:hover {
  color: var(--rh-accent);
  background: var(--rh-accent-soft);
}

.crumb.is-current {
  color: var(--rh-ink-2);
  font-weight: 600;
  cursor: default;
}

.crumb.is-current:hover {
  color: var(--rh-ink-2);
  background: transparent;
}

.crumb-sep {
  flex-shrink: 0;
  color: var(--rh-faint);
  font-size: 11px;
}

.browser-tools {
  display: flex;
  align-items: center;
  gap: 4px;
  flex-shrink: 0;
}

.external-selection {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 8px 10px;
  margin-bottom: 10px;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  line-height: 1.5;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 9px;
}

.external-selection .el-icon {
  flex-shrink: 0;
  font-size: 14px;
}

.external-selection > span {
  flex: 1;
  min-width: 0;
}

.filter-input {
  width: 176px;
}

.file-table-shell {
  position: relative;
}

.file-name {
  display: flex;
  align-items: center;
  gap: 10px;
  width: 100%;
  padding: 0;
  color: var(--rh-ink);
  font: inherit;
  font-size: 13px;
  font-weight: 500;
  text-align: left;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.file-name:hover .file-name-text {
  color: var(--rh-accent);
}

.file-name-text {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.cell-muted {
  color: var(--rh-muted);
  font-size: 12px;
}

.cell-num {
  font-variant-numeric: tabular-nums;
}

.list-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  margin-top: 10px;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.list-footer-actions {
  display: flex;
  align-items: center;
  gap: 6px;
}

.rule-list {
  display: grid;
  gap: 10px;
  margin-bottom: 14px;
}

.rule-card {
  display: flex;
  gap: 10px;
  padding: 12px;
  background: var(--rh-card-soft, var(--rh-surface-2));
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
  transition: border-color 0.16s ease, box-shadow 0.16s ease;
}

.rule-card:hover {
  border-color: var(--rh-border);
}

.rule-rail {
  display: flex;
  flex-direction: column;
  align-items: center;
  flex-shrink: 0;
  width: 24px;
}

.rule-index {
  display: grid;
  place-items: center;
  width: 24px;
  height: 24px;
  flex-shrink: 0;
  color: var(--rh-accent-strong);
  font-size: 11px;
  font-weight: 700;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 6px;
}

.rule-connector {
  width: 1px;
  flex: 1;
  min-height: 10px;
  margin-top: 4px;
  background: var(--rh-border);
}

.rule-body {
  flex: 1;
  min-width: 0;
}

.rule-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  margin-bottom: 8px;
}

.rule-type-line {
  display: flex;
  align-items: center;
  gap: 8px;
  min-width: 0;
}

.rule-type-name {
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
}

.rule-type-toggle {
  padding: 0;
  color: var(--rh-accent);
  font-size: 11.5px;
  background: none;
  border: 0;
}

.rule-type-toggle:hover {
  text-decoration: underline;
}

.type-picker {
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 8px;
  margin-bottom: 10px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.type-picker-note {
  color: var(--rh-muted);
  font-size: 11px;
}

.type-group {
  display: flex;
  flex-direction: column;
  gap: 4px;
}

.type-group-label {
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
  letter-spacing: 0.03em;
}

.type-group-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 6px;
}

.type-option {
  display: flex;
  flex-direction: column;
  gap: 2px;
  padding: 6px 8px;
  text-align: left;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
  transition: border-color 0.15s ease, background-color 0.15s ease;
}

.type-option:hover {
  background: var(--rh-surface-2);
  border-color: var(--rh-border-strong);
}

.type-option.is-current {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.type-option-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
}

.type-option.is-current .type-option-label {
  color: var(--rh-accent-strong);
}

.type-option-hint {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 10.5px;
  line-height: 1.4;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.rule-actions {
  display: flex;
  align-items: center;
  gap: 2px;
}

.rule-action {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  color: var(--rh-muted);
  font-size: 13px;
  cursor: pointer;
  background: transparent;
  border: 1px solid transparent;
  border-radius: 7px;
  transition: all 0.16s ease;
}

.rule-action:hover:not(:disabled) {
  color: var(--rh-accent);
  background: var(--rh-accent-soft);
}

.rule-action.is-danger:hover:not(:disabled) {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.rule-action:disabled {
  cursor: not-allowed;
  opacity: 0.35;
}

.pattern-input :deep(.el-input__inner) {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 12px;
}

.pattern-prefix {
  color: var(--rh-faint);
  font-family: var(--el-font-family);
  font-size: 11px;
}

.field-row {
  display: flex;
  align-items: center;
  gap: 8px;
}

.field-row > * {
  flex: 1;
  min-width: 0;
}

.field-row-options {
  margin-top: 8px;
}

.field-row-options > .compact-select {
  flex: 0 0 132px;
}

.field-row-options :deep(.el-checkbox) {
  margin-right: 0;
  height: 32px;
}

.field-prefix {
  color: var(--rh-faint);
  font-size: 11px;
}

.field-gap {
  margin-top: 8px;
}

.mode-select {
  width: 100%;
}

.number-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 8px;
}

.number-field {
  display: flex;
  flex-direction: column;
  gap: 4px;
  min-width: 0;
}

.number-field > span {
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
}

.number-field :deep(.el-input-number) {
  width: 100%;
}

.number-field :deep(.el-input-number .el-input__inner) {
  text-align: left;
}

.number-field-wide {
  grid-column: 1 / -1;
}

.date-grid {
  display: grid;
  grid-template-columns: 1.1fr 0.7fr 1fr;
  gap: 8px;
}

.template-vars {
  display: flex;
  flex-wrap: wrap;
  gap: 5px;
  margin-top: 8px;
}

.template-var {
  height: 22px;
  padding: 0 6px;
  color: var(--rh-accent-strong);
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 10px;
  cursor: pointer;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 6px;
  transition: background-color 0.16s ease, border-color 0.16s ease;
}

.template-var:hover {
  background: var(--rh-blue-soft);
  border-color: var(--rh-accent);
}

.filter-box {
  padding: 11px 12px;
  margin-bottom: 0;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.filter-box-head {
  display: flex;
  flex-wrap: wrap;
  align-items: baseline;
  gap: 6px 10px;
  margin-bottom: 8px;
}

.filter-box-title {
  color: var(--rh-ink-2);
  font-size: 11.5px;
  font-weight: 650;
}

.filter-box-hint {
  color: var(--rh-faint);
  font-size: 10.5px;
  line-height: 1.5;
}

.filter-row {
  display: flex;
  gap: 8px;
}

.filter-row > * {
  flex: 1;
  min-width: 0;
}

.rule-hint {
  margin: 7px 2px 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.55;
}

.rule-error {
  margin: 6px 2px 0;
  color: var(--rh-danger-ink);
  font-size: 11.5px;
  line-height: 1.5;
}

.rule-card.is-invalid {
  border-color: var(--rh-danger-border);
  background: var(--rh-danger-soft);
}

.status-reason {
  display: block;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.45;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preview-head-actions {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  justify-content: flex-end;
  gap: 8px;
}

.rule-note {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding: 7px 9px;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.6;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.rule-note .el-icon {
  margin-top: 2px;
  color: var(--rh-accent);
}

.section-label {
  display: flex;
  align-items: baseline;
  gap: 8px;
  margin-bottom: 8px;
}

.section-label > span:first-child {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 600;
}

.section-hint {
  color: var(--rh-faint);
  font-size: 10.5px;
}

.rules-palette-inline {
  display: none;
  margin-top: 14px;
  padding-top: 12px;
  border-top: 1px solid var(--rh-border-soft);
}

.palette-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 6px;
}

.palette-option {
  display: flex;
  flex-direction: column;
  gap: 2px;
  padding: 7px 9px;
  text-align: left;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 6px;
}

.palette-option:hover {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.palette-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
}

.palette-hint {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 10.5px;
  line-height: 1.4;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preset-box {
  margin-top: 14px;
  padding-top: 12px;
  border-top: 1px solid var(--rh-border-soft);
}

.preset-chips {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.preset-chip {
  height: 28px;
  padding: 0 9px;
  color: var(--rh-ink-2);
  font-size: 11.5px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 6px;
  transition: border-color 0.15s ease, background-color 0.15s ease, color 0.15s ease;
}

.preset-chip:hover {
  color: var(--rh-accent);
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.preview-card {
  min-height: 300px;
  scroll-margin-top: 80px;
}

.job-result {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 11px 13px;
  margin-bottom: 14px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 12px;
}

.job-result.is-partial,
.job-result.is-failed,
.job-result.is-undo_partial {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.job-result.is-undone {
  background: var(--rh-surface-2);
  border-color: var(--rh-border);
}

.job-result-icon {
  display: grid;
  place-items: center;
  width: 32px;
  height: 32px;
  flex-shrink: 0;
  color: var(--rh-success-ink);
  font-size: 17px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-success-border);
  border-radius: 9px;
}

.job-result.is-partial .job-result-icon,
.job-result.is-failed .job-result-icon,
.job-result.is-undo_partial .job-result-icon {
  color: var(--rh-warning-ink);
  border-color: var(--rh-warning-border);
}

.job-result.is-undone .job-result-icon {
  color: var(--rh-muted);
  border-color: var(--rh-border);
}

.job-result-copy {
  display: flex;
  flex: 1;
  flex-direction: column;
  gap: 2px;
  min-width: 0;
}

.job-result-copy strong {
  display: flex;
  align-items: center;
  gap: 7px;
  color: var(--rh-ink);
  font-size: 12.5px;
  font-weight: 650;
}

.job-result-id {
  color: var(--rh-muted);
  font-size: 10.5px;
  font-weight: 400;
}

.job-result-copy > span {
  color: var(--rh-muted);
  font-size: 11px;
}

.job-result-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.preview-summary {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 8px;
  margin-bottom: 12px;
}

.preview-tile {
  display: flex;
  flex-direction: column;
  gap: 3px;
  padding: 9px 11px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 10px;
}

.tile-value {
  color: var(--rh-ink);
  font-size: 19px;
  font-weight: 700;
  font-variant-numeric: tabular-nums;
  line-height: 1.15;
}

.tile-label {
  color: var(--rh-muted);
  font-size: 10.5px;
}

.preview-tile.is-ready {
  background: var(--rh-success-soft);
  border-color: var(--rh-success-border);
}

.preview-tile.is-ready .tile-value {
  color: var(--rh-success-ink);
}

.preview-tile.is-conflict {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.preview-tile.is-conflict .tile-value {
  color: var(--rh-warning-ink);
}

.preview-tile.is-error {
  background: var(--rh-danger-soft);
  border-color: var(--rh-danger-border);
}

.preview-tile.is-error .tile-value {
  color: var(--rh-danger-ink);
}

.preview-tile.is-skipped {
  background: var(--rh-surface-2);
  border-color: var(--rh-border-soft);
}

.preview-tile.is-skipped .tile-value {
  color: var(--rh-muted);
}

.preview-alert {
  margin-bottom: 10px;
}

.preview-table-shell {
  position: relative;
}

.preview-actions {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-top: 12px;
}

.execute-hint {
  display: flex;
  align-items: flex-start;
  gap: 5px;
  flex: 1;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.5;
}

.execute-hint .el-icon {
  margin-top: 2px;
  flex-shrink: 0;
  color: var(--rh-success);
}

.preview-empty {
  padding: 40px 18px 34px;
}

:deep(.preview-row-conflict) {
  --el-table-tr-bg-color: var(--rh-row-conflict-bg);
}

:deep(.preview-row-error) {
  --el-table-tr-bg-color: var(--rh-row-error-bg);
}

@media (max-width: 1180px) {
  .workbench-grid {
    grid-template-columns: minmax(0, 1fr);
  }
}

@media (max-width: 900px) {
  .drive-select {
    display: inline-flex;
  }

  .rules-palette-inline {
    display: block;
  }

  .path-row {
    flex-wrap: wrap;
  }

  .path-input {
    flex: 1 1 180px;
  }
}

@media (max-width: 560px) {
  .drive-select {
    width: 100%;
  }

  .file-head-pills {
    width: 100%;
  }

  .rh-card-head {
    flex-wrap: wrap;
  }

  .preview-head-actions {
    width: 100%;
    justify-content: flex-start;
  }
}
</style>
