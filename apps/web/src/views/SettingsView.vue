<script setup lang="ts">
import { computed, h, onMounted, ref } from "vue";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  CircleCheck,
  Connection,
  FolderOpened,
  Monitor,
  Refresh,
  RefreshRight,
  Setting,
  Tools,
  VideoPause,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import { ApiError, request } from "../api";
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

interface LanStatus {
  mode: "loopback" | "lan";
  bind_address: string;
  port: number;
  auth_required: boolean;
  tls: string;
  tls_proxy: boolean;
  setup_pending: boolean;
  username?: string;
  credentials_file?: string;
}

interface LanEnableResult {
  mode: "lan";
  bind_address: string;
  port: number;
  auth_required: boolean;
  tls: string;
  credentials?: {
    username: string;
    password: string;
    once_file: string;
    note?: string;
  } | null;
}

interface DesktopServiceStatus {
  serviceName: string;
  installed: boolean;
  state: string;
  pid: number;
  hubHealthy: boolean;
  startType: string;
  displayName: string;
  binaryPath: string;
  account: string;
  toolAvailable: boolean;
  checkedAt: string;
  error: string;
  isAdmin?: boolean;
  paths?: {
    rhServiceExe: string;
    hubExe: string;
    webRoot: string;
  };
}

interface DesktopServiceActionResult {
  ok: boolean;
  action: string;
  errorCode: string;
  message: string;
  needsAdmin: boolean;
  cancelled: boolean;
  exitCode: number;
  detail: string;
  status: DesktopServiceStatus | null;
  isAdmin?: boolean;
}

interface DesktopServiceBridge {
  isDesktop?: boolean;
  serviceStatus?: () => Promise<DesktopServiceStatus>;
  serviceAction?: (
    action: string,
    options?: { elevate?: boolean },
  ) => Promise<DesktopServiceActionResult>;
}

const LAN_CONFIRM_PHRASE = "ENABLE LAN ACCESS";

// Default locations only; the Hub accepts --data-dir and the Windows service
// keeps its own log at C:\ProgramData\RenameHub\service\service.log.
const DATA_DIR = "%LOCALAPPDATA%\\RenameHub\\data";
const SERVICE_LOG = "C:\\ProgramData\\RenameHub\\service\\service.log";

const refreshing = ref(false);
const lanStatus = ref<LanStatus | null>(null);
const lanError = ref("");
const lanLoading = ref(false);
const lanBusy = ref(false);
const showEnableForm = ref(false);
const lanBindAddress = ref("0.0.0.0");
const lanConfirmPhrase = ref("");

// Service control is only available through the Electron preload bridge. The
// browser build keeps the status read-only and explains how to use the script.
const desktopBridge: DesktopServiceBridge | undefined = (() => {
  if (typeof window === "undefined") return undefined;
  const candidate = (window as unknown as { renamehubDesktop?: DesktopServiceBridge })
    .renamehubDesktop;
  if (
    candidate &&
    typeof candidate.serviceStatus === "function" &&
    typeof candidate.serviceAction === "function"
  ) {
    return candidate;
  }
  return undefined;
})();

const serviceStatus = ref<DesktopServiceStatus | null>(null);
const serviceLoading = ref(false);
const serviceBusy = ref("");
const serviceError = ref("");

/** Inline bilingual helper for the LAN section (kept local to avoid touching i18n.ts). */
function L(zh: string, en: string): string {
  return locale.value === "en" ? en : zh;
}

const lanEnabled = computed(() => lanStatus.value?.mode === "lan");
const lanModeLabel = computed(() =>
  lanEnabled.value
    ? L("已开启（需登录）", "Enabled (login required)")
    : L("已关闭（仅本机回环）", "Off (loopback only)"),
);
const lanBindText = computed(() => {
  if (!lanStatus.value || lanStatus.value.mode !== "lan") return "127.0.0.1";
  return lanStatus.value.bind_address;
});
const lanPortText = computed(() => lanStatus.value?.port ?? 18420);
const lanTlsText = computed(() =>
  lanStatus.value?.tls_proxy
    ? L("由前置反向代理终止 TLS（Hub 自身仍为 HTTP）", "TLS terminated by a reverse proxy (Hub itself is HTTP)")
    : L("无（HTTP，仅限可信网络）", "None (HTTP; trusted networks only)"),
);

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

