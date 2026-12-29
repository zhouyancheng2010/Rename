<script setup lang="ts">
import { computed, nextTick, onBeforeUnmount, onMounted, reactive, ref, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  ArrowLeft,
  ArrowRight,
  ArrowUp,
  CircleCheck,
  Clock,
  CopyDocument,
  Delete,
  Document,
  Download,
  Folder,
  FolderAdd,
  FolderChecked,
  FolderOpened,
  InfoFilled,
  Plus,
  Refresh,
  RefreshLeft,
  Search,
  Upload,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  applyChanges,
  clearSelection as clearPendingSelection,
  extractNames,
  getDesktopPath,
  getDrives,
  getHomeDirectory,
  getSelection,
  listDirectory,
  makeFolders,
  pickNativePaths,
  previewChanges,
  statPath,
  timeAttributes,
  undoJob,
  type ApiRule,
  type DirectoryEntry,
  type DriveInfo,
  type ExtractResult,
  type Job,
  type PlanResult,
  type TargetKind,
  type TimeAttributeItem,
} from "../api";
import RuleSummary from "../components/RuleSummary.vue";
import { findPreset, RULE_PRESETS, type PresetRule, type RulePreset } from "../presets";
import { describeCode, errorText, formatBytes, getParentPath, planStatusLabel, planStatusType, shortenId, stateLabel } from "../utils";
import type { ToolMode } from "../router";

const route = useRoute();
const router = useRouter();

const mode = computed<ToolMode>(() => (route.meta.tool as ToolMode) || "files");

const isMixed = computed(() => mode.value === "mixed");
const isRename = computed(
  () => mode.value === "files" || mode.value === "folders" || mode.value === "mixed",
);
const isTime = computed(() => mode.value === "time-files" || mode.value === "time-folders");
const isExtract = computed(() => mode.value === "extract-files" || mode.value === "extract-folders");
const isMkdir = computed(() => mode.value === "mkdir");
const itemKind = computed<TargetKind>(() =>
  mode.value === "mixed"
    ? "mixed"
    : mode.value === "files" || mode.value === "time-files" || mode.value === "extract-files"
      ? "file"
      : "directory",
);
const isFolderMode = computed(() => itemKind.value === "directory");

const itemNoun = computed(() =>
  isMixed.value ? "文件或文件夹" : isFolderMode.value ? "文件夹" : "文件",
);
const targetNoun = computed(() =>
  isMixed.value ? "文件/文件夹" : isFolderMode.value ? "文件夹" : "文件",
);
const primaryLabel = computed(() => {
  if (isRename.value) return "开始命名";
  if (isTime.value) return "开始修改";
  if (isExtract.value) return "开始提取";
  return "开始生成";
});
const primaryDisabled = computed(() => {
  if (isMkdir.value) return mkdirPreview.value.length === 0;
  return items.value.length === 0;
});

/* ------------------------------- batch ------------------------------ */

interface BatchItem {
  path: string;
  name: string;
  is_directory: boolean;
  size?: number;
}

const items = ref<BatchItem[]>([]);
const lastJob = ref<Job | null>(null);
const resultText = ref("");
const undoing = ref(false);

function baseName(path: string): string {
  const trimmed = path.replace(/[\\/]+$/, "");
  const index = Math.max(trimmed.lastIndexOf("\\"), trimmed.lastIndexOf("/"));
  return index >= 0 ? trimmed.slice(index + 1) : trimmed;
}

function addBatchItems(additions: BatchItem[]) {
  const known = new Set(items.value.map((item) => item.path.toLowerCase()));
  for (const addition of additions) {
    if (!addition.path || known.has(addition.path.toLowerCase())) continue;
    known.add(addition.path.toLowerCase());
    items.value.push(addition);
  }
  resultText.value = "";
}

async function addPaths(paths: string[], hint?: "file" | "folder" | "folder-files" | "auto") {
  if (paths.length === 0) return;
  const kind = hint || "auto";
  const additions: BatchItem[] = [];
  const toast = ElMessage;
  if (kind === "file") {
    for (const path of paths) {
      additions.push({ path, name: baseName(path), is_directory: false });
    }
  } else if (kind === "folder") {
    for (const path of paths) {
      additions.push({ path, name: baseName(path), is_directory: true });
    }
  } else if (kind === "folder-files") {
    for (const path of paths) {
      try {
        const page = await listDirectory(path, 0, 1000);
        for (const entry of page.entries) {
          if (!entry.is_directory) {
            additions.push({ path: entry.path, name: entry.name, is_directory: false });
          }
        }
      } catch (error) {
        toast.warning(`无法读取文件夹：${baseName(path)}`);
      }
    }
  } else {
    for (const path of paths) {
      let isDirectory = false;
      try {
        const stat = await statPath(path);
        isDirectory = stat.is_directory;
      } catch {
        isDirectory = false;
      }
      if (isFolderMode.value) {
        if (isDirectory) additions.push({ path, name: baseName(path), is_directory: true });
      } else if (isMixed.value) {
        additions.push({ path, name: baseName(path), is_directory: isDirectory });
      } else if (isDirectory) {
        try {
          const page = await listDirectory(path, 0, 1000);
          for (const entry of page.entries) {
            if (!entry.is_directory) {
              additions.push({ path: entry.path, name: entry.name, is_directory: false });
            }
          }
        } catch {
          // Ignore unreadable directories.
        }
      } else {
        additions.push({ path, name: baseName(path), is_directory: false });
      }
    }
  }
  addBatchItems(additions);
}

function removeItem(path: string) {
  items.value = items.value.filter((item) => item.path !== path);
}

function clearItems() {
  items.value = [];
  lastJob.value = null;
  resultText.value = "";
  extractResult.value = null;
}

