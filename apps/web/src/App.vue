<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, watch, type Component } from "vue";
import { RouterLink, RouterView, useRoute } from "vue-router";
import {
  Clock,
  Collection,
  CopyDocument,
  Document,
  Filter,
  Files,
  Folder,
  FolderAdd,
  FolderOpened,
  FolderChecked,
  Moon,
  Operation,
  Setting,
  Sunny,
  Tickets,
  Timer,
  Warning,
} from "@element-plus/icons-vue";
import { listJobs } from "./api";
import {
  authState,
  authStatus,
  health,
  healthState,
  login,
  logout,
  refreshAuthStatus,
  refreshHealth,
} from "./health";
import { formatUptime, locale, t, type MessageKey } from "./i18n";
import { theme, toggleTheme } from "./theme";

const route = useRoute();
const jobCount = ref<number | null>(null);
const loginUsername = ref("admin");
const loginPassword = ref("");
const loginError = ref("");
const loginBusy = ref(false);
let authPollTimer: number | null = null;

const isLoginRequired = computed(() => authState.value === "login-required");
const isAuthUnknown = computed(() => authState.value === "unknown");
const isLanMode = computed(() => authStatus.value?.mode === "lan");

const loginText = computed(() => {
  const en = locale.value === "en";
  return {
    title: en ? "Sign in to RenameHub" : "登录 RenameHub",
    subtitle: en ? "LAN access is enabled on this Hub" : "此 Hub 已开启局域网访问",
    lead: en
      ? "This Hub is reachable from the local network, so a login is required before any file operation."
      : "本机 Hub 已开放到局域网，进行任何文件操作前必须先登录。",
    username: en ? "Username" : "用户名",
    password: en ? "Password" : "密码",
    usernamePlaceholder: en ? "Username" : "请输入用户名",
    passwordPlaceholder: en ? "Password" : "请输入密码",
    submit: en ? "Sign in" : "登录",
    submitting: en ? "Signing in…" : "正在登录…",
    signOut: en ? "Sign out" : "退出登录",
    missing: en ? "Enter both username and password." : "请输入用户名和密码。",
    invalid: en ? "Invalid username or password." : "用户名或密码错误。",
    locked: (seconds?: number) =>
      en
        ? `Too many failed attempts. Try again in ${seconds ?? 60} seconds.`
        : `登录失败次数过多，请在 ${seconds ?? 60} 秒后重试。`,
    origin: en
      ? "The request was rejected by the Origin check. Open the Hub directly at its address."
      : "来源校验失败，请直接通过 Hub 地址访问。",
    network: en
      ? "Cannot reach the Local Hub. Check that it is still running."
      : "无法连接本机 Hub，请确认服务仍在运行。",
    firstRunTitle: en ? "First LAN sign-in" : "首次局域网登录",
    firstRunBody: en
      ? "A one-time password was generated in the Hub data directory: lan-credentials-once.txt (deleted after the first successful login). Desktop-launched Hub: %APPDATA%\\RenameHub\\data; direct Hub/service: %LOCALAPPDATA%\\RenameHub\\data. Open it on this computer, sign in, then keep the password somewhere safe."
      : "首次开启时已生成一次性登录凭据，保存在 Hub 数据目录的 lan-credentials-once.txt（首次登录成功后自动删除）：桌面端启动的 Hub 通常为 %APPDATA%\\RenameHub\\data，直接启动/服务为 %LOCALAPPDATA%\\RenameHub\\data。请在本机打开该文件，用其中的用户名和密码登录，并妥善保存密码。",
    httpWarning: en
      ? "LAN access uses plain HTTP in this build (no TLS). Use it only on a trusted network, restrict the port with the firewall, or terminate TLS at a reverse proxy."
      : "当前局域网访问使用 HTTP（本版本不含 TLS）。请仅在可信网络中使用，并用防火墙限制端口，或在前置反向代理上终止 TLS。",
    booting: en ? "Checking sign-in status…" : "正在检查登录状态…",
    foot: en
      ? "Local files stay on this computer; the browser only sends commands to the Hub."
      : "文件始终留在本机；浏览器只向 Hub 发送操作指令。",
  };
});

function describeLoginError(result: { code?: string; message?: string; retryAfter?: number }): string {
  const text = loginText.value;
  if (result.code === "invalid_credentials") return text.invalid;
  if (result.code === "too_many_attempts") return text.locked(result.retryAfter);
  if (result.code === "origin_not_allowed" || result.code === "csrf_origin_required") return text.origin;
  if (result.code === "network_error") return text.network;
  return result.message || text.invalid;
}

async function submitLogin() {
  if (loginBusy.value) return;
  loginError.value = "";
  const username = loginUsername.value.trim();
  if (!username || !loginPassword.value) {
    loginError.value = loginText.value.missing;
    return;
  }
  loginBusy.value = true;
  try {
    const result = await login(username, loginPassword.value);
    if (result.ok) {
      loginPassword.value = "";
      await refreshHealth();
      await refreshJobCount();
    } else {
      loginError.value = describeLoginError(result);
    }
  } finally {
    loginBusy.value = false;
  }
}