const serviceStateLabel = computed(() => {
  if (!desktopBridge) return L("仅桌面端", "Desktop only");
  if (serviceLoading.value && !serviceStatus.value) return L("检查中", "Checking");
  const state = serviceStatus.value?.state || "unknown";
  if (state === "RUNNING") return L("运行中", "Running");
  if (state === "STOPPED") return L("已停止", "Stopped");
  if (state === "START_PENDING") return L("正在启动", "Starting");
  if (state === "STOP_PENDING") return L("正在停止", "Stopping");
  if (state === "PAUSED") return L("已暂停", "Paused");
  if (state === "not-installed") return L("未安装", "Not installed");
  return L("未知", "Unknown");
});

const serviceTone = computed(() => {
  const state = serviceStatus.value?.state || "";
  if (state === "RUNNING") return "success";
  if (state === "STOPPED" || state === "not-installed") return "warning";
  if (state === "START_PENDING" || state === "STOP_PENDING" || state === "PAUSED") {
    return "warning";
  }
  return "danger";
});

const serviceInstalled = computed(() => Boolean(serviceStatus.value?.installed));
const serviceRunning = computed(() => serviceStatus.value?.state === "RUNNING");
const serviceTransitional = computed(() =>
  ["START_PENDING", "STOP_PENDING"].includes(serviceStatus.value?.state || ""),
);
const serviceCanStart = computed(
  () =>
    Boolean(desktopBridge) &&
    serviceInstalled.value &&
    !serviceRunning.value &&
    !serviceTransitional.value &&
    !serviceBusy.value,
);
const serviceCanStop = computed(
  () =>
    Boolean(desktopBridge) &&
    serviceRunning.value &&
    !serviceTransitional.value &&
    !serviceBusy.value,
);
const serviceCanRestart = computed(
  () =>
    Boolean(desktopBridge) &&
    serviceInstalled.value &&
    !serviceTransitional.value &&
    !serviceBusy.value,
);
const serviceCanRepair = computed(
  () => Boolean(desktopBridge) && Boolean(serviceStatus.value?.toolAvailable) && !serviceBusy.value,
);
const serviceStartTypeLabel = computed(() => {
  const type = serviceStatus.value?.startType || "unknown";
  if (type === "delayed-auto") return L("自动（延迟启动）", "Automatic (delayed)");
  if (type === "auto") return L("自动", "Automatic");
  if (type === "demand") return L("手动", "Manual");
  if (type === "disabled") return L("已禁用", "Disabled");
  return L("未知", "Unknown");
});
const serviceHubLabel = computed(() => {
  if (!serviceStatus.value?.installed) return "—";
  return serviceStatus.value.hubHealthy ? L("正常", "OK") : L("异常", "Unhealthy");
});
const servicePrivilegeLabel = computed(() => {
  if (!serviceStatus.value) return "—";
  return serviceStatus.value.isAdmin
    ? L("管理员", "Administrator")
    : L("标准用户（需 UAC 授权）", "Standard user (UAC required)");
});

function chooseTheme(next: "light" | "dark") {
  if (theme.value !== next) {
    toggleTheme();
  }
}

function chooseLocale(next: Locale) {
  setLocale(next);
}

async function refreshService() {
  if (!desktopBridge || serviceLoading.value) {
    return;
  }
  serviceLoading.value = true;
  try {
    const status = await desktopBridge.serviceStatus!();
    serviceStatus.value = status;
    serviceError.value = status.error || "";
  } catch (error) {
    serviceStatus.value = null;
    serviceError.value = error instanceof Error ? error.message : String(error);
  } finally {
    serviceLoading.value = false;
  }
}

function describeServiceError(result: DesktopServiceActionResult): string {
  const detail = (result.detail || result.message || "").trim();
  if (result.errorCode === "access-denied" || result.needsAdmin) {
    return (
      L(
        "需要管理员权限才能操作 Windows 服务。",
        "Administrator privileges are required to control the Windows service.",
      ) + (detail ? `（${detail.slice(0, 240)}）` : "")
    );
  }
  if (result.errorCode === "not-installed") {
    return L(
      "未找到 RenameHubAgent 服务；可使用“修复（重注册服务）”重新注册。",
      "The RenameHubAgent service was not found; use Repair to register it again.",
    );
  }
  return detail || L("服务操作失败。", "The service action failed.");
}