async function undoLast() {
  if (!lastJob.value) return;
  const undoMode = lastJob.value.output_mode || "inplace";
  const undoMessage =
    undoMode === "copy"
      ? "撤销会删除本次复制到目标目录的文件，原文件保持不变。是否继续？"
      : undoMode === "move"
        ? "撤销会把本次移动并改名的文件移回原位置并恢复原名；若原路径已被占用则无法恢复。是否继续？"
        : "撤销会把本次已改名的项目恢复为原名；若原路径已被占用则无法恢复。是否继续？";
  try {
    await ElMessageBox.confirm(
      undoMessage,
      "确认撤销",
      { confirmButtonText: "撤销改名", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(lastJob.value.id);
    lastJob.value = job;
    ElMessage.success(undoMode === "copy" ? "已删除本次另存的文件" : "本次改名已撤销");
    resultText.value = `${undoMode === "copy" ? "已删除另存文件" : "已撤销任务"} ${shortenId(job.id)}`;
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

/* ------------------------------ drag drop --------------------------- */

const dragging = ref(false);

function onDragOver(event: DragEvent) {
  event.preventDefault();
  dragging.value = true;
}

function onDragLeave() {
  dragging.value = false;
}

async function onDrop(event: DragEvent) {
  event.preventDefault();
  dragging.value = false;
  const files = Array.from(event.dataTransfer?.files ?? []);
  if (files.length === 0) return;
  const paths = files.map((file) => getDesktopPath(file)).filter(Boolean);
  if (paths.length === 0) {
    ElMessage.warning("浏览器无法读取拖入文件的完整路径，请使用桌面端或点击“添加”按钮选择");
    return;
  }
  await addPaths(paths, "auto");
}

/* ------------------------------ browser ----------------------------- */

const browser = reactive({
  open: false,
  mode: "file" as "file" | "folder" | "folder-files" | "dir-pick",
  title: "添加文件",
  path: "",
  entries: [] as DirectoryEntry[],
  selected: new Set<string>(),
  filter: "",
  loading: false,
  drives: [] as DriveInfo[],
  dirTarget: "mkdir" as "mkdir" | "save" | "extract",
});
const browserInput = ref("");
const browserFilterInput = ref("");

const browserVisibleEntries = computed(() => {
  const keyword = browser.filter.trim().toLowerCase();
  const list = keyword
    ? browser.entries.filter((entry) => entry.name.toLowerCase().includes(keyword))
    : browser.entries;
  return [...list].sort((a, b) => {
    if (a.is_directory !== b.is_directory) return a.is_directory ? -1 : 1;
    return a.name.localeCompare(b.name, "zh-CN", { numeric: true });
  });
});

async function applyPickedPaths(
  modeValue: "file" | "folder" | "folder-files" | "dir-pick",
  dirTarget: "mkdir" | "save" | "extract",
  picked: string[],
) {
  if (picked.length === 0) return;
  if (modeValue === "dir-pick") {
    const target = picked[0];
    if (dirTarget === "save") {
      rename.saveDir = target;
    } else if (dirTarget === "extract") {
      extract.outputDir = target;
    } else {
      mkdir.parent = target;
      await refreshMkdirPreview();
    }
    return;
  }
  if (modeValue === "file") {
    await addPaths(picked, "file");
    return;
  }
  await addPaths(picked, modeValue === "folder-files" ? "folder-files" : "folder");
}

async function openBrowser(
  modeValue: "file" | "folder" | "folder-files" | "dir-pick",
  initialPath?: string,
  dirTarget: "mkdir" | "save" | "extract" = "mkdir",
) {
  // Both the desktop shell and the local web UI use the real Windows Explorer
  // dialog: desktop via Electron's dialog API, browser via the local Hub's
  // native picker. Only if both are unavailable do we fall back to the
  // in-app browser below.
  const bridge = window.renamehubDesktop;
  if (bridge?.pickFiles || bridge?.pickFolders) {
    try {
      const picked =
        modeValue === "file"
          ? ((await bridge.pickFiles?.()) ?? [])
          : ((await bridge.pickFolders?.()) ?? []);
      await applyPickedPaths(modeValue, dirTarget, picked);
      return;
    } catch (error) {
      ElMessage.error(errorText(error));
      return;
    }
  }
  const nativePicked = await pickNativePaths(modeValue === "file" ? "file" : "folder", true);
  if (nativePicked !== null) {
    await applyPickedPaths(modeValue, dirTarget, nativePicked);
    return;
  }
  browser.mode = modeValue;
  browser.dirTarget = dirTarget;
  browser.title =
    modeValue === "file"
      ? "添加文件"
      : modeValue === "folder"
        ? "添加文件夹"
        : modeValue === "folder-files"
          ? "添加文件夹中的文件"
          : "选择目录";
  browser.selected = new Set();
  browser.filter = "";
  browserFilterInput.value = "";
  browser.open = true;
  if (browser.drives.length === 0) {
    try {
      browser.drives = await getDrives();
    } catch {
      browser.drives = [];
    }
  }
  let target = initialPath || browser.path;
  if (!target) {
    try {
      const home = await getHomeDirectory();
      target = home.path;
    } catch {
      target = browser.drives.find((drive) => drive.letter.toUpperCase() !== "C")?.root || browser.drives[0]?.root || "";
    }
  }
  if (target) {
    await loadBrowser(target);
  }
}

async function loadBrowser(path: string) {
  browser.loading = true;
  try {
    const page = await listDirectory(path, 0, 500);
    browser.path = page.path;
    browserInput.value = page.path;
    browser.entries = page.entries;
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    browser.loading = false;
  }
}

async function browserEnter(entry: DirectoryEntry) {
  if (entry.is_directory) {
    await loadBrowser(entry.path);
  }
}

async function browserUp() {
  const parent = getParentPath(browser.path);
  if (parent) await loadBrowser(parent);
}

function browserToggle(entry: DirectoryEntry) {
  if (browser.mode === "file" && entry.is_directory) return;
  if ((browser.mode === "folder" || browser.mode === "folder-files") && !entry.is_directory) return;
  const next = new Set(browser.selected);
  if (next.has(entry.path)) next.delete(entry.path);
  else next.add(entry.path);
  browser.selected = next;
}

function browserSelectAll() {
  const next = new Set(browser.selected);
  for (const entry of browserVisibleEntries.value) {
    if (browser.mode === "file" && entry.is_directory) continue;
    if ((browser.mode === "folder" || browser.mode === "folder-files") && !entry.is_directory) continue;
    next.add(entry.path);
  }
  browser.selected = next;
}

function browserClose() {
  browser.open = false;
}

async function browserConfirm() {
  if (browser.mode === "dir-pick") {
    const target = browser.path;
    browser.open = false;
    if (target) {
      if (browser.dirTarget === "save") {
        rename.saveDir = target;
      } else if (browser.dirTarget === "extract") {
        extract.outputDir = target;
      } else {
        mkdir.parent = target;
        await refreshMkdirPreview();
      }
    }
    return;
  }
  if (browser.mode === "file") {
    if (browser.selected.size === 0) {
      ElMessage.warning("请先勾选要添加的文件");
      return;
    }
    await addPaths(Array.from(browser.selected), "file");
  } else if (browser.mode === "folder") {
    const picked = Array.from(browser.selected);
    if (picked.length === 0 && browser.path) picked.push(browser.path);
    if (picked.length === 0) {
      ElMessage.warning("请先勾选要添加的文件夹");
      return;
    }
    await addPaths(picked, "folder");
  } else if (browser.mode === "folder-files") {
    const picked = Array.from(browser.selected);
    if (picked.length === 0 && browser.path) picked.push(browser.path);
    if (picked.length === 0) {
      ElMessage.warning("请先选择文件夹");
      return;
    }
    await addPaths(picked, "folder-files");
  }
  browser.open = false;
}

/* ----------------------------- rename panel ------------------------- */

type RenameTab = "templates" | "custom" | "insert" | "replace" | "delete" | "clean" | "import";

const rename = reactive({
  tab: "custom" as RenameTab,
  customName: "",
  insertPosition: "prefix" as "prefix" | "suffix",
  insertText: "",
  findText: "",
  replaceText: "",
  swapDelimiter: false,
  swapSeparator: "-",
  deleteMode: "content" as "content" | "position",
  deleteContent: "",
  deleteStart: 1,
  deleteLength: 1,
  importNames: "",
  caseMode: "none",
  chineseMode: "none",
  numbering: {
    enabled: false,
    onlyNumber: false,
    position: "prefix" as "prefix" | "suffix",
    mode: "number" as "number" | "alpha" | "random" | "time",
    start: 1,
    step: 1,
    padding: 1,
    separator: "-",
    format: "yyyyMMdd",
  },
  extension: {
    enabled: false,
    mode: "set" as "set" | "replace",
    text: "",
  },
  includeFilter: "",
  excludeFilter: "",
  cleanMode: "strip_prefix" as
    | "strip_prefix"
    | "strip_suffix"
    | "trim"
    | "parent_name"
    | "regex_replace",
  cleanPattern: "",
  cleanReplacement: "",
  cleanTrimMode: "both" as "both" | "start" | "end",
  saveMode: "inplace" as "inplace" | "move" | "copy",
  saveDir: "",
});

const presetRules = ref<ApiRule[] | null>(null);
const presetName = ref("");
const importFileInput = ref<HTMLInputElement | null>(null);

const renameTabs: Array<{ key: RenameTab; label: string }> = [
  { key: "templates", label: "模板" },
  { key: "custom", label: "自定义" },
  { key: "insert", label: "插入" },
  { key: "replace", label: "替换" },
  { key: "delete", label: "删除" },
  { key: "clean", label: "清理" },
  { key: "import", label: "导入" },
];

function resetRenamePanel() {
  rename.tab = "custom";
  rename.customName = "";
  rename.insertPosition = "prefix";
  rename.insertText = "";
  rename.findText = "";
  rename.replaceText = "";
  rename.swapDelimiter = false;
  rename.swapSeparator = "-";
  rename.deleteMode = "content";
  rename.deleteContent = "";
  rename.deleteStart = 1;
  rename.deleteLength = 1;
  rename.importNames = "";
  rename.caseMode = "none";
  rename.chineseMode = "none";
  rename.numbering.enabled = false;
  rename.numbering.onlyNumber = false;
  rename.numbering.position = "prefix";
  rename.numbering.mode = "number";
  rename.numbering.start = 1;
  rename.numbering.step = 1;
  rename.numbering.padding = 1;
  rename.numbering.separator = "-";
  rename.numbering.format = "yyyyMMdd";
  rename.extension.enabled = false;
  rename.extension.mode = "set";
  rename.extension.text = "";
  rename.includeFilter = "";
  rename.excludeFilter = "";
  rename.cleanMode = "strip_prefix";
  rename.cleanPattern = "";
  rename.cleanReplacement = "";
  rename.cleanTrimMode = "both";
  rename.saveMode = "inplace";
  rename.saveDir = "";
  presetRules.value = null;
  presetName.value = "";
}

function hasExtension(text: string): boolean {
  const index = text.lastIndexOf(".");
  return index > 0 && index < text.length - 1 && !text.slice(index + 1).includes(" ");
}

function escapeRegex(value: string): string {
  return value.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
}

function buildRenameRules(): ApiRule[] {
  const rules: ApiRule[] = [];
  const onlyNumber = rename.numbering.enabled && rename.numbering.onlyNumber && rename.tab === "custom";
  if (!onlyNumber) {
    if (rename.tab === "custom") {
      const name = rename.customName.trim();
      if (name) {
        if (name.includes("{")) {
          rules.push({ type: "template", text: name });
        } else if (hasExtension(name) || isFolderMode.value) {
          rules.push({ type: "template", text: name });
        } else {
          rules.push({ type: "template", text: `${name}{ext}` });
        }
      }
    } else if (rename.tab === "insert") {
      if (rename.insertText) {
        rules.push({
          type: rename.insertPosition === "suffix" ? "add_suffix" : "add_prefix",
          text: rename.insertText,
        });
      }
    } else if (rename.tab === "replace") {
      if (rename.findText) {
        rules.push({ type: "find_replace", search: rename.findText, replace: rename.replaceText, match: "all" });
      }
      if (rename.swapDelimiter && rename.swapSeparator) {
        const sep = escapeRegex(rename.swapSeparator);
        rules.push({
          type: "regex_replace",
          pattern: `^([^${sep}]+)${sep}(.+)$`,
          replacement: `$2${rename.swapSeparator}$1`,
        });
      }
    } else if (rename.tab === "delete") {
      if (rename.deleteMode === "content") {
        if (rename.deleteContent) {
          rules.push({ type: "find_replace", search: rename.deleteContent, replace: "", match: "all" });
        }
      } else {
        rules.push({
          type: "delete_position",
          start: Math.max(1, Number(rename.deleteStart) || 1),
          step: Math.max(1, Number(rename.deleteLength) || 1),
          position: "prefix",
        });
      }
    } else if (rename.tab === "clean") {
      if (rename.cleanMode === "strip_prefix") {
        rules.push({
          type: "strip_prefix",
          pattern: rename.cleanPattern.trim() || undefined,
        });
      } else if (rename.cleanMode === "strip_suffix") {
        rules.push({
          type: "strip_suffix",
          pattern: rename.cleanPattern.trim() || undefined,
        });
      } else if (rename.cleanMode === "trim") {
        rules.push({ type: "trim", mode: rename.cleanTrimMode });
      } else if (rename.cleanMode === "parent_name") {
        rules.push({ type: "parent_name" });
      } else if (rename.cleanPattern.trim()) {
        rules.push({
          type: "regex_replace",
          pattern: rename.cleanPattern.trim(),
          replacement: rename.cleanReplacement,
        });
      }
    } else if (rename.tab === "import") {
      const names = rename.importNames
        .split(/\r?\n/)
        .map((line) => line.trim())
        .filter(Boolean);
      if (names.length > 0) {
        rules.push({ type: "name_list", text: names.join("\n") });
      }
    }
  }
  if (rename.numbering.enabled) {
    const numbering = rename.numbering;
    rules.push({
      type: "numbering",
      mode: numbering.mode,
      position: onlyNumber ? "only" : numbering.position,
      start: Math.max(0, Number(numbering.start) || 0),
      step: Math.max(1, Number(numbering.step) || 1),
      padding: Math.max(0, Number(numbering.padding) || 0),
      separator: numbering.separator,
      format: numbering.format || "yyyyMMdd",
    });
  }
  if (rename.caseMode !== "none") {
    rules.push({ type: "case", mode: rename.caseMode });
  }
  if (rename.chineseMode !== "none") {
    rules.push({ type: "chinese_convert", mode: rename.chineseMode });
  }
  if (rename.extension.enabled && !isFolderMode.value) {
    const text = rename.extension.text.trim();
    if (text) {
      rules.push({ type: "extension", mode: rename.extension.mode, text });
    }
  }
  return rules;
}

function renameOutput() {
  if (rename.saveMode === "inplace") return undefined;
  return { mode: rename.saveMode, dir: rename.saveDir.trim() };
}

function validateRenameOutput(): string {
  if (rename.saveMode === "inplace") return "";
  const dir = rename.saveDir.trim();
  if (!dir) {
    return rename.saveMode === "move" ? "请选择要移动到的目标目录" : "请选择要另存到的目标目录";
  }
  if (!/^[A-Za-z]:[\\/]/.test(dir) && !dir.startsWith("\\\\")) {
    return "目标目录必须是绝对路径";
  }
  return "";
}

function saveModeLabel(): string {
  if (rename.saveMode === "move") return "移动至";
  if (rename.saveMode === "copy") return "另存至";
  return "覆盖原文件";
}

function parseCsvFirstColumn(text: string): string[] {
  const names: string[] = [];
  for (const rawLine of text.split(/\r?\n/)) {
    let line = rawLine.trim();
    if (!line) continue;
    if (line.startsWith('"')) {
      const match = /^"((?:[^"]|"")*)"/.exec(line);
      if (match) {
        line = match[1].replace(/""/g, '"');
      }
    } else {
      const comma = line.indexOf(",");
      if (comma >= 0) line = line.slice(0, comma);
    }
    line = line.trim();
    if (line) names.push(line);
  }
  return names;
}

async function onImportFileChange(event: Event) {
  const input = event.target as HTMLInputElement;
  const file = input.files?.[0];
  if (!file) return;
  try {
    const text = await file.text();
    const names = parseCsvFirstColumn(text);
    if (names.length === 0) {
      ElMessage.warning("文件里没有可用的名称");
    } else {
      rename.importNames = names.join("\n");
      ElMessage.success(`已导入 ${names.length} 个名称`);
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    input.value = "";
  }
}

function importFromText() {
  importFileInput.value?.click();
}

/* --------------------------- preview modal -------------------------- */

interface PreviewRow {
  old: string;
  new: string;
  status: string;
  reason: string;
}

const preview = reactive({
  open: false,
  title: "",
  subtitle: "",
  rules: [] as ApiRule[],
  ruleSource: "",
  rows: [] as PreviewRow[],
  summary: { ready: 0, conflict: 0, error: 0, unchanged: 0, skipped: 0 },
  confirmLabel: "执行",
  canConfirm: false,
  busy: false,
});
let previewConfirmHandler: (() => Promise<void>) | null = null;

function closePreview() {
  if (preview.busy) return;
  preview.open = false;
  previewConfirmHandler = null;
}

async function confirmPreview() {
  if (!previewConfirmHandler || preview.busy) return;
  preview.busy = true;
  try {
    await previewConfirmHandler();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    preview.busy = false;
  }
}

function rowStatusClass(status: string): string {
  switch (status) {
    case "ready":
    case "existing":
      return "is-ready";
    case "conflict":
      return "is-conflict";
    case "error":
      return "is-error";
    case "unchanged":
      return "is-unchanged";
    case "skipped":
      return "is-skipped";
    default:
      return "";
  }
}

/* ----------------------------- rename flow -------------------------- */

function renameFilters() {
  const include = rename.includeFilter
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
  const exclude = rename.excludeFilter
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
  if (include.length === 0 && exclude.length === 0) return undefined;
  return { include, exclude };
}

async function startRename() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要改名的${itemNoun.value}`);
    return;
  }
  if (
    rename.tab === "clean" &&
    rename.cleanMode === "regex_replace" &&
    !rename.cleanPattern.trim()
  ) {
    ElMessage.warning("请输入正则表达式");
    return;
  }
  const rules = presetRules.value && presetRules.value.length > 0 ? presetRules.value : buildRenameRules();
  if (rules.length === 0) {
    ElMessage.warning("请先在右侧设置一种改名方式（或选择模板）");
    return;
  }
  const outputProblem = validateRenameOutput();
  if (outputProblem) {
    ElMessage.warning(outputProblem);
    return;
  }
  const paths = items.value.map((item) => item.path);
  const kind = itemKind.value;
  const output = renameOutput();
  try {
    const plan: PlanResult = await previewChanges(paths, rules, renameFilters(), kind, output);
    preview.title =
      rename.saveMode === "move"
        ? `预览${targetNoun.value}改名并移动`
        : rename.saveMode === "copy"
          ? `预览${targetNoun.value}改名并另存`
          : `预览${targetNoun.value}改名`;
    const presetNote = presetName.value ? `已套用模板「${presetName.value}」；` : "";
    preview.subtitle =
      presetNote +
      (rename.saveMode === "inplace"
        ? "核对每个新名称；存在冲突或错误时不会执行，执行后可在任务记录中撤销。"
        : `核对每个新名称；执行后${rename.saveMode === "move" ? "文件会移动到" : "副本会保存到"}：${rename.saveDir.trim()}`);
    preview.rules = rules;
    preview.ruleSource =
      presetName.value && presetRules.value?.length ? `模板「${presetName.value}」` : "手动设置";
    preview.rows = plan.items.map((item) => ({
      old: item.old_name,
      new: item.new_name || item.old_name,
      status: item.status,
      reason: item.code ? describeCode(item.code, item.message) : "",
    }));
    preview.summary = { ...plan.summary };
    preview.confirmLabel = `执行 ${plan.summary.ready} 项改名`;
    preview.canConfirm = plan.summary.ready > 0 && plan.summary.conflict === 0 && plan.summary.error === 0;
    previewConfirmHandler = async () => {
      const job = await applyChanges(paths, rules, renameFilters(), kind, output);
      lastJob.value = job;
      preview.open = false;
      previewConfirmHandler = null;
      if (job.state === "succeeded") {
        const action = rename.saveMode === "move" ? "改名并移动" : rename.saveMode === "copy" ? "改名并另存" : "改名";
        resultText.value = `已完成 ${job.summary.done ?? 0} 项${action}${job.summary.unchanged ? `，${job.summary.unchanged} 项未变化` : ""}`;
        ElMessage.success(resultText.value);
        items.value = [];
      } else if (job.state === "partial") {
        resultText.value = `部分完成：成功 ${job.summary.done ?? 0} 项，失败 ${job.summary.failed ?? 0} 项`;
        ElMessage.warning(resultText.value);
      } else {
        resultText.value = `改名失败：${job.summary.failed ?? 0} 项`;
        ElMessage.error(resultText.value);
      }
    };
    preview.open = true;
  } catch (error) {
    ElMessage.error(errorText(error));
  }
}

/* ------------------------------ time flow --------------------------- */

function localDateTimeInput(date: Date): string {
  const pad = (value: number) => String(value).padStart(2, "0");
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())}T${pad(date.getHours())}:${pad(date.getMinutes())}`;
}

const timeForm = reactive({
  setCreated: false,
  setModified: true,
  created: localDateTimeInput(new Date()),
  modified: localDateTimeInput(new Date()),
});

async function startTime() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要修改时间属性的${itemNoun.value}`);
    return;
  }
  if (!timeForm.setCreated && !timeForm.setModified) {
    ElMessage.warning("请至少勾选一个要修改的时间");
    return;
  }
  const paths = items.value.map((item) => item.path);
  try {
    const data = (await timeAttributes({ paths, preview: true })) as { items: TimeAttributeItem[]; count: number };
    const rows: PreviewRow[] = data.items.map((item) => {
      const oldParts: string[] = [];
      const newParts: string[] = [];
      if (timeForm.setCreated) {
        oldParts.push(`创建 ${item.created || "—"}`);
        newParts.push(`创建 ${timeForm.created.replace("T", " ")}`);
      }
      if (timeForm.setModified) {
        oldParts.push(`修改 ${item.modified || "—"}`);
        newParts.push(`修改 ${timeForm.modified.replace("T", " ")}`);
      }
      return {
        old: item.exists ? oldParts.join(" / ") : "路径不存在",
        new: item.exists ? newParts.join(" / ") : "—",
        status: item.exists ? "ready" : "error",
        reason: item.error || "",
      };
    });
    preview.title = isFolderMode.value ? "预览文件夹时间属性" : "预览文件时间属性";
    preview.subtitle = "时间属性修改后不可撤销，请核对后再执行。";
    preview.rules = [];
    preview.ruleSource = "";
    preview.rows = rows;
    preview.summary = {
      ready: rows.filter((row) => row.status === "ready").length,
      conflict: 0,
      error: rows.filter((row) => row.status === "error").length,
      unchanged: 0,
      skipped: 0,
    };
    preview.confirmLabel = `应用 ${preview.summary.ready} 项修改`;
    preview.canConfirm = preview.summary.ready > 0 && preview.summary.error === 0;
    previewConfirmHandler = async () => {
      const requestBody: {
        paths: string[];
        set_created?: boolean;
        set_modified?: boolean;
        created?: string;
        modified?: string;
      } = { paths };
      if (timeForm.setCreated) {
        requestBody.set_created = true;
        requestBody.created = timeForm.created;
      }
      if (timeForm.setModified) {
        requestBody.set_modified = true;
        requestBody.modified = timeForm.modified;
      }
      const applied = (await timeAttributes(requestBody)) as {
        updated: number;
        failed: { path: string; message: string }[];
      };
      preview.open = false;
      previewConfirmHandler = null;
      resultText.value = `已更新 ${applied.updated} 项时间属性${applied.failed.length ? `，${applied.failed.length} 项失败` : ""}`;
      if (applied.failed.length > 0) ElMessage.warning(resultText.value);
      else ElMessage.success(resultText.value);
    };
    preview.open = true;
  } catch (error) {
    ElMessage.error(errorText(error));
  }
}

/* ----------------------------- extract flow ------------------------- */

const extract = reactive({
  includeExtension: true,
  includePath: false,
  includeCreated: false,
  includeModified: false,
  fileName: "文件名提取",
  format: "csv",
  outputDir: "",
});
const extractResult = ref<ExtractResult | null>(null);
const extracting = ref(false);

async function startExtract() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要提取的${itemNoun.value}`);
    return;
  }
  if (!extract.outputDir.trim()) {
    ElMessage.warning("请填写输出目录");
    return;
  }
  extracting.value = true;
  try {
    const result = await extractNames({
      paths: items.value.map((item) => item.path),
      include_extension: extract.includeExtension && !isFolderMode.value,
      include_path: extract.includePath,
      include_created: extract.includeCreated,
      include_modified: extract.includeModified,
      kind: isFolderMode.value ? "folder" : "file",
      output_dir: extract.outputDir.trim(),
      file_name: extract.fileName.trim() || (isFolderMode.value ? "文件夹名称提取" : "文件名提取"),
      format: "csv",
    });
    extractResult.value = result;
    resultText.value = `已导出 ${result.count} 条记录`;
    ElMessage.success(resultText.value);
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    extracting.value = false;
  }
}

