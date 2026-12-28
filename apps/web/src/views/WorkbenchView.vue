<script setup lang="ts">
import { computed, nextTick, onMounted, ref, watch } from "vue";
import { useRoute } from "vue-router";
import { ElMessage } from "element-plus";
import {
  ArrowDown,
  ArrowUp,
  Delete,
  Document,
  Folder,
  Plus,
  Refresh,
  Search,
  VideoPlay,
} from "@element-plus/icons-vue";
import {
  applyChanges,
  getDrives,
  listDirectory,
  previewChanges,
  undoJob,
  type ApiRule,
  type DirectoryEntry,
  type DriveInfo,
  type Job,
  type PlanResult,
  type RuleType,
} from "../api";
import {
  describeCode,
  driveRootOf,
  errorText,
  formatBytes,
  formatDate,
  formatFileTime,
  getParentPath,
  planStatusLabel,
  planStatusType,
  shortenId,
  stateLabel,
} from "../utils";

interface RuleItem {
  id: string;
  type: RuleType;
  pattern: string;
}

const DEFAULT_PATTERN = "^[0-9]+[-_ ]+";

const route = useRoute();

const drives = ref<DriveInfo[]>([]);
const selectedDrive = ref("");
const pathInput = ref("");
const currentPath = ref("");
const entries = ref<DirectoryEntry[]>([]);
const hasMore = ref(false);
const nextOffset = ref(0);

const loadingDir = ref(false);
const loadingMore = ref(false);
const selectedPaths = ref<string[]>([]);
const rules = ref<RuleItem[]>([createRule("strip_prefix")]);

const previewResult = ref<PlanResult | null>(null);
const previewLoading = ref(false);
const applying = ref(false);
const undoing = ref(false);
const lastJob = ref<Job | null>(null);
const tableRef = ref<any>(null);

let previewSequence = 0;

function createRuleId(): string {
  if (typeof crypto !== "undefined" && "randomUUID" in crypto) {
    return crypto.randomUUID();
  }
  return `rule-${Date.now()}-${Math.random().toString(16).slice(2)}`;
}

function createRule(type: RuleType, pattern?: string): RuleItem {
  return {
    id: createRuleId(),
    type,
    pattern: type === "strip_prefix" ? (pattern ?? DEFAULT_PATTERN) : "",
  };
}

const fileCount = computed(() => entries.value.filter((entry) => !entry.is_directory).length);
const canGoUp = computed(() => getParentPath(currentPath.value) !== null);
const blockerCount = computed(() => {
  const summary = previewResult.value?.summary;
  return summary ? summary.conflict + summary.error : 0;
});

const canExecute = computed(() => {
  const summary = previewResult.value?.summary;
  return Boolean(
    summary &&
      summary.ready > 0 &&
      summary.conflict === 0 &&
      summary.error === 0 &&
      !applying.value,
  );
});