function serviceSuccessText(action: string, result: DesktopServiceActionResult): string {
  if (result.errorCode === "already-running") {
    return L("服务已在运行。", "The service is already running.");
  }
  if (result.errorCode === "already-stopped") {
    return L("服务已停止。", "The service is already stopped.");
  }
  if (action === "start") return L("已启动 RenameHubAgent 服务。", "RenameHubAgent service started.");
  if (action === "stop") return L("已停止 RenameHubAgent 服务。", "RenameHubAgent service stopped.");
  if (action === "restart") {
    return L("已重启 RenameHubAgent 服务。", "RenameHubAgent service restarted.");
  }
  return L("已重新注册 RenameHubAgent 服务。", "RenameHubAgent service re-registered.");
}

async function confirmServiceAction(action: string): Promise<boolean> {
  if (action === "start") return true;
  const prompts: Record<string, { title: string; body: string; confirm: string }> = {
    stop: {
      title: L("停止本机服务", "Stop local service"),
      body: L(
        "停止 RenameHubAgent 后，由该服务守护的本机 Hub 也会停止，当前页面会离线，直到重新启动服务。继续？",
        "Stopping RenameHubAgent also stops the Local Hub it guards. This page goes offline until the service is started again. Continue?",
      ),
      confirm: L("停止服务", "Stop service"),
    },
    restart: {
      title: L("重启本机服务", "Restart local service"),
      body: L(
        "重启会短暂中断本机 Hub，当前页面可能短暂离线后自动恢复。继续？",
        "Restarting briefly interrupts the Local Hub; this page may go offline and then recover. Continue?",
      ),
      confirm: L("重启服务", "Restart service"),
    },
    repair: {
      title: L("修复（重注册服务）", "Repair (re-register service)"),
      body: L(
        "将使用当前应用目录的 rh-service.exe 重新注册 RenameHubAgent 服务并启动；可能需要管理员权限。继续？",
        "This re-registers RenameHubAgent using the rh-service.exe in the current app directory and starts it. Administrator rights may be required. Continue?",
      ),
      confirm: L("重新注册服务", "Re-register service"),
    },
  };
  const prompt = prompts[action];
  if (!prompt) return true;
  try {
    await ElMessageBox.confirm(prompt.body, prompt.title, {
      confirmButtonText: prompt.confirm,
      cancelButtonText: L("取消", "Cancel"),
      type: "warning",
    });
    return true;
  } catch {
    return false;
  }
}

async function controlService(action: "start" | "stop" | "restart" | "repair") {
  if (!desktopBridge || serviceBusy.value) return;
  serviceError.value = "";
  if (!(await confirmServiceAction(action))) return;
  serviceBusy.value = action;
  try {
    let result = await desktopBridge.serviceAction!(action, { elevate: false });
    if (!result.ok && result.needsAdmin && !result.cancelled) {
      const runElevated = await ElMessageBox.confirm(
        L(
          "此操作需要管理员权限，Windows 将弹出 UAC 授权窗口。是否以管理员身份继续？",
          "This action requires administrator rights and Windows will show a UAC prompt. Continue as administrator?",
        ),
        L("需要管理员权限", "Administrator privileges required"),
        {
          confirmButtonText: L("以管理员身份运行", "Run as administrator"),
          cancelButtonText: L("取消", "Cancel"),
          type: "warning",
        },
      )
        .then(() => true)
        .catch(() => false);
      if (!runElevated) {
        return;
      }
      result = await desktopBridge.serviceAction!(action, { elevate: true });
    }
    if (result.ok) {
      if (result.status) {
        serviceStatus.value = {
          ...(serviceStatus.value || {}),
          ...result.status,
        } as DesktopServiceStatus;
      }
      ElMessage.success(serviceSuccessText(action, result));
      await new Promise((resolve) => window.setTimeout(resolve, 600));
      await Promise.all([refreshHealth(), refreshService()]);
    } else if (result.cancelled) {
      ElMessage.info(
        L("已取消管理员授权，服务未变更。", "Elevation was cancelled; the service was not changed."),
      );
    } else {
      serviceError.value = describeServiceError(result);
      ElMessage.error(serviceError.value);
    }
  } catch (error) {
    serviceError.value = error instanceof Error ? error.message : String(error);
    ElMessage.error(serviceError.value);
  } finally {
    serviceBusy.value = "";
  }
}

