<script setup lang="ts">
import { computed, nextTick, onMounted, ref, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { ElMessage } from "element-plus";
import {
  ArrowDown,
  ArrowRight,
  ArrowUp,
  CircleCheck,
  Clock,
  Delete,
  Document,
  Folder,
  FolderOpened,
  MagicStick,
  Operation,
  Plus,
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
import { findPreset, RULE_PRESETS, type PresetRule } from "../presets";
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
const selectedPaths = ref<string[]>([]);
const externalPaths = ref<string[]>([]);
const rules = ref<RuleItem[]>([createRule("strip_prefix")]);
const presetSelection = ref("");
const filterInclude = ref("");
const filterExclude = ref("");
const ruleTypeMenu = computed(() =>
  RULE_TYPE_GROUPS.flatMap((group, groupIndex) =>
    group.options.map((option, optionIndex) => ({
      ...option,
      divided: groupIndex > 0 && optionIndex === 0,
    })),
  ),
);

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

const currentStep = computed(() => {
  if (previewResult.value) {
    return 3;
  }
  if (effectiveSelectedPaths.value.length > 0) {
    return 2;
  }
  return 1;
});

const steps = computed(() => [
  {
    index: 1,
    title: "选择文件",
    description: currentPath.value ? `当前目录 ${filteredEntries.value.length} 项` : "浏览本机磁盘并勾选文件",
  },
  {
    index: 2,
    title: "配置规则",
    description: `${rules.value.length} 条规则，按顺序应用`,
  },
  {
    index: 3,
    title: "预览与执行",
    description: previewResult.value
      ? `${previewResult.value.summary.ready} 项可执行`
      : "确认新名称后再执行",
  },
]);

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

const previewItems = computed(() => previewResult.value?.items ?? []);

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

function handleSelectionChange(rows: DirectoryEntry[]) {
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
  tableRef.value?.clearSelection();
  selectedPaths.value = [];
  invalidatePreview();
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

function addRule(command: string | number | object) {
  const type = String(command);
  const known = RULE_TYPE_GROUPS.some((group) =>
    group.options.some((option) => option.value === type),
  );
  if (!known) {
    return;
  }
  rules.value.push(createRule(type as RuleType));
}

function removeRule(index: number) {
  if (rules.value.length <= 1) {
    return;
  }
  rules.value.splice(index, 1);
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

function onRuleTypeChange(rule: RuleItem) {
  const defaults = createRule(rule.type);
  Object.assign(rule, defaults, { id: rule.id });
}

function applyPresetById(presetId: string | number | object) {
  const preset = findPreset(String(presetId));
  if (!preset) {
    return;
  }
  rules.value = rulesFromPreset(preset.rules);
  presetSelection.value = "";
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

watch(
  rules,
  () => {
    invalidatePreview();
  },
  { deep: true },
);

watch(selectedPaths, () => {
  invalidatePreview();
});

watch(externalPaths, () => {
  invalidatePreview();
});

watch([filterInclude, filterExclude], () => {
  invalidatePreview();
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

onMounted(async () => {
  try {
    drives.value = await getDrives();
    const presetId = typeof route.query.preset === "string" ? route.query.preset : "";
    const preset = presetId ? findPreset(presetId) : undefined;
    if (preset) {
      rules.value = rulesFromPreset(preset.rules);
      ElMessage.success(`已应用模板：${preset.name}`);
    }
    let handledSelection = false;
    if (route.query.selection === "1") {
      handledSelection = await applyPendingSelection();
    }
    const queryPath = typeof route.query.path === "string" ? route.query.path : "";
    if (queryPath) {
      await openDirectory(queryPath);
    } else if (!handledSelection && !currentPath.value) {
      const initialPath = drives.value[0]?.root || "";
      if (!initialPath) {
        ElMessage.warning("没有发现可用磁盘");
      } else {
        await openDirectory(initialPath);
      }
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  }
});
</script>

<template>
  <div class="workbench">
    <section class="stepper-card">
      <div class="stepper">
        <template v-for="(step, index) in steps" :key="step.index">
          <div
            class="step"
            :class="{
              'is-active': currentStep === step.index,
              'is-done': currentStep > step.index,
            }"
          >
            <span class="step-index">
              <el-icon v-if="currentStep > step.index"><CircleCheck /></el-icon>
              <template v-else>{{ step.index }}</template>
            </span>
            <span class="step-copy">
              <span class="step-title">{{ step.title }}</span>
              <span class="step-desc">{{ step.description }}</span>
            </span>
          </div>
          <span v-if="index < steps.length - 1" class="step-line" :class="{ 'is-done': currentStep > step.index }"></span>
        </template>
      </div>
      <div class="stepper-note">
        <el-icon><Operation /></el-icon>
        预览与执行使用同一套 C++ 规则引擎
      </div>
    </section>

    <div class="workbench-grid">
      <section class="rh-card file-card">
        <div class="rh-card-head">
          <div>
            <div class="rh-eyebrow">步骤 01</div>
            <h3 class="rh-card-title">选择文件</h3>
            <p class="rh-card-sub">浏览本机磁盘；点击文件夹进入，勾选需要处理的文件</p>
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
            height="432"
            class="rh-table file-table"
            @selection-change="handleSelectionChange"
          >
            <el-table-column type="selection" width="46" :selectable="isSelectable" />
            <el-table-column label="名称" min-width="250">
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
            <el-table-column label="类型" width="76">
              <template #default="{ row }">
                <span class="cell-muted">{{ row.is_directory ? "文件夹" : "文件" }}</span>
              </template>
            </el-table-column>
            <el-table-column label="大小" width="88" align="right">
              <template #default="{ row }">
                <span class="cell-muted cell-num">{{ row.is_directory ? "—" : formatBytes(row.size) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="修改时间" width="138">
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

      <div class="side-column">
        <section class="rh-card rules-card">
          <div class="rh-card-head">
            <div>
              <div class="rh-eyebrow">步骤 02</div>
              <h3 class="rh-card-title">规则流水线</h3>
              <p class="rh-card-sub">按从上到下的顺序依次应用，可调整顺序或增删规则</p>
            </div>
            <el-dropdown trigger="click" @command="addRule">
              <el-button type="primary" plain :icon="Plus">添加规则</el-button>
              <template #dropdown>
                <el-dropdown-menu>
                  <el-dropdown-item
                    v-for="option in ruleTypeMenu"
                    :key="option.value"
                    :command="option.value"
                    :divided="option.divided"
                  >
                    {{ option.label }}
                  </el-dropdown-item>
                </el-dropdown-menu>
              </template>
            </el-dropdown>
          </div>

          <div class="rule-list">
            <div v-for="(rule, index) in rules" :key="rule.id" class="rule-card">
              <div class="rule-rail">
                <span class="rule-index">{{ index + 1 }}</span>
                <span v-if="index < rules.length - 1" class="rule-connector"></span>
              </div>
              <div class="rule-body">
                <div class="rule-head">
                  <el-select
                    v-model="rule.type"
                    class="rule-type"
                    placeholder="规则类型"
                    @change="onRuleTypeChange(rule)"
                  >
                    <el-option-group
                      v-for="group in RULE_TYPE_GROUPS"
                      :key="group.label"
                      :label="group.label"
                    >
                      <el-option
                        v-for="option in group.options"
                        :key="option.value"
                        :label="option.label"
                        :value="option.value"
                      />
                    </el-option-group>
                  </el-select>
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

                <template v-if="rule.type === 'strip_prefix' || rule.type === 'strip_suffix'">
                  <el-input
                    v-model="rule.pattern"
                    class="pattern-input mono"
                    spellcheck="false"
                    :placeholder="rule.type === 'strip_prefix' ? '正则，例如 ^[0-9]+[-_ ]+' : '正则，例如 [-_ ]v[0-9]+$'"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">正则</span></template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'find_replace'">
                  <div class="field-row">
                    <el-input
                      v-model="rule.search"
                      placeholder="查找内容"
                      clearable
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="field-prefix">查找</span></template>
                    </el-input>
                    <el-input
                      v-model="rule.replace"
                      placeholder="替换为（可留空）"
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
                    placeholder="正则，例如 ^([0-9]+)-(.+)$"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">正则</span></template>
                  </el-input>
                  <el-input
                    v-model="rule.replacement"
                    class="pattern-input mono field-gap"
                    spellcheck="false"
                    placeholder="替换模板，例如 $2-$1"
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
                  />
                  <div class="template-vars">
                    <button
                      v-for="item in TEMPLATE_HINTS"
                      :key="item.token"
                      type="button"
                      class="template-var"
                      :title="item.desc"
                      @click="rule.text = rule.text + item.token"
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
                placeholder="包含，例如 *.pdf;*.docx"
                clearable
              >
                <template #prefix><span class="pattern-prefix">包含</span></template>
              </el-input>
              <el-input
                v-model="filterExclude"
                placeholder="排除，例如 ~$*;*.tmp"
                clearable
              >
                <template #prefix><span class="pattern-prefix">排除</span></template>
              </el-input>
            </div>
          </div>

          <div class="rules-footer">
            <el-select
              class="preset-select"
              v-model="presetSelection"
              placeholder="套用规则模板"
              @change="applyPresetById"
            >
              <el-option
                v-for="preset in RULE_PRESETS"
                :key="preset.id"
                :label="preset.name"
                :value="preset.id"
              />
            </el-select>
            <div class="spacer"></div>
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
        </section>

        <section class="rh-card preview-card">
          <div class="rh-card-head">
            <div>
              <div class="rh-eyebrow">步骤 03</div>
              <h3 class="rh-card-title">预览与执行</h3>
              <p class="rh-card-sub">先核对每个新名称；存在冲突或错误时不会执行</p>
            </div>
            <span v-if="previewResult" class="rh-pill" :class="blockerCount > 0 ? 'is-warning' : 'is-success'">
              {{ blockerCount > 0 ? `${blockerCount} 项需处理` : `${previewResult.summary.ready} 项可执行` }}
            </span>
            <span v-else class="rh-pill">等待预览</span>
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
                height="252"
                class="rh-table preview-table"
                :row-class-name="previewRowClass"
              >
                <el-table-column label="原文件名" prop="old_name" min-width="126" show-overflow-tooltip />
                <el-table-column label="新文件名（变更高亮）" min-width="170">
                  <template #default="{ row }">
                    <NameDiff :old-name="row.old_name" :new-name="row.new_name" />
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

            <div class="preview-actions">
              <span class="execute-hint">
                <el-icon><CircleCheck /></el-icon>
                {{
                  canExecute
                    ? "核对无误后执行；执行完成后可在上方撤销本次任务。"
                    : "当前没有可执行的项目，请调整规则或选择。"
                }}
              </span>
              <el-button
                type="primary"
                size="large"
                :loading="applying"
                :disabled="!canExecute"
                @click="executeChanges"
              >
                {{ executeLabel }}
              </el-button>
            </div>
          </template>

          <div v-else class="empty-state preview-empty">
            <span class="empty-art"><el-icon><MagicStick /></el-icon></span>
            <strong>还没有预览结果</strong>
            <p>勾选文件并配置规则后点击“预览改名”，这里会显示每个文件的新名称与冲突情况。</p>
            <div class="preview-empty-steps">
              <span><b>1</b> 选择文件</span>
              <el-icon><ArrowRight /></el-icon>
              <span><b>2</b> 配置规则</span>
              <el-icon><ArrowRight /></el-icon>
              <span><b>3</b> 预览执行</span>
            </div>
          </div>
        </section>
      </div>
    </div>
  </div>
</template>

<style scoped>
.workbench {
  display: flex;
  flex-direction: column;
  gap: 16px;
}

.stepper-card {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 20px;
  padding: 13px 20px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 14px;
  box-shadow: var(--rh-shadow-sm);
}

.stepper {
  display: flex;
  align-items: center;
  gap: 10px;
  min-width: 0;
}

.step {
  display: flex;
  align-items: center;
  gap: 9px;
  min-width: 0;
}

.step-index {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  flex-shrink: 0;
  color: var(--rh-faint);
  font-size: 11.5px;
  font-weight: 700;
  font-variant-numeric: tabular-nums;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 50%;
  transition: all 0.18s ease;
}

.step.is-active .step-index {
  color: #fff;
  background: linear-gradient(180deg, #5a8cff, var(--rh-accent));
  border-color: var(--rh-accent-strong);
  box-shadow: 0 6px 14px -8px rgba(47, 107, 255, 0.8);
}

.step.is-done .step-index {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
  border-color: var(--rh-success-border);
  font-size: 14px;
}

.step-copy {
  display: flex;
  flex-direction: column;
  line-height: 1.3;
  min-width: 0;
}

.step-title {
  color: var(--rh-muted);
  font-size: 12.5px;
  font-weight: 600;
  white-space: nowrap;
}

.step.is-active .step-title {
  color: var(--rh-ink);
}

.step-desc {
  color: var(--rh-faint);
  font-size: 10.5px;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.step-line {
  width: 34px;
  height: 1px;
  flex-shrink: 0;
  background: var(--rh-border);
}

.step-line.is-done {
  background: var(--rh-success-border);
}

.stepper-note {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.stepper-note .el-icon {
  color: var(--rh-accent);
}

.workbench-grid {
  display: grid;
  grid-template-columns: minmax(0, 1.28fr) minmax(0, 1fr);
  gap: 16px;
  align-items: start;
}

.side-column {
  display: grid;
  gap: 16px;
  min-width: 0;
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
  border-radius: 12px;
  transition: border-color 0.16s ease, box-shadow 0.16s ease;
}

.rule-card:hover {
  border-color: var(--rh-border);
  box-shadow: 0 6px 18px -14px rgba(16, 24, 40, 0.3);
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
  border-radius: 8px;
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

.rule-type {
  width: 190px;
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
  margin-bottom: 12px;
  background: var(--rh-surface-2);
  border: 1px dashed var(--rh-border);
  border-radius: 11px;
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

.rules-footer {
  display: flex;
  align-items: center;
  gap: 8px;
}

.preset-select {
  width: 178px;
}

.preview-card {
  min-height: 300px;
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

.preview-empty-steps {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-top: 10px;
  padding: 7px 12px;
  color: var(--rh-muted);
  font-size: 11px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 999px;
}

.preview-empty-steps span {
  display: inline-flex;
  align-items: center;
  gap: 4px;
}

.preview-empty-steps b {
  display: inline-grid;
  place-items: center;
  width: 16px;
  height: 16px;
  color: var(--rh-accent-strong);
  font-size: 9.5px;
  font-weight: 700;
  background: var(--rh-accent-soft);
  border-radius: 50%;
}

.preview-empty-steps .el-icon {
  color: var(--rh-faint);
  font-size: 11px;
}

:deep(.preview-row-conflict) {
  --el-table-tr-bg-color: var(--rh-row-conflict-bg);
}

:deep(.preview-row-error) {
  --el-table-tr-bg-color: var(--rh-row-error-bg);
}

@media (max-width: 1460px) {
  .workbench-grid {
    grid-template-columns: minmax(0, 1fr);
  }
}

@media (max-width: 1320px) {
  .stepper-note {
    display: none;
  }
}
</style>
