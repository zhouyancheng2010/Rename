<script setup lang="ts">
import { computed, onMounted, ref, watch } from "vue";
import { RouterLink, RouterView, useRoute } from "vue-router";
import {
  ArrowRight,
  Clock,
  Collection,
  DataBoard,
  Files,
  Lock,
  Monitor,
  Moon,
  Sunny,
} from "@element-plus/icons-vue";
import { getHealth, listJobs, type Health } from "./api";
import { theme, toggleTheme } from "./theme";

const route = useRoute();
const health = ref<Health | null>(null);
const healthState = ref<"checking" | "online" | "offline">("checking");
const jobCount = ref<number | null>(null);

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

onMounted(() => {
  void refreshHealth();
  void refreshJobCount();
});

watch(
  () => route.name,
  () => {
    void refreshHealth();
    void refreshJobCount();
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

      <div class="workspace-switch" title="当前仅连接本机服务">
        <span class="workspace-icon"><el-icon><Monitor /></el-icon></span>
        <span class="workspace-copy">
          <span class="workspace-name">
            本机工作区
            <span class="workspace-dot"></span>
          </span>
          <span class="workspace-meta">127.0.0.1:18420 · 本地会话</span>
        </span>
        <el-icon class="workspace-chevron"><ArrowRight /></el-icon>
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

      <div class="sidebar-spacer"></div>

      <div class="engine-card">
        <div class="engine-head">
          <span class="engine-dot" :class="{ 'is-offline': healthState === 'offline' }"></span>
          <span class="engine-name">本机执行引擎</span>
          <span class="engine-state">{{ healthState === "online" ? "运行中" : healthState === "offline" ? "未连接" : "检测中" }}</span>
        </div>
        <div class="engine-meta">
          <span>C++20 Hub <b>{{ versionLabel }}</b></span>
          <span v-if="health">端口 <b>18420</b></span>
        </div>
        <div class="engine-meta">
          <span>文件内容不出本机</span>
        </div>
      </div>

      <div class="sidebar-footer">
        <span>{{ versionLabel }} · M0 预览</span>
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
