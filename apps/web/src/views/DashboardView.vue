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
import { locale, t } from "../i18n";

const router = useRouter();

const loading = ref(true);
const drives = ref<DriveInfo[]>([]);
const jobs = ref<JobSummary[]>([]);
const health = ref<Health | null>(null);

const todayLabel = computed(() =>
  new Intl.DateTimeFormat(locale.value === "en" ? "en-US" : "zh-CN", {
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
        ? t("dashboard.drive.fixed")
        : drive.type === "removable"
          ? t("dashboard.drive.removable")
          : drive.type === "remote"
            ? t("dashboard.drive.remote")
            : drive.type === "cdrom"
              ? t("dashboard.drive.cdrom")
              : t("dashboard.drive.disk");
    return {
      ...drive,
      used,
      percent,
      displayLabel:
        drive.letter.toUpperCase() === "C"
          ? t("dashboard.drive.system")
          : drive.label || typeLabel,
      level: percent >= 90 ? "danger" : percent >= 78 ? "warning" : "normal",
      typeLabel,
    };
  }),
);

const uptimeLabel = computed(() => {
  if (!health.value) return "—";
  const seconds = Math.max(0, Math.floor(health.value.uptime_s));
  if (seconds < 60) return t("time.seconds", { n: seconds });
  if (seconds < 3600) return t("time.minutes", { n: Math.floor(seconds / 60) });
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  return minutes > 0 ? t("time.hoursMinutes", { h: hours, m: minutes }) : t("time.hours", { h: hours });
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
      <span class="dash-toolbar-note">{{ todayLabel }} · {{ t("dashboard.toolbarNote") }}</span>
      <div class="page-head-actions">
        <el-button :icon="Refresh" :loading="loading" @click="loadAll">{{ t("dashboard.refresh") }}</el-button>
        <el-button type="primary" :icon="MagicStick" @click="router.push('/workbench')">
          {{ t("dashboard.newTask") }}
        </el-button>
      </div>
    </div>

    <div class="stat-grid">
      <div class="stat-card is-blue">
        <div class="stat-top">
          <span class="stat-label">{{ t("dashboard.stat.total") }}</span>
          <span class="stat-icon"><el-icon><Files /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.total }}<small>{{ t("dashboard.unit.times") }}</small></div>
        <div class="stat-foot">{{ t("dashboard.stat.totalFoot") }}</div>
      </div>
      <div class="stat-card is-green">
        <div class="stat-top">
          <span class="stat-label">{{ t("dashboard.stat.success") }}</span>
          <span class="stat-icon"><el-icon><CircleCheck /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.succeeded }}<small>{{ t("dashboard.unit.times") }}</small></div>
        <div class="stat-foot">{{ t("dashboard.stat.successFoot") }}</div>
      </div>
      <div class="stat-card is-amber">
        <div class="stat-top">
          <span class="stat-label">{{ t("dashboard.stat.attention") }}</span>
          <span class="stat-icon"><el-icon><Warning /></el-icon></span>
        </div>
        <div class="stat-value">{{ stats.attention }}<small>{{ t("dashboard.unit.times") }}</small></div>
        <div class="stat-foot">{{ t("dashboard.stat.attentionFoot") }}</div>
      </div>
      <div class="stat-card is-violet">
        <div class="stat-top">
          <span class="stat-label">{{ t("dashboard.stat.drives") }}</span>
          <span class="stat-icon"><el-icon><FolderOpened /></el-icon></span>
        </div>
        <div class="stat-value">{{ drives.length }}<small>{{ t("dashboard.unit.drives") }}</small></div>
        <div class="stat-foot">
          {{ t("dashboard.stat.freeOf", { free: formatBytes(stats.freeBytes), total: formatBytes(stats.totalBytes) }) }}
        </div>
      </div>
    </div>

    <div class="dash-grid">
      <section class="rh-card recent-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">{{ t("dashboard.recent.title") }}</h3>
            <p class="rh-card-sub">{{ t("dashboard.recent.subtitle") }}</p>
          </div>
          <el-button text type="primary" @click="router.push('/jobs')">
            {{ t("dashboard.recent.all") }}
            <el-icon class="el-icon--right"><ArrowRight /></el-icon>
          </el-button>
        </div>

        <div v-if="loading" class="recent-loading">
          <el-skeleton :rows="5" animated />
        </div>
        <div v-else-if="recentJobs.length === 0" class="empty-state recent-empty">
          <span class="empty-art"><el-icon><Clock /></el-icon></span>
          <strong>{{ t("dashboard.empty.title") }}</strong>
          <p>{{ t("dashboard.empty.body") }}</p>
          <el-button type="primary" plain @click="router.push('/workbench')">{{ t("dashboard.empty.action") }}</el-button>
        </div>
        <div v-else class="table-shell">
          <el-table :data="recentJobs" class="rh-table" @row-click="openJob">
            <el-table-column :label="t('dashboard.col.id')" width="170">
              <template #default="{ row }">
                <span class="mono job-id">{{ shortenId(row.id) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('dashboard.col.status')" width="128">
              <template #default="{ row }">
                <span class="status-tag" :class="`is-${stateType(row.state)}`">
                  {{ stateLabel(row.state) }}
                </span>
              </template>
            </el-table-column>
            <el-table-column :label="t('dashboard.col.files')" width="92">
              <template #default="{ row }">
                <span class="file-count">{{ row.item_count }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('dashboard.col.created')" min-width="170">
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
              <h3 class="rh-card-title">{{ t("dashboard.storage.title") }}</h3>
            </div>
            <span class="rh-pill">{{ t("dashboard.storage.count", { n: drives.length }) }}</span>
          </div>
          <div v-if="drivesView.length === 0" class="storage-empty muted">{{ t("dashboard.storage.empty") }}</div>
          <div v-else class="drive-list">
            <div v-for="drive in drivesView" :key="drive.root" class="drive-row">
              <div class="drive-head">
                <span class="drive-letter">{{ drive.letter }}:</span>
                <span class="drive-label">{{ drive.displayLabel }}</span>
                <span class="drive-free">{{ t("dashboard.storage.free", { free: formatBytes(drive.free_bytes) }) }}</span>
              </div>
              <div class="usage-bar" :class="`is-${drive.level}`">
                <span :style="{ width: `${drive.percent}%` }"></span>
              </div>
              <div class="drive-meta">
                <span>{{ t("dashboard.storage.used", { used: formatBytes(drive.used), total: formatBytes(drive.total_bytes) }) }}</span>
                <span>{{ drive.percent }}%</span>
              </div>
            </div>
          </div>
        </section>

      </div>
    </div>

    <section class="rh-card engine-strip">
      <div class="engine-strip-item">
        <span class="strip-label">{{ t("dashboard.engine.title") }}</span>
        <span class="strip-value">
          <span class="strip-dot" :class="{ 'is-offline': !health }"></span>
          {{ t("dashboard.engine.service", { version: health ? ` · v${health.version}` : "" }) }}
        </span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">{{ t("dashboard.engine.storage") }}</span>
        <span class="strip-value">{{ health?.db === "ok" ? t("dashboard.engine.sqlite") : t("dashboard.engine.disconnected") }}</span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">{{ t("dashboard.engine.uptime") }}</span>
        <span class="strip-value">{{ uptimeLabel }}</span>
      </div>
      <div class="engine-strip-item">
        <span class="strip-label">{{ t("dashboard.engine.scope") }}</span>
        <span class="strip-value">{{ t("dashboard.engine.localOnly") }}</span>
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
