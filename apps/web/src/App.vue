<script setup lang="ts">
import { computed, onMounted, ref } from "vue";
import { RouterLink, RouterView, useRoute } from "vue-router";
import { Clock, Files, Lock, Monitor, Moon, Sunny } from "@element-plus/icons-vue";
import { getHealth, type Health } from "./api";
import { theme, toggleTheme } from "./theme";

const route = useRoute();
const health = ref<Health | null>(null);
const healthState = ref<"checking" | "online" | "offline">("checking");

const healthLabel = computed(() => {
  if (healthState.value === "online") {
    return "Hub 在线";
  }
  if (healthState.value === "offline") {
    return "Hub 离线";
  }
  return "正在连接 Hub";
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
  return `RenameHub Local Hub ${health.value.version} · commit ${health.value.git_commit}`;
});

const versionLabel = computed(() =>
  health.value?.version ? `v${health.value.version}` : "v0.1.0",
);

onMounted(async () => {
  try {
    health.value = await getHealth();
    healthState.value = "online";
  } catch {
    healthState.value = "offline";
  }
});
</script>

<template>
  <div class="app-shell">
    <aside class="sidebar">
      <div class="brand">
        <div class="brand-mark">R</div>
        <div>
          <div class="brand-name">RenameHub</div>
          <div class="brand-tag">文件命名治理</div>
        </div>
      </div>

      <nav class="nav" aria-label="主导航">
        <RouterLink to="/" class="nav-item">
          <el-icon class="nav-icon"><Files /></el-icon>
          <span>重命名工作台</span>
        </RouterLink>
        <RouterLink to="/jobs" class="nav-item">
          <el-icon class="nav-icon"><Clock /></el-icon>
          <span>任务记录</span>
        </RouterLink>
      </nav>

      <div class="sidebar-spacer"></div>

      <div class="privacy-card">
        <el-icon><Lock /></el-icon>
        <div>
          <strong>本机处理</strong>
          <span>文件内容不会上传。敏感目录请谨慎操作。</span>
        </div>
      </div>

      <div class="sidebar-footer">
        <span>{{ versionLabel }}</span>
        <span>M0 预览</span>
      </div>
    </aside>

    <section class="app-main">
      <header class="topbar">
        <div>
          <h1>{{ route.meta.title }}</h1>
          <p>{{ route.meta.subtitle }}</p>
        </div>
        <div class="topbar-right">
          <button
            type="button"
            class="theme-toggle"
            :title="theme === 'light' ? '切换为深色模式' : '切换为浅色模式'"
            :aria-label="theme === 'light' ? '切换为深色模式' : '切换为浅色模式'"
            @click="toggleTheme"
          >
            <el-icon>
              <component :is="theme === 'light' ? Moon : Sunny" />
            </el-icon>
            <span>{{ theme === "light" ? "深色模式" : "浅色模式" }}</span>
          </button>
          <span class="mode-chip">
            <el-icon><Monitor /></el-icon>
            本机模式
          </span>
          <span class="health-chip" :class="healthClass" :title="healthTooltip">
            <span class="dot"></span>
            {{ healthLabel }}
          </span>
        </div>
      </header>

      <main class="page">
        <RouterView />
      </main>
    </section>
  </div>
</template>