async function copyText(value: string, label: string) {
  try {
    await navigator.clipboard.writeText(value);
    ElMessage.success(`${label}已复制`);
  } catch {
    ElMessage.warning("复制失败，请手动选择复制");
  }
}

async function openOutputFolder() {
  if (!extractResult.value) return;
  const folder = extractResult.value.file.replace(/[\\/][^\\/]+$/, "");
  const bridge = window.renamehubDesktop;
  if (bridge?.openFolder) {
    const result = await bridge.openFolder(folder);
    if (result) ElMessage.error(`无法打开目录：${result}`);
  } else {
    await copyText(folder, "目录路径");
  }
}

/* ------------------------------ mkdir flow -------------------------- */

const mkdir = reactive({
  parent: "",
  name: "新建文件夹",
  count: 5,
  onlyNumber: false,
  position: "prefix" as "prefix" | "suffix",
  mode: "number" as "number" | "alpha" | "random" | "time",
  start: 1,
  step: 1,
  padding: 1,
  separator: "-",
  format: "yyyyMMdd",
});
const mkdirPreview = ref<{ name: string; exists: boolean }[]>([]);
const mkdirLoading = ref(false);
let mkdirTimer: number | undefined;
let mkdirSequence = 0;

function mkdirRequest(dryRun: boolean) {
  return {
    parent: mkdir.parent.trim(),
    name: mkdir.onlyNumber ? "" : mkdir.name.trim(),
    count: Math.max(1, Math.min(1000, Number(mkdir.count) || 1)),
    start: Math.max(0, Number(mkdir.start) || 0),
    step: Math.max(1, Number(mkdir.step) || 1),
    padding: Math.max(0, Number(mkdir.padding) || 0),
    separator: mkdir.separator,
    position: mkdir.position,
    only_number: mkdir.onlyNumber,
    mode: mkdir.mode,
    format: mkdir.format || "yyyyMMdd",
    dry_run: dryRun,
  };
}

async function refreshMkdirPreview() {
  if (!mkdir.parent.trim()) {
    mkdirPreview.value = [];
    return;
  }
  if (!mkdir.onlyNumber && !mkdir.name.trim()) {
    mkdirPreview.value = [];
    return;
  }
  const sequence = ++mkdirSequence;
  mkdirLoading.value = true;
  try {
    const result = await makeFolders(mkdirRequest(true));
    if (sequence !== mkdirSequence) return;
    mkdirPreview.value = result.names ?? [];
  } catch {
    if (sequence !== mkdirSequence) return;
    mkdirPreview.value = [];
  } finally {
    if (sequence === mkdirSequence) mkdirLoading.value = false;
  }
}

function scheduleMkdirPreview() {
  window.clearTimeout(mkdirTimer);
  mkdirTimer = window.setTimeout(() => {
    void refreshMkdirPreview();
  }, 320);
}

