import { readonly, ref } from "vue";

export type Locale = "zh" | "en";

const STORAGE_KEY = "renamehub.locale";

const zh = {
  "brand.name": "RenameHub 批量重命名",
  "brand.subtitle": "文件命名治理平台",
  "brand.logoAlt": "RenameHub 标识",

  "nav.ariaTools": "工具导航",
  "nav.ariaRenameTools": "重命名工具",
  "nav.ariaOther": "其他",
  "nav.files": "文件重命名",
  "nav.folders": "文件夹重命名",
  "nav.mixed": "文件+文件夹",
  "nav.timeFiles": "文件时间属性",
  "nav.timeFolders": "文件夹时间属性",
  "nav.extractFiles": "提取文件名称",
  "nav.extractFolders": "提取文件夹名称",
  "nav.mkdir": "批量新建文件夹",
  "nav.collect": "收集最新版本",
  "nav.flatten": "展平整理",
  "nav.moveCopy": "批量移动/复制",
  "nav.jobs": "任务记录",
  "nav.settings": "设置",

  "topbar.healthOnline": "本机服务正常",
  "topbar.healthOffline": "本机服务离线",
  "topbar.healthChecking": "正在连接",
  "topbar.healthTooltipConnecting": "正在连接本机服务",
  "topbar.healthTooltipOffline": "无法连接本机服务，可在“设置”中查看诊断建议",
  "topbar.healthTooltip": "RenameHub 本机服务 {version} · commit {commit} · 运行 {uptime}",
  "topbar.themeToDark": "切换为深色模式",
  "topbar.themeToLight": "切换为浅色模式",
  "topbar.profileTitle": "本机模式，无远程账号",
  "topbar.profileAvatar": "本",
  "topbar.profileName": "本机管理员",
  "topbar.profileRole": "本地模式",

  "status.localMode": "本机模式 · 127.0.0.1:18420",
  "status.filesStayLocal": "文件内容不出本机",
  "status.safety": "预览后才执行 · 执行后可撤销",
  "status.version": "RenameHub {version}",

  "page.jobs.title": "任务记录",
  "page.jobs.subtitle": "查看已执行任务的逐项结果，必要时撤销改名",
  "page.settings.title": "设置",
  "page.settings.subtitle": "本机服务、界面语言、主题与数据目录",

  "settings.service.title": "本机服务状态",
  "settings.service.subtitle": "通过 /api/v1/health 实时检查本机 Hub",
  "settings.service.refresh": "刷新状态",
  "settings.service.online": "在线",
  "settings.service.offline": "离线",
  "settings.service.checking": "检查中",
  "settings.service.version": "版本",
  "settings.service.commit": "构建提交",
  "settings.service.uptime": "运行时长",
  "settings.service.db": "数据存储",
  "settings.service.dbOk": "正常",
  "settings.service.dbUnknown": "未知",
  "settings.service.component": "服务组件",
  "settings.service.lastChecked": "最近检查",
  "settings.service.neverChecked": "尚未检查",
  "settings.service.onlineNote": "服务响应正常，数据保存在本机。",
  "settings.service.offlineNote": "无法访问本机服务，以下信息可能不完整。",

  "settings.connection.title": "本机地址与版本",
  "settings.connection.subtitle": "本机 Web 入口与当前运行版本",
  "settings.connection.address": "本机地址",
  "settings.connection.access": "访问范围",
  "settings.connection.localOnly": "仅本机（127.0.0.1），不对局域网开放",
  "settings.connection.version": "程序版本",
  "settings.connection.commit": "Git 提交",
  "settings.connection.unavailable": "未获取",

  "settings.preferences.title": "界面偏好",
  "settings.preferences.subtitle": "设置保存在本机浏览器，刷新后保持",
  "settings.preferences.language": "界面语言",
  "settings.preferences.languageHint": "切换后立即生效；尚未翻译的页面仍显示中文",
  "settings.preferences.langZh": "中文",
  "settings.preferences.langEn": "English",
  "settings.preferences.theme": "主题",
  "settings.preferences.themeHint": "切换浅色或深色外观",
  "settings.preferences.light": "浅色",
  "settings.preferences.dark": "深色",

  "settings.storage.title": "数据与日志目录",
  "settings.storage.subtitle": "默认位置，便于备份与排查问题",
  "settings.storage.dataLabel": "数据目录",
  "settings.storage.dataHint": "保存任务记录（jobs.db）等本机数据；开发模式为 build\\dev-data",
  "settings.storage.logLabel": "日志目录",
  "settings.storage.logHint": "安装版服务日志；开发模式日志位于 build\\logs\\local-hub.stdout.log 与 local-hub.stderr.log",
  "settings.storage.note": "以上为默认位置，实际路径以启动参数 --data-dir 或安装配置为准。",

  "settings.diagnostics.title": "诊断建议",
  "settings.diagnostics.subtitle": "服务异常时按以下步骤排查",
  "settings.diagnostics.checking": "正在检查本机服务状态…",
  "settings.diagnostics.onlineTitle": "本机服务运行正常",
  "settings.diagnostics.onlineBody": "无需处理。如页面数据异常，可刷新状态，或重新启动 RenameHub 本机服务。",
  "settings.diagnostics.offlineTitle": "本机服务当前离线",
  "settings.diagnostics.offlineBody": "页面无法访问 127.0.0.1:18420，请按以下步骤排查：",
  "settings.diagnostics.stepStart": "启动服务：运行 scripts\\start-all.ps1，或重启 RenameHub 本机服务（安装版由 RenameHubAgent 服务守护）。",
  "settings.diagnostics.stepPort": "检查端口：确认 127.0.0.1:18420 未被其他程序占用。",
  "settings.diagnostics.stepLog": "查看日志：安装版见 C:\\ProgramData\\RenameHub\\service\\service.log，开发模式见 build\\logs\\local-hub.*.log。",
  "settings.diagnostics.stepRefresh": "处理完成后点击“刷新状态”重新检查。",
  "settings.diagnostics.errorLabel": "最近错误",

  "settings.footnote": "所有设置仅保存在本机，不会上传到远端。",

  "time.seconds": "{n} 秒",
  "time.minutes": "{n} 分钟",
  "time.hours": "{h} 小时",
  "time.hoursMinutes": "{h} 小时 {m} 分钟",
  "time.days": "{d} 天",
  "time.daysHours": "{d} 天 {h} 小时",
} as const;

