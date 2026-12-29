<script setup lang="ts">
import { computed, onMounted, ref, watch } from "vue";
import { RouterLink, RouterView, useRoute, useRouter } from "vue-router";
import {
  Clock,
  Collection,
  DataBoard,
  Files,
  Lock,
  Moon,
  Refresh,
  Sunny,
} from "@element-plus/icons-vue";
import { getDrives, getHealth, listJobs, type DriveInfo, type Health, type RuleType } from "./api";
import { RULE_LABELS, RULE_TYPE_GROUPS } from "./rules";
import { theme, toggleTheme } from "./theme";
import { formatBytes } from "./utils";
import { pendingPath, pendingRuleType, workbenchPath } from "./workbenchState";

const route = useRoute();
const router = useRouter();
const health = ref<Health | null>(null);
const healthState = ref<"checking" | "online" | "offline">("checking");
const jobCount = ref<number | null>(null);
const drives = ref<DriveInfo[]>([]);
const drivesLoading = ref(false);

const ruleOptions = RULE_TYPE_GROUPS.flatMap((group) =>
  group.options.map((option) => ({
    value: option.value,
    short: RULE_LABELS[option.value],
    hint: option.hint,
  })),
);

const activeDrive = computed(() => {
  if (route.name !== "workbench") {
    return "";
  }
  const path = workbenchPath.value.toLowerCase();
  return drives.value.find((drive) => path.startsWith(drive.root.toLowerCase()))?.root || "";
});

const healthLabel = computed(() => {
  if (healthState.value === "online") {
    return "本机服务正常";
  }
  if (healthState.value === "offline") {
    return "本机服务离线";
  }
  return "正在连接";
});

const healthClass = computed(() => ({
  "is-online": healthState.value === "online",
  "is-offline": healthState.value === "offline",
  "is-checking": healthState.value === "checking",
}));

const healthTooltip = computed(() => {
  if (!health.value) {
    return "正在连接本机 C++ Local Hub";
  }
  return `Local Hub ${health.value.version} · commit ${health.value.git_commit} · 运行 ${Math.floor(health.value.uptime_s / 60)} 分钟`;
});

const versionLabel = computed(() => (health.value?.version ? `v${health.value.version}` : "v0.1.0"));

const pageTitle = computed(() => route.meta.title ?? "RenameHub");
const pageSubtitle = computed(() => route.meta.subtitle ?? "");

async function refreshHealth() {
  try {
    health.value = await getHealth();
    healthState.value = "online";
  } catch {
    healthState.value = "offline";
  }
}

async function refreshJobCount() {
  try {
    const jobs = await listJobs(100);
    jobCount.value = jobs.length;
  } catch {
    jobCount.value = null;
  }
}

async function loadDrives() {
  drivesLoading.value = true;
  try {
    drives.value = await getDrives();
  } catch {
    drives.value = [];
  } finally {
    drivesLoading.value = false;
  }
}

function openDrive(root: string) {
  pendingPath.value = root;
  if (route.name !== "workbench") {
    void router.push({ name: "workbench" });
  }
}

function addRuleFromSidebar(type: RuleType) {
  pendingRuleType.value = type;
  if (route.name !== "workbench") {
    void router.push({ name: "workbench" });
  }
}

function driveLabel(drive: DriveInfo) {
  if (drive.letter.toUpperCase() === "C") {
    return "系统盘";
  }
  return drive.label || (drive.type === "fixed" ? "本地磁盘" : "磁盘");
}

onMounted(() => {
  void refreshHealth();
  void refreshJobCount();
  void loadDrives();
});

watch(
  () => route.name,
  () => {
    void refreshHealth();
    void refreshJobCount();
    void loadDrives();
  },
);
</script>