async function startMkdir() {
  if (!mkdir.parent.trim()) {
    ElMessage.warning("请选择创建目录");
    return;
  }
  await refreshMkdirPreview();
  if (mkdirPreview.value.length === 0) {
    ElMessage.warning("请检查创建名称、数量与编号设置");
    return;
  }
  const rows: PreviewRow[] = mkdirPreview.value.map((entry) => ({
    old: entry.name,
    new: entry.name,
    status: entry.exists ? "existing" : "ready",
    reason: entry.exists ? "已存在，将跳过" : "待创建",
  }));
  preview.title = "预览新建文件夹";
  preview.subtitle = "将按以下名称在目标目录中创建文件夹；已存在的同名文件夹会被跳过。";
  preview.rules = [];
  preview.ruleSource = "";
  preview.rows = rows;
  preview.summary = {
    ready: rows.filter((row) => row.status === "ready").length,
    conflict: 0,
    error: 0,
    unchanged: rows.filter((row) => row.status === "existing").length,
    skipped: 0,
  };
  preview.confirmLabel = `创建 ${preview.summary.ready} 个文件夹`;
  preview.canConfirm = preview.summary.ready > 0;
  previewConfirmHandler = async () => {
    const result = await makeFolders(mkdirRequest(false));
    preview.open = false;
    previewConfirmHandler = null;
    resultText.value = `已创建 ${result.created?.length ?? 0} 个文件夹${result.existing?.length ? `，${result.existing.length} 个已存在` : ""}`;
    ElMessage.success(resultText.value);
    await refreshMkdirPreview();
  };
  preview.open = true;
}

/* ------------------------------ lifecycle --------------------------- */

function applyPresetFromRoute() {
  const wantsTemplates = route.query.templates === "1";
  const presetId = typeof route.query.preset === "string" ? route.query.preset : "";
  if (wantsTemplates || presetId) {
    rename.tab = "templates";
  }
  if (!presetId) {
    if (wantsTemplates) {
      void router.replace({ name: "files" });
    }
    return;
  }
  const preset = findPreset(presetId);
  if (!preset) return;
  presetRules.value = preset.rules as PresetRule[];
  presetName.value = preset.name;
  ElMessage.success(`已套用模板：${preset.name}`);
  void router.replace({ name: "files" });
}

const activePreset = computed(
  () => RULE_PRESETS.find((preset) => preset.name === presetName.value) || null,
);

// The single source of truth shown to the user: what will actually run.
// A template simply fills this list with its pre-configured rules.
const currentRules = computed<ApiRule[]>(() => {
  if (presetName.value && presetRules.value && presetRules.value.length > 0) {
    return presetRules.value;
  }
  return buildRenameRules();
});

const currentRuleSource = computed(() => {
  if (presetName.value && presetRules.value && presetRules.value.length > 0) {
    return `模板「${presetName.value}」`;
  }
  return currentRules.value.length > 0 ? "手动设置" : "未设置";
});

function applyPreset(preset: RulePreset) {
  presetRules.value = preset.rules as PresetRule[];
  presetName.value = preset.name;
  rename.tab = "templates";
  if (items.value.length === 0) {
    ElMessage.success(`已套用模板：${preset.name}，请先添加文件`);
    return;
  }
  ElMessage.success(`已套用模板：${preset.name}`);
  void startRename();
}

async function applySelectionFromHub() {
  try {
    const pending = await getSelection();
    await clearPendingSelection();
    if (pending.paths && pending.paths.length > 0) {
      // A new Explorer handoff replaces the current list so a second
      // right-click action does not silently merge with old items.
      items.value = [];
      lastJob.value = null;
      resultText.value = "";
      extractResult.value = null;
      await addPaths(pending.paths, "auto");
    }
  } catch {
    // Ignore selection handoff failures; the user can add files manually.
  }
}

async function applyPathFromRoute() {
  const path = typeof route.query.path === "string" ? route.query.path : "";
  if (!path || isMkdir.value) return;
  try {
    const page = await listDirectory(path, 0, 1000);
    if (isMixed.value) {
      const all: BatchItem[] = page.entries.map((entry) => ({
        path: entry.path,
        name: entry.name,
        is_directory: entry.is_directory,
      }));
      addBatchItems(all);
    } else if (isFolderMode.value) {
      const folders: BatchItem[] = page.entries
        .filter((entry) => entry.is_directory)
        .map((entry) => ({ path: entry.path, name: entry.name, is_directory: true }));
      addBatchItems(folders);
    } else {
      const files: BatchItem[] = page.entries
        .filter((entry) => !entry.is_directory)
        .map((entry) => ({ path: entry.path, name: entry.name, is_directory: false }));
      addBatchItems(files);
    }
  } catch {
    // Ignore missing path hints.
  }
}

onMounted(async () => {
  try {
    const home = await getHomeDirectory();
    extract.outputDir = home.path;
    mkdir.parent = home.path;
    browser.path = home.path;
  } catch {
    // Home directory is optional; user can type paths manually.
  }
  if (route.query.selection === "1") {
    await applySelectionFromHub();
  }
  if (route.query.path) {
    await applyPathFromRoute();
  }
  applyPresetFromRoute();
  if (isMkdir.value) {
    void refreshMkdirPreview();
  }
});

watch(
  () => route.query.t,
  async () => {
    if (route.query.selection === "1") {
      await applySelectionFromHub();
    }
  },
);

watch(
  () => route.query.path,
  async (value) => {
    if (typeof value === "string" && value) {
      await applyPathFromRoute();
    }
  },
);

watch(
  () => [
    mkdir.parent,
    mkdir.name,
    mkdir.count,
    mkdir.onlyNumber,
    mkdir.position,
    mkdir.mode,
    mkdir.start,
    mkdir.step,
    mkdir.padding,
    mkdir.separator,
    mkdir.format,
  ],
  () => {
    if (isMkdir.value) scheduleMkdirPreview();
  },
);

watch(
  () => [
    rename.customName,
    rename.insertPosition,
    rename.insertText,
    rename.findText,
    rename.replaceText,
    rename.swapDelimiter,
    rename.swapSeparator,
    rename.deleteMode,
    rename.deleteContent,
    rename.deleteStart,
    rename.deleteLength,
    rename.importNames,
    rename.caseMode,
    rename.chineseMode,
    rename.numbering.enabled,
    rename.numbering.onlyNumber,
    rename.numbering.position,
    rename.numbering.mode,
    rename.numbering.start,
    rename.numbering.step,
    rename.numbering.padding,
    rename.numbering.separator,
    rename.numbering.format,
    rename.extension.enabled,
    rename.extension.mode,
    rename.extension.text,
    rename.includeFilter,
    rename.excludeFilter,
    rename.cleanMode,
    rename.cleanPattern,
    rename.cleanReplacement,
    rename.cleanTrimMode,
  ],
  () => {
    if (presetRules.value) {
      presetRules.value = null;
      presetName.value = "";
    }
  },
);

watch(
  () => route.name,
  () => {
    if (isMkdir.value) void refreshMkdirPreview();
  },
);

onBeforeUnmount(() => {
  window.clearTimeout(mkdirTimer);
});

function clearPreset() {
  presetRules.value = null;
  presetName.value = "";
}
</script>

