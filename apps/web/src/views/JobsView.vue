<script setup lang="ts">
import { computed, onMounted, ref } from "vue";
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
  Search,
  Tickets,
  Warning,
} from "@element-plus/icons-vue";
import { clearJobs, getJob, listJobs, undoJob, type Job, type JobSummary } from "../api";
import NameDiff from "../components/NameDiff.vue";
import RuleSummary from "../components/RuleSummary.vue";
import {
  describeCode,
  errorText,
  formatDate,
  getParentPath,
  shortenId,
  stateLabel,
  stateType,
} from "../utils";

type FilterKey = "all" | "success" | "partial" | "failed" | "undone";

const FILTERS: Array<{ key: FilterKey; label: string }> = [
  { key: "all", label: "全部" },
  { key: "success", label: "成功" },
  { key: "partial", label: "部分成功" },
  { key: "failed", label: "失败" },
  { key: "undone", label: "已撤销" },
];

const route = useRoute();
const router = useRouter();

const jobs = ref<JobSummary[]>([]);
const loading = ref(false);
const loadedAt = ref<Date | null>(null);
const filter = ref<FilterKey>("all");
const keyword = ref("");

const drawerOpen = ref(false);
const detailLoading = ref(false);
const detailError = ref("");
const detail = ref<Job | null>(null);
const undoing = ref(false);
const clearing = ref(false);
const activeJobId = ref("");

const counts = computed(() => {
  const result = { total: jobs.value.length, success: 0, partial: 0, failed: 0, undone: 0 };
  for (const job of jobs.value) {
    if (job.state === "succeeded") result.success += 1;
    else if (job.state === "undone") result.undone += 1;
    else if (job.state === "partial" || job.state === "undo_partial") result.partial += 1;
    else if (job.state === "failed") result.failed += 1;
  }
  return result;
});

const detailStats = computed(() => {
  const job = detail.value;
  if (!job) return [];
  const summary = job.summary || {};
  const entries = [
    { key: "done", label: "成功改名", value: summary.done ?? 0 },
    { key: "unchanged", label: "未变化", value: summary.unchanged ?? 0 },
    { key: "failed", label: "失败", value: summary.failed ?? 0 },
    { key: "undone", label: "已撤销", value: summary.undone ?? 0 },
    { key: "undo_failed", label: "撤销失败", value: summary.undo_failed ?? 0 },
    { key: "skipped", label: "已过滤", value: summary.skipped ?? 0 },
  ].filter((entry) => entry.value > 0);
  return entries.length > 0 ? entries : [{ key: "total", label: "文件总数", value: job.items.length }];
});

const detailSourceDir = computed(() => {
  const job = detail.value;
  if (!job) return "";
  if (job.source_dir) return job.source_dir;
  const first = job.items?.[0]?.source || "";
  return first ? getParentPath(first) || "" : "";
});

const filteredJobs = computed(() => {
  const term = keyword.value.trim().toLowerCase();
  return jobs.value.filter((job) => {
    if (filter.value === "success" && job.state !== "succeeded") return false;
    if (filter.value === "undone" && job.state !== "undone") return false;
    if (filter.value === "partial" && job.state !== "partial" && job.state !== "undo_partial") {
      return false;
    }
    if (filter.value === "failed" && job.state !== "failed") return false;
    if (term) {
      const haystack = `${job.id} ${job.source_dir || ""}`.toLowerCase();
      if (!haystack.includes(term)) return false;
    }
    return true;
  });
});

function itemStatusLabel(status: string): string {
  switch (status) {
    case "done":
      return "成功";
    case "failed":
      return "失败";
    case "unchanged":
      return "未变化";
    case "undone":
      return "已撤销";
    case "undo_failed":
      return "撤销失败";
    case "pending":
      return "待处理";
    case "skipped":
      return "已过滤";
    default:
      return status || "未知";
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
    case "skipped":
      return "info";
    default:
      return "info";
  }
}

async function loadJobs() {
  loading.value = true;
  try {
    jobs.value = await listJobs(100);
    loadedAt.value = new Date();
  } catch (error) {
    ElMessage.error(errorText(error));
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
      `将清空全部 ${jobs.value.length} 条任务记录（只删除历史记录，不会改动已改名的文件）。是否继续？`,
      "清空任务记录",
      { confirmButtonText: "清空记录", cancelButtonText: "取消", type: "warning" },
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
    ElMessage.success(`已清空 ${result.deleted} 条任务记录`);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    clearing.value = false;
  }
}