<template>
  <div class="app-shell">
    <aside class="sidebar">
      <div class="brand">
        <img class="brand-mark" src="/assets/pku-emblem.png" alt="北京大学校徽" width="38" height="38" />
        <div>
          <div class="brand-name">RenameHub</div>
          <div class="brand-tag">北京大学 · 文件命名治理平台</div>
        </div>
      </div>

      <div class="nav-section-label">工作台</div>
      <nav class="nav" aria-label="主导航">
        <RouterLink to="/" class="nav-item">
          <span class="nav-icon"><el-icon><DataBoard /></el-icon></span>
          <span class="nav-label">总览</span>
        </RouterLink>
        <RouterLink to="/workbench" class="nav-item">
          <span class="nav-icon"><el-icon><Files /></el-icon></span>
          <span class="nav-label">重命名工作台</span>
        </RouterLink>
        <RouterLink to="/jobs" class="nav-item">
          <span class="nav-icon"><el-icon><Clock /></el-icon></span>
          <span class="nav-label">任务记录</span>
          <span v-if="jobCount !== null && jobCount > 0" class="nav-count">{{ jobCount }}</span>
        </RouterLink>
      </nav>

      <div class="nav-section-label">资源</div>
      <nav class="nav" aria-label="资源导航">
        <RouterLink to="/templates" class="nav-item">
          <span class="nav-icon"><el-icon><Collection /></el-icon></span>
          <span class="nav-label">规则模板</span>
        </RouterLink>
      </nav>

      <section class="sidebar-section sidebar-tools" aria-label="规则工具">
        <div class="sidebar-section-head">
          <span>规则工具</span>
          <span class="sidebar-section-hint">点击添加</span>
        </div>
        <div class="sidebar-tool-grid">
          <button
            v-for="option in ruleOptions"
            :key="option.value"
            type="button"
            class="sidebar-tool"
            :title="option.hint"
            @click="addRuleFromSidebar(option.value)"
          >
            {{ option.short }}
          </button>
        </div>
      </section>

      <section class="sidebar-section sidebar-drives" aria-label="本机磁盘">
        <div class="sidebar-section-head">
          <span>本机磁盘</span>
          <button
            type="button"
            class="sidebar-refresh"
            aria-label="刷新磁盘列表"
            title="刷新磁盘列表"
            :disabled="drivesLoading"
            @click="loadDrives"
          >
            <el-icon :class="{ 'is-loading': drivesLoading }"><Refresh /></el-icon>
          </button>
        </div>
        <div v-if="drives.length === 0" class="sidebar-empty">未读取到可用磁盘</div>
        <div v-else class="sidebar-drive-list">
          <button
            v-for="drive in drives"
            :key="drive.root"
            type="button"
            class="sidebar-drive"
            :class="{ 'is-active': activeDrive === drive.root }"
            :title="`${drive.letter}: ${driveLabel(drive)} · 可用 ${formatBytes(drive.free_bytes)} · 在重命名工作台中打开`"
            @click="openDrive(drive.root)"
          >
            <span class="sidebar-drive-letter">{{ drive.letter }}:</span>
            <span class="sidebar-drive-label">{{ driveLabel(drive) }}</span>
            <span class="sidebar-drive-free">{{ formatBytes(drive.free_bytes) }}</span>
          </button>
        </div>
      </section>

      <div class="sidebar-spacer"></div>

      <div class="engine-card">
        <div class="engine-head">
          <span class="engine-dot" :class="{ 'is-offline': healthState === 'offline' }"></span>
          <span class="engine-name">本机服务</span>
          <span class="engine-state">{{ healthState === "online" ? "运行中" : healthState === "offline" ? "未连接" : "检测中" }}</span>
        </div>
        <div class="engine-meta">
          <span>版本 <b>{{ versionLabel }}</b></span>
          <span>文件内容不出本机</span>
        </div>
      </div>

      <div class="sidebar-footer">
        <span>{{ versionLabel }}</span>
        <span><el-icon><Lock /></el-icon> 本地模式</span>
      </div>
    </aside>

    <section class="app-main">
      <header class="topbar">
        <div class="topbar-left">
          <h1 class="topbar-title">{{ pageTitle }}</h1>
          <p class="topbar-sub">{{ pageSubtitle }}</p>
        </div>
        <div class="topbar-right">
          <el-tooltip :content="theme === 'light' ? '切换为深色模式' : '切换为浅色模式'" placement="bottom">
            <button
              type="button"
              class="icon-button theme-toggle"
              :aria-label="theme === 'light' ? '切换为深色模式' : '切换为浅色模式'"
              @click="toggleTheme"
            >
              <el-icon><component :is="theme === 'light' ? Moon : Sunny" /></el-icon>
            </button>
          </el-tooltip>
          <span class="health-chip" :class="healthClass" :title="healthTooltip">
            <span class="dot"></span>
            {{ healthLabel }}
          </span>
          <span class="topbar-divider"></span>
          <span class="profile-chip" title="本机模式，无远程账号">
            <span class="profile-avatar">本</span>
            <span class="profile-copy">
              <span class="profile-name">本机管理员</span>
              <span class="profile-role">本地会话</span>
            </span>
          </span>
        </div>
      </header>

      <main class="page">
        <RouterView v-slot="{ Component }">
          <Transition name="page" mode="out-in">
            <component :is="Component" :key="route.name" />
          </Transition>
        </RouterView>
      </main>
    </section>
  </div>
</template>