const executeLabel = computed(() => {
  const ready = previewResult.value?.summary.ready ?? 0;
  return ready > 0 ? `执行 ${ready} 项` : "执行";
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
  return `${drive.letter}: ${kind}${label}（可用 ${formatBytes(drive.free_bytes)}）`;
}

function formatEntryDate(filetime: number): string {
  return formatFileTime(filetime);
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

function selectAllFiles() {
  if (fileCount.value === 0) {
    return;
  }
  if (selectedPaths.value.length === fileCount.value) {
    tableRef.value?.clearSelection();
    return;
  }
  for (const entry of entries.value) {
    if (!entry.is_directory) {
      tableRef.value?.toggleRowSelection(entry, true);
    }
  }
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
  if (type !== "strip_prefix" && type !== "parent_name") {
    return;
  }
  rules.value.push(createRule(type));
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
  if (rule.type === "strip_prefix") {
    if (!rule.pattern) {
      rule.pattern = DEFAULT_PATTERN;
    }
  } else {
    rule.pattern = "";
  }
}

function applyControlledPreset() {
  rules.value = [createRule("strip_prefix", DEFAULT_PATTERN)];
}

function rulesToApi(): ApiRule[] {
  return rules.value.map((rule) =>
    rule.type === "strip_prefix"
      ? { type: rule.type, pattern: rule.pattern }
      : { type: rule.type },
  );
}

async function previewChangesClicked() {
  if (selectedPaths.value.length === 0) {
    ElMessage.warning("请先勾选至少一个文件");
    return;
  }
  if (rules.value.length === 0) {
    ElMessage.warning("请至少添加一条规则");
    return;
  }
  const sequence = ++previewSequence;
  previewLoading.value = true;
  try {
    const result = await previewChanges(selectedPaths.value, rulesToApi());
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
  const paths = [...selectedPaths.value];
  const apiRules = rulesToApi();
  applying.value = true;
  try {
    const job = await applyChanges(paths, apiRules);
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

onMounted(async () => {
  try {
    drives.value = await getDrives();
    const queryPath = typeof route.query.path === "string" ? route.query.path : "";
    const initialPath = queryPath || drives.value[0]?.root || "";
    if (!initialPath) {
      ElMessage.warning("没有发现可用磁盘");
      return;
    }
    await openDirectory(initialPath);
  } catch (error) {
    ElMessage.error(errorText(error));
  }
});
</script>

<template>
  <div class="workbench-grid">
    <section class="panel file-panel">
      <div class="panel-head">
        <div>
          <div class="panel-title">选择文件</div>
          <div class="panel-subtitle">从本机磁盘选择要处理的文件；名称列可点击文件夹进入</div>
        </div>
        <span class="panel-meta">{{ selectedPaths.length }} 个文件已选</span>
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
          placeholder="输入文件夹的绝对路径"
          clearable
          @keyup.enter="openCurrentPath"
        >
          <template #prefix>
            <el-icon><Folder /></el-icon>
          </template>
        </el-input>
        <el-button :icon="Search" @click="openCurrentPath">打开</el-button>
        <el-button :icon="Refresh" circle title="刷新当前目录" @click="refreshCurrent" />
      </div>

      <div class="path-nav-row">
        <el-button :icon="ArrowUp" text :disabled="!canGoUp" @click="goUp">上一级</el-button>
        <span class="current-path" :title="currentPath">{{ currentPath || "尚未打开目录" }}</span>
        <div class="spacer"></div>
        <el-button type="primary" link :disabled="fileCount === 0" @click="selectAllFiles">
          全选文件
        </el-button>
      </div>

      <el-table
        ref="tableRef"
        v-loading="loadingDir"
        :data="entries"
        row-key="path"
        height="424"
        class="file-table"
        @selection-change="handleSelectionChange"
      >
        <el-table-column type="selection" width="44" :selectable="isSelectable" />
        <el-table-column label="名称" min-width="300">
          <template #default="{ row }">
            <button
              type="button"
              class="file-name"
              :title="row.name"
              @click="row.is_directory ? openDirectory(row.path) : toggleFileSelection(row)"
            >
              <span class="file-icon" :class="{ folder: row.is_directory }">
                <el-icon>
                  <component :is="row.is_directory ? Folder : Document" />
                </el-icon>
              </span>
              <span class="file-name-text">{{ row.name }}</span>
            </button>
          </template>
        </el-table-column>
        <el-table-column label="类型" width="84">
          <template #default="{ row }">
            <span class="muted-text">{{ row.is_directory ? "文件夹" : "文件" }}</span>
          </template>
        </el-table-column>
        <el-table-column label="大小" width="100">
          <template #default="{ row }">
            <span class="muted-text">{{ row.is_directory ? "—" : formatBytes(row.size) }}</span>
          </template>
        </el-table-column>
        <el-table-column label="修改时间" width="148">
          <template #default="{ row }">
            <span class="muted-text">{{ formatEntryDate(row.modified_filetime) }}</span>
          </template>
        </el-table-column>
        <template #empty>
          <div class="table-empty">
            <el-icon><Folder /></el-icon>
            <strong>还没有可显示的文件</strong>
            <span>选择磁盘或输入路径后点击“打开”。</span>
          </div>
        </template>
      </el-table>

      <div class="list-footer">
        <span>
          {{ hasMore ? `已加载 ${entries.length} 项，还有更多` : `当前目录 ${entries.length} 项` }}
        </span>
        <el-button v-if="hasMore" link type="primary" :loading="loadingMore" @click="loadMore">
          加载更多
        </el-button>
      </div>
    </section>

    <div class="right-column">
      <section class="panel rules-panel">
        <div class="panel-head">
          <div>
            <div class="panel-title">规则流水线</div>
            <div class="panel-subtitle">按从上到下的顺序执行；支持正则与父目录字段</div>
          </div>
          <el-dropdown trigger="click" @command="addRule">
            <el-button type="primary" plain :icon="Plus">添加规则</el-button>
            <template #dropdown>
              <el-dropdown-menu>
                <el-dropdown-item command="strip_prefix">去除前缀（正则）</el-dropdown-item>
                <el-dropdown-item command="parent_name">使用父目录名</el-dropdown-item>
              </el-dropdown-menu>
            </template>
          </el-dropdown>
        </div>

        <div class="rule-list">
          <div v-for="(rule, index) in rules" :key="rule.id" class="rule-card">
            <div class="rule-number">{{ index + 1 }}</div>
            <div class="rule-body">
              <div class="rule-head">
                <el-select
                  v-model="rule.type"
                  class="rule-type"
                  placeholder="规则类型"
                  @change="onRuleTypeChange(rule)"
                >
                  <el-option label="去除前缀（正则）" value="strip_prefix" />
                  <el-option label="使用父目录名" value="parent_name" />
                </el-select>
                <div class="rule-actions">
                  <el-button
                    text
                    circle
                    :icon="ArrowUp"
                    title="上移"
                    :disabled="index === 0"
                    @click="moveRule(index, -1)"
                  />
                  <el-button
                    text
                    circle
                    :icon="ArrowDown"
                    title="下移"
                    :disabled="index === rules.length - 1"
                    @click="moveRule(index, 1)"
                  />
                  <el-button
                    text
                    circle
                    :icon="Delete"
                    title="删除规则"
                    :disabled="rules.length === 1"
                    @click="removeRule(index)"
                  />
                </div>
              </div>

              <el-input
                v-if="rule.type === 'strip_prefix'"
                v-model="rule.pattern"
                class="pattern-input"
                spellcheck="false"
                placeholder="正则，例如 ^[0-9]+[-_ ]+"
                @keyup.enter="previewChangesClicked"
              >
                <template #prefix>正则</template>
              </el-input>
              <div v-else class="rule-note">
                保留扩展名，把文件名替换为父文件夹名称；适合受控图纸、项目资料。
              </div>
            </div>
          </div>
        </div>

        <div class="rule-footer">
          <el-button text type="primary" @click="applyControlledPreset">受控 PDF 预设</el-button>
          <el-button
            type="primary"
            :icon="VideoPlay"
            :loading="previewLoading"
            :disabled="selectedPaths.length === 0"
            @click="previewChangesClicked"
          >
            预览改名
          </el-button>
        </div>
      </section>

      <section class="panel preview-panel">
        <div class="panel-head">
          <div>
            <div class="panel-title">预览与执行</div>
            <div class="panel-subtitle">先看结果，再执行；默认不覆盖已有文件</div>
          </div>
          <span v-if="previewResult" class="panel-meta">
            {{ previewResult.summary.ready }} 项可执行
          </span>
        </div>

        <template v-if="previewResult">
          <div class="summary-grid">
            <div class="summary-card ready">
              <strong>{{ previewResult.summary.ready }}</strong>
              <span>可执行</span>
            </div>
            <div class="summary-card unchanged">
              <strong>{{ previewResult.summary.unchanged }}</strong>
              <span>未变化</span>
            </div>
            <div class="summary-card conflict">
              <strong>{{ previewResult.summary.conflict }}</strong>
              <span>冲突</span>
            </div>
            <div class="summary-card error">
              <strong>{{ previewResult.summary.error }}</strong>
              <span>错误</span>
            </div>
          </div>

          <el-alert
            v-if="blockerCount > 0"
            class="preview-alert"
            type="warning"
            :closable="false"
            show-icon
            :title="`存在 ${blockerCount} 项冲突或错误，执行已禁用`"
            description="请调整规则或取消勾选有问题的文件，再重新预览。"
          />

          <el-table
            :data="previewResult.items"
            row-key="index"
            height="248"
            class="preview-table"
            :row-class-name="previewRowClass"
          >
            <el-table-column label="原文件名" prop="old_name" min-width="130" show-overflow-tooltip />
            <el-table-column label="新文件名" min-width="140" show-overflow-tooltip>
              <template #default="{ row }">
                <span class="new-name" :class="{ changed: row.status === 'ready' }">
                  {{ row.new_name || "—" }}
                </span>
              </template>
            </el-table-column>
            <el-table-column label="状态" width="94">
              <template #default="{ row }">
                <el-tag
                  :type="planStatusType(row.status)"
                  size="small"
                  :title="row.code ? describeCode(row.code, row.message) : planStatusLabel(row.status)"
                >
                  {{ planStatusLabel(row.status) }}
                </el-tag>
              </template>
            </el-table-column>
          </el-table>

          <div class="preview-actions">
            <span class="execute-hint">
              {{ canExecute ? "确认无误后执行，可在下方撤销本次任务。" : "当前没有可执行的项目。" }}
            </span>
            <el-button
              type="primary"
              :loading="applying"
              :disabled="!canExecute"
              @click="executeChanges"
            >
              {{ executeLabel }}
            </el-button>
          </div>
        </template>

        <div v-else class="empty-preview">
          <div class="empty-art">
            <el-icon><VideoPlay /></el-icon>
          </div>
          <strong>还没有预览结果</strong>
          <p>选择文件，配置规则，然后点击“预览改名”。</p>
        </div>

        <div v-if="lastJob" class="last-job" :class="`last-job-${lastJob.state}`">
          <div class="last-job-main">
            <div class="last-job-title">
              {{ stateLabel(lastJob.state) }}
              <span>{{ shortenId(lastJob.id) }}</span>
            </div>
            <div class="last-job-meta">
              完成 {{ lastJob.summary.done ?? 0 }} 项
              <template v-if="lastJob.summary.unchanged">
                · 未变化 {{ lastJob.summary.unchanged }} 项
              </template>
              <template v-if="lastJob.summary.failed">
                · 失败 {{ lastJob.summary.failed }} 项
              </template>
            </div>
          </div>
          <el-button
            v-if="lastJob.can_undo"
            size="small"
            :loading="undoing"
            @click="undoLast"
          >
            撤销本次
          </el-button>
        </div>
      </section>
    </div>
  </div>
</template>

<style scoped>
.workbench-grid {
  display: grid;
  grid-template-columns: minmax(0, 1.34fr) minmax(0, 1fr);
  gap: 16px;
  align-items: start;
}

.right-column {
  display: grid;
  gap: 16px;
  min-width: 0;
}

.path-row {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-bottom: 6px;
}

.drive-select {
  width: 188px;
  flex-shrink: 0;
}

.path-input {
  flex: 1;
  min-width: 180px;
}

.path-nav-row {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-bottom: 10px;
  min-width: 0;
}

.current-path {
  flex: 1;
  min-width: 0;
  padding: 5px 9px;
  overflow: hidden;
  color: var(--rh-ink-soft);
  font-size: 12px;
  font-family: "Cascadia Code", Consolas, "Segoe UI", monospace;
  text-overflow: ellipsis;
  white-space: nowrap;
  background: var(--rh-surface-soft);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.list-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-top: 10px;
  color: var(--rh-muted);
  font-size: 12px;
}

.file-name {
  display: flex;
  align-items: center;
  gap: 9px;
  width: 100%;
  padding: 0;
  color: var(--rh-ink-soft);
  font: inherit;
  text-align: left;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.file-name:hover .file-name-text {
  color: var(--rh-blue);
}

.file-icon {
  display: grid;
  place-items: center;
  flex-shrink: 0;
  width: 28px;
  height: 28px;
  color: var(--rh-muted);
  background: var(--rh-surface-muted);
  border-radius: 8px;
}

.file-icon.folder {
  color: var(--rh-blue);
  background: var(--rh-blue-soft);
}

.file-name-text {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.muted-text {
  color: var(--rh-muted);
  font-size: 12px;
}

.table-empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 7px;
  padding: 38px 0;
  color: var(--rh-muted-light);
}

.table-empty .el-icon {
  color: var(--rh-border);
  font-size: 34px;
}

.table-empty strong {
  color: var(--rh-ink-soft);
  font-size: 13px;
  font-weight: 600;
}

.table-empty span {
  font-size: 12px;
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
  background: var(--rh-card-soft);
  border: 1px solid var(--rh-card-border);
  border-radius: 12px;
}

.rule-number {
  display: grid;
  place-items: center;
  flex-shrink: 0;
  width: 22px;
  height: 22px;
  margin-top: 3px;
  color: var(--rh-blue);
  font-size: 11px;
  font-weight: 700;
  background: var(--rh-blue-soft);
  border-radius: 50%;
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
  width: 188px;
}

.rule-actions {
  display: flex;
  align-items: center;
}

.rule-note {
  padding: 4px 1px;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.rule-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
}

.summary-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 8px;
  margin-bottom: 12px;
}

.summary-card {
  padding: 10px 6px;
  text-align: center;
  background: var(--rh-surface-soft);
  border: 1px solid var(--rh-border-soft);
  border-radius: 10px;
}

.summary-card strong {
  display: block;
  font-size: 19px;
  font-weight: 700;
  line-height: 1.1;
  color: var(--rh-ink-soft);
}

.summary-card span {
  display: block;
  margin-top: 4px;
  color: var(--rh-muted);
  font-size: 11px;
}

.summary-card.ready {
  background: var(--rh-success-soft);
  border-color: var(--rh-success-border);
}

.summary-card.ready strong {
  color: var(--rh-success-ink);
}

.summary-card.conflict {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.summary-card.conflict strong {
  color: var(--rh-warning-ink);
}

.summary-card.error {
  background: var(--rh-danger-soft);
  border-color: var(--rh-danger-border);
}

.summary-card.error strong {
  color: var(--rh-danger-ink);
}

.preview-alert {
  margin-bottom: 10px;
}

.new-name.changed {
  color: var(--rh-blue);
  font-weight: 500;
}

.preview-actions {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-top: 12px;
}

.execute-hint {
  flex: 1;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.45;
}

.empty-preview {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 8px;
  padding: 36px 18px;
  text-align: center;
  background: var(--rh-card-soft);
  border: 1px dashed var(--rh-border);
  border-radius: 12px;
}

.empty-preview .empty-art {
  display: grid;
  place-items: center;
  width: 52px;
  height: 52px;
  color: var(--rh-blue);
  font-size: 25px;
  background: var(--rh-blue-soft);
  border-radius: 50%;
}

.empty-preview strong {
  color: var(--rh-ink-soft);
  font-size: 14px;
}

.empty-preview p {
  margin: 0;
  color: var(--rh-muted);
  font-size: 12px;
}

.last-job {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-top: 14px;
  padding: 12px 14px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 11px;
}

.last-job.partial,
.last-job.failed,
.last-job.undo_partial {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.last-job.undone {
  background: var(--rh-surface-soft);
  border-color: var(--rh-border);
}

.last-job-main {
  min-width: 0;
}

.last-job-title {
  color: var(--rh-success-ink);
  font-size: 13px;
  font-weight: 600;
}

.last-job.partial .last-job-title,
.last-job.failed .last-job-title,
.last-job.undo_partial .last-job-title {
  color: var(--rh-warning-ink);
}

.last-job.undone .last-job-title {
  color: var(--rh-ink-soft);
}

.last-job-title span {
  margin-left: 7px;
  color: var(--rh-muted);
  font-size: 11px;
  font-weight: 400;
  font-family: "Cascadia Code", Consolas, monospace;
}

.last-job-meta {
  margin-top: 4px;
  color: var(--rh-muted);
  font-size: 11px;
}

:deep(.preview-row-conflict) {
  --el-table-tr-bg-color: var(--rh-row-conflict-bg);
}

:deep(.preview-row-error) {
  --el-table-tr-bg-color: var(--rh-row-error-bg);
}

@media (max-width: 1280px) {
  .workbench-grid {
    grid-template-columns: minmax(0, 1.15fr) minmax(0, 1fr);
  }
}

@media (max-width: 1080px) {
  .workbench-grid {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