<template>
  <div class="tool-page" :class="`mode-${mode}`">
    <div class="tool-body">
      <section class="tool-center">
        <div class="center-head">
          <div class="center-title">
            <h1>{{ isMkdir ? "文件夹" : itemNoun }} <span class="count">{{ isMkdir ? mkdirPreview.length : items.length }}</span></h1>
            <span v-if="isMkdir && mkdir.parent" class="center-sub" :title="mkdir.parent">{{ mkdir.parent }}</span>
            <span v-else-if="!isMkdir && items.length > 0" class="center-sub">共 {{ items.length }} 项 · 预览后才会执行</span>
          </div>
          <div class="center-actions">
            <template v-if="!isMkdir">
              <el-tooltip content="清空列表" placement="bottom">
                <el-button :icon="Delete" :disabled="items.length === 0" aria-label="清空列表" @click="clearItems" />
              </el-tooltip>
              <el-tooltip v-if="!isFolderMode" content="添加文件" placement="bottom">
                <el-button :icon="Plus" aria-label="添加文件" @click="openBrowser('file')" />
              </el-tooltip>
              <el-tooltip :content="isFolderMode || isMixed ? '添加文件夹' : '添加文件夹中的全部文件'" placement="bottom">
                <el-button :icon="FolderAdd" :aria-label="isFolderMode || isMixed ? '添加文件夹' : '添加文件夹中的全部文件'" @click="openBrowser(isFolderMode || isMixed ? 'folder' : 'folder-files')" />
              </el-tooltip>
            </template>
            <el-button
              type="primary"
              :icon="VideoPlay"
              :disabled="primaryDisabled"
              :loading="extracting || mkdirLoading"
              @click="isRename ? startRename() : isTime ? startTime() : isExtract ? startExtract() : startMkdir()"
            >
              {{ primaryLabel }}
            </el-button>
          </div>
        </div>

        <div v-if="resultText" class="result-banner">
          <el-icon><CircleCheck /></el-icon>
          <span>{{ resultText }}</span>
          <el-button v-if="lastJob && lastJob.can_undo" size="small" :icon="RefreshLeft" :loading="undoing" @click="undoLast">
            撤销本次
          </el-button>
          <el-button v-if="lastJob" size="small" text @click="router.push({ name: 'jobs', query: { job: lastJob.id } })">任务详情</el-button>
          <button type="button" class="banner-close" aria-label="关闭提示" @click="resultText = ''">×</button>
        </div>

        <div v-if="isExtract && extractResult" class="result-banner is-info">
          <el-icon><Document /></el-icon>
          <span class="extract-file" :title="extractResult.file">已导出 {{ extractResult.count }} 条 → {{ extractResult.file }}</span>
          <el-button size="small" :icon="CopyDocument" @click="copyText(extractResult.file, '文件路径')">复制路径</el-button>
          <el-button size="small" @click="openOutputFolder">打开目录</el-button>
        </div>

        <!-- mkdir preview list -->
        <template v-if="isMkdir">
          <div v-if="mkdirPreview.length === 0" class="empty-zone is-mkdir">
            <span class="empty-art"><el-icon><FolderAdd /></el-icon></span>
            <strong>还没有预览</strong>
            <p>在右侧设置创建目录、名称和编号规则后，这里会自动显示将创建的文件夹。</p>
          </div>
          <div v-else class="batch-table">
            <div class="batch-row is-head">
              <span class="col-name">文件夹名称</span>
              <span class="col-path">位置</span>
              <span class="col-status">状态</span>
            </div>
            <div v-for="entry in mkdirPreview" :key="entry.name" class="batch-row">
              <span class="col-name"><el-icon class="row-icon"><Folder /></el-icon>{{ entry.name }}</span>
              <span class="col-path" :title="mkdir.parent">{{ mkdir.parent }}</span>
              <span class="col-status">
                <span class="status-tag" :class="entry.exists ? 'is-info' : 'is-success'">{{ entry.exists ? "已存在" : "待创建" }}</span>
              </span>
            </div>
          </div>
        </template>

        <!-- batch list -->
        <template v-else>
          <div v-if="items.length === 0" class="empty-zone" :class="{ 'is-dragging': dragging }" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <span class="empty-art"><el-icon><component :is="isFolderMode ? FolderOpened : isMixed ? FolderChecked : Document" /></el-icon></span>
            <strong>点击添加 / 拖拽{{ itemNoun }}到此区域</strong>
            <p>
              {{ isFolderMode ? "选择要批量处理的文件夹；" : isMixed ? "可同时选择文件和文件夹，按同一套规则一起改名；" : "选择要批量处理的文件；" }}
              {{ isExtract ? "提取结果将导出为 CSV 文件。" : isTime ? "时间属性修改前会先预览。" : isMixed ? "文件和文件夹可改成同一名称（如文件 报告.pdf 与文件夹 报告）。" : "支持插入、替换、删除、编号与导入名称表。" }}
            </p>
            <div class="empty-actions">
              <el-button v-if="!isFolderMode" type="primary" plain :icon="Plus" @click="openBrowser('file')">添加文件</el-button>
              <el-button type="primary" plain :icon="FolderAdd" @click="openBrowser(isFolderMode || isMixed ? 'folder' : 'folder-files')">
                {{ isFolderMode || isMixed ? "添加文件夹" : "添加文件夹中的文件" }}
              </el-button>
            </div>
          </div>
          <div v-else class="batch-table" :class="{ 'is-dragging': dragging }" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <div class="batch-row is-head">
              <span class="col-name">名称</span>
              <span class="col-path">路径</span>
              <span class="col-status">状态</span>
              <span class="col-action">操作</span>
            </div>
            <div v-for="item in items" :key="item.path" class="batch-row">
              <span class="col-name">
                <el-icon class="row-icon"><component :is="item.is_directory ? Folder : Document" /></el-icon>
                <span class="name-text" :title="item.name">{{ item.name }}</span>
              </span>
              <span class="col-path" :title="item.path">{{ item.path }}</span>
              <span class="col-status"><span class="status-tag is-info">待处理</span></span>
              <span class="col-action">
                <el-tooltip content="从列表移除" placement="top">
                  <button type="button" class="row-remove" aria-label="从列表移除" @click="removeItem(item.path)">
                    <el-icon><Delete /></el-icon>
                  </button>
                </el-tooltip>
              </span>
            </div>
          </div>
        </template>
      </section>

      <aside class="tool-panel">
        <div class="panel-head">
          <div class="panel-title">
            <el-icon><component :is="isMkdir ? FolderAdd : isExtract ? Download : isTime ? Clock : VideoPlay" /></el-icon>
            <span>{{ isMkdir ? "新建文件夹" : isExtract ? "提取设置" : isTime ? `${itemNoun}属性` : "工作台" }}</span>
          </div>
          <el-tooltip v-if="isRename" content="重置右侧设置" placement="bottom">
            <button type="button" class="panel-reset" aria-label="重置设置" @click="resetRenamePanel">
              <el-icon><Refresh /></el-icon>
            </button>
          </el-tooltip>
        </div>

        <!-- Rename workbench -->
        <template v-if="isRename">
          <div v-if="presetName" class="preset-banner">
            <el-icon><InfoFilled /></el-icon>
            <span>当前使用模板：{{ presetName }}（下方“当前规则”即模板内容；修改任意设置会改为手动规则并取消模板）</span>
            <button type="button" class="banner-close" @click="clearPreset">×</button>
          </div>
          <div class="panel-tabs" role="tablist" aria-label="改名方式">
            <button
              v-for="tab in renameTabs"
              :key="tab.key"
              type="button"
              class="panel-tab"
              :class="{ 'is-active': rename.tab === tab.key }"
              role="tab"
              :aria-selected="rename.tab === tab.key"
              @click="rename.tab = tab.key"
            >
              {{ tab.label }}
            </button>
          </div>

          <div class="current-rules" :class="{ 'is-empty': currentRules.length === 0 }">
            <div class="current-rules-head">
              <span class="current-rules-label">当前规则</span>
              <span class="current-rules-source">{{ currentRuleSource }}</span>
              <span class="current-rules-count">{{ currentRules.length }} 条</span>
            </div>
            <div v-if="currentRules.length > 0" class="current-rules-list">
              <span v-for="(rule, index) in currentRules" :key="index" class="rule-chip">
                <span class="rule-chip-index">{{ index + 1 }}</span>
                <RuleSummary :rule="rule" />
              </span>
            </div>
            <p v-else class="current-rules-empty">在下方页签选择改名方式，或从“模板”页签选一个场景。</p>
          </div>

          <div class="panel-scroll">
            <div v-if="rename.tab === 'templates'" class="panel-section template-panel">
              <p class="p-hint">
                模板 = 一组预先配好的规则。套用后这些规则立即成为“当前规则”并自动预览；到其他页签修改设置会改为手动规则（模板取消），不会叠加。
              </p>
              <div v-if="activePreset" class="template-active">
                <div class="template-active-head">
                  <strong>已套用：{{ activePreset.name }}</strong>
                  <button type="button" class="btn-link" @click="clearPreset">取消模板</button>
                </div>
                <div class="template-active-rules">
                  <span v-for="(rule, index) in activePreset.rules" :key="index" class="rule-chip">
                    <span class="rule-chip-index">{{ index + 1 }}</span>
                    <RuleSummary :rule="rule" />
                  </span>
                </div>
                <div class="template-active-actions">
                  <el-button type="primary" plain size="small" @click="startRename">预览效果</el-button>
                </div>
              </div>
              <div class="template-list">
                <button
                  v-for="preset in RULE_PRESETS"
                  :key="preset.id"
                  type="button"
                  class="template-item"
                  :class="{ 'is-active': presetName === preset.name }"
                  @click="applyPreset(preset)"
                >
                  <span class="template-item-scenario">{{ preset.scenario }}</span>
                  <span class="template-item-name">{{ preset.name }}</span>
                  <span class="template-item-tagline">{{ preset.tagline }}</span>
                  <span class="template-item-example">{{ preset.example.before }} → {{ preset.example.after }}</span>
                  <span class="template-item-cta">{{ presetName === preset.name ? "已套用 · 点击重新预览" : "使用此模板 →" }}</span>
                </button>
              </div>
            </div>

            <div v-else-if="rename.tab === 'custom'" class="panel-section">
              <label class="p-label" for="customName">新文件名</label>
              <el-input
                id="customName"
                v-model="rename.customName"
                type="textarea"
                :rows="3"
                resize="none"
                placeholder="输入新文件名；留空表示保留原名，可配合下方编号、大小写等"
              />
              <p class="p-hint">支持变量：{name} 原名、{ext} 扩展名、{parent} 文件夹名、{index} 序号、{date} 日期、{size} 大小。</p>
              <label class="p-check">
                <el-checkbox v-model="rename.numbering.onlyNumber" :disabled="!rename.numbering.enabled" />
                <span>仅使用编号作为文件名</span>
              </label>
            </div>

            <div v-else-if="rename.tab === 'insert'" class="panel-section">
              <div class="p-label">位置</div>
              <div class="p-radio-row">
                <label class="p-radio"><input v-model="rename.insertPosition" type="radio" value="prefix" /><span>开头</span></label>
                <label class="p-radio"><input v-model="rename.insertPosition" type="radio" value="suffix" /><span>末尾</span></label>
              </div>
              <label class="p-label" for="insertText">插入内容</label>
              <el-input id="insertText" v-model="rename.insertText" type="textarea" :rows="3" resize="none" placeholder="输入要插入的文本" />
            </div>

            <div v-else-if="rename.tab === 'replace'" class="panel-section">
              <div class="p-field">
                <label class="p-label" for="findText">查找内容</label>
                <el-input id="findText" v-model="rename.findText" placeholder="输入查找内容" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="replaceText">替换内容</label>
                <el-input id="replaceText" v-model="rename.replaceText" placeholder="输入替换内容" clearable />
              </div>
              <label class="p-check">
                <el-checkbox v-model="rename.swapDelimiter" />
                <span>根据分隔符对调内容</span>
              </label>
              <div v-if="rename.swapDelimiter" class="p-field">
                <label class="p-label" for="swapSeparator">分隔符</label>
                <el-input id="swapSeparator" v-model="rename.swapSeparator" maxlength="8" placeholder="例如 -" />
                <p class="p-hint">例如：项目-报告 → 报告-项目</p>
              </div>
            </div>

            <div v-else-if="rename.tab === 'delete'" class="panel-section">
              <div class="p-label">删除方式</div>
              <div class="p-radio-row">
                <label class="p-radio"><input v-model="rename.deleteMode" type="radio" value="content" /><span>指定内容</span></label>
                <label class="p-radio"><input v-model="rename.deleteMode" type="radio" value="position" /><span>指定位置</span></label>
              </div>
              <template v-if="rename.deleteMode === 'content'">
                <label class="p-label" for="deleteContent">删除内容</label>
                <el-input id="deleteContent" v-model="rename.deleteContent" type="textarea" :rows="3" resize="none" placeholder="输入要删除的文字" />
              </template>
              <template v-else>
                <div class="p-grid-2">
                  <div class="p-field">
                    <label class="p-label" for="deleteStart">起始位置</label>
                    <el-input-number id="deleteStart" v-model="rename.deleteStart" :min="1" :max="9999" controls-position="right" />
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="deleteLength">删除字符数</label>
                    <el-input-number id="deleteLength" v-model="rename.deleteLength" :min="1" :max="9999" controls-position="right" />
                  </div>
                </div>
                <p class="p-hint">从文件名开头第 N 个字符起删除 M 个字符。</p>
              </template>
            </div>

            <div v-else-if="rename.tab === 'clean'" class="panel-section">
              <div class="p-field">
                <label class="p-label" for="cleanMode">清理方式</label>
                <el-select id="cleanMode" v-model="rename.cleanMode">
                  <el-option label="去掉开头编号（如 001-、02_）" value="strip_prefix" />
                  <el-option label="去掉结尾编号（如 -01、_v2）" value="strip_suffix" />
                  <el-option label="去掉首尾空格" value="trim" />
                  <el-option label="按所在文件夹名重命名" value="parent_name" />
                  <el-option label="正则替换（高级）" value="regex_replace" />
                </el-select>
              </div>
              <template v-if="rename.cleanMode === 'strip_prefix' || rename.cleanMode === 'strip_suffix'">
                <p class="p-hint">
                  {{ rename.cleanMode === "strip_prefix" ? "默认去掉开头的数字编号与分隔符；无需填写，直接预览。" : "默认去掉结尾的数字编号与分隔符；无需填写，直接预览。" }}
                </p>
                <div class="p-field">
                  <label class="p-label" for="cleanPattern">匹配规则（可选）</label>
                  <el-input id="cleanPattern" v-model="rename.cleanPattern" class="mono-input" placeholder="留空使用默认规则；填写则按正则匹配" clearable />
                </div>
              </template>
              <template v-else-if="rename.cleanMode === 'trim'">
                <div class="p-field">
                  <div class="p-label">去除位置</div>
                  <div class="p-radio-row">
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="both" /><span>首尾</span></label>
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="start" /><span>开头</span></label>
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="end" /><span>结尾</span></label>
                  </div>
                </div>
              </template>
              <template v-else-if="rename.cleanMode === 'parent_name'">
                <p class="p-hint">保留扩展名，把名称替换为所在文件夹的名称；适合按项目文件夹归档资料。</p>
              </template>
              <template v-else>
                <div class="p-field">
                  <label class="p-label" for="cleanRegex">正则表达式</label>
                  <el-input id="cleanRegex" v-model="rename.cleanPattern" class="mono-input" placeholder="例如 ^([0-9]+)-(.+)$" clearable />
                </div>
                <div class="p-field">
                  <label class="p-label" for="cleanReplacement">替换为</label>
                  <el-input id="cleanReplacement" v-model="rename.cleanReplacement" class="mono-input" placeholder="例如 $2-$1" clearable />
                </div>
                <p class="p-hint">使用 $1、$2 引用捕获组。</p>
              </template>
            </div>

            <div v-else class="panel-section">
              <label class="p-label" for="importNames">导入文件名</label>
              <el-input
                id="importNames"
                v-model="rename.importNames"
                type="textarea"
                :rows="7"
                resize="none"
                placeholder="每行一个名称，按列表顺序对应文件"
              />
              <p class="p-hint">支持粘贴或导入 CSV / TXT 名称表（Excel 请先另存为 CSV）；名称不足时会提示。</p>
              <el-button :icon="Upload" @click="importFromText">导入 CSV / TXT 名称表</el-button>
              <input ref="importFileInput" type="file" accept=".csv,.txt,text/csv,text/plain" hidden @change="onImportFileChange" />
            </div>

            <div class="panel-divider"></div>

            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="caseMode">大小写转换</label>
                <el-select id="caseMode" v-model="rename.caseMode">
                  <el-option label="不改变" value="none" />
                  <el-option label="全部小写" value="lower" />
                  <el-option label="全部大写" value="upper" />
                  <el-option label="标题式（每个单词首字母大写）" value="title" />
                  <el-option label="首字母大写" value="capitalize" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="chineseMode">简繁体转换</label>
                <el-select id="chineseMode" v-model="rename.chineseMode">
                  <el-option label="不改变" value="none" />
                  <el-option label="繁体转简体" value="simplified" />
                  <el-option label="简体转繁体" value="traditional" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label">中文转拼音</label>
                <el-select model-value="none" disabled title="暂不支持中文转拼音，后续版本提供">
                  <el-option label="不改变（暂不支持拼音转换）" value="none" />
                </el-select>
              </div>
            </div>

            <div class="panel-divider"></div>

            <div class="panel-section">
              <label class="p-check">
                <el-checkbox v-model="rename.numbering.enabled" />
                <span class="p-check-title">编号设置</span>
              </label>
              <template v-if="rename.numbering.enabled">
                <div class="p-field">
                  <div class="p-label">位置</div>
                  <div class="p-radio-row">
                    <label class="p-radio"><input v-model="rename.numbering.position" type="radio" value="prefix" :disabled="rename.tab === 'custom' && rename.numbering.onlyNumber" /><span>开头</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.position" type="radio" value="suffix" :disabled="rename.tab === 'custom' && rename.numbering.onlyNumber" /><span>末尾</span></label>
                  </div>
                </div>
                <div class="p-field">
                  <div class="p-label">类型</div>
                  <div class="p-radio-row p-radio-wrap">
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="number" /><span>数字</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="alpha" /><span>字母</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="random" /><span>随机字符</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="time" /><span>时间</span></label>
                  </div>
                </div>
                <div class="p-grid-3">
                  <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'alpha' || rename.numbering.mode === 'random'" class="p-field">
                    <label class="p-label" for="numStart">起始</label>
                    <el-input-number id="numStart" v-model="rename.numbering.start" :min="0" :max="999999" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'random'" class="p-field">
                    <label class="p-label" for="numPadding">{{ rename.numbering.mode === "random" ? "位数" : "补零" }}</label>
                    <el-input-number id="numPadding" v-model="rename.numbering.padding" :min="0" :max="12" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'number'" class="p-field">
                    <label class="p-label" for="numStep">增量</label>
                    <el-input-number id="numStep" v-model="rename.numbering.step" :min="1" :max="10000" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'time'" class="p-field p-span-2">
                    <label class="p-label" for="numFormat">时间格式</label>
                    <el-input id="numFormat" v-model="rename.numbering.format" placeholder="yyyyMMdd" />
                  </div>
                  <div v-if="rename.numbering.mode !== 'time' && rename.numbering.mode !== 'alpha'" class="p-field">
                    <label class="p-label" for="numSeparator">分隔符</label>
                    <el-input id="numSeparator" v-model="rename.numbering.separator" maxlength="8" placeholder="例如 -" />
                  </div>
                </div>
              </template>
            </div>

            <template v-if="!isFolderMode">
              <div class="panel-divider"></div>
              <div class="panel-section">
                <label class="p-check">
                  <el-checkbox v-model="rename.extension.enabled" />
                  <span class="p-check-title">拓展名</span>
                </label>
                <template v-if="rename.extension.enabled">
                  <div class="p-field">
                    <div class="p-label">类型</div>
                    <div class="p-radio-row">
                      <label class="p-radio"><input v-model="rename.extension.mode" type="radio" value="set" /><span>自定义</span></label>
                      <label class="p-radio"><input v-model="rename.extension.mode" type="radio" value="replace" /><span>替换</span></label>
                    </div>
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="extText">新拓展名</label>
                    <el-input id="extText" v-model="rename.extension.text" placeholder="例如 pdf（不带点）" clearable />
                  </div>
                </template>
              </div>
            </template>

            <details class="panel-details">
              <summary>高级：只处理部分文件</summary>
              <div class="p-field">
                <label class="p-label" for="includeFilter">包含（; 分隔）</label>
                <el-input id="includeFilter" v-model="rename.includeFilter" placeholder="例如 *.pdf;*.docx" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="excludeFilter">排除（; 分隔）</label>
                <el-input id="excludeFilter" v-model="rename.excludeFilter" placeholder="例如 ~$*;*.tmp" clearable />
              </div>
            </details>
          </div>
          <div class="panel-footer">
            <div class="save-mode-row">
              <label class="p-label" for="saveMode">保存方式</label>
              <el-select id="saveMode" v-model="rename.saveMode" class="save-mode-select">
                <el-option label="覆盖原文件" value="inplace" />
                <el-option label="移动至" value="move" />
                <el-option label="另存至" value="copy" />
              </el-select>
            </div>
            <template v-if="rename.saveMode !== 'inplace'">
              <div class="save-dir-row">
                <el-input
                  v-model="rename.saveDir"
                  :placeholder="rename.saveMode === 'move' ? '选择要移动到的目标目录' : '选择要另存到的目标目录'"
                  clearable
                />
                <el-button @click="openBrowser('dir-pick', undefined, 'save')">选择</el-button>
              </div>
              <p class="p-hint">
                {{
                  rename.saveMode === "move"
                    ? "按新名称移动到目标目录，原位置不再保留；可在任务记录中撤销。"
                    : "原文件保持不变，按新名称在目标目录生成副本；撤销会删除副本。"
                }}
              </p>
            </template>
            <p v-else class="p-hint">直接修改原文件名，不改变所在目录；执行后可撤销。</p>
          </div>
        </template>

        <!-- Time attributes panel -->
        <template v-else-if="isTime">
          <div class="panel-scroll">
            <div class="panel-section">
              <p class="p-hint">选择要修改的时间属性并填写新时间。修改前会先预览当前值与新值。</p>
              <label class="p-check">
                <el-checkbox v-model="timeForm.setCreated" />
                <span class="p-check-title">创建时间</span>
              </label>
              <el-input v-model="timeForm.created" type="datetime-local" :disabled="!timeForm.setCreated" />
              <label class="p-check">
                <el-checkbox v-model="timeForm.setModified" />
                <span class="p-check-title">修改时间</span>
              </label>
              <el-input v-model="timeForm.modified" type="datetime-local" :disabled="!timeForm.setModified" />
              <p class="p-hint is-warning"><el-icon><Warning /></el-icon> 时间属性修改后不可撤销。</p>
            </div>
          </div>
        </template>

        <!-- Extract panel -->
        <template v-else-if="isExtract">
          <div class="panel-scroll">
            <div class="panel-section">
              <div class="p-label">提取内容</div>
              <label v-if="!isFolderMode" class="p-check">
                <el-checkbox v-model="extract.includeExtension" />
                <span>包含扩展名</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includePath" />
                <span>提取文件路径</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includeCreated" />
                <span>提取创建时间</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includeModified" />
                <span>提取修改时间</span>
              </label>
            </div>
            <div class="panel-divider"></div>
            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="extractName">导出名称</label>
                <el-input id="extractName" v-model="extract.fileName" placeholder="例如 文件清单" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="extractFormat">导出格式</label>
                <el-select id="extractFormat" v-model="extract.format">
                  <el-option label="CSV（Excel 可直接打开）" value="csv" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="extractOutput">输出目录</label>
                <div class="p-input-row">
                  <el-input id="extractOutput" v-model="extract.outputDir" placeholder="选择输出目录" />
                  <el-button @click="openBrowser('dir-pick', undefined, 'extract')">选择</el-button>
                </div>
              </div>
              <p class="p-hint">导出为 UTF-8 CSV，可直接用 Excel 打开。</p>
            </div>
          </div>
        </template>

        <!-- Mkdir panel -->
        <template v-else>
          <div class="panel-scroll">
            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="mkdirParent">创建目录</label>
                <div class="p-input-row">
                  <el-input id="mkdirParent" v-model="mkdir.parent" placeholder="选择文件夹" />
                  <el-button @click="openBrowser('dir-pick', undefined, 'mkdir')">选择</el-button>
                </div>
              </div>
              <div class="p-field">
                <label class="p-label" for="mkdirName">创建名称</label>
                <el-input id="mkdirName" v-model="mkdir.name" :disabled="mkdir.onlyNumber" placeholder="例如 新建文件夹" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="mkdirCount">创建数量</label>
                <el-input-number id="mkdirCount" v-model="mkdir.count" :min="1" :max="1000" controls-position="right" />
              </div>
            </div>
            <div class="panel-divider"></div>
            <div class="panel-section">
              <label class="p-check">
                <el-checkbox v-model="mkdir.onlyNumber" />
                <span class="p-check-title">仅使用编号作为名称</span>
              </label>
              <div class="p-field">
                <div class="p-label">位置</div>
                <div class="p-radio-row">
                  <label class="p-radio"><input v-model="mkdir.position" type="radio" value="prefix" :disabled="mkdir.onlyNumber" /><span>开头</span></label>
                  <label class="p-radio"><input v-model="mkdir.position" type="radio" value="suffix" :disabled="mkdir.onlyNumber" /><span>末尾</span></label>
                </div>
              </div>
              <div class="p-field">
                <div class="p-label">类型</div>
                <div class="p-radio-row p-radio-wrap">
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="number" /><span>数字</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="alpha" /><span>字母</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="random" /><span>随机字符</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="time" /><span>时间</span></label>
                </div>
              </div>
              <div class="p-grid-3">
                <div v-if="mkdir.mode !== 'time'" class="p-field">
                  <label class="p-label" for="mkdirStart">起始</label>
                  <el-input-number id="mkdirStart" v-model="mkdir.start" :min="0" :max="999999" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'number' || mkdir.mode === 'random'" class="p-field">
                  <label class="p-label" for="mkdirPadding">{{ mkdir.mode === "random" ? "位数" : "补零" }}</label>
                  <el-input-number id="mkdirPadding" v-model="mkdir.padding" :min="0" :max="12" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'number'" class="p-field">
                  <label class="p-label" for="mkdirStep">增量</label>
                  <el-input-number id="mkdirStep" v-model="mkdir.step" :min="1" :max="10000" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'time'" class="p-field p-span-2">
                  <label class="p-label" for="mkdirFormat">时间格式</label>
                  <el-input id="mkdirFormat" v-model="mkdir.format" placeholder="yyyyMMdd" />
                </div>
                <div v-if="mkdir.mode !== 'time' && mkdir.mode !== 'alpha'" class="p-field">
                  <label class="p-label" for="mkdirSeparator">分隔符</label>
                  <el-input id="mkdirSeparator" v-model="mkdir.separator" maxlength="8" placeholder="例如 -" />
                </div>
              </div>
              <p class="p-hint">修改参数后，左侧会自动刷新预览；已存在的同名文件夹会被跳过。</p>
            </div>
          </div>
        </template>
      </aside>
    </div>

    <!-- Browser modal -->
    <div v-if="browser.open" class="modal-mask" @click.self="browserClose">
      <div class="modal browser-modal" role="dialog" aria-modal="true" :aria-label="browser.title">
        <div class="modal-head">
          <h2>{{ browser.title }}</h2>
          <button type="button" class="modal-close" aria-label="关闭" @click="browserClose">×</button>
        </div>
        <div class="browser-bar">
          <el-select v-model="browser.path" class="browser-drive" placeholder="选择磁盘" @change="loadBrowser">
            <el-option
              v-for="drive in browser.drives"
              :key="drive.root"
              :label="`${drive.letter}: ${drive.letter.toUpperCase() === 'C' ? '系统盘' : drive.label || '本地磁盘'} · 可用 ${formatBytes(drive.free_bytes)}`"
              :value="drive.root"
            />
          </el-select>
          <el-input
            v-model="browserInput"
            class="browser-path"
            placeholder="输入文件夹绝对路径"
            @keyup.enter="loadBrowser(browserInput)"
          />
          <el-button type="primary" @click="loadBrowser(browserInput)">打开</el-button>
          <el-button :icon="ArrowUp" :disabled="!getParentPath(browser.path)" aria-label="上一级" @click="browserUp" />
        </div>
        <div class="browser-tools">
          <span class="browser-crumbs" :title="browser.path">{{ browser.path }}</span>
          <el-input v-model="browserFilterInput" class="browser-filter" placeholder="筛选当前目录" clearable :prefix-icon="Search" @input="browser.filter = browserFilterInput" />
          <el-button text type="primary" @click="browserSelectAll">全选</el-button>
        </div>
        <div class="browser-list" v-loading="browser.loading">
          <div
            v-for="entry in browserVisibleEntries"
            :key="entry.path"
            class="browser-row"
            :class="{ 'is-selected': browser.selected.has(entry.path), 'is-dir': entry.is_directory }"
          >
            <label v-if="browser.mode !== 'dir-pick' && ((browser.mode === 'file' && !entry.is_directory) || ((browser.mode === 'folder' || browser.mode === 'folder-files') && entry.is_directory))" class="browser-check">
              <input type="checkbox" :checked="browser.selected.has(entry.path)" @change="browserToggle(entry)" />
            </label>
            <span v-else class="browser-check"></span>
            <button type="button" class="browser-entry" @click="entry.is_directory ? browserEnter(entry) : browserToggle(entry)">
              <el-icon><component :is="entry.is_directory ? Folder : Document" /></el-icon>
              <span class="browser-name">{{ entry.name }}</span>
            </button>
            <span class="browser-meta">{{ entry.is_directory ? "文件夹" : formatBytes(entry.size) }}</span>
          </div>
          <div v-if="browserVisibleEntries.length === 0" class="browser-empty">
            {{ browser.filter ? "没有匹配的项目" : "这个文件夹是空的" }}
          </div>
        </div>
        <div class="modal-foot">
          <span class="browser-note">
            {{ browser.mode === "dir-pick" ? `当前目录：${browser.path}` : `已选 ${browser.selected.size} 项` }}
          </span>
          <el-button @click="browserClose">取消</el-button>
          <el-button type="primary" @click="browserConfirm">
            {{ browser.mode === "dir-pick" ? "选择当前目录" : browser.mode === "file" ? "添加所选文件" : "添加所选文件夹" }}
          </el-button>
        </div>
      </div>
    </div>

    <!-- Preview / confirm modal -->
    <div v-if="preview.open" class="modal-mask">
      <div class="modal preview-modal" role="dialog" aria-modal="true" :aria-label="preview.title">
        <div class="modal-head">
          <div>
            <h2>{{ preview.title }}</h2>
            <p class="modal-sub">{{ preview.subtitle }}</p>
          </div>
          <button type="button" class="modal-close" aria-label="关闭" :disabled="preview.busy" @click="closePreview">×</button>
        </div>
        <div class="preview-summary">
          <span class="summary-pill is-ready">{{ preview.summary.ready }} 可执行</span>
          <span v-if="preview.summary.unchanged" class="summary-pill is-muted">{{ preview.summary.unchanged }} 未变化</span>
          <span v-if="preview.summary.conflict" class="summary-pill is-conflict">{{ preview.summary.conflict }} 冲突</span>
          <span v-if="preview.summary.error" class="summary-pill is-error">{{ preview.summary.error }} 错误</span>
          <span v-if="preview.summary.skipped" class="summary-pill is-muted">{{ preview.summary.skipped }} 已过滤</span>
        </div>
        <div v-if="preview.rules.length > 0" class="preview-rules">
          <span class="preview-rules-label">执行规则</span>
          <span v-for="(rule, index) in preview.rules" :key="index" class="rule-chip">
            <span class="rule-chip-index">{{ index + 1 }}</span>
            <RuleSummary :rule="rule" />
          </span>
          <span class="preview-rules-source">来源：{{ preview.ruleSource }}</span>
        </div>
        <div class="preview-table">
          <div class="preview-row is-head">
            <span class="p-old">{{ isTime ? "当前时间" : "原名称" }}</span>
            <span class="p-new">{{ isTime ? "新时间" : isMkdir ? "文件夹名称" : "新名称" }}</span>
            <span class="p-reason">说明</span>
            <span class="p-status">状态</span>
          </div>
          <div v-for="(row, index) in preview.rows" :key="index" class="preview-row">
            <span class="p-old" :title="row.old">{{ row.old }}</span>
            <span class="p-new" :title="row.new">{{ row.new }}</span>
            <span class="p-reason" :title="row.reason">{{ row.reason || "—" }}</span>
            <span class="p-status">
              <span class="status-tag" :class="rowStatusClass(row.status)">
                {{ row.status === "existing" ? "已存在" : row.status === "ready" ? (isMkdir ? "待创建" : "可执行") : row.status === "conflict" ? "冲突" : row.status === "error" ? "错误" : row.status === "unchanged" ? "未变化" : "已过滤" }}
              </span>
            </span>
          </div>
          <div v-if="preview.rows.length === 0" class="preview-empty">没有可显示的项目</div>
        </div>
        <div class="modal-foot">
          <span v-if="!preview.canConfirm" class="preview-warn">
            <el-icon><Warning /></el-icon>
            {{ preview.summary.conflict || preview.summary.error ? "存在冲突或错误，请先调整设置" : "没有可执行的项目" }}
          </span>
          <span v-else class="browser-note">执行前会再次校验文件身份与目标占用</span>
          <el-button :disabled="preview.busy" @click="closePreview">取消</el-button>
          <el-button type="primary" :loading="preview.busy" :disabled="!preview.canConfirm" @click="confirmPreview">
            {{ preview.confirmLabel }}
          </el-button>
        </div>
      </div>
    </div>
  </div>