async function refresh() {
  if (refreshing.value) {
    return;
  }
  refreshing.value = true;
  try {
    await Promise.all([refreshHealth(), refreshLan(), refreshService()]);
  } finally {
    refreshing.value = false;
  }
}

async function refreshLan() {
  if (lanLoading.value) {
    return;
  }
  lanLoading.value = true;
  lanError.value = "";
  try {
    lanStatus.value = await request<LanStatus>("/lan/status");
  } catch (error) {
    lanError.value = error instanceof ApiError ? error.message : String(error);
  } finally {
    lanLoading.value = false;
  }
}

function openEnableForm() {
  lanError.value = "";
  lanConfirmPhrase.value = "";
  lanBindAddress.value = "0.0.0.0";
  showEnableForm.value = true;
}

async function submitEnable() {
  if (lanBusy.value) {
    return;
  }
  lanError.value = "";
  if (lanConfirmPhrase.value.trim() !== LAN_CONFIRM_PHRASE) {
    lanError.value = L(
      `请输入确认短语 ${LAN_CONFIRM_PHRASE}`,
      `Type ${LAN_CONFIRM_PHRASE} to confirm`,
    );
    return;
  }
  const bindAddress = lanBindAddress.value.trim() || "0.0.0.0";
  if (bindAddress !== "0.0.0.0" && !/^\d{1,3}(\.\d{1,3}){3}$/.test(bindAddress)) {
    lanError.value = L(
      "绑定地址必须是 0.0.0.0 或一个本机 IPv4 地址",
      "Bind address must be 0.0.0.0 or a local IPv4 address",
    );
    return;
  }
  lanBusy.value = true;
  try {
    const result = await request<LanEnableResult>("/lan/enable", {
      method: "POST",
      body: JSON.stringify({
        confirm: lanConfirmPhrase.value.trim(),
        bind_address: bindAddress,
      }),
    });
    showEnableForm.value = false;
    lanConfirmPhrase.value = "";
    const credentials = result.credentials ?? null;
    const onceFile = credentials?.once_file ?? "lan-credentials-once.txt";
    const paragraphStyle =
      "margin: 0 0 6px; font-size: 13px; line-height: 1.65; word-break: break-word;";
    const credentialStyle =
      "margin: 0 0 6px; font-size: 13px; line-height: 1.65; font-family: Consolas, monospace; word-break: break-all;";
    const nodes = [
      h(
        "p",
        { style: paragraphStyle },
        credentials
          ? L(
              "局域网访问已开启。以下凭据只显示这一次，请立即保存：",
              "LAN access is enabled. These credentials are shown only once — save them now:",
            )
          : L(
              "局域网访问已开启。请使用已有的 LAN 用户名和密码登录。",
              "LAN access is enabled. Sign in with the existing LAN credentials.",
            ),
      ),
    ];
    if (credentials) {
      nodes.push(
        h("p", { style: credentialStyle }, `${L("用户名", "Username")}: ${credentials.username}`),
        h("p", { style: credentialStyle }, `${L("密码", "Password")}: ${credentials.password}`),
      );
    }
    nodes.push(
      h(
        "p",
        { style: paragraphStyle },
        credentials
          ? L(
              `凭据同时写入 Hub 数据目录的 ${onceFile}（桌面端通常为 %APPDATA%\\RenameHub\\data，直接启动为 %LOCALAPPDATA%\\RenameHub\\data），首次登录成功后自动删除。`,
              `The same credentials were written to ${onceFile} in the Hub data directory (desktop-launched: %APPDATA%\\RenameHub\\data; direct Hub/service: %LOCALAPPDATA%\\RenameHub\\data) and are deleted after the first successful login.`,
            )
          : L(
              "凭据保存在 Hub 数据目录的 lan-auth.json（仅存哈希）。",
              "Credentials are stored in lan-auth.json in the Hub data directory (hash only).",
            ),
      ),
      h(
        "p",
        { style: paragraphStyle },
        L(
          "点击下方按钮后页面会重新加载并进入登录页。当前局域网访问为 HTTP（无 TLS），请仅在可信网络使用或在前置反向代理终止 TLS。",
          "After you confirm, the page reloads to the sign-in screen. LAN access uses HTTP (no TLS); use it only on a trusted network or terminate TLS at a reverse proxy.",
        ),
      ),
    );
    await ElMessageBox.alert(
      h("div", {}, nodes),
      L("局域网访问已开启", "LAN access enabled"),
      {
        confirmButtonText: L("我已保存，重新加载登录", "Saved — reload to sign in"),
        showClose: false,
        closeOnClickModal: false,
        closeOnPressEscape: false,
        type: "warning",
      },
    ).catch(() => {});
    window.location.reload();
  } catch (error) {
    lanError.value = error instanceof ApiError ? error.message : String(error);
    ElMessage.error(lanError.value);
  } finally {
    lanBusy.value = false;
  }
}