export type MessageKey = keyof typeof zh;

const en: Record<MessageKey, string> = {
  "brand.name": "RenameHub Batch Rename",
  "brand.subtitle": "File Naming Governance Platform",
  "brand.logoAlt": "RenameHub logo",

  "nav.ariaTools": "Tool navigation",
  "nav.ariaRenameTools": "Rename tools",
  "nav.ariaOther": "Other",
  "nav.files": "File Rename",
  "nav.folders": "Folder Rename",
  "nav.mixed": "Files + Folders",
  "nav.timeFiles": "File Times",
  "nav.timeFolders": "Folder Times",
  "nav.extractFiles": "Extract File Names",
  "nav.extractFolders": "Extract Folder Names",
  "nav.mkdir": "New Folders",
  "nav.collect": "Collect Latest",
  "nav.flatten": "Flatten",
  "nav.moveCopy": "Move / Copy",
  "nav.jobs": "Job History",
  "nav.settings": "Settings",

  "topbar.healthOnline": "Local service online",
  "topbar.healthOffline": "Local service offline",
  "topbar.healthChecking": "Connecting",
  "topbar.healthTooltipConnecting": "Connecting to the local service",
  "topbar.healthTooltipOffline": "Cannot reach the local service; open Settings for diagnostics",
  "topbar.healthTooltip": "RenameHub local service {version} · commit {commit} · uptime {uptime}",
  "topbar.themeToDark": "Switch to dark mode",
  "topbar.themeToLight": "Switch to light mode",
  "topbar.profileTitle": "Local mode, no remote account",
  "topbar.profileAvatar": "L",
  "topbar.profileName": "Local admin",
  "topbar.profileRole": "Local mode",

  "status.localMode": "Local mode · 127.0.0.1:18420",
  "status.filesStayLocal": "File contents stay local",
  "status.safety": "Preview first · Undo anytime",
  "status.version": "RenameHub {version}",

  "page.jobs.title": "Job History",
  "page.jobs.subtitle": "Review per-item results of applied jobs and undo renames when needed",
  "page.settings.title": "Settings",
  "page.settings.subtitle": "Local service, language, theme and data directories",

  "settings.service.title": "Local service status",
  "settings.service.subtitle": "Live check of the local Hub via /api/v1/health",
  "settings.service.refresh": "Refresh",
  "settings.service.online": "Online",
  "settings.service.offline": "Offline",
  "settings.service.checking": "Checking",
  "settings.service.version": "Version",
  "settings.service.commit": "Commit",
  "settings.service.uptime": "Uptime",
  "settings.service.db": "Data store",
  "settings.service.dbOk": "OK",
  "settings.service.dbUnknown": "Unknown",
  "settings.service.component": "Component",
  "settings.service.lastChecked": "Last checked",
  "settings.service.neverChecked": "Not checked yet",
  "settings.service.onlineNote": "The service is responding; data stays on this device.",
  "settings.service.offlineNote": "The local service is unreachable; details below may be incomplete.",

  "settings.connection.title": "Local address & version",
  "settings.connection.subtitle": "Local web entry point and running version",
  "settings.connection.address": "Local address",
  "settings.connection.access": "Access scope",
  "settings.connection.localOnly": "This device only (127.0.0.1); not exposed to the LAN",
  "settings.connection.version": "App version",
  "settings.connection.commit": "Git commit",
  "settings.connection.unavailable": "Unavailable",

  "settings.preferences.title": "Interface preferences",
  "settings.preferences.subtitle": "Stored in this browser and kept after refresh",
  "settings.preferences.language": "Interface language",
  "settings.preferences.languageHint": "Applies immediately; untranslated pages remain in Chinese",
  "settings.preferences.langZh": "中文",
  "settings.preferences.langEn": "English",
  "settings.preferences.theme": "Theme",
  "settings.preferences.themeHint": "Switch between light and dark appearance",
  "settings.preferences.light": "Light",
  "settings.preferences.dark": "Dark",

  "settings.storage.title": "Data & log directories",
  "settings.storage.subtitle": "Default locations for backup and troubleshooting",
  "settings.storage.dataLabel": "Data directory",
  "settings.storage.dataHint": "Local data such as job records (jobs.db); development mode uses build\\dev-data",
  "settings.storage.logLabel": "Log directory",
  "settings.storage.logHint": "Service log for installed builds; development logs live at build\\logs\\local-hub.stdout.log and local-hub.stderr.log",
  "settings.storage.note": "These are defaults; actual paths follow the --data-dir argument or installation configuration.",

  "settings.diagnostics.title": "Diagnostics",
  "settings.diagnostics.subtitle": "Troubleshooting steps when the service is unavailable",
  "settings.diagnostics.checking": "Checking local service status…",
  "settings.diagnostics.onlineTitle": "Local service is healthy",
  "settings.diagnostics.onlineBody": "No action needed. If the page looks stale, refresh the status or restart the local RenameHub service.",
  "settings.diagnostics.offlineTitle": "Local service is offline",
  "settings.diagnostics.offlineBody": "The page cannot reach 127.0.0.1:18420. Try the following:",
  "settings.diagnostics.stepStart": "Start the service: run scripts\\start-all.ps1, or restart the RenameHub local service (installed builds are guarded by RenameHubAgent).",
  "settings.diagnostics.stepPort": "Check the port: make sure 127.0.0.1:18420 is not used by another program.",
  "settings.diagnostics.stepLog": "Read the logs: C:\\ProgramData\\RenameHub\\service\\service.log for installed builds, or build\\logs\\local-hub.*.log in development.",
  "settings.diagnostics.stepRefresh": "When done, click “Refresh” to check again.",
  "settings.diagnostics.errorLabel": "Last error",

  "settings.footnote": "All settings are stored locally and never uploaded.",

  "time.seconds": "{n}s",
  "time.minutes": "{n}m",
  "time.hours": "{h}h",
  "time.hoursMinutes": "{h}h {m}m",
  "time.days": "{d}d",
  "time.daysHours": "{d}d {h}h",
};