</template>

<style scoped>
.tool-page {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  padding: 14px 16px 16px;
  overflow: hidden;
}

.tool-body {
  display: flex;
  flex: 1;
  gap: 14px;
  min-height: 0;
}

/* Center */
.tool-center {
  display: flex;
  flex: 1;
  flex-direction: column;
  min-width: 0;
  min-height: 0;
  padding: 14px 16px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.center-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  padding-bottom: 12px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.center-title {
  display: flex;
  align-items: baseline;
  gap: 10px;
  min-width: 0;
}

.center-title h1 {
  margin: 0;
  color: var(--rh-ink);
  font-size: 17px;
  font-weight: 600;
  white-space: nowrap;
}

.center-title .count {
  margin-left: 2px;
  color: var(--rh-muted);
  font-size: 14px;
  font-weight: 500;
  font-variant-numeric: tabular-nums;
}

.center-sub {
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.center-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.result-banner {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 8px 12px;
  margin-top: 10px;
  color: var(--rh-success-ink);
  font-size: 12.5px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 6px;
}

.result-banner.is-info {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.result-banner > span {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.banner-close {
  width: 22px;
  height: 22px;
  padding: 0;
  color: inherit;
  font-size: 15px;
  line-height: 1;
  background: transparent;
  border: 0;
  border-radius: 4px;
  cursor: pointer;
  opacity: 0.7;
}

.banner-close:hover {
  opacity: 1;
  background: rgba(0, 0, 0, 0.06);
}

.empty-zone {
  display: flex;
  flex: 1;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 8px;
  margin-top: 14px;
  padding: 40px 20px;
  color: var(--rh-muted);
  text-align: center;
  background: var(--rh-surface-2);
  border: 1px dashed var(--rh-border-strong);
  border-radius: 8px;
  transition: border-color 0.15s ease, background-color 0.15s ease;
}

.empty-zone.is-dragging,
.batch-table.is-dragging {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent);
}

.empty-zone.is-mkdir {
  border-style: solid;
  border-color: var(--rh-border);
}

.empty-art {
  display: grid;
  place-items: center;
  width: 52px;
  height: 52px;
  color: var(--rh-faint);
  font-size: 26px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 14px;
}

.empty-zone strong {
  color: var(--rh-ink-2);
  font-size: 13.5px;
  font-weight: 550;
}

.empty-zone p {
  max-width: 420px;
  margin: 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.empty-actions {
  display: flex;
  gap: 8px;
  margin-top: 6px;
}

.batch-table {
  flex: 1;
  min-height: 0;
  margin-top: 12px;
  overflow-y: auto;
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.batch-row {
  display: grid;
  grid-template-columns: minmax(180px, 1.1fr) minmax(160px, 1.6fr) 92px 54px;
  align-items: center;
  gap: 10px;
  padding: 8px 12px;
  border-bottom: 1px solid var(--rh-border-soft);
  font-size: 12.5px;
}

.batch-row.is-head {
  position: sticky;
  top: 0;
  z-index: 1;
  color: var(--rh-muted);
  font-size: 11.5px;
  font-weight: 500;
  background: var(--rh-surface-2);
}

.batch-row:last-child {
  border-bottom: 0;
}

.batch-row:not(.is-head):hover {
  background: var(--rh-row-hover);
}

.col-name {
  display: flex;
  align-items: center;
  gap: 7px;
  min-width: 0;
  color: var(--rh-ink);
  font-weight: 500;
}

.name-text {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.row-icon {
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 15px;
}

.col-path {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-action {
  text-align: right;
}

.row-remove {
  display: inline-grid;
  place-items: center;
  width: 26px;
  height: 26px;
  padding: 0;
  color: var(--rh-muted);
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.row-remove:hover {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.tool-page.mode-mkdir .batch-row {
  grid-template-columns: minmax(180px, 1fr) minmax(200px, 2fr) 100px;
}

/* Panel */
.tool-panel {
  display: flex;
  flex-direction: column;
  width: 404px;
  flex-shrink: 0;
  min-height: 0;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.panel-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 11px 14px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.panel-title {
  display: flex;
  align-items: center;
  gap: 7px;
  color: var(--rh-ink);
  font-size: 14px;
  font-weight: 600;
}

.panel-title .el-icon {
  color: var(--rh-accent);
  font-size: 15px;
}

.panel-reset {
  display: grid;
  place-items: center;
  width: 28px;
  height: 28px;
  padding: 0;
  color: var(--rh-muted);
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.panel-reset:hover {
  color: var(--rh-ink);
  background: var(--rh-surface-3);
}

.preset-banner {
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 7px 12px;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  background: var(--rh-accent-soft);
  border-bottom: 1px solid var(--rh-accent-border);
}

.preset-banner > span {
  flex: 1;
  min-width: 0;
}

.panel-tabs {
  display: flex;
  gap: 2px;
  padding: 8px 12px 0;
  border-bottom: 1px solid var(--rh-border-soft);
}

.panel-tab {
  flex: 1;
  height: 32px;
  padding: 0 6px;
  color: var(--rh-muted);
  font-size: 12.5px;
  font-weight: 500;
  background: transparent;
  border: 0;
  border-bottom: 2px solid transparent;
  cursor: pointer;
}

.panel-tab:hover {
  color: var(--rh-ink);
}

.panel-tab.is-active {
  color: var(--rh-accent-strong);
  font-weight: 600;
  border-bottom-color: var(--rh-accent);
}

.current-rules {
  display: flex;
  flex-direction: column;
  gap: 6px;
  flex-shrink: 0;
  padding: 9px 14px;
  background: var(--rh-surface-2);
  border-bottom: 1px solid var(--rh-border-soft);
}

.current-rules-head {
  display: flex;
  align-items: center;
  gap: 7px;
  font-size: 11px;
}

.current-rules-label {
  color: var(--rh-ink-2);
  font-weight: 600;
}

.current-rules-source {
  padding: 1px 6px;
  color: var(--rh-accent-strong);
  font-size: 10.5px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 999px;
}

.current-rules-count {
  margin-left: auto;
  color: var(--rh-faint);
  font-variant-numeric: tabular-nums;
}

.current-rules-list {
  display: flex;
  flex-direction: column;
  gap: 4px;
  max-height: 104px;
  overflow-y: auto;
}

.current-rules-list .rule-chip,
.preview-rules .rule-chip {
  display: inline-flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  padding: 3px 6px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 5px;
}

.current-rules-list .rule-chip-index,
.preview-rules .rule-chip-index {
  display: inline-grid;
  place-items: center;
  width: 16px;
  height: 16px;
  color: var(--rh-accent-strong);
  font-size: 9.5px;
  font-weight: 600;
  background: var(--rh-accent-soft);
  border-radius: 4px;
}

.current-rules-empty {
  margin: 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.5;
}

.panel-scroll {
  flex: 1;
  min-height: 0;
  padding: 12px 14px 16px;
  overflow-y: auto;
}

.panel-section {
  display: flex;
  flex-direction: column;
  gap: 8px;
}

.panel-divider {
  height: 1px;
  margin: 12px 0;
  background: var(--rh-border-soft);
}

.p-label {
  color: var(--rh-ink-2);
  font-size: 12px;
  font-weight: 550;
}

.p-hint {
  margin: 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.55;
}

.mono-input :deep(.el-input__inner) {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 12px;
}

.p-hint.is-warning {
  display: flex;
  align-items: flex-start;
  gap: 5px;
  color: var(--rh-warning-ink);
}

.p-field {
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.p-grid-2 {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 8px;
}

.p-grid-3 {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 8px;
}

.p-span-2 {
  grid-column: span 2;
}

.p-check {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  color: var(--rh-ink-2);
  font-size: 12px;
  cursor: pointer;
}

.p-check-title {
  font-weight: 550;
}

.p-radio-row {
  display: flex;
  align-items: center;
  gap: 14px;
}

.p-radio-wrap {
  flex-wrap: wrap;
  gap: 8px 14px;
}

.p-radio {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  color: var(--rh-ink-2);
  font-size: 12px;
  cursor: pointer;
}

.p-radio input {
  accent-color: var(--rh-accent);
}

.p-input-row {
  display: flex;
  gap: 6px;
}

.p-input-row .el-input {
  flex: 1;
  min-width: 0;
}

.panel-details {
  margin-top: 12px;
  font-size: 12px;
}

.panel-details summary {
  color: var(--rh-muted);
  cursor: pointer;
  user-select: none;
}

.panel-details summary:hover {
  color: var(--rh-accent-strong);
}

.panel-details .p-field {
  margin-top: 8px;
}

.panel-footer {
  display: flex;
  flex-direction: column;
  gap: 7px;
  flex-shrink: 0;
  padding: 10px 14px 12px;
  background: var(--rh-surface-2);
  border-top: 1px solid var(--rh-border-soft);
  border-radius: 0 0 8px 8px;
}

.save-mode-row {
  display: flex;
  align-items: center;
  gap: 10px;
}

.save-mode-row .p-label {
  flex-shrink: 0;
  width: 56px;
}

.save-mode-select {
  flex: 1;
  min-width: 0;
}

.save-dir-row {
  display: flex;
  gap: 6px;
}

.save-dir-row .el-input {
  flex: 1;
  min-width: 0;
}

.template-panel {
  gap: 10px;
}

.template-active {
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 10px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 8px;
}

.template-active-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  font-size: 12px;
}

.template-active-head strong {
  color: var(--rh-accent-strong);
  font-weight: 600;
}

.btn-link {
  padding: 0;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.btn-link:hover {
  text-decoration: underline;
}

.template-active-rules {
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.template-active-rules .rule-chip {
  display: inline-flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  padding: 4px 7px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 5px;
}

.template-active-rules .rule-chip-index {
  display: inline-grid;
  place-items: center;
  width: 16px;
  height: 16px;
  color: var(--rh-accent-strong);
  font-size: 9.5px;
  font-weight: 600;
  background: var(--rh-accent-soft);
  border-radius: 4px;
}

.template-list {
  display: flex;
  flex-direction: column;
  gap: 7px;
}

.template-item {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 3px;
  padding: 9px 11px;
  text-align: left;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
  cursor: pointer;
  transition: border-color 0.15s ease, background-color 0.15s ease;
}

.template-item:hover {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.template-item.is-active {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent);
}

.template-item-scenario {
  color: var(--rh-faint);
  font-size: 10.5px;
}

.template-item-name {
  color: var(--rh-ink);
  font-size: 12.5px;
  font-weight: 600;
}

.template-item-tagline {
  color: var(--rh-muted);
  font-size: 11px;
  line-height: 1.5;
}

.template-item-example {
  color: var(--rh-ink-2);
  font-size: 11px;
  line-height: 1.5;
  word-break: break-all;
}

.template-item-cta {
  margin-top: 1px;
  color: var(--rh-accent-strong);
  font-size: 11px;
  font-weight: 550;
}

/* Modals */
.modal-mask {
  position: fixed;
  inset: 0;
  z-index: 80;
  display: grid;
  place-items: center;
  padding: 18px;
  background: rgba(15, 23, 42, 0.48);
}

.modal {
  display: flex;
  flex-direction: column;
  max-height: calc(100vh - 36px);
  background: var(--rh-surface);
  border-radius: 10px;
  box-shadow: 0 30px 80px -24px rgba(0, 0, 0, 0.55);
}

.browser-modal {
  width: min(760px, 100%);
  height: min(640px, calc(100vh - 36px));
}

.preview-modal {
  width: min(880px, 100%);
}

.modal-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 12px;
  padding: 13px 16px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.modal-head h2 {
  margin: 0;
  color: var(--rh-ink);
  font-size: 15px;
  font-weight: 600;
}

.modal-sub {
  margin: 4px 0 0;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.modal-close {
  width: 26px;
  height: 26px;
  padding: 0;
  color: var(--rh-muted);
  font-size: 18px;
  line-height: 1;
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.modal-close:hover {
  color: var(--rh-ink);
  background: var(--rh-surface-3);
}

.modal-foot {
  display: flex;
  align-items: center;
  justify-content: flex-end;
  gap: 8px;
  padding: 11px 16px;
  border-top: 1px solid var(--rh-border-soft);
}

.modal-foot .browser-note,
.modal-foot .preview-warn {
  flex: 1;
  min-width: 0;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.preview-warn {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-warning-ink);
}

.browser-bar {
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 10px 16px 6px;
}

.browser-drive {
  width: 190px;
  flex-shrink: 0;
}

.browser-path {
  flex: 1;
  min-width: 0;
}

.browser-tools {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 4px 16px 8px;
}

.browser-crumbs {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.browser-filter {
  width: 180px;
}

.browser-list {
  flex: 1;
  min-height: 0;
  margin: 0 16px;
  overflow-y: auto;
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.browser-row {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 6px 10px;
  border-bottom: 1px solid var(--rh-border-soft);
}

.browser-row:last-child {
  border-bottom: 0;
}

.browser-row.is-selected {
  background: var(--rh-accent-soft);
}

.browser-check {
  display: grid;
  place-items: center;
  width: 18px;
  flex-shrink: 0;
}

.browser-check input {
  accent-color: var(--rh-accent);
}

.browser-entry {
  display: flex;
  flex: 1;
  align-items: center;
  gap: 7px;
  min-width: 0;
  padding: 2px 0;
  color: var(--rh-ink-2);
  font-size: 12.5px;
  text-align: left;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.browser-entry:hover .browser-name {
  color: var(--rh-accent);
}

.browser-entry .el-icon {
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 15px;
}

.browser-name {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.browser-meta {
  flex-shrink: 0;
  color: var(--rh-faint);
  font-size: 11px;
}

.browser-empty {
  padding: 36px 16px;
  color: var(--rh-faint);
  font-size: 12px;
  text-align: center;
}

.preview-summary {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  padding: 10px 16px 0;
}

.preview-rules {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
  padding: 8px 16px 0;
  font-size: 11px;
}

.preview-rules-label {
  color: var(--rh-ink-2);
  font-weight: 600;
}

.preview-rules-source {
  color: var(--rh-faint);
  font-size: 10.5px;
}

.summary-pill {
  display: inline-flex;
  align-items: center;
  height: 24px;
  padding: 0 9px;
  font-size: 11.5px;
  font-weight: 550;
  border-radius: 4px;
}

.summary-pill.is-ready {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
}

.summary-pill.is-muted {
  color: var(--rh-muted);
  background: var(--rh-surface-3);
}

.summary-pill.is-conflict {
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
}

.summary-pill.is-error {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.preview-table {
  flex: 1;
  min-height: 120px;
  max-height: 52vh;
  margin: 10px 16px 12px;
  overflow-y: auto;
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.preview-row {
  display: grid;
  grid-template-columns: minmax(160px, 1.2fr) minmax(160px, 1.2fr) minmax(110px, 1fr) 84px;
  align-items: center;
  gap: 10px;
  padding: 8px 12px;
  border-bottom: 1px solid var(--rh-border-soft);
  font-size: 12.5px;
}

.preview-row.is-head {
  position: sticky;
  top: 0;
  z-index: 1;
  color: var(--rh-muted);
  font-size: 11.5px;
  font-weight: 500;
  background: var(--rh-surface-2);
}

.preview-row:last-child {
  border-bottom: 0;
}

.preview-row .p-old {
  overflow: hidden;
  color: var(--rh-ink-2);
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preview-row .p-new {
  overflow: hidden;
  color: var(--rh-accent-strong);
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preview-row .p-reason {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preview-row .p-status {
  text-align: right;
}

.preview-empty {
  padding: 32px 16px;
  color: var(--rh-faint);
  font-size: 12px;
  text-align: center;
}

@media (max-width: 1100px) {
  .tool-panel {
    width: 360px;
  }
}

@media (max-width: 900px) {
  .tool-page {
    height: auto;
    padding: 10px;
    overflow: visible;
  }

  .tool-body {
    flex-direction: column;
  }

  .tool-panel {
    width: 100%;
  }

  .tool-center {
    min-height: 320px;
  }

  .batch-row {
    grid-template-columns: minmax(140px, 1fr) 84px 44px;
  }

  .batch-row .col-path {
    display: none;
  }

  .preview-row {
    grid-template-columns: minmax(110px, 1fr) minmax(110px, 1fr) 74px;
  }

  .preview-row .p-reason {
    display: none;
  }
}
</style>
