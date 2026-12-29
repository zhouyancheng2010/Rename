<script setup lang="ts">
import { computed, onMounted, ref, watch } from "vue";
import { RouterLink, RouterView, useRoute } from "vue-router";
import {
  Clock,
  Collection,
  Document,
  Files,
  Folder,
  FolderAdd,
  FolderOpened,
  FolderChecked,
  Moon,
  Sunny,
  Tickets,
  Timer,
} from "@element-plus/icons-vue";
import { getHealth, listJobs, type Health } from "./api";
import { theme, toggleTheme } from "./theme";

const route = useRoute();
const health = ref<Health | null>(null);
const healthState = ref<"checking" | "online" | "offline">("checking");
const jobCount = ref<number | null>(null);

const healthLabel = computed(() => {
  if (healthState.value === "online") return "本机服务正常";
  if (healthState.value === "offline") return "本机服务离线";
  return "正在连接";
});

const healthClass = computed(() => ({
  "is-online": healthState.value === "online",
  "is-offline": healthState.value === "offline",
  "is-checking": healthState.value === "checking",
}));

const healthTooltip = computed(() => {
  if (!health.value) return "正在连接本机服务";
  return `RenameHub 本机服务 ${health.value.version} · commit ${health.value.git_commit} · 运行 ${Math.floor(health.value.uptime_s / 60)} 分钟`;
});

const versionLabel = computed(() => (health.value?.version ? `v${health.value.version}` : "v0.1.0"));
const isToolRoute = computed(() => Boolean(route.meta.tool));

const toolLinks = [
  { to: "/files", label: "文件重命名", icon: Files },
  { to: "/folders", label: "文件夹重命名", icon: Folder },
  { to: "/mixed", label: "文件+文件夹", icon: FolderChecked },
  { to: "/time/files", label: "文件时间属性", icon: Clock },
  { to: "/time/folders", label: "文件夹时间属性", icon: Timer },
  { to: "/extract/files", label: "提取文件名称", icon: Document },
  { to: "/extract/folders", label: "提取文件夹名称", icon: FolderOpened },
  { to: "/mkdir", label: "批量新建文件夹", icon: FolderAdd },
];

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
    <header class="app-topbar">
      <div class="app-brand">
        <img class="app-emblem" src="/assets/pku-emblem.png" alt="北京大学校徽" width="30" height="30" />
        <div class="app-brand-copy">
          <strong>RenameHub 批量重命名</strong>
          <span>北京大学 · 文件命名治理平台</span>
        </div>
      </div>
      <div class="app-topbar-right">
        <el-tooltip :content="healthTooltip" placement="bottom">
          <span class="health-chip" :class="healthClass">
            <span class="dot"></span>
            {{ healthLabel }}
          </span>
        </el-tooltip>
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
        <span class="topbar-divider"></span>
        <span class="profile-chip" title="本机模式，无远程账号">
          <span class="profile-avatar">本</span>
          <span class="profile-copy">
            <span class="profile-name">本机管理员</span>
            <span class="profile-role">本地模式</span>
          </span>
        </span>
      </div>
    </header>

    <div class="app-body">
      <aside class="tool-rail" aria-label="工具导航">
        <nav class="rail-nav">
          <RouterLink
            v-for="link in toolLinks"
            :key="link.to"
            :to="link.to"
            class="rail-item"
            :title="link.label"
          >
            <span class="rail-icon"><el-icon><component :is="link.icon" /></el-icon></span>
            <span class="rail-label">{{ link.label }}</span>
          </RouterLink>
        </nav>
        <div class="rail-spacer"></div>
        <nav class="rail-nav rail-nav-secondary" aria-label="其他">
          <RouterLink to="/jobs" class="rail-item" title="任务记录">
            <span class="rail-icon">
              <el-icon><Tickets /></el-icon>
              <span v-if="jobCount !== null && jobCount > 0" class="rail-count">{{ jobCount }}</span>
            </span>
            <span class="rail-label">任务记录</span>
          </RouterLink>
          <RouterLink to="/templates" class="rail-item" title="规则模板">
            <span class="rail-icon"><el-icon><Collection /></el-icon></span>
            <span class="rail-label">规则模板</span>
          </RouterLink>
        </nav>
      </aside>

      <main class="app-main">
        <template v-if="isToolRoute">
          <RouterView v-slot="{ Component }">
            <component :is="Component" :key="route.name" />
          </RouterView>
        </template>
        <template v-else>
          <div class="subpage-head">
            <div>
              <h1>{{ route.meta.title }}</h1>
              <p>{{ route.meta.subtitle }}</p>
            </div>
          </div>
          <div class="subpage-body">
            <RouterView v-slot="{ Component }">
              <component :is="Component" :key="route.name" />
            </RouterView>
          </div>
        </template>
      </main>
    </div>

    <footer class="app-statusbar">
      <div class="status-left">
        <span class="status-dot"></span>
        <span>本机模式 · 127.0.0.1:18420</span>
        <span class="status-sep">·</span>
        <span>文件内容不出本机</span>
      </div>
      <div class="status-center">
        <RouterLink to="/jobs">任务记录</RouterLink>
        <RouterLink to="/templates">规则模板</RouterLink>
        <span>预览后才执行 · 执行后可撤销</span>
      </div>
      <div class="status-right">
        <span>RenameHub {{ versionLabel }}</span>
      </div>
    </footer>
  </div>
</template>