async function loadDetail(jobId: string) {
  if (!jobId) {
    return;
  }
  detailLoading.value = true;
  detailError.value = "";
  try {
    detail.value = await getJob(jobId);
  } catch (error) {
    detail.value = null;
    detailError.value = errorText(error);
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
      `将把该任务的 ${detail.value.items.filter((item) => item.status === "done").length} 个文件恢复为原名；若原路径已被占用则无法恢复。是否继续？`,
      "确认撤销",
      { confirmButtonText: "撤销改名", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(detail.value.id);
    detail.value = job;
    if (job.state === "undone") {
      ElMessage.success("该任务已完整撤销");
    } else if (job.state === "undo_partial") {
      ElMessage.warning("部分项目未能撤销，请检查文件状态");
    }
    await loadJobs();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

async function copyText(value: string, label: string) {
  try {
    await navigator.clipboard.writeText(value);
    ElMessage.success(`${label}已复制`);
  } catch {
    ElMessage.warning("复制失败，请手动选择文本复制");
  }
}

function goWorkbench() {
  void router.push({ name: "files" });
}

onMounted(async () => {
  await loadJobs();
  const jobId = typeof route.query.job === "string" ? route.query.job : "";
  if (jobId) {
    await openDetail(jobId);
  }
});
</script>

<template>
  <div class="jobs-page">
    <div class="stat-grid">
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">任务记录</span>
          <span class="stat-icon"><el-icon><Tickets /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.total }}<small>条</small></div>
        <div class="stat-foot">本机最近执行记录</div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">成功任务</span>
          <span class="stat-icon"><el-icon><CircleCheck /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.success }}<small>条</small></div>
        <div class="stat-foot">所有文件均已按规则改名</div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">部分成功</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.partial }}<small>条</small></div>
        <div class="stat-foot">存在失败项或撤销不完整</div>
      </div>
      <div class="stat-card is-red">
        <div class="stat-top">
          <span class="stat-label">失败任务</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ counts.failed }}<small>条</small></div>
        <div class="stat-foot">本次任务没有成功改名项</div>
      </div>
    </div>

    <section class="rh-card jobs-card">
      <div class="rh-card-head">
        <div>
          <div class="rh-eyebrow">执行记录</div>
          <h3 class="rh-card-title">任务列表</h3>
          <p class="rh-card-sub">
            {{ loadedAt ? `最近刷新 ${loadedAt.toLocaleTimeString("zh-CN", { hour12: false })}` : "正在读取本机任务记录" }}
            · 点击任意任务查看逐项结果
          </p>
        </div>
        <div class="jobs-tools">
          <el-input
            v-model="keyword"
            class="jobs-search"
            placeholder="搜索任务编号或目录"
            clearable
            :prefix-icon="Search"
          />
          <el-button :icon="Refresh" :loading="loading" @click="loadJobs">刷新</el-button>
          <el-button
            :icon="Delete"
            :loading="clearing"
            :disabled="jobs.length === 0"
            @click="clearAllJobs"
          >
            清空记录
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
                  : item.key === "success"
                    ? counts.success
                    : item.key === "partial"
                      ? counts.partial
                      : item.key === "failed"
                        ? counts.failed
                        : counts.undone
              }}
            </span>
          </button>
        </div>
        <span class="filter-result">共 {{ filteredJobs.length }} 条</span>
      </div>

      <div class="table-shell">
        <el-table
          v-loading="loading"
          :data="filteredJobs"
          class="rh-table jobs-table"
          height="446"
          @row-click="openDetail"
        >
          <el-table-column label="任务" width="230">
            <template #default="{ row }">
              <div class="job-id-cell">
                <span class="mono job-id">{{ shortenId(row.id) }}</span>
                <span class="job-dir" :title="row.source_dir || ''">{{ row.source_dir || "—" }}</span>
              </div>
            </template>
          </el-table-column>
          <el-table-column label="状态" width="136">
            <template #default="{ row }">
              <span class="status-tag" :class="`is-${stateType(row.state)}`">
                {{ stateLabel(row.state) }}
              </span>
            </template>
          </el-table-column>
          <el-table-column label="文件数" width="100">
            <template #default="{ row }">
              <span class="file-count">{{ row.item_count }}</span>
            </template>
          </el-table-column>
          <el-table-column label="创建时间" min-width="180">
            <template #default="{ row }">
              <span class="muted">{{ formatDate(row.created_at) }}</span>
            </template>
          </el-table-column>
          <el-table-column width="130" align="right">
            <template #default="{ row }">
              <el-button text type="primary" @click.stop="openDetail(row)">
                查看详情
                <el-icon class="el-icon--right"><ArrowRight /></el-icon>
              </el-button>
            </template>
          </el-table-column>
          <template #empty>
            <div class="empty-state jobs-empty">
              <span class="empty-art">
                <el-icon><Clock /></el-icon>
              </span>
              <strong>{{ jobs.length === 0 ? "还没有任务记录" : "没有符合条件的任务" }}</strong>
              <p v-if="jobs.length === 0">
                前往重命名工作台，选择文件、预览改名并执行后，任务会出现在这里。
              </p>
              <p v-else>调整筛选条件或清空搜索关键字后重试。</p>
              <el-button v-if="jobs.length === 0" type="primary" plain @click="goWorkbench">
                前往重命名工作台
              </el-button>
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
          <div class="rh-eyebrow">任务详情</div>
          <div class="drawer-title">
            <span>任务详情</span>
            <span class="mono drawer-short-id">{{ shortenId(activeJobId) }}</span>
            <span v-if="detail" class="status-tag" :class="`is-${stateType(detail.state)}`">
              {{ stateLabel(detail.state) }}
            </span>
          </div>
          <p v-if="detail" class="drawer-sub">
            创建于 {{ formatDate(detail.created_at) }} · 共 {{ detail.items.length }} 个文件
            <span class="drawer-full-id mono" :title="activeJobId"> · {{ activeJobId }}</span>
          </p>
          <p v-if="detailSourceDir" class="drawer-path">
            <span class="drawer-path-label">源目录</span>
            <span class="drawer-path-value" :title="detailSourceDir">{{ detailSourceDir }}</span>
            <button type="button" class="btn-link" @click="copyText(detailSourceDir, '源目录')">复制</button>
          </p>
          <p v-if="detail && detail.output_mode && detail.output_mode !== 'inplace'" class="drawer-path">
            <span class="drawer-path-label">{{ detail.output_mode === "move" ? "移动到" : "另存到" }}</span>
            <span class="drawer-path-value" :title="detail.output_dir">{{ detail.output_dir }}</span>
            <button type="button" class="btn-link" @click="copyText(detail.output_dir || '', '目标目录')">复制</button>
          </p>
          <p v-if="detail && detail.conflict_policy && detail.conflict_policy !== 'fail'" class="drawer-path">
            <span class="drawer-path-label">冲突处理</span>
            <span class="drawer-path-value">
              {{
                detail.conflict_policy === "skip"
                  ? "目标已存在时跳过"
                  : detail.conflict_policy === "suffix"
                    ? "目标已存在时自动加序号"
                    : "目标已存在时备份后替换"
              }}
            </span>
          </p>
        </div>
        <button type="button" class="icon-button" aria-label="关闭" @click="drawerOpen = false">
          <el-icon><CircleClose /></el-icon>
        </button>
      </div>

      <div v-if="detailLoading" class="drawer-loading">
        <el-skeleton :rows="8" animated />
      </div>

      <div v-else-if="detailError" class="drawer-error">
        <el-alert type="error" :closable="false" show-icon :title="detailError" />
        <el-button @click="loadDetail(activeJobId)">重新加载</el-button>
      </div>

      <template v-else-if="detail">
        <div class="detail-stats">
          <div v-for="stat in detailStats" :key="stat.key" class="detail-stat" :class="`is-${stat.key}`">
            <span class="detail-stat-value">{{ stat.value }}</span>
            <span class="detail-stat-label">{{ stat.label }}</span>
          </div>
        </div>

        <div class="detail-section">
          <div class="section-label">应用规则</div>
          <div v-if="detail.rules.length === 0" class="muted detail-rule-empty">无规则记录</div>
          <div v-else class="detail-rules">
            <span v-for="(rule, index) in detail.rules" :key="index" class="rule-chip">
              <span class="rule-chip-index">{{ index + 1 }}</span>
              <RuleSummary :rule="rule" />
            </span>
          </div>
        </div>

        <div class="detail-section">
          <div class="section-label">逐项结果</div>
          <div class="table-shell">
            <el-table :data="detail.items" row-key="index" class="rh-table detail-table" max-height="330">
              <el-table-column label="原文件名" min-width="150">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" variant="old" />
                </template>
              </el-table-column>
              <el-table-column label="新文件名" min-width="180">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" />
                </template>
              </el-table-column>
              <el-table-column label="状态" width="98">
                <template #default="{ row }">
                  <span class="status-tag" :class="`is-${itemStatusType(row.status)}`">
                    {{ itemStatusLabel(row.status) }}
                  </span>
                </template>
              </el-table-column>
              <el-table-column label="说明" min-width="120">
                <template #default="{ row }">
                  <span v-if="row.code" class="muted detail-code" :title="row.code">{{ describeCode(row.code, row.message) }}</span>
                  <span v-else class="faint">—</span>
                </template>
              </el-table-column>
            </el-table>
          </div>
        </div>

        <div class="drawer-actions">
          <el-button @click="drawerOpen = false">关闭</el-button>
          <div class="spacer"></div>
          <el-button
            v-if="detail.can_undo"
            type="primary"
            :icon="RefreshLeft"
            :loading="undoing"
            @click="undoCurrent"
          >
            撤销该任务
          </el-button>
          <span v-else class="undo-hint">
            <el-icon><CircleCheck /></el-icon>
            {{ detail.state === "undone" ? "该任务已撤销" : "当前没有可撤销的项目" }}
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
  width: 190px;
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

.file-count {
  color: var(--rh-ink-2);
  font-weight: 600;
  font-variant-numeric: tabular-nums;
}

.jobs-table :deep(.el-table__row) {
  cursor: pointer;
}

.jobs-empty {
  padding: 48px 18px;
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

.drawer-sub {
  margin: 5px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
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
  gap: 10px;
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

  .jobs-search {
    width: 100%;
  }
}
</style>
