<script setup lang="ts">
import { computed, onMounted, ref } from "vue";
import { useRouter } from "vue-router";
import { ElMessage } from "element-plus";
import {
  ArrowRight,
  CircleCheck,
  Clock,
  Files,
  FolderOpened,
  MagicStick,
  Refresh,
  Warning,
} from "@element-plus/icons-vue";
import { getDrives, getHealth, listJobs, type DriveInfo, type Health, type JobSummary } from "../api";
import {
  errorText,
  formatBytes,
  formatDate,
  shortenId,
  stateLabel,
  stateType,
} from "../utils";

const router = useRouter();

const loading = ref(true);
const drives = ref<DriveInfo[]>([]);
const jobs = ref<JobSummary[]>([]);
const health = ref<Health | null>(null);

const todayLabel = computed(() =>
  new Intl.DateTimeFormat("zh-CN", {
    year: "numeric",
    month: "long",
    day: "numeric",
    weekday: "long",
  }).format(new Date()),
);

const stats = computed(() => {
  const total = jobs.value.length;
  const succeeded = jobs.value.filter(
    (job) => job.state === "succeeded" || job.state === "undone",
  ).length;
  const attention = jobs.value.filter(
    (job) => job.state === "partial" || job.state === "failed" || job.state === "undo_partial",
  ).length;
  const items = jobs.value.reduce((sum, job) => sum + (job.item_count || 0), 0);
  const totalBytes = drives.value.reduce((sum, drive) => sum + drive.total_bytes, 0);
  const freeBytes = drives.value.reduce((sum, drive) => sum + drive.free_bytes, 0);
  return { total, succeeded, attention, items, totalBytes, freeBytes };
});

const recentJobs = computed(() => jobs.value.slice(0, 6));

const drivesView = computed(() =>
  drives.value.map((drive) => {
    const used = Math.max(0, drive.total_bytes - drive.free_bytes);
    const percent =
      drive.total_bytes > 0 ? Math.min(100, Math.round((used / drive.total_bytes) * 100)) : 0;
    const typeLabel =
      drive.type === "fixed"
        ? "本地磁盘"
        : drive.type === "removable"
          ? "可移动磁盘"
          : drive.type === "remote"
            ? "网络磁盘"
            : drive.type === "cdrom"
              ? "光盘"
              : "磁盘";
    return {
      ...drive,
      used,
      percent,
      displayLabel:
        drive.letter.toUpperCase() === "C"
          ? "系统盘"
          : drive.label || typeLabel,
      level: percent >= 90 ? "danger" : percent >= 78 ? "warning" : "normal",
      typeLabel,
    };
  }),
);

const uptimeLabel = computed(() => {
  if (!health.value) return "—";
  const seconds = Math.max(0, Math.floor(health.value.uptime_s));
  if (seconds < 60) return `${seconds} 秒`;
  if (seconds < 3600) return `${Math.floor(seconds / 60)} 分钟`;
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  return minutes > 0 ? `${hours} 小时 ${minutes} 分钟` : `${hours} 小时`;
});

async function loadAll() {
  loading.value = true;
  const results = await Promise.allSettled([getDrives(), listJobs(100), getHealth()]);
  const [driveResult, jobResult, healthResult] = results;
  if (driveResult.status === "fulfilled") {
    drives.value = driveResult.value;
  } else {
    ElMessage.error(errorText(driveResult.reason));
  }
  if (jobResult.status === "fulfilled") {
    jobs.value = jobResult.value;
  } else {
    ElMessage.error(errorText(jobResult.reason));
  }
  if (healthResult.status === "fulfilled") {
    health.value = healthResult.value;
  }
  loading.value = false;
}

function openJob(job: JobSummary) {
  void router.push({ name: "jobs", query: { job: job.id } });
}

onMounted(loadAll);
</script>

