<script setup lang="ts">
import { computed, onMounted, ref, watch, type Component } from "vue";
import { RouterLink, RouterView, useRoute } from "vue-router";
import {
  Clock,
  Document,
  Files,
  Folder,
  FolderAdd,
  FolderOpened,
  FolderChecked,
  Moon,
  Setting,
  Sunny,
  Tickets,
  Timer,
} from "@element-plus/icons-vue";
import { listJobs } from "./api";
import { health, healthState, refreshHealth } from "./health";
import { formatUptime, t, type MessageKey } from "./i18n";
import { theme, toggleTheme } from "./theme";

const route = useRoute();
const jobCount = ref<number | null>(null);

const healthLabel = computed(() => {
  if (healthState.value === "online") return t("topbar.healthOnline");
  if (healthState.value === "offline") return t("topbar.healthOffline");
  return t("topbar.healthChecking");
});

const healthClass = computed(() => ({
  "is-online": healthState.value === "online",
  "is-offline": healthState.value === "offline",
  "is-checking": healthState.value === "checking",
}));

const healthTooltip = computed(() => {
  if (health.value) {
    return t("topbar.healthTooltip", {
      version: health.value.version,
      commit: health.value.git_commit,
      uptime: formatUptime(health.value.uptime_s),
    });
  }
  if (healthState.value === "offline") return t("topbar.healthTooltipOffline");
  return t("topbar.healthTooltipConnecting");
});

const versionLabel = computed(() => (health.value?.version ? `v${health.value.version}` : "v0.1.0"));
const isToolRoute = computed(() => Boolean(route.meta.tool));

const pageTitle = computed(() => {
  if (route.name === "jobs") return t("page.jobs.title");
  if (route.name === "settings") return t("page.settings.title");
  return route.meta.title;
});

const pageSubtitle = computed(() => {
  if (route.name === "jobs") return t("page.jobs.subtitle");
  if (route.name === "settings") return t("page.settings.subtitle");
  return route.meta.subtitle;
});

const TOOL_LINKS: Array<{ to: string; labelKey: MessageKey; icon: Component }> = [
  { to: "/files", labelKey: "nav.files", icon: Files },
  { to: "/folders", labelKey: "nav.folders", icon: Folder },
  { to: "/mixed", labelKey: "nav.mixed", icon: FolderChecked },
  { to: "/time/files", labelKey: "nav.timeFiles", icon: Clock },
  { to: "/time/folders", labelKey: "nav.timeFolders", icon: Timer },
  { to: "/extract/files", labelKey: "nav.extractFiles", icon: Document },
  { to: "/extract/folders", labelKey: "nav.extractFolders", icon: FolderOpened },
  { to: "/mkdir", labelKey: "nav.mkdir", icon: FolderAdd },
];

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
        <img class="app-emblem" src="/assets/pku-emblem.png" :alt="t('brand.logoAlt')" width="30" height="30" />
        <div class="app-brand-copy">
          <strong>
            <span class="brand-full">{{ t("brand.name") }}</span>
            <span class="brand-short">RenameHub</span>
          </strong>
          <span>{{ t("brand.subtitle") }}</span>
        </div>
      </div>
      <div class="app-topbar-right">
        <el-tooltip :content="healthTooltip" placement="bottom">
          <span class="health-chip" :class="healthClass" role="status" aria-live="polite">
            <span class="dot"></span>
            {{ healthLabel }}
          </span>
        </el-tooltip>
        <el-tooltip :content="theme === 'light' ? t('topbar.themeToDark') : t('topbar.themeToLight')" placement="bottom">
          <button
            type="button"
            class="icon-button theme-toggle"
            :aria-label="theme === 'light' ? t('topbar.themeToDark') : t('topbar.themeToLight')"
            @click="toggleTheme"
          >
            <el-icon><component :is="theme === 'light' ? Moon : Sunny" /></el-icon>
          </button>
        </el-tooltip>
        <span class="topbar-divider"></span>
        <span class="profile-chip" :title="t('topbar.profileTitle')">
          <span class="profile-avatar">{{ t("topbar.profileAvatar") }}</span>
          <span class="profile-copy">
            <span class="profile-name">{{ t("topbar.profileName") }}</span>
            <span class="profile-role">{{ t("topbar.profileRole") }}</span>
          </span>
        </span>
      </div>
    </header>

    <div class="app-body">
      <aside class="tool-rail" :aria-label="t('nav.ariaTools')">
        <nav class="rail-nav" :aria-label="t('nav.ariaRenameTools')">
          <RouterLink
            v-for="link in TOOL_LINKS"
            :key="link.to"
            :to="link.to"
            class="rail-item"
            :title="t(link.labelKey)"
          >
            <span class="rail-icon"><el-icon><component :is="link.icon" /></el-icon></span>
            <span class="rail-label">{{ t(link.labelKey) }}</span>
          </RouterLink>
        </nav>
        <div class="rail-spacer"></div>
        <nav class="rail-nav rail-nav-secondary" :aria-label="t('nav.ariaOther')">
          <RouterLink to="/jobs" class="rail-item" :title="t('nav.jobs')">
            <span class="rail-icon">
              <el-icon><Tickets /></el-icon>
              <span v-if="jobCount !== null && jobCount > 0" class="rail-count">{{ jobCount }}</span>
            </span>
            <span class="rail-label">{{ t("nav.jobs") }}</span>
          </RouterLink>
          <RouterLink to="/settings" class="rail-item" :title="t('nav.settings')">
            <span class="rail-icon"><el-icon><Setting /></el-icon></span>
            <span class="rail-label">{{ t("nav.settings") }}</span>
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
              <h1>{{ pageTitle }}</h1>
              <p>{{ pageSubtitle }}</p>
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
        <span>{{ t("status.localMode") }}</span>
        <span class="status-sep">·</span>
        <span>{{ t("status.filesStayLocal") }}</span>
      </div>
      <div class="status-center">
        <RouterLink to="/jobs">{{ t("nav.jobs") }}</RouterLink>
        <span>{{ t("status.safety") }}</span>
      </div>
      <div class="status-right">
        <span>{{ t("status.version", { version: versionLabel }) }}</span>
      </div>
    </footer>
  </div>
</template>
