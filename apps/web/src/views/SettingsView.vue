<script setup lang="ts">
import { computed, onMounted, ref } from "vue";
import {
  CircleCheck,
  Connection,
  FolderOpened,
  Monitor,
  Refresh,
  Setting,
  Warning,
} from "@element-plus/icons-vue";
import {
  formatDateTime,
  formatUptime,
  locale,
  setLocale,
  t,
  type Locale,
} from "../i18n";
import {
  health,
  healthCheckedAt,
  healthError,
  healthState,
  refreshHealth,
} from "../health";
import { theme, toggleTheme } from "../theme";

// Default locations only; the Hub accepts --data-dir and the Windows service
// keeps its own log at C:\ProgramData\RenameHub\service\service.log.
const DATA_DIR = "%LOCALAPPDATA%\\RenameHub\\data";
const SERVICE_LOG = "C:\\ProgramData\\RenameHub\\service\\service.log";

const refreshing = ref(false);

const isOffline = computed(() => healthState.value === "offline");

const statusLabel = computed(() => {
  if (healthState.value === "online") return t("settings.service.online");
  if (healthState.value === "offline") return t("settings.service.offline");
  return t("settings.service.checking");
});

const statusTone = computed(() =>
  healthState.value === "online" ? "success" : healthState.value === "offline" ? "danger" : "warning",
);

const statusNote = computed(() => {
  if (healthState.value === "online") return t("settings.service.onlineNote");
  if (healthState.value === "offline") return t("settings.service.offlineNote");
  return "";
});

const versionText = computed(() => (health.value?.version ? `v${health.value.version}` : "—"));
const commitText = computed(() => health.value?.git_commit || "—");
const componentText = computed(() => health.value?.component || "—");
const uptimeText = computed(() => (health.value ? formatUptime(health.value.uptime_s) : "—"));
const dbText = computed(() => {
  if (!health.value) return "—";
  return health.value.db === "ok"
    ? t("settings.service.dbOk")
    : health.value.db || t("settings.service.dbUnknown");
});
const lastCheckedText = computed(() =>
  healthCheckedAt.value ? formatDateTime(healthCheckedAt.value) : t("settings.service.neverChecked"),
);

const connectionVersion = computed(() => (health.value?.version ? `v${health.value.version}` : "v0.1.0"));
const connectionCommit = computed(() => health.value?.git_commit || t("settings.connection.unavailable"));

function chooseTheme(next: "light" | "dark") {
  if (theme.value !== next) {
    toggleTheme();
  }
}

function chooseLocale(next: Locale) {
  setLocale(next);
}

async function refresh() {
  if (refreshing.value) {
    return;
  }
  refreshing.value = true;
  try {
    await refreshHealth();
  } finally {
    refreshing.value = false;
  }
}

onMounted(() => {
  void refresh();
});
</script>

