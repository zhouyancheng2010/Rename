<script setup lang="ts">
import { computed, onMounted, ref } from "vue";
import { useRouter } from "vue-router";
import { ElMessage } from "element-plus";
import { Clock, Refresh } from "@element-plus/icons-vue";
import { listJobs, type JobSummary } from "../api";
import { errorText, formatDate, shortenId, stateLabel, stateType } from "../utils";

const router = useRouter();
const jobs = ref<JobSummary[]>([]);
const loading = ref(false);
const loadedAt = ref<Date | null>(null);

const counts = computed(() => {
  const result = { total: jobs.value.length, success: 0, partial: 0, failed: 0 };
  for (const job of jobs.value) {
    if (job.state === "succeeded" || job.state === "undone") {
      result.success += 1;
    } else if (job.state === "partial" || job.state === "undo_partial") {
      result.partial += 1;
    } else if (job.state === "failed") {
      result.failed += 1;
    }
  }
  return result;
});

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

function goWorkbench() {
  void router.push("/");
}

onMounted(loadJobs);
</script>

<template>
  <div class="jobs-page">
    <div class="jobs-summary">
      <div class="stat-card stat-total">
        <span class="stat-label">最近任务</span>
        <strong>{{ counts.total }}</strong>
        <span class="stat-hint">最多显示最近 100 条</span>
      </div>
      <div class="stat-card stat-success">
        <span class="stat-label">成功 / 已撤销</span>
        <strong>{{ counts.success }}</strong>
        <span class="stat-hint">执行成功或完整撤销</span>
      </div>
      <div class="stat-card stat-partial">
        <span class="stat-label">部分成功</span>
        <strong>{{ counts.partial }}</strong>
        <span class="stat-hint">存在失败项或撤销不完整</span>
      </div>
      <div class="stat-card stat-failed">
        <span class="stat-label">失败</span>
        <strong>{{ counts.failed }}</strong>
        <span class="stat-hint">本次任务没有成功项</span>
      </div>
    </div>

    <section class="panel jobs-panel">
      <div class="panel-head">
        <div>
          <div class="panel-title">任务记录</div>
          <div class="panel-subtitle">
            {{ loadedAt ? `最近刷新 ${loadedAt.toLocaleTimeString("zh-CN", { hour12: false })}` : "正在读取本机任务记录" }}
          </div>
        </div>
        <el-button :icon="Refresh" :loading="loading" @click="loadJobs">刷新</el-button>
      </div>

      <el-table v-loading="loading" :data="jobs" height="430" class="jobs-table">
        <el-table-column label="任务编号" width="190">
          <template #default="{ row }">
            <el-tooltip :content="row.id" placement="top">
              <span class="job-id">{{ shortenId(row.id) }}</span>
            </el-tooltip>
          </template>
        </el-table-column>
        <el-table-column label="创建时间" width="190">
          <template #default="{ row }">{{ formatDate(row.created_at) }}</template>
        </el-table-column>
        <el-table-column label="状态" width="130">
          <template #default="{ row }">
            <el-tag :type="stateType(row.state)" size="small">{{ stateLabel(row.state) }}</el-tag>
          </template>
        </el-table-column>
        <el-table-column label="文件数" prop="item_count" width="110" />
        <el-table-column label="说明" min-width="240">
          <template #default="{ row }">
            <span class="muted-text">仅本机持久化记录；详细逐项结果请在执行时查看。</span>
          </template>
        </el-table-column>
        <template #empty>
          <div class="jobs-empty">
            <el-icon><Clock /></el-icon>
            <strong>还没有任务记录</strong>
            <p>完成一次预览并执行改名后，任务会出现在这里。</p>
            <el-button type="primary" plain @click="goWorkbench">前往重命名工作台</el-button>
          </div>
        </template>
      </el-table>

      <p class="jobs-note">
        当前 M0 的任务记录只保存任务摘要；如需撤销最近一次任务，请回到“重命名工作台”使用“撤销本次”。
      </p>
    </section>
  </div>
</template>

<style scoped>
.jobs-page {
  display: grid;
  gap: 16px;
}

.jobs-summary {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 14px;
}

.stat-card {
  display: flex;
  flex-direction: column;
  min-height: 128px;
  padding: 17px 18px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 16px;
  box-shadow: var(--rh-shadow);
}

.stat-label {
  color: var(--rh-muted);
  font-size: 12px;
}

.stat-card strong {
  margin-top: 11px;
  color: var(--rh-ink);
  font-size: 30px;
  line-height: 1;
  font-weight: 700;
}

.stat-hint {
  margin-top: auto;
  padding-top: 12px;
  color: var(--rh-muted-light);
  font-size: 11px;
}

.stat-success {
  background: linear-gradient(135deg, var(--rh-surface) 35%, var(--rh-success-soft));
  border-color: var(--rh-success-border);
}

.stat-success strong {
  color: var(--rh-success-ink);
}

.stat-partial {
  background: linear-gradient(135deg, var(--rh-surface) 35%, var(--rh-warning-soft));
  border-color: var(--rh-warning-border);
}

.stat-partial strong {
  color: var(--rh-warning-ink);
}

.stat-failed {
  background: linear-gradient(135deg, var(--rh-surface) 35%, var(--rh-danger-soft));
  border-color: var(--rh-danger-border);
}

.stat-failed strong {
  color: var(--rh-danger-ink);
}

.jobs-panel {
  min-height: 520px;
}

.job-id {
  color: var(--rh-ink-soft);
  font-family: "Cascadia Code", Consolas, monospace;
  font-size: 12px;
}

.muted-text {
  color: var(--rh-muted);
  font-size: 12px;
}

.jobs-empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 9px;
  padding: 44px 0;
}

.jobs-empty .el-icon {
  display: grid;
  place-items: center;
  width: 52px;
  height: 52px;
  color: var(--rh-blue);
  font-size: 25px;
  background: var(--rh-blue-soft);
  border-radius: 50%;
}

.jobs-empty strong {
  color: var(--rh-ink-soft);
  font-size: 14px;
}

.jobs-empty p {
  margin: 0 0 6px;
  color: var(--rh-muted);
  font-size: 12px;
}

.jobs-note {
  margin: 14px 0 0;
  color: var(--rh-muted-light);
  font-size: 12px;
  line-height: 1.6;
}

@media (max-width: 1080px) {
  .jobs-summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