const messages: Record<Locale, Record<MessageKey, string>> = { zh, en };

const currentLocale = ref<Locale>("zh");

/** Reactive, read-only view of the active interface language. */
export const locale = readonly(currentLocale);

function applyDocumentLocale(value: Locale) {
  if (typeof document === "undefined") {
    return;
  }
  document.documentElement.lang = value === "en" ? "en" : "zh-CN";
  document.title = value === "en" ? "RenameHub Batch Rename" : "RenameHub 批量重命名";
}

/** Restores the persisted language before the app mounts. */
export function initLocale(): Locale {
  let stored: string | null = null;
  try {
    stored = localStorage.getItem(STORAGE_KEY);
  } catch {
    stored = null;
  }
  const next: Locale = stored === "en" ? "en" : "zh";
  currentLocale.value = next;
  applyDocumentLocale(next);
  return next;
}

/** Switches the interface language and persists it for the next visit. */
export function setLocale(next: Locale) {
  if (next !== "zh" && next !== "en") {
    return;
  }
  currentLocale.value = next;
  applyDocumentLocale(next);
  try {
    localStorage.setItem(STORAGE_KEY, next);
  } catch {
    // Private mode or blocked storage: keep the in-memory language only.
  }
}

/** Translates a dictionary key, interpolating `{name}` placeholders. */
export function t(key: MessageKey, params?: Record<string, string | number>): string {
  const dictionary = messages[currentLocale.value] ?? messages.zh;
  const template = dictionary[key] ?? messages.zh[key] ?? key;
  if (!params) {
    return template;
  }
  return template.replace(/\{(\w+)\}/g, (match, name: string) => {
    const value = params[name];
    return value === undefined ? match : String(value);
  });
}

/** Formats a duration in seconds with locale-appropriate units. */
export function formatUptime(totalSeconds: number): string {
  const seconds = Math.max(0, Math.floor(totalSeconds));
  if (seconds < 60) {
    return t("time.seconds", { n: seconds });
  }
  if (seconds < 3600) {
    return t("time.minutes", { n: Math.floor(seconds / 60) });
  }
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  if (seconds < 86400) {
    return minutes > 0 ? t("time.hoursMinutes", { h: hours, m: minutes }) : t("time.hours", { h: hours });
  }
  const days = Math.floor(seconds / 86400);
  const remainingHours = Math.floor((seconds % 86400) / 3600);
  return remainingHours > 0
    ? t("time.daysHours", { d: days, h: remainingHours })
    : t("time.days", { d: days });
}

/** Formats a local timestamp for the "last checked" label. */
export function formatDateTime(date: Date): string {
  return new Intl.DateTimeFormat(currentLocale.value === "en" ? "en-US" : "zh-CN", {
    month: "2-digit",
    day: "2-digit",
    hour: "2-digit",
    minute: "2-digit",
    second: "2-digit",
    hour12: false,
  }).format(date);
}