<template>
  <div class="settings-page">
    <div class="settings-grid">
      <div class="settings-col">
        <section
          class="rh-card settings-card settings-service"
          aria-labelledby="settings-service-title"
          :aria-busy="refreshing"
        >
          <div class="rh-card-head">
            <div class="settings-card-heading">
              <span class="settings-card-icon" aria-hidden="true"><el-icon><Monitor /></el-icon></span>
              <div>
                <h3 id="settings-service-title" class="rh-card-title">{{ t("settings.service.title") }}</h3>
                <p class="rh-card-sub">{{ t("settings.service.subtitle") }}</p>
              </div>
            </div>
            <el-button :icon="Refresh" :loading="refreshing" @click="refresh">
              {{ t("settings.service.refresh") }}
            </el-button>
          </div>

          <div class="settings-status-row">
            <span class="status-tag" :class="`is-${statusTone}`" role="status" aria-live="polite">
              {{ statusLabel }}
            </span>
            <span v-if="statusNote" class="settings-status-note">{{ statusNote }}</span>
          </div>

          <dl class="kv-grid">
            <div class="kv-item">
              <dt>{{ t("settings.service.version") }}</dt>
              <dd>{{ versionText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ t("settings.service.commit") }}</dt>
              <dd class="mono">{{ commitText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ t("settings.service.uptime") }}</dt>
              <dd>{{ uptimeText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ t("settings.service.db") }}</dt>
              <dd>{{ dbText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ t("settings.service.component") }}</dt>
              <dd class="mono">{{ componentText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ t("settings.service.lastChecked") }}</dt>
              <dd>{{ lastCheckedText }}</dd>
            </div>
          </dl>
        </section>

        <section
          class="rh-card settings-card settings-diagnostics"
          :class="`is-${statusTone}`"
          aria-labelledby="settings-diagnostics-title"
        >
          <div class="rh-card-head is-tight">
            <div class="settings-card-heading">
              <span class="settings-card-icon" :class="`is-${statusTone}`" aria-hidden="true">
                <el-icon><component :is="isOffline ? Warning : CircleCheck" /></el-icon>
              </span>
              <div>
                <h3 id="settings-diagnostics-title" class="rh-card-title">{{ t("settings.diagnostics.title") }}</h3>
                <p class="rh-card-sub">{{ t("settings.diagnostics.subtitle") }}</p>
              </div>
            </div>
          </div>

          <div v-if="healthState === 'checking'" class="diag-checking">
            <span class="diag-spinner" aria-hidden="true"></span>
            <span>{{ t("settings.diagnostics.checking") }}</span>
          </div>

          <template v-else-if="isOffline">
            <div class="diag-lead is-danger">
              <el-icon class="diag-lead-icon" aria-hidden="true"><Warning /></el-icon>
              <div>
                <strong>{{ t("settings.diagnostics.offlineTitle") }}</strong>
                <p>{{ t("settings.diagnostics.offlineBody") }}</p>
              </div>
            </div>
            <ol class="diag-steps">
              <li>{{ t("settings.diagnostics.stepStart") }}</li>
              <li>{{ t("settings.diagnostics.stepPort") }}</li>
              <li>{{ t("settings.diagnostics.stepLog") }}</li>
              <li>{{ t("settings.diagnostics.stepRefresh") }}</li>
            </ol>
            <p v-if="healthError" class="diag-error">
              <span>{{ t("settings.diagnostics.errorLabel") }}</span>
              <code class="path-value mono">{{ healthError }}</code>
            </p>
          </template>

          <div v-else class="diag-lead is-success">
            <el-icon class="diag-lead-icon" aria-hidden="true"><CircleCheck /></el-icon>
            <div>
              <strong>{{ t("settings.diagnostics.onlineTitle") }}</strong>
              <p>{{ t("settings.diagnostics.onlineBody") }}</p>
            </div>
          </div>
        </section>
      </div>

      <div class="settings-col">
        <section
          class="rh-card settings-card settings-preferences"
          aria-labelledby="settings-preferences-title"
        >
          <div class="rh-card-head is-tight">
            <div class="settings-card-heading">
              <span class="settings-card-icon" aria-hidden="true"><el-icon><Setting /></el-icon></span>
              <div>
                <h3 id="settings-preferences-title" class="rh-card-title">{{ t("settings.preferences.title") }}</h3>
                <p class="rh-card-sub">{{ t("settings.preferences.subtitle") }}</p>
              </div>
            </div>
          </div>

          <div class="pref-list">
            <div class="pref-row">
              <div class="pref-label">
                <span class="pref-name">{{ t("settings.preferences.language") }}</span>
                <span class="pref-hint">{{ t("settings.preferences.languageHint") }}</span>
              </div>
              <div class="rh-segmented" role="radiogroup" :aria-label="t('settings.preferences.language')">
                <label class="seg-option" :class="{ 'is-active': locale === 'zh' }">
                  <input
                    type="radio"
                    name="rh-locale"
                    value="zh"
                    :checked="locale === 'zh'"
                    @change="chooseLocale('zh')"
                  />
                  <span class="seg-text">{{ t("settings.preferences.langZh") }}</span>
                </label>
                <label class="seg-option" :class="{ 'is-active': locale === 'en' }">
                  <input
                    type="radio"
                    name="rh-locale"
                    value="en"
                    :checked="locale === 'en'"
                    @change="chooseLocale('en')"
                  />
                  <span class="seg-text">{{ t("settings.preferences.langEn") }}</span>
                </label>
              </div>
            </div>

            <div class="pref-row">
              <div class="pref-label">
                <span class="pref-name">{{ t("settings.preferences.theme") }}</span>
                <span class="pref-hint">{{ t("settings.preferences.themeHint") }}</span>
              </div>
              <div class="rh-segmented" role="radiogroup" :aria-label="t('settings.preferences.theme')">
                <label class="seg-option" :class="{ 'is-active': theme === 'light' }">
                  <input
                    type="radio"
                    name="rh-theme"
                    value="light"
                    :checked="theme === 'light'"
                    @change="chooseTheme('light')"
                  />
                  <span class="seg-text">{{ t("settings.preferences.light") }}</span>
                </label>
                <label class="seg-option" :class="{ 'is-active': theme === 'dark' }">
                  <input
                    type="radio"
                    name="rh-theme"
                    value="dark"
                    :checked="theme === 'dark'"
                    @change="chooseTheme('dark')"
                  />
                  <span class="seg-text">{{ t("settings.preferences.dark") }}</span>
                </label>
              </div>
            </div>
          </div>
        </section>

        <section
          class="rh-card settings-card settings-connection"
          aria-labelledby="settings-connection-title"
        >
          <div class="rh-card-head is-tight">
            <div class="settings-card-heading">
              <span class="settings-card-icon" aria-hidden="true"><el-icon><Connection /></el-icon></span>
              <div>
                <h3 id="settings-connection-title" class="rh-card-title">{{ t("settings.connection.title") }}</h3>
                <p class="rh-card-sub">{{ t("settings.connection.subtitle") }}</p>
              </div>
            </div>
          </div>

          <div class="addr-row">
            <span class="addr-label">{{ t("settings.connection.address") }}</span>
            <code class="path-value mono">http://127.0.0.1:18420</code>
          </div>

          <dl class="info-list">
            <div class="info-row">
              <dt>{{ t("settings.connection.access") }}</dt>
              <dd>{{ t("settings.connection.localOnly") }}</dd>
            </div>
            <div class="info-row">
              <dt>{{ t("settings.connection.version") }}</dt>
              <dd>{{ connectionVersion }}</dd>
            </div>
            <div class="info-row">
              <dt>{{ t("settings.connection.commit") }}</dt>
              <dd class="mono">{{ connectionCommit }}</dd>
            </div>
          </dl>
        </section>

        <section
          class="rh-card settings-card settings-storage"
          aria-labelledby="settings-storage-title"
        >
          <div class="rh-card-head is-tight">
            <div class="settings-card-heading">
              <span class="settings-card-icon" aria-hidden="true"><el-icon><FolderOpened /></el-icon></span>
              <div>
                <h3 id="settings-storage-title" class="rh-card-title">{{ t("settings.storage.title") }}</h3>
                <p class="rh-card-sub">{{ t("settings.storage.subtitle") }}</p>
              </div>
            </div>
          </div>

          <div class="path-list">
            <div class="path-item">
              <span class="path-label">{{ t("settings.storage.dataLabel") }}</span>
              <code class="path-value mono">{{ DATA_DIR }}</code>
              <span class="path-hint">{{ t("settings.storage.dataHint") }}</span>
            </div>
            <div class="path-item">
              <span class="path-label">{{ t("settings.storage.logLabel") }}</span>
              <code class="path-value mono">{{ SERVICE_LOG }}</code>
              <span class="path-hint">{{ t("settings.storage.logHint") }}</span>
            </div>
          </div>
          <p class="storage-note">{{ t("settings.storage.note") }}</p>
        </section>
      </div>
    </div>

    <p class="settings-footnote">{{ t("settings.footnote") }}</p>
  </div>