<template>
  <div class="dashboard">
    <div class="dash-toolbar">
      <span class="dash-toolbar-note">{{ todayLabel }} · 本机文件命名任务与执行引擎状态</span>
      <div class="page-head-actions">
        <el-button :icon="Refresh" :loading="loading" @click="loadAll">刷新</el-button>
        <el-button type="primary" :icon="MagicStick" @click="router.push('/workbench')">
          新建重命名任务
        </el-button>
      </div>
    </div>

    <div class="stat-grid">
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">任务记录</span>
          <span class="stat-icon"><el-icon><Files /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.total }}<small>次</small></div>
        <div class="stat-foot">本机最近执行记录</div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">成功任务</span>
          <span class="stat-icon"><el-icon><CircleCheck /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.succeeded }}<small>次</small></div>
        <div class="stat-foot">执行成功或已完整撤销</div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">待关注任务</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.attention }}<small>次</small></div>
        <div class="stat-foot">部分成功、失败或撤销不完整</div>
      </div>
      <div class="stat-card is-violet">
        <div class="stat-top">
          <span class="stat-label">本机磁盘</span>
          <span class="stat-icon"><el-icon><FolderOpened /></el-icon></span>
        </div>
        <div class="stat-value">{{ drives.length }}<small>个</small></div>
        <div class="stat-foot">
          可用 {{ formatBytes(stats.freeBytes) }} / 共 {{ formatBytes(stats.totalBytes) }}
        </div>
      </div>
    </div>

    <div class="dash-grid">
      <section class="rh-card recent-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">最近任务</h3>
            <p class="rh-card-sub">点击任意任务查看逐项结果</p>
          </div>
          <el-button text type="primary" @click="router.push('/jobs')">
            全部任务
            <el-icon class="el-icon--right"><ArrowRight /></el-icon>
          </el-button>
        </div>

        <div v-if="loading" class="recent-loading">
          <el-skeleton :rows="5" animated />
        </div>
        <div v-else-if="recentJobs.length === 0" class="empty-state recent-empty">
          <span class="empty-art"><el-icon><Clock /></el-icon></span>
          <strong>还没有任务记录</strong>
          <p>前往重命名工作台，选择文件、预览改名并执行后，任务会出现在这里。</p>
          <el-button type="primary" plain @click="router.push('/workbench')">开始第一次重命名</el-button>
        </div>
        <div v-else class="table-shell">
          <el-table :data="recentJobs" class="rh-table" @row-click="openJob">
            <el-table-column label="任务编号" width="170">
              <template #default="{ row }">
                <span class="mono job-id">{{ shortenId(row.id) }}</span>
              </template>
            </el-table-column>
            <el-table-column label="状态" width="128">
              <template #default="{ row }">
                <span class="status-tag" :class="`is-${stateType(row.state)}`">
                  {{ stateLabel(row.state) }}
                </span>
              </template>
            </el-table-column>
            <el-table-column label="文件数" width="92">
              <template #default="{ row }">
                <span class="file-count">{{ row.item_count }}</span>
              </template>
            </el-table-column>
            <el-table-column label="创建时间" min-width="170">
              <template #default="{ row }">
                <span class="muted">{{ formatDate(row.created_at) }}</span>
              </template>
            </el-table-column>
            <el-table-column width="54" align="right">
              <template #default>
                <el-icon class="row-arrow"><ArrowRight /></el-icon>
              </template>
            </el-table-column>
          </el-table>
        </div>
      </section>

      <div class="dash-side">
        <section class="rh-card storage-card">
          <div class="rh-card-head is-tight">
            <div>
              <h3 class="rh-card-title">磁盘空间</h3>
            </div>
            <span class="rh-pill">{{ drives.length }} 个磁盘</span>
          </div>
          <div v-if="drivesView.length === 0" class="storage-empty muted">未读取到可用磁盘</div>
          <div v-else class="drive-list">
            <div v-for="drive in drivesView" :key="drive.root" class="drive-row">
              <div class="drive-head">
                <span class="drive-letter">{{ drive.letter }}:</span>
                <span class="drive-label">{{ drive.displayLabel }}</span>
                <span class="drive-free">可用 {{ formatBytes(drive.free_bytes) }}</span>
              </div>
              <div class="usage-bar" :class="`is-${drive.level}`">
                <span :style="{ width: `${drive.percent}%` }"></span>
              </div>
              <div class="drive-meta">
                <span>已用 {{ formatBytes(drive.used) }} / {{ formatBytes(drive.total_bytes) }}</span>
                <span>{{ drive.percent }}%</span>
              </div>
            </div>
          </div>
        </section>

      </div>
    </div>

    <section class="rh-card engine-strip">
      <div class="engine-strip-item">
        <span class="strip-label">执行引擎</span>
        <span class="strip-value">
          <span class="strip-dot" :class="{ 'is-offline': !health }"></span>
          本机服务{{ health ? ` · v${health.version}` : "" }}
        </span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">数据存储</span>
        <span class="strip-value">{{ health?.db === "ok" ? "本机 SQLite" : "未连接" }}</span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">运行时长</span>
        <span class="strip-value">{{ uptimeLabel }}</span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">访问范围</span>
        <span class="strip-value">仅本机</span>
      </div>
    </section>
  </div>