async function handleLogout() {
  await logout();
  jobCount.value = null;
  loginPassword.value = "";
  loginError.value = "";
}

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
const usesWorkbenchLayout = computed(() => Boolean(route.meta.tool) || Boolean(route.meta.workspace));

const pageTitle = computed(() => {
  if (route.name === "jobs") return t("page.jobs.title");
  if (route.name === "settings") return t("page.settings.title");
  if (route.name === "automation") return t("page.automation.title");
  return route.meta.title;
});

const pageSubtitle = computed(() => {
  if (route.name === "jobs") return t("page.jobs.subtitle");
  if (route.name === "settings") return t("page.settings.subtitle");
  if (route.name === "automation") return t("page.automation.subtitle");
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
  { to: "/collect", labelKey: "nav.collect", icon: Collection },
  { to: "/flatten", labelKey: "nav.flatten", icon: Filter },
  { to: "/move-copy", labelKey: "nav.moveCopy", icon: CopyDocument },
];

async function refreshJobCount() {
  try {
    const jobs = await listJobs(100);
    jobCount.value = jobs.length;
  } catch {
    jobCount.value = null;
  }
}

async function bootstrap() {
  await refreshAuthStatus();
  if (authState.value !== "login-required") {
    void refreshHealth();
    void refreshJobCount();
  }
}

async function pollAuth() {
  const previous = authState.value;
  await refreshAuthStatus();
  if (previous !== authState.value) {
    if (authState.value === "authenticated" || authState.value === "loopback") {
      void refreshHealth();
      void refreshJobCount();
    }
    return;
  }
  if (authState.value === "authenticated" && healthState.value !== "online") {
    void refreshHealth();
  }
}

onMounted(() => {
  void bootstrap();
  authPollTimer = window.setInterval(() => {
    void pollAuth();
  }, 8000);
});

onBeforeUnmount(() => {
  if (authPollTimer !== null) {
    window.clearInterval(authPollTimer);
    authPollTimer = null;
  }
});

watch(
  () => route.name,
  () => {
    if (authState.value !== "login-required" && authState.value !== "unknown") {
      void refreshHealth();
      void refreshJobCount();
    }
  },
);
</script>

<template>
  <div v-if="isLoginRequired" class="login-shell">
    <section class="login-card" aria-labelledby="rh-login-title">
      <div class="login-brand">
        <img class="app-emblem" src="/assets/pku-emblem.png" :alt="t('brand.logoAlt')" width="40" height="40" />
        <div class="login-brand-copy">
          <strong>RenameHub</strong>
          <span>{{ loginText.subtitle }}</span>
        </div>
      </div>
      <h1 id="rh-login-title">{{ loginText.title }}</h1>
      <p class="login-lead">{{ loginText.lead }}</p>
      <div v-if="isLanMode" class="login-warning" role="note">
        <el-icon aria-hidden="true"><Warning /></el-icon>
        <span>{{ loginText.httpWarning }}</span>
      </div>
      <div v-if="authStatus?.setup_pending" class="login-setup" role="note">
        <strong>{{ loginText.firstRunTitle }}</strong>
        <p>{{ loginText.firstRunBody }}</p>
      </div>
      <form class="login-form" @submit.prevent="submitLogin">
        <label class="login-field">
          <span>{{ loginText.username }}</span>
          <el-input
            v-model="loginUsername"
            name="username"
            autocomplete="username"
            size="large"
            :placeholder="loginText.usernamePlaceholder"
            :disabled="loginBusy"
          />
        </label>
        <label class="login-field">
          <span>{{ loginText.password }}</span>
          <el-input
            v-model="loginPassword"
            name="password"
            type="password"
            show-password
            autocomplete="current-password"
            size="large"
            :placeholder="loginText.passwordPlaceholder"
            :disabled="loginBusy"
          />
        </label>
        <p v-if="loginError" class="login-error" role="alert">{{ loginError }}</p>
        <el-button
          type="primary"
          size="large"
          native-type="submit"
          class="login-submit"
          :loading="loginBusy"
        >
          {{ loginBusy ? loginText.submitting : loginText.submit }}
        </el-button>
      </form>
      <p class="login-foot">{{ loginText.foot }}</p>
    </section>
  </div>
  <div v-else-if="isAuthUnknown" class="login-shell">
    <div class="login-boot" role="status" aria-live="polite">
      <span class="login-boot-spinner" aria-hidden="true"></span>
      <span>{{ loginText.booting }}</span>
    </div>
  </div>
  <div v-else class="app-shell">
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
        <button
          v-if="authState === 'authenticated'"
          type="button"
          class="logout-button"
          :title="loginText.signOut"
          @click="handleLogout"
        >
          {{ loginText.signOut }}
        </button>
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
          <RouterLink to="/automation" class="rail-item" :title="t('nav.automation')">
            <span class="rail-icon"><el-icon><Operation /></el-icon></span>
            <span class="rail-label">{{ t("nav.automation") }}</span>
          </RouterLink>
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
        <template v-if="usesWorkbenchLayout">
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

<style scoped>
/* Keep the full tool list, including job history and settings, visible in the
   690-762px tall viewport of a 1366x768 or 1120x800 laptop window. */
@media (max-height: 840px) and (min-width: 901px) {
  .rail-nav {
    gap: 1px;
  }

  .rail-item {
    gap: 3px;
    padding: 6px 4px 5px;
  }

  .rail-icon {
    font-size: 19px;
  }

  .rail-label {
    line-height: 1.2;
  }

  .rail-nav-secondary {
    padding-top: 6px;
  }
}

/* LAN login gate (WEB-007 / DEP-015). Only shown when the Hub runs in LAN mode
   without a valid session; loopback mode renders the regular shell. */
.login-shell {
  display: grid;
  place-items: center;
  min-height: 100vh;
  padding: 28px 18px;
  background:
    radial-gradient(1100px 480px at 12% -10%, rgba(37, 99, 235, 0.16), transparent 60%),
    radial-gradient(900px 420px at 105% 110%, rgba(14, 165, 233, 0.12), transparent 58%),
    var(--rh-bg, #f4f6fa);
}

.login-card {
  width: min(430px, 100%);
  padding: 28px 30px 24px;
  background: var(--rh-surface, #ffffff);
  border: 1px solid var(--rh-border, #dbe3ef);
  border-radius: 18px;
  box-shadow: 0 24px 60px -28px rgba(15, 23, 42, 0.45);
}

.login-brand {
  display: flex;
  align-items: center;
  gap: 11px;
  margin-bottom: 18px;
}

.login-brand-copy {
  display: flex;
  flex-direction: column;
  gap: 2px;
  min-width: 0;
}

.login-brand-copy strong {
  color: var(--rh-ink, #0c1729);
  font-size: 17px;
  font-weight: 700;
  letter-spacing: -0.2px;
}

.login-brand-copy span {
  color: var(--rh-muted, #64748b);
  font-size: 11.5px;
}

.login-card h1 {
  margin: 0;
  color: var(--rh-ink, #0c1729);
  font-size: 22px;
  font-weight: 700;
  letter-spacing: -0.3px;
}

.login-lead {
  margin: 7px 0 14px;
  color: var(--rh-muted, #64748b);
  font-size: 12.5px;
  line-height: 1.65;
}

.login-warning,
.login-setup {
  display: flex;
  gap: 8px;
  padding: 9px 11px;
  margin-bottom: 12px;
  font-size: 11.5px;
  line-height: 1.6;
  border-radius: 9px;
}

.login-warning {
  align-items: flex-start;
  color: var(--rh-warning-ink, #92400e);
  background: var(--rh-warning-soft, #fef3c7);
  border: 1px solid var(--rh-warning-border, #fcd34d);
}

.login-warning .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
  font-size: 14px;
}

.login-setup {
  flex-direction: column;
  gap: 3px;
  color: var(--rh-ink-2, #1e293b);
  background: var(--rh-accent-soft, #e8efff);
  border: 1px solid var(--rh-accent-border, #bfd3ff);
}

.login-setup strong {
  font-size: 12px;
}

.login-setup p {
  margin: 0;
  color: var(--rh-muted, #64748b);
  line-height: 1.6;
  overflow-wrap: anywhere;
}

.login-form {
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.login-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.login-field > span {
  color: var(--rh-ink-2, #1e293b);
  font-size: 12px;
  font-weight: 600;
}

.login-error {
  margin: 0;
  padding: 7px 10px;
  color: var(--rh-danger-ink, #b91c1c);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-danger-soft, #fee2e2);
  border: 1px solid var(--rh-danger-border, #fecaca);
  border-radius: 8px;
}

.login-submit {
  width: 100%;
  margin-top: 2px;
}

.login-foot {
  margin: 16px 0 0;
  padding-top: 12px;
  color: var(--rh-faint, #94a3b8);
  font-size: 11px;
  line-height: 1.55;
  border-top: 1px solid var(--rh-border-soft, #e8edf5);
}

.login-boot {
  display: flex;
  align-items: center;
  gap: 10px;
  color: var(--rh-muted, #64748b);
  font-size: 13px;
}

.login-boot-spinner {
  width: 16px;
  height: 16px;
  border: 2px solid var(--rh-border-strong, #cbd5e1);
  border-top-color: var(--rh-accent, #2563eb);
  border-radius: 50%;
  animation: rh-login-spin 0.8s linear infinite;
}

@keyframes rh-login-spin {
  to {
    transform: rotate(360deg);
  }
}

.logout-button {
  flex-shrink: 0;
  padding: 5px 10px;
  color: var(--rh-ink-2, #1e293b);
  font-size: 11.5px;
  font-weight: 600;
  cursor: pointer;
  background: var(--rh-surface-2, #f1f5f9);
  border: 1px solid var(--rh-border, #dbe3ef);
  border-radius: 8px;
  transition: background-color 0.15s ease, border-color 0.15s ease;
}

.logout-button:hover {
  background: var(--rh-surface-3, #e2e8f0);
  border-color: var(--rh-border-strong, #cbd5e1);
}

@media (prefers-reduced-motion: reduce) {
  .login-boot-spinner {
    animation: none;
  }
}
</style>