</template>

<style scoped>
.settings-page {
  display: flex;
  flex-direction: column;
  gap: 14px;
  min-width: 0;
}

.settings-grid {
  display: grid;
  grid-template-columns: minmax(0, 1.45fr) minmax(0, 1fr);
  gap: 16px;
  align-items: start;
}

.settings-col {
  display: flex;
  flex-direction: column;
  gap: 16px;
  min-width: 0;
}

.settings-card {
  min-width: 0;
}

.settings-card .rh-card-head {
  flex-wrap: wrap;
  align-items: center;
  gap: 10px 14px;
}

.settings-card-heading {
  display: flex;
  align-items: flex-start;
  gap: 10px;
  min-width: 0;
}

.settings-card-heading > div {
  min-width: 0;
}

.settings-card-icon {
  display: grid;
  place-items: center;
  width: 32px;
  height: 32px;
  flex-shrink: 0;
  color: var(--rh-accent);
  font-size: 16px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 9px;
}

.settings-card-icon.is-success {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
  border-color: var(--rh-success-border);
}

.settings-card-icon.is-danger {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
  border-color: var(--rh-danger-border);
}

.settings-card-icon.is-warning {
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

/* Service status */

.settings-status-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 6px 10px;
  margin-bottom: 13px;
}

.settings-status-note {
  min-width: 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.5;
}

.kv-grid {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 10px;
  margin: 0;
  padding: 0;
}