</template>

<style scoped>
.dashboard {
  display: flex;
  flex-direction: column;
  gap: 18px;
}

.dash-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}

.dash-toolbar-note {
  color: var(--rh-muted);
  font-size: 12.5px;
}

.dash-grid {
  display: grid;
  grid-template-columns: minmax(0, 1.55fr) minmax(320px, 1fr);
  gap: 18px;
  align-items: start;
}

.dash-side {
  display: grid;
  gap: 18px;
  min-width: 0;
}

.recent-card {
  min-width: 0;
}

.recent-loading {
  padding: 6px 4px;
}

.recent-empty {
  padding: 44px 18px;
}

.job-id {
  color: var(--rh-ink-2);
  font-weight: 550;
}

.file-count {
  color: var(--rh-ink-2);
  font-weight: 600;
  font-variant-numeric: tabular-nums;
}

.row-arrow {
  color: var(--rh-faint);
  font-size: 14px;
  transition: color 0.16s ease, transform 0.16s ease;
}

.recent-card :deep(.el-table__row) {
  cursor: pointer;
}

.recent-card :deep(.el-table__row:hover) .row-arrow {
  color: var(--rh-accent);
  transform: translateX(2px);
}

.storage-empty {
  padding: 18px 0;
  font-size: 12px;
}

.drive-list {
  display: flex;
  flex-direction: column;
  gap: 15px;
}

.drive-row {
  display: flex;
  flex-direction: column;
  gap: 7px;
}

.drive-head {
  display: flex;
  align-items: baseline;
  gap: 7px;
}

.drive-letter {
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 700;
  font-variant-numeric: tabular-nums;
}

.drive-label {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  color: var(--rh-ink-2);
  font-size: 12px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.drive-free {
  color: var(--rh-muted);
  font-size: 11px;
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

.usage-bar {
  height: 6px;
  overflow: hidden;
  background: var(--rh-surface-3);
  border-radius: 999px;
}

.usage-bar span {
  display: block;
  height: 100%;
  background: #94a3b8;
  border-radius: 999px;
  transition: width 0.4s ease;
}

.usage-bar.is-warning span {
  background: linear-gradient(90deg, #fbbf24, #f59e0b);
}

.usage-bar.is-danger span {
  background: linear-gradient(90deg, #f87171, #dc2626);
}

.drive-meta {
  display: flex;
  justify-content: space-between;
  color: var(--rh-faint);
  font-size: 10.5px;
  font-variant-numeric: tabular-nums;
}

.safety-list {
  display: flex;
  flex-direction: column;
  gap: 14px;
  padding: 0;
  margin: 0;
  list-style: none;
}

.safety-list li {
  display: flex;
  gap: 10px;
  align-items: flex-start;
}

.safety-icon {
  display: grid;
  place-items: center;
  width: 30px;
  height: 30px;
  flex-shrink: 0;
  color: var(--rh-accent);
  font-size: 15px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 9px;
}

.safety-list strong {
  display: block;
  color: var(--rh-ink-2);
  font-size: 12.5px;
  font-weight: 600;
}

.safety-list p {
  margin: 2px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.55;
}

.engine-strip {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 14px;
  padding: 15px 22px;
}

.engine-strip-item {
  display: flex;
  flex-direction: column;
  gap: 4px;
  min-width: 0;
  padding-left: 14px;
  border-left: 1px solid var(--rh-border-soft);
}

.engine-strip-item:first-child {
  padding-left: 0;
  border-left: 0;
}

.strip-label {
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
  letter-spacing: 0.04em;
}

.strip-value {
  display: flex;
  align-items: center;
  gap: 6px;
  overflow: hidden;
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.strip-dot {
  width: 6px;
  height: 6px;
  border-radius: 50%;
  background: var(--rh-success);
  box-shadow: 0 0 0 3px rgba(14, 159, 110, 0.13);
}

.strip-dot.is-offline {
  background: var(--rh-danger);
  box-shadow: 0 0 0 3px rgba(220, 38, 38, 0.13);
}

@media (max-width: 1180px) {
  .dash-grid {
    grid-template-columns: minmax(0, 1fr);
  }

  .engine-strip {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
}

@media (max-width: 860px) {
  .engine-strip {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .page-head {
    flex-direction: column;
    align-items: flex-start;
  }

  .dash-toolbar {
    flex-direction: column;
    align-items: flex-start;
  }
}
</style>