async function submitDisable() {
  if (lanBusy.value) {
    return;
  }
  lanError.value = "";
  try {
    await ElMessageBox.confirm(
      L(
        "关闭后 Hub 会立即停止非回环监听并回到 127.0.0.1，所有局域网登录会话失效。继续？",
        "Disabling immediately stops the non-loopback listener, returns to 127.0.0.1 and invalidates all LAN sessions. Continue?",
      ),
      L("关闭局域网访问", "Disable LAN access"),
      {
        confirmButtonText: L("关闭局域网访问", "Disable"),
        cancelButtonText: L("取消", "Cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  lanBusy.value = true;
  try {
    await request("/lan/disable", { method: "POST", body: "{}" });
    ElMessage.success(
      L(
        "已关闭局域网访问，正在恢复本机回环访问…",
        "LAN access disabled; restoring loopback access…",
      ),
    );
    window.setTimeout(() => window.location.reload(), 900);
  } catch (error) {
    lanError.value = error instanceof ApiError ? error.message : String(error);
    ElMessage.error(lanError.value);
    lanBusy.value = false;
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

          <div
            id="settings-service-control"
            class="service-control"
            :aria-busy="serviceLoading || Boolean(serviceBusy)"
          >
            <div class="service-control-head">
              <div class="service-control-copy">
                <span class="service-control-title">
                  {{ L("Windows 服务（RenameHubAgent）", "Windows service (RenameHubAgent)") }}
                </span>
                <p class="service-control-hint">
                  {{ L("延迟自动启动并守护本机 Hub；启停、重启与修复需要管理员权限。", "Delayed auto-start guardian for the Local Hub; start, stop, restart and repair require administrator rights.") }}
                </p>
              </div>
              <span
                class="status-tag"
                :class="`is-${serviceTone}`"
                role="status"
                aria-live="polite"
                data-testid="service-state"
              >
                {{ serviceStateLabel }}
              </span>
            </div>

            <div v-if="!desktopBridge" class="service-fallback" role="note">
              {{ L("当前为浏览器访问，服务启停/修复仅在 RenameHub 桌面端可用。可运行安装目录下的 scripts\\renamehub-service.ps1 或 sc.exe 管理 RenameHubAgent。", "Browser mode: service control is only available in the RenameHub desktop app. Use scripts\\renamehub-service.ps1 from the install directory or sc.exe to manage RenameHubAgent.") }}
            </div>
            <template v-else>
              <dl class="service-meta">
                <div class="service-meta-item">
                  <dt>{{ L("服务名", "Service") }}</dt>
                  <dd class="mono">{{ serviceStatus?.serviceName || "RenameHubAgent" }}</dd>
                </div>
                <div class="service-meta-item">
                  <dt>{{ L("启动类型", "Startup") }}</dt>
                  <dd>{{ serviceStartTypeLabel }}</dd>
                </div>
                <div class="service-meta-item">
                  <dt>PID</dt>
                  <dd>{{ serviceStatus?.pid ? serviceStatus.pid : "—" }}</dd>
                </div>
                <div class="service-meta-item">
                  <dt>{{ L("Hub 健康", "Hub health") }}</dt>
                  <dd>{{ serviceHubLabel }}</dd>
                </div>
                <div class="service-meta-item">
                  <dt>{{ L("当前权限", "Privilege") }}</dt>
                  <dd>{{ servicePrivilegeLabel }}</dd>
                </div>
                <div class="service-meta-item">
                  <dt>{{ L("控制工具", "Control tool") }}</dt>
                  <dd>
                    {{ serviceStatus?.toolAvailable ? L("可用", "Available") : L("缺失", "Missing") }}
                  </dd>
                </div>
              </dl>
              <div
                class="service-actions"
                role="group"
                :aria-label="L('服务控制', 'Service control')"
              >
                <el-button
                  id="settings-service-start"
                  type="primary"
                  :icon="VideoPlay"
                  :loading="serviceBusy === 'start'"
                  :disabled="!serviceCanStart"
                  @click="controlService('start')"
                >
                  {{ L("启动", "Start") }}
                </el-button>
                <el-button
                  id="settings-service-stop"
                  :icon="VideoPause"
                  :loading="serviceBusy === 'stop'"
                  :disabled="!serviceCanStop"
                  @click="controlService('stop')"
                >
                  {{ L("停止", "Stop") }}
                </el-button>
                <el-button
                  id="settings-service-restart"
                  :icon="RefreshRight"
                  :loading="serviceBusy === 'restart'"
                  :disabled="!serviceCanRestart"
                  @click="controlService('restart')"
                >
                  {{ L("重启", "Restart") }}
                </el-button>
                <el-button
                  id="settings-service-repair"
                  :icon="Tools"
                  :loading="serviceBusy === 'repair'"
                  :disabled="!serviceCanRepair"
                  @click="controlService('repair')"
                >
                  {{ L("修复（重注册服务）", "Repair (re-register)") }}
                </el-button>
              </div>
              <p v-if="serviceError" class="service-error" role="alert">{{ serviceError }}</p>
              <p class="service-note">
                {{ L("修复会用当前应用目录的 rh-service.exe 重新注册服务；非管理员操作时会在确认后弹出 UAC。", "Repair re-registers the service with rh-service.exe from the current app directory; non-admin actions prompt for UAC after confirmation.") }}
              </p>
            </template>
          </div>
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
          class="rh-card settings-card settings-lan"
          aria-labelledby="settings-lan-title"
        >
          <div class="rh-card-head is-tight">
            <div class="settings-card-heading">
              <span
                class="settings-card-icon"
                :class="lanEnabled ? 'is-warning' : ''"
                aria-hidden="true"
              ><el-icon><Connection /></el-icon></span>
              <div>
                <h3 id="settings-lan-title" class="rh-card-title">
                  {{ L("局域网访问", "LAN access") }}
                </h3>
                <p class="rh-card-sub">
                  {{ L("默认关闭，仅监听 127.0.0.1；显式开启后需登录", "Off by default (127.0.0.1 only); explicit opt-in requires sign-in") }}
                </p>
              </div>
            </div>
            <el-button :icon="Refresh" :loading="lanLoading" @click="refreshLan">
              {{ L("刷新", "Refresh") }}
            </el-button>
          </div>

          <div class="settings-status-row">
            <span
              class="status-tag"
              :class="lanEnabled ? 'is-warning' : 'is-success'"
              role="status"
              aria-live="polite"
            >
              {{ lanModeLabel }}
            </span>
            <span class="settings-status-note">
              {{ L("绑定", "Bind") }}: <code class="mono">{{ lanBindText }}</code>
              · {{ L("端口", "Port") }} {{ lanPortText }}
            </span>
          </div>

          <dl class="kv-grid">
            <div class="kv-item">
              <dt>{{ L("认证", "Authentication") }}</dt>
              <dd>{{ lanEnabled ? L("必须登录（会话 Cookie）", "Required (session cookie)") : L("本机页面令牌", "Local page token") }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ L("传输加密", "Transport security") }}</dt>
              <dd>{{ lanTlsText }}</dd>
            </div>
            <div class="kv-item">
              <dt>{{ L("一次性凭据", "One-time credentials") }}</dt>
              <dd>{{ lanStatus?.setup_pending ? L("待首次登录", "Pending first sign-in") : L("无", "None") }}</dd>
            </div>
          </dl>

          <div v-if="lanEnabled" class="lan-actions">
            <p class="lan-note">
              {{ L("当前局域网访问使用 HTTP（本版本不含 TLS），仅建议在可信网络使用，或在前置反向代理终止 TLS。关闭后立即停止非回环监听并回到 127.0.0.1。", "LAN access uses HTTP (no TLS in this build). Use it only on a trusted network or terminate TLS at a reverse proxy. Disabling stops the non-loopback listener immediately and returns to 127.0.0.1.") }}
            </p>
            <el-button type="danger" plain :loading="lanBusy" @click="submitDisable">
              {{ L("关闭局域网访问", "Disable LAN access") }}
            </el-button>
          </div>

          <template v-else>
            <div class="lan-risk" role="note">
              <strong>{{ L("开启前请确认风险", "Confirm the risks before enabling") }}</strong>
              <ul>
                <li>
                  {{ L("开启后本机文件操作 API 会暴露到局域网，任何能访问该端口的人都需要登录；", "File-operation APIs become reachable from the LAN; everyone who can reach the port must sign in.") }}
                </li>
                <li>
                  {{ L("本版本 Hub 不内置 HTTPS/TLS，局域网流量未加密；建议仅绑定具体网卡并用防火墙限制来源，或在前置反向代理终止 TLS。", "This Hub build has no built-in HTTPS/TLS, so LAN traffic is unencrypted. Prefer binding a specific interface and restricting sources with the firewall, or terminate TLS at a reverse proxy.") }}
                </li>
                <li>
                  {{ L("首次开启会生成一次性用户名/密码并写入数据目录；请立即保存，首次登录后该文件自动删除。", "The first enable generates one-time credentials in the data directory; save them immediately — the file is deleted after the first successful login.") }}
                </li>
              </ul>
            </div>

            <div v-if="!showEnableForm" class="lan-actions">
              <el-button type="primary" @click="openEnableForm">
                {{ L("开启局域网访问…", "Enable LAN access…") }}
              </el-button>
            </div>

            <div v-else class="lan-enable-form">
              <label class="lan-field">
                <span>{{ L("绑定地址", "Bind address") }}</span>
                <el-input
                  v-model="lanBindAddress"
                  placeholder="0.0.0.0"
                  :disabled="lanBusy"
                />
                <small>
                  {{ L("0.0.0.0 表示所有网卡；也可填本机某个局域网 IPv4 地址。", "0.0.0.0 means all interfaces; you can also enter a specific local LAN IPv4 address.") }}
                </small>
              </label>
              <label class="lan-field">
                <span>{{ L(`输入确认短语 ${LAN_CONFIRM_PHRASE} 以继续`, `Type ${LAN_CONFIRM_PHRASE} to confirm`) }}</span>
                <el-input
                  v-model="lanConfirmPhrase"
                  :placeholder="LAN_CONFIRM_PHRASE"
                  :disabled="lanBusy"
                  @keyup.enter="submitEnable"
                />
              </label>
              <p v-if="lanError" class="lan-error" role="alert">{{ lanError }}</p>
              <div class="lan-form-actions">
                <el-button
                  type="primary"
                  :loading="lanBusy"
                  :disabled="lanConfirmPhrase.trim() !== LAN_CONFIRM_PHRASE"
                  @click="submitEnable"
                >
                  {{ L("确认开启", "Enable") }}
                </el-button>
                <el-button :disabled="lanBusy" @click="showEnableForm = false">
                  {{ L("取消", "Cancel") }}
                </el-button>
              </div>
            </div>
          </template>

          <p v-if="lanError && !showEnableForm" class="lan-error" role="alert">{{ lanError }}</p>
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
  grid-template-columns: minmax(0, 1.3fr) minmax(0, 1fr);
  gap: 14px;
  align-items: start;
}

.settings-col {
  display: flex;
  flex-direction: column;
  gap: 14px;
  min-width: 0;
}

.settings-card {
  padding: 14px 16px;
  min-width: 0;
}

.settings-card .rh-card-head {
  flex-wrap: wrap;
  align-items: center;
  gap: 8px 12px;
  margin-bottom: 10px;
}

.settings-card .rh-card-sub {
  margin-top: 2px;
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
  margin-bottom: 10px;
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
  gap: 8px;
  margin: 0;
  padding: 0;
}

.kv-item {
  min-width: 0;
  padding: 7px 9px;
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
  margin: 3px 0 0;
  overflow-wrap: anywhere;
  color: var(--rh-ink);
  font-size: 12.5px;
  font-weight: 600;
  line-height: 1.4;
}

/* Windows service control (UI-007) */

.service-control {
  margin-top: 12px;
  padding-top: 11px;
  border-top: 1px solid var(--rh-border-soft);
}

.service-control-head {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: 6px 10px;
  margin-bottom: 8px;
}

.service-control-copy {
  flex: 1 1 220px;
  min-width: 0;
}

.service-control-title {
  display: block;
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
  line-height: 1.4;
}

.service-control-hint {
  margin: 2px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.5;
}

.service-meta {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 6px 8px;
  margin: 0 0 10px;
  padding: 0;
}

.service-meta-item {
  min-width: 0;
  padding: 6px 8px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 7px;
}

.service-meta-item dt {
  margin: 0;
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
  letter-spacing: 0.03em;
}

.service-meta-item dd {
  margin: 3px 0 0;
  overflow-wrap: anywhere;
  color: var(--rh-ink);
  font-size: 12px;
  font-weight: 600;
  line-height: 1.35;
}

.service-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
}

.service-actions .el-button {
  margin-left: 0;
}

.service-fallback {
  margin: 8px 0 0;
  padding: 8px 10px;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.55;
  overflow-wrap: anywhere;
  background: var(--rh-surface-2);
  border: 1px dashed var(--rh-border-strong);
  border-radius: 8px;
}

.service-error {
  margin: 8px 0 0;
  padding: 7px 10px;
  color: var(--rh-danger-ink);
  font-size: 11.5px;
  line-height: 1.55;
  overflow-wrap: anywhere;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 8px;
}

.service-note {
  margin: 8px 0 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.5;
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
  gap: 12px;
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
  padding: 8px 10px;
  margin-bottom: 10px;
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
  gap: 8px;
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
  gap: 10px;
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
  margin: 10px 0 0;
  padding-top: 8px;
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.55;
  border-top: 1px solid var(--rh-border-soft);
}

.settings-footnote {
  margin: -2px 0 0;
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.5;
}

/* LAN access (WEB-007 / DEP-015) */

.lan-actions {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 8px;
  margin-top: 10px;
}

.lan-note {
  margin: 0;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.5;
}

.lan-risk {
  margin-top: 10px;
  padding: 9px 11px;
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
  border: 1px solid var(--rh-warning-border);
  border-radius: 9px;
}

.lan-risk strong {
  display: block;
  margin-bottom: 4px;
  font-size: 12px;
}

.lan-risk ul {
  columns: 2;
  column-gap: 16px;
  margin: 0;
  padding-left: 16px;
  font-size: 11.5px;
  line-height: 1.5;
}

.lan-risk li {
  break-inside: avoid;
  overflow-wrap: anywhere;
}

.lan-enable-form {
  display: flex;
  flex-direction: column;
  gap: 11px;
  margin-top: 12px;
  padding: 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 9px;
}

.lan-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
  min-width: 0;
}

.lan-field > span {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 600;
}

.lan-field small {
  color: var(--rh-muted);
  font-size: 11px;
  line-height: 1.55;
}

.lan-form-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
}

.lan-error {
  margin: 0;
  padding: 7px 10px;
  color: var(--rh-danger-ink);
  font-size: 11.5px;
  line-height: 1.55;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 8px;
}

.settings-lan .kv-item dd {
  font-size: 12px;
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

  .service-meta {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .lan-risk ul {
    columns: 1;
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