.kv-item {
  min-width: 0;
  padding: 9px 11px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.kv-item dt {
  margin: 0;
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
  letter-spacing: 0.03em;
}

.kv-item dd {
  margin: 4px 0 0;
  overflow-wrap: anywhere;
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
  line-height: 1.4;
}

/* Diagnostics */

.diag-checking {
  display: flex;
  align-items: center;
  gap: 9px;
  padding: 4px 0;
  color: var(--rh-muted);
  font-size: 12.5px;
}

.diag-spinner {
  width: 14px;
  height: 14px;
  flex-shrink: 0;
  border: 2px solid var(--rh-border-strong);
  border-top-color: var(--rh-accent);
  border-radius: 50%;
  animation: settings-spin 0.8s linear infinite;
}

@keyframes settings-spin {
  to {
    transform: rotate(360deg);
  }
}

.diag-lead {
  display: flex;
  align-items: flex-start;
  gap: 10px;
}

.diag-lead-icon {
  flex-shrink: 0;
  margin-top: 1px;
  font-size: 18px;
}

.diag-lead.is-success .diag-lead-icon {
  color: var(--rh-success);
}

.diag-lead.is-danger .diag-lead-icon {
  color: var(--rh-danger);
}

.diag-lead strong {
  display: block;
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
  line-height: 1.4;
}

.diag-lead p {
  margin: 3px 0 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.diag-steps {
  display: flex;
  flex-direction: column;
  gap: 7px;
  margin: 12px 0 0;
  padding-left: 19px;
  color: var(--rh-ink-2);
  font-size: 12px;
  line-height: 1.6;
}

.diag-steps li {
  overflow-wrap: anywhere;
}

.diag-steps li::marker {
  color: var(--rh-accent);
  font-weight: 600;
}

.diag-error {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 6px;
  margin: 12px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
}

/* Preferences */

.pref-list {
  display: flex;
  flex-direction: column;
  gap: 14px;
}

.pref-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: 8px 14px;
}

.pref-label {
  flex: 1 1 170px;
  min-width: 0;
}

.pref-name {
  display: block;
  color: var(--rh-ink-2);
  font-size: 13px;
  font-weight: 600;
  line-height: 1.4;
}

.pref-hint {
  display: block;
  margin-top: 2px;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.5;
}

.rh-segmented {
  display: inline-flex;
  flex-shrink: 0;
  padding: 2px;
  background: var(--rh-surface-3);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.seg-option {
  position: relative;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-width: 60px;
  padding: 5px 12px;
  color: var(--rh-muted);
  font-size: 12px;
  font-weight: 550;
  white-space: nowrap;
  cursor: pointer;
  border-radius: 6px;
  transition: background-color 0.15s ease, color 0.15s ease, box-shadow 0.15s ease;
}

.seg-option:hover {
  color: var(--rh-ink);
}

.seg-option.is-active {
  color: var(--rh-accent-strong);
  background: var(--rh-surface);
  box-shadow: var(--rh-shadow-sm);
}

.seg-option input {
  position: absolute;
  width: 1px;
  height: 1px;
  margin: 0;
  padding: 0;
  overflow: hidden;
  clip: rect(0 0 0 0);
  white-space: nowrap;
  border: 0;
}

.seg-option input:focus-visible + .seg-text {
  outline: 2px solid var(--rh-accent);
  outline-offset: 3px;
  border-radius: 3px;
}

/* Connection */

.addr-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 6px 10px;
  padding: 10px 12px;
  margin-bottom: 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.addr-label {
  color: var(--rh-muted);
  font-size: 12px;
}

.path-value {
  display: inline-block;
  max-width: 100%;
  padding: 3px 8px;
  overflow-wrap: anywhere;
  word-break: break-word;
  color: var(--rh-code-ink);
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, "SFMono-Regular", monospace;
  font-size: 11.5px;
  line-height: 1.5;
  background: var(--rh-code-bg);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
  user-select: all;
}

.info-list {
  display: flex;
  flex-direction: column;
  gap: 10px;
  margin: 0;
  padding: 0;
}

.info-row {
  display: flex;
  flex-wrap: wrap;
  align-items: baseline;
  justify-content: space-between;
  gap: 4px 12px;
}

.info-row dt {
  color: var(--rh-muted);
  font-size: 12px;
}

.info-row dd {
  margin: 0;
  overflow-wrap: anywhere;
  color: var(--rh-ink-2);
  font-size: 12.5px;
  font-weight: 600;
  text-align: right;
}

/* Storage */

.path-list {
  display: flex;
  flex-direction: column;
  gap: 13px;
}

.path-item {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 5px;
  min-width: 0;
}

.path-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 600;
}

.path-hint {
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.55;
  overflow-wrap: anywhere;
}

.storage-note {
  margin: 12px 0 0;
  padding-top: 10px;
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.55;
  border-top: 1px solid var(--rh-border-soft);
}

.settings-footnote {
  margin: 0;
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.5;
}

@media (max-width: 1080px) {
  .settings-grid {
    grid-template-columns: minmax(0, 1fr);
  }
}

@media (max-width: 560px) {
  .settings-card .rh-card-head {
    align-items: flex-start;
  }

  .kv-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .pref-label {
    flex-basis: 100%;
  }

  .info-row {
    align-items: flex-start;
  }

  .info-row dd {
    text-align: left;
  }

  .settings-card-icon {
    width: 28px;
    height: 28px;
    font-size: 14px;
  }
}

@media (prefers-reduced-motion: reduce) {
  .diag-spinner {
    animation: none;
  }
}
</style>
