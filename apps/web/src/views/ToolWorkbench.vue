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
  Loading,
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
  scanDirectory,
  statPath,
  timeAttributes,
  undoJob,
  type ApiRule,
  type DirectoryEntry,
  type DriveInfo,
  type ExtractResult,
  type Filters,
  type Job,
  type PlanResult,
  type TargetKind,
  type TimeAttributeItem,
} from "../api";
import RuleSummary from "../components/RuleSummary.vue";
import { findPreset, RULE_PRESETS, type PresetRule, type RulePreset } from "../presets";
import { describeCode, errorText, formatBytes, formatFileTime, getParentPath, planStatusLabel, planStatusType, shortenId, stateLabel } from "../utils";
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
  if (isRename.value) {
    if (preview.summary.ready > 0 && preview.summary.conflict === 0 && preview.summary.error === 0) {
      return `执行 ${preview.summary.ready} 项改名`;
    }
    return "开始命名";
  }
  if (isTime.value) {
    if (preview.summary.ready > 0 && preview.summary.error === 0) {
      return `应用 ${preview.summary.ready} 项修改`;
    }
    return "开始修改";
  }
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
  size: number;
  modified_filetime: number;
}

const items = ref<BatchItem[]>([]);
const includeSubfolders = ref(false);
const lastJob = ref<Job | null>(null);
const resultText = ref("");
const undoing = ref(false);

function baseName(path: string): string {
  const trimmed = path.replace(/[\\/]+$/, "");
  const index = Math.max(trimmed.lastIndexOf("\\"), trimmed.lastIndexOf("/"));
  return index >= 0 ? trimmed.slice(index + 1) : trimmed;
}

function finiteOrZero(value: unknown): number {
  const numeric = Number(value);
  return Number.isFinite(numeric) ? numeric : 0;
}

interface BatchItemMeta {
  name?: string;
  is_directory?: boolean;
  size?: number;
  modified_filetime?: number;
}

function makeBatchItem(
  path: string,
  isDirectory: boolean,
  meta?: BatchItemMeta,
): BatchItem {
  return {
    path,
    name: meta?.name ?? baseName(path),
    is_directory: meta?.is_directory ?? isDirectory,
    size: finiteOrZero(meta?.size),
    modified_filetime: finiteOrZero(meta?.modified_filetime),
  };
}

// Directory listings (`/fs/list`, `/fs/scan`) include size and a Windows
// FILETIME for the last write; keep both so the list can sort by them.
// `statPath` does not return these fields, so manually picked paths keep 0.
function batchItemFromEntry(entry: DirectoryEntry, isDirectory = entry.is_directory): BatchItem {
  return makeBatchItem(entry.path, isDirectory, {
    name: entry.name,
    is_directory: isDirectory,
    size: entry.size,
    modified_filetime: entry.modified_filetime,
  });
}

function itemMeta(item: BatchItem): string {
  const parts: string[] = [];
  if (item.modified_filetime > 0) parts.push(formatFileTime(item.modified_filetime));
  if (!item.is_directory || item.size > 0) parts.push(formatBytes(item.size));
  return parts.join(" · ");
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

async function addPaths(
  paths: string[],
  hint?: "file" | "folder" | "folder-files" | "auto",
  metaByPath?: Map<string, BatchItemMeta>,
) {
  if (paths.length === 0) return;
  const kind = hint || "auto";
  const additions: BatchItem[] = [];
  const toast = ElMessage;
  const metaFor = (path: string) => metaByPath?.get(path);
  if (kind === "file") {
    for (const path of paths) {
      additions.push(makeBatchItem(path, false, metaFor(path)));
    }
  } else if (kind === "folder") {
    for (const path of paths) {
      additions.push(makeBatchItem(path, true, metaFor(path)));
    }
  } else if (kind === "folder-files") {
    for (const path of paths) {
      try {
        if (includeSubfolders.value) {
          const result = await scanDirectory(path, true, true, false, 5000);
          for (const entry of result.entries) {
            additions.push(batchItemFromEntry(entry, false));
          }
          if (result.has_more) {
            toast.warning("子文件夹内容较多，仅添加了前 5000 项");
          }
        } else {
          const page = await listDirectory(path, 0, 1000);
          for (const entry of page.entries) {
            if (!entry.is_directory) {
              additions.push(batchItemFromEntry(entry, false));
            }
          }
        }
      } catch (error) {
        toast.warning(`无法读取文件夹：${baseName(path)}`);
      }
    }
  } else {
    for (const path of paths) {
      const meta = metaFor(path);
      let isDirectory = meta?.is_directory ?? false;
      if (!meta) {
        try {
          const stat = await statPath(path);
          isDirectory = stat.is_directory;
        } catch {
          isDirectory = false;
        }
      }
      if (isFolderMode.value) {
        if (isDirectory) {
          additions.push(makeBatchItem(path, true, meta));
          if (includeSubfolders.value) {
            try {
              const result = await scanDirectory(path, true, false, true, 5000);
              for (const entry of result.entries) {
                additions.push(batchItemFromEntry(entry, true));
              }
            } catch {
              // Ignore unreadable directories.
            }
          }
        }
      } else if (isMixed.value) {
        additions.push(makeBatchItem(path, isDirectory, meta));
        if (isDirectory && includeSubfolders.value) {
          try {
            const result = await scanDirectory(path, true, true, true, 5000);
            for (const entry of result.entries) {
              additions.push(batchItemFromEntry(entry));
            }
          } catch {
            // Ignore unreadable directories.
          }
        }
      } else if (isDirectory) {
        try {
          if (includeSubfolders.value) {
            const result = await scanDirectory(path, true, true, false, 5000);
            for (const entry of result.entries) {
              additions.push(batchItemFromEntry(entry, false));
            }
          } else {
            const page = await listDirectory(path, 0, 1000);
            for (const entry of page.entries) {
              if (!entry.is_directory) {
                additions.push(batchItemFromEntry(entry, false));
              }
            }
          }
        } catch {
          // Ignore unreadable directories.
        }
      } else {
        additions.push(makeBatchItem(path, false, meta));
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
  resetListOrder();
  lastJob.value = null;
  resultText.value = "";
  extractResult.value = null;
}

/* ------------------------- sort & sampling -------------------------- */

type SortMode = "manual" | "name" | "natural" | "modified" | "size";

const SORT_MODES: Array<{ value: SortMode; label: string }> = [
  { value: "manual", label: "手动（添加顺序）" },
  { value: "name", label: "名称（A→Z）" },
  { value: "natural", label: "自然顺序" },
  { value: "modified", label: "修改时间（新→旧）" },
  { value: "size", label: "大小（大→小）" },
];

// Default is "manual" so the list keeps the exact order items were added in,
// preserving numbering/import order for existing flows.
const sortMode = ref<SortMode>("manual");
// Empty or "全部"/"all" means no sampling; otherwise only the first N sorted
// items are displayed, previewed, executed and exported.
const sampleInput = ref("");

function resetListOrder() {
  sortMode.value = "manual";
  sampleInput.value = "";
}

const sampleRequested = computed(() => {
  const raw = sampleInput.value.trim();
  return raw.length > 0 && raw !== "全部" && raw.toLowerCase() !== "all";
});

const sampleLimit = computed(() => {
  const raw = sampleInput.value.trim();
  if (!raw || raw === "全部" || raw.toLowerCase() === "all") return 0;
  if (!/^\d+$/.test(raw)) return 0;
  const value = Number(raw);
  return Number.isFinite(value) && value > 0 ? Math.floor(value) : 0;
});

const sampleInvalid = computed(() => sampleRequested.value && sampleLimit.value === 0);

function compareItemNames(left: BatchItem, right: BatchItem, natural: boolean): number {
  return left.name.localeCompare(right.name, "zh-CN", {
    numeric: natural,
    sensitivity: "base",
  });
}

// Sorting never mutates `items`; it derives a view. Ties fall back to the
// original add order so results are stable across re-renders.
const orderedItems = computed<BatchItem[]>(() => {
  const indexed = items.value.map((item, index) => ({ item, index }));
  const mode = sortMode.value;
  if (mode === "manual") return indexed.map((entry) => entry.item);
  indexed.sort((left, right) => {
    let result = 0;
    if (mode === "name") {
      result = compareItemNames(left.item, right.item, false);
    } else if (mode === "natural") {
      result = compareItemNames(left.item, right.item, true);
    } else if (mode === "modified") {
      result = (right.item.modified_filetime || 0) - (left.item.modified_filetime || 0);
    } else if (mode === "size") {
      result = (right.item.size || 0) - (left.item.size || 0);
    }
    return result !== 0 ? result : left.index - right.index;
  });
  return indexed.map((entry) => entry.item);
});

// Single source of truth for list display, live preview, execute and export.
const effectiveItems = computed<BatchItem[]>(() => {
  const ordered = orderedItems.value;
  const limit = sampleLimit.value;
  return limit > 0 ? ordered.slice(0, limit) : ordered;
});

const sampleReduced = computed(
  () => sampleLimit.value > 0 && sampleLimit.value < items.value.length,
);

const sampleNotice = computed(() => {
  const limit = sampleLimit.value;
  const total = items.value.length;
  if (limit <= 0 || total === 0) return "";
  if (limit >= total) return `抽样 ${limit} 项 ≥ 当前 ${total} 项，将处理全部`;
  return `已按前 ${limit} 项处理（共 ${total} 项）`;
});

const sampleInvalidNotice = computed(() =>
  sampleInvalid.value ? "抽样数量请输入正整数 N 或“全部”" : "",
);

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
  if (includeSubfolders.value && modeValue === "folder-files") {
    const additions: BatchItem[] = [];
    for (const folder of picked) {
      try {
        const result = await scanDirectory(folder, true, true, false, 5000);
        for (const entry of result.entries) {
          additions.push(batchItemFromEntry(entry, false));
        }
        if (result.has_more) {
          ElMessage.warning("子文件夹内容较多，仅添加了前 5000 项");
        }
      } catch (error) {
        ElMessage.warning(`无法扫描文件夹：${baseName(folder)}`);
      }
    }
    addBatchItems(additions);
    return;
  }
  if (includeSubfolders.value && modeValue === "folder") {
    const additions: BatchItem[] = [];
    for (const folder of picked) {
      additions.push(makeBatchItem(folder, true));
      try {
        const result = await scanDirectory(
          folder,
          true,
          isMixed.value,
          true,
          5000,
        );
        for (const entry of result.entries) {
          additions.push(batchItemFromEntry(entry));
        }
        if (result.has_more) {
          ElMessage.warning("子文件夹内容较多，仅添加了前 5000 项");
        }
      } catch {
        ElMessage.warning(`无法扫描文件夹：${baseName(folder)}`);
      }
    }
    addBatchItems(additions);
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

function browserEntryMeta(): Map<string, BatchItemMeta> {
  const meta = new Map<string, BatchItemMeta>();
  for (const entry of browser.entries) {
    meta.set(entry.path, {
      name: entry.name,
      is_directory: entry.is_directory,
      size: entry.size,
      modified_filetime: entry.modified_filetime,
    });
  }
  return meta;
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
    await addPaths(Array.from(browser.selected), "file", browserEntryMeta());
  } else if (browser.mode === "folder") {
    const picked = Array.from(browser.selected);
    if (picked.length === 0 && browser.path) picked.push(browser.path);
    if (picked.length === 0) {
      ElMessage.warning("请先勾选要添加的文件夹");
      return;
    }
    await addPaths(picked, "folder", browserEntryMeta());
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
  importMode: "list" as "list" | "map",
  caseMode: "none",
  chineseMode: "none",
  pinyinMode: "none",
  numbering: {
    enabled: false,
    onlyNumber: false,
    position: "prefix" as "prefix" | "suffix",
    mode: "number" as "number" | "alpha" | "random" | "time" | "uuid",
    start: 1,
    step: 1,
    padding: 1,
    separator: "-",
    format: "yyyyMMdd",
    seed: "",
    counterScope: "global" as "global" | "parent",
  },
  extension: {
    enabled: false,
    mode: "set" as "set" | "replace",
    text: "",
  },
  includeFilter: "",
  excludeFilter: "",
  filterIncludeRegex: "",
  filterExcludeRegex: "",
  filterExtensions: "",
  filterMinSizeMb: "",
  filterMaxSizeMb: "",
  filterModifiedAfter: "",
  filterModifiedBefore: "",
  filterReadonly: false,
  filterHidden: false,
  cleanMode: "strip_prefix" as
    | "strip_prefix"
    | "strip_suffix"
    | "trim"
    | "parent_name"
    | "regex_replace"
    | "split_template",
  cleanPattern: "",
  cleanReplacement: "",
  splitDelimiter: "-",
  splitTemplate: "{1}-{0}",
  splitTrim: false,
  cleanTrimMode: "both" as "both" | "start" | "end",
  saveMode: "inplace" as "inplace" | "move" | "copy",
  saveDir: "",
  verifyHash: false,
  conflictPolicy: "fail" as "fail" | "skip" | "suffix" | "replace",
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
  rename.importMode = "list";
  rename.caseMode = "none";
  rename.chineseMode = "none";
  rename.pinyinMode = "none";
  rename.numbering.enabled = false;
  rename.numbering.onlyNumber = false;
  rename.numbering.position = "prefix";
  rename.numbering.mode = "number";
  rename.numbering.start = 1;
  rename.numbering.step = 1;
  rename.numbering.padding = 1;
  rename.numbering.separator = "-";
  rename.numbering.format = "yyyyMMdd";
  rename.numbering.seed = "";
  rename.numbering.counterScope = "global";
  rename.extension.enabled = false;
  rename.extension.mode = "set";
  rename.extension.text = "";
  rename.includeFilter = "";
  rename.excludeFilter = "";
  rename.filterIncludeRegex = "";
  rename.filterExcludeRegex = "";
  rename.filterExtensions = "";
  rename.filterMinSizeMb = "";
  rename.filterMaxSizeMb = "";
  rename.filterModifiedAfter = "";
  rename.filterModifiedBefore = "";
  rename.filterReadonly = false;
  rename.filterHidden = false;
  rename.cleanMode = "strip_prefix";
  rename.cleanPattern = "";
  rename.cleanReplacement = "";
  rename.splitDelimiter = "-";
  rename.splitTemplate = "{1}-{0}";
  rename.splitTrim = false;
  rename.cleanTrimMode = "both";
  rename.saveMode = "inplace";
  rename.saveDir = "";
  rename.verifyHash = false;
  rename.conflictPolicy = "fail";
  ruleOrder.value = [];
  ruleDisabled.value = [];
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

function buildRenameRuleEntries(): Array<{ key: string; rule: ApiRule }> {
  const entries: Array<{ key: string; rule: ApiRule }> = [];
  const add = (key: string, rule: ApiRule) => entries.push({ key, rule });
  const onlyNumber = rename.numbering.enabled && rename.numbering.onlyNumber && rename.tab === "custom";
  if (!onlyNumber) {
    if (rename.tab === "custom") {
      const name = rename.customName.trim();
      if (name) {
        if (name.includes("{")) {
          add("primary", { type: "template", text: name });
        } else if (hasExtension(name) || isFolderMode.value) {
          add("primary", { type: "template", text: name });
        } else {
          add("primary", { type: "template", text: `${name}{ext}` });
        }
      }
    } else if (rename.tab === "insert") {
      if (rename.insertText) {
        add("primary", {
          type: rename.insertPosition === "suffix" ? "add_suffix" : "add_prefix",
          text: rename.insertText,
        });
      }
    } else if (rename.tab === "replace") {
      if (rename.findText) {
        add("primary", { type: "find_replace", search: rename.findText, replace: rename.replaceText, match: "all" });
      }
      if (rename.swapDelimiter && rename.swapSeparator) {
        const sep = escapeRegex(rename.swapSeparator);
        add("primary:swap", {
          type: "regex_replace",
          pattern: `^([^${sep}]+)${sep}(.+)$`,
          replacement: `$2${rename.swapSeparator}$1`,
        });
      }
    } else if (rename.tab === "delete") {
      if (rename.deleteMode === "content") {
        if (rename.deleteContent) {
          add("primary", { type: "find_replace", search: rename.deleteContent, replace: "", match: "all" });
        }
      } else {
        add("primary", {
          type: "delete_position",
          start: Math.max(1, Number(rename.deleteStart) || 1),
          step: Math.max(1, Number(rename.deleteLength) || 1),
          position: "prefix",
        });
      }
    } else if (rename.tab === "clean") {
      if (rename.cleanMode === "strip_prefix") {
        add("primary", { type: "strip_prefix", pattern: rename.cleanPattern.trim() || undefined });
      } else if (rename.cleanMode === "strip_suffix") {
        add("primary", { type: "strip_suffix", pattern: rename.cleanPattern.trim() || undefined });
      } else if (rename.cleanMode === "trim") {
        add("primary", { type: "trim", mode: rename.cleanTrimMode });
      } else if (rename.cleanMode === "parent_name") {
        add("primary", { type: "parent_name" });
      } else if (rename.cleanMode === "split_template") {
        if (rename.splitDelimiter && rename.splitTemplate.trim()) {
          add("primary", {
            type: "split_template",
            delimiter: rename.splitDelimiter,
            text: rename.splitTemplate.trim(),
            trim_fields: rename.splitTrim,
          });
        }
      } else if (rename.cleanPattern.trim()) {
        add("primary", {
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
        add("primary", {
          type: rename.importMode === "map" ? "name_map" : "name_list",
          text: names.join("\n"),
        });
      }
    }
  }
  if (rename.numbering.enabled) {
    const numbering = rename.numbering;
    add("numbering", {
      type: "numbering",
      mode: numbering.mode,
      position: onlyNumber ? "only" : numbering.position,
      start: Math.max(0, Number(numbering.start) || 0),
      step: Math.max(1, Number(numbering.step) || 1),
      padding: Math.max(0, Number(numbering.padding) || 0),
      separator: numbering.separator,
      format: numbering.format || "yyyyMMdd",
      ...(numbering.seed.trim() ? { seed: numbering.seed.trim() } : {}),
      ...(numbering.counterScope === "parent" ? { counter_scope: "parent" as const } : {}),
    });
  }
  if (rename.caseMode !== "none") {
    add("case", { type: "case", mode: rename.caseMode });
  }
  if (rename.chineseMode !== "none") {
    add("chinese", { type: "chinese_convert", mode: rename.chineseMode });
  }
  if (rename.pinyinMode !== "none") {
    add("pinyin", { type: "pinyin", mode: rename.pinyinMode });
  }
  if (rename.extension.enabled && !isFolderMode.value) {
    const text = rename.extension.text.trim();
    if (text) {
      add("extension", { type: "extension", mode: rename.extension.mode, text });
    }
  }
  return entries;
}

function renameOutput() {
  if (rename.saveMode === "inplace") return undefined;
  return {
    mode: rename.saveMode,
    dir: rename.saveDir.trim(),
    verify_hash: rename.saveMode === "copy" && rename.verifyHash,
  };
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

function parseCsvRows(text: string): string[][] {
  const rows: string[][] = [];
  let row: string[] = [];
  let field = "";
  let quoted = false;
  const source = text.replace(/^\uFEFF/, "");
  for (let index = 0; index < source.length; index += 1) {
    const character = source[index];
    if (quoted) {
      if (character === '"') {
        if (source[index + 1] === '"') {
          field += '"';
          index += 1;
        } else {
          quoted = false;
        }
      } else {
        field += character;
      }
      continue;
    }
    if (character === '"') {
      quoted = true;
    } else if (character === "," || character === "\t") {
      row.push(field.trim());
      field = "";
    } else if (character === "\n") {
      row.push(field.trim());
      if (row.some((cell) => cell.length > 0)) rows.push(row);
      row = [];
      field = "";
    } else if (character !== "\r") {
      field += character;
    }
  }
  row.push(field.trim());
  if (row.some((cell) => cell.length > 0)) rows.push(row);
  return rows;
}

function normalizeImportRows(rows: string[][]): { mode: "list" | "map"; lines: string[] } {
  const cleaned = rows
    .map((row) => row.map((cell) => cell.trim()))
    .filter((row) => row.some((cell) => cell.length > 0));
  if (cleaned.length > 0) {
    const header = cleaned[0].map((cell) => cell.toLowerCase());
    const isHeader =
      header.length >= 2 &&
      /旧名|原名|原名称|old|from/.test(header[0]) &&
      /新名|新名称|new|to/.test(header[1]);
    if (isHeader) cleaned.shift();
  }
  const mapping = cleaned.filter((row) => row.length >= 2 && row[0] && row[1]);
  if (mapping.length > 0) {
    return { mode: "map", lines: mapping.map((row) => `${row[0]}=>${row[1]}`) };
  }
  return {
    mode: "list",
    lines: cleaned.map((row) => row[0]).filter(Boolean),
  };
}

function xmlDecode(value: string): string {
  return value
    .replace(/&#x([0-9a-fA-F]+);/g, (_, hex: string) => String.fromCodePoint(parseInt(hex, 16)))
    .replace(/&#(\d+);/g, (_, digits: string) => String.fromCodePoint(Number(digits)))
    .replace(/&lt;/g, "<")
    .replace(/&gt;/g, ">")
    .replace(/&quot;/g, '"')
    .replace(/&apos;/g, "'")
    .replace(/&amp;/g, "&");
}

async function inflateRaw(data: Uint8Array): Promise<Uint8Array> {
  const copy = data.slice();
  const stream = new Blob([copy.buffer as ArrayBuffer])
    .stream()
    .pipeThrough(new DecompressionStream("deflate-raw"));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

async function readXlsxRows(file: File): Promise<string[][]> {
  const bytes = new Uint8Array(await file.arrayBuffer());
  const view = new DataView(bytes.buffer);
  let eocd = -1;
  for (let index = bytes.length - 22; index >= Math.max(0, bytes.length - 65557); index -= 1) {
    if (view.getUint32(index, true) === 0x06054b50) {
      eocd = index;
      break;
    }
  }
  if (eocd < 0) throw new Error("不是有效的 XLSX 文件");
  const entryCount = view.getUint16(eocd + 10, true);
  let cursor = view.getUint32(eocd + 16, true);
  const decoder = new TextDecoder("utf-8");
  const entries = new Map<string, { method: number; size: number; offset: number }>();
  for (let index = 0; index < entryCount; index += 1) {
    if (view.getUint32(cursor, true) !== 0x02014b50) break;
    const method = view.getUint16(cursor + 10, true);
    const compressedSize = view.getUint32(cursor + 20, true);
    const nameLength = view.getUint16(cursor + 28, true);
    const extraLength = view.getUint16(cursor + 30, true);
    const commentLength = view.getUint16(cursor + 32, true);
    const localOffset = view.getUint32(cursor + 42, true);
    const name = decoder.decode(bytes.subarray(cursor + 46, cursor + 46 + nameLength));
    entries.set(name, { method, size: compressedSize, offset: localOffset });
    cursor += 46 + nameLength + extraLength + commentLength;
  }
  const readEntry = async (name: string): Promise<string | null> => {
    const entry = entries.get(name);
    if (!entry) return null;
    if (view.getUint32(entry.offset, true) !== 0x04034b50) return null;
    const nameLength = view.getUint16(entry.offset + 26, true);
    const extraLength = view.getUint16(entry.offset + 28, true);
    const dataStart = entry.offset + 30 + nameLength + extraLength;
    const compressed = bytes.subarray(dataStart, dataStart + entry.size);
    const raw = entry.method === 0 ? compressed : await inflateRaw(compressed);
    return decoder.decode(raw);
  };
  const sharedXml = (await readEntry("xl/sharedStrings.xml")) ?? "";
  const shared: string[] = [];
  for (const match of sharedXml.matchAll(/<si>([\s\S]*?)<\/si>/g)) {
    const texts = Array.from(match[1].matchAll(/<t[^>]*>([\s\S]*?)<\/t>/g)).map((item) =>
      xmlDecode(item[1]),
    );
    shared.push(texts.join(""));
  }
  const sheetName =
    Array.from(entries.keys())
      .filter((name) => /^xl\/worksheets\/sheet\d+\.xml$/.test(name))
      .sort()[0] ?? "xl/worksheets/sheet1.xml";
  const sheetXml = (await readEntry(sheetName)) ?? "";
  const rows: string[][] = [];
  for (const rowMatch of sheetXml.matchAll(/<row[^>]*>([\s\S]*?)<\/row>/g)) {
    const cells: string[] = [];
    for (const cellMatch of rowMatch[1].matchAll(/<c\s+([^>]*)>([\s\S]*?)<\/c>/g)) {
      const attributes = cellMatch[1];
      const body = cellMatch[2];
      const ref = /r="([A-Z]+)\d+"/.exec(attributes)?.[1] ?? "";
      let column = 0;
      for (const letter of ref) column = column * 26 + (letter.charCodeAt(0) - 64);
      column = Math.max(0, column - 1);
      const type = /t="([^"]+)"/.exec(attributes)?.[1] ?? "";
      let value = "";
      if (type === "inlineStr") {
        value = Array.from(body.matchAll(/<t[^>]*>([\s\S]*?)<\/t>/g))
          .map((item) => xmlDecode(item[1]))
          .join("");
      } else {
        const raw = /<v[^>]*>([\s\S]*?)<\/v>/.exec(body)?.[1] ?? "";
        value = type === "s" ? shared[Number(raw)] ?? "" : xmlDecode(raw);
      }
      cells[column] = value;
    }
    if (cells.some((cell) => (cell ?? "").trim().length > 0)) {
      rows.push(Array.from(cells, (cell) => cell ?? ""));
    }
  }
  return rows;
}

function parseJsonImport(text: string): { mode: "list" | "map"; lines: string[] } | null {
  try {
    const parsed = JSON.parse(text);
    if (Array.isArray(parsed)) {
      if (parsed.every((item) => typeof item === "string")) {
        return { mode: "list", lines: parsed.map((item) => item.trim()).filter(Boolean) };
      }
      const pairs = parsed
        .map((item) => {
          if (!item || typeof item !== "object") return null;
          const oldName = item.old ?? item.from ?? item.old_name ?? item.source;
          const newName = item.new ?? item.to ?? item.new_name ?? item.target;
          return oldName && newName ? `${String(oldName).trim()}=>${String(newName).trim()}` : null;
        })
        .filter((item): item is string => Boolean(item));
      return pairs.length > 0 ? { mode: "map", lines: pairs } : null;
    }
    if (parsed && typeof parsed === "object") {
      const lines = Object.entries(parsed)
        .filter(([key, value]) => key.trim() && typeof value === "string" && value.trim())
        .map(([key, value]) => `${key.trim()}=>${String(value).trim()}`);
      return lines.length > 0 ? { mode: "map", lines } : null;
    }
  } catch {
    return null;
  }
  return null;
}

async function onImportFileChange(event: Event) {
  const input = event.target as HTMLInputElement;
  const file = input.files?.[0];
  if (!file) return;
  try {
    const name = file.name.toLowerCase();
    let result: { mode: "list" | "map"; lines: string[] } | null = null;
    if (name.endsWith(".xlsx")) {
      result = normalizeImportRows(await readXlsxRows(file));
    } else if (name.endsWith(".json")) {
      result = parseJsonImport(await file.text());
    } else {
      result = normalizeImportRows(parseCsvRows(await file.text()));
    }
    if (!result || result.lines.length === 0) {
      ElMessage.warning("文件里没有可用的名称或映射");
    } else {
      rename.importMode = result.mode;
      rename.importNames = result.lines.join("\n");
      ElMessage.success(
        result.mode === "map"
          ? `已导入 ${result.lines.length} 条名称映射`
          : `已导入 ${result.lines.length} 个名称`,
      );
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

/* --------------------------- live preview --------------------------- */

interface PreviewRow {
  source: string;
  old: string;
  new: string;
  status: string;
  reason: string;
}

const EMPTY_SUMMARY = { ready: 0, conflict: 0, error: 0, unchanged: 0, skipped: 0 };

const preview = reactive({
  loading: false,
  error: "",
  rules: [] as ApiRule[],
  ruleSource: "",
  rows: [] as PreviewRow[],
  overrides: {} as Record<string, string>,
  editable: false,
  summary: { ...EMPTY_SUMMARY },
  busy: false,
});

const applying = ref(false);
let livePreviewTimer: number | undefined;
let livePreviewSequence = 0;

const previewRowsBySource = computed(() => {
  const map = new Map<string, PreviewRow>();
  for (const row of preview.rows) map.set(row.source, row);
  return map;
});
const blockerCount = computed(() => preview.summary.conflict + preview.summary.error);
const hasRules = computed(() => (isRename.value ? currentRules.value.length > 0 : true));

function previewRowFor(path: string): PreviewRow | null {
  return previewRowsBySource.value.get(path) ?? null;
}

function inlineRow(item: BatchItem): PreviewRow | null {
  return previewRowFor(item.path);
}

function isPreviewEditable(item: BatchItem): boolean {
  const row = previewRowFor(item.path);
  return isRename.value && !!row && row.status !== "skipped";
}

function runPrimary() {
  if (isRename.value) void executeRename();
  else if (isTime.value) void executeTime();
  else if (isExtract.value) void startExtract();
  else void executeMkdir();
}

function previewRowClass(path: string): string {
  const row = previewRowFor(path);
  return row ? `preview-row-${row.status}` : "";
}

function inlineStatusClass(path: string): string {
  const row = previewRowFor(path);
  if (!row) return "is-info";
  switch (row.status) {
    case "ready":
      return "is-success";
    case "conflict":
      return "is-warning";
    case "error":
      return "is-danger";
    default:
      return "is-info";
  }
}

function inlineStatusLabel(path: string): string {
  const row = previewRowFor(path);
  if (!row) {
    if (isExtract.value) return "待提取";
    return hasRules.value ? "计算中" : "待处理";
  }
  return planStatusLabel(row.status as Parameters<typeof planStatusLabel>[0]);
}

function inlineReason(path: string): string {
  const row = previewRowFor(path);
  if (row) return row.reason || (isTime.value ? row.old : "—");
  if (isExtract.value) return "将写入导出文件";
  return "—";
}

function inlineNewValue(item: BatchItem): string {
  const row = previewRowFor(item.path);
  if (row) return row.new;
  if (isExtract.value) return "导出";
  return "—";
}

function renameConflict() {
  return rename.conflictPolicy === "fail" ? undefined : { policy: rename.conflictPolicy };
}

function scheduleLivePreview() {
  window.clearTimeout(livePreviewTimer);
  livePreviewTimer = window.setTimeout(() => {
    void runLivePreview();
  }, 240);
}

function onInlineNameChange(item: BatchItem, value: string) {
  const next = String(value ?? "").trim();
  if (!next) return;
  preview.overrides = { ...preview.overrides, [item.path]: next };
  void runLivePreview();
}

function scrollToPreview() {
  document.querySelector(".live-table")?.scrollIntoView({ behavior: "smooth", block: "start" });
}

async function runLivePreview() {
  window.clearTimeout(livePreviewTimer);
  const sequence = ++livePreviewSequence;
  // Preview always follows the effective (sorted + sampled) list and order.
  const sourceItems = effectiveItems.value;
  const paths = sourceItems.map((item) => item.path);
  if (paths.length === 0) {
    preview.loading = false;
    preview.error = "";
    preview.rows = [];
    preview.summary = { ...EMPTY_SUMMARY };
    preview.rules = [];
    preview.ruleSource = "";
    return;
  }
  if (isExtract.value) {
    preview.loading = false;
    preview.error = "";
    preview.rules = [];
    preview.ruleSource = "";
    preview.editable = false;
    preview.rows = sourceItems.map((item) => ({
      source: item.path,
      old: item.name,
      new: "导出",
      status: "ready",
      reason: `将写入 ${extractFormatLabel.value} 导出文件`,
    }));
    preview.summary = { ready: sourceItems.length, conflict: 0, error: 0, unchanged: 0, skipped: 0 };
    return;
  }
  preview.loading = true;
  preview.error = "";
  try {
    if (isRename.value) {
      const rules = currentRules.value;
      if (rules.length === 0) {
        if (sequence === livePreviewSequence) {
          preview.rows = [];
          preview.summary = { ...EMPTY_SUMMARY };
          preview.rules = [];
          preview.ruleSource = currentRuleSource.value;
          preview.editable = true;
        }
        return;
      }
      const outputProblem = validateRenameOutput();
      if (outputProblem) {
        if (sequence === livePreviewSequence) {
          preview.error = outputProblem;
          preview.rows = [];
          preview.summary = { ...EMPTY_SUMMARY };
        }
        return;
      }
      const plan = await previewChanges(
        paths,
        rules,
        renameFilters(),
        itemKind.value,
        renameOutput(),
        renameConflict(),
        preview.overrides,
      );
      if (sequence !== livePreviewSequence) return;
      preview.rules = rules;
      preview.ruleSource = currentRuleSource.value;
      preview.editable = true;
      preview.rows = plan.items.map((item) => ({
        source: item.source,
        old: item.old_name,
        new: item.new_name || item.old_name,
        status: item.status,
        reason: item.code ? describeCode(item.code, item.message) : "",
      }));
      preview.summary = { ...plan.summary };
    } else if (isTime.value) {
      const attributeChanged =
        timeForm.readonly !== "unchanged" || timeForm.hidden !== "unchanged";
      const anyTime = timeForm.setCreated || timeForm.setAccessed || timeForm.setModified;
      if (!anyTime && !attributeChanged) {
        if (sequence === livePreviewSequence) {
          preview.rows = [];
          preview.summary = { ...EMPTY_SUMMARY };
          preview.rules = [];
          preview.ruleSource = "";
          preview.editable = false;
        }
        return;
      }
      const data = (await timeAttributes({ paths, preview: true })) as {
        items: TimeAttributeItem[];
        count: number;
      };
      if (sequence !== livePreviewSequence) return;
      preview.rules = [];
      preview.ruleSource = "";
      preview.editable = false;
      preview.rows = data.items.map((item) => {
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
        if (timeForm.setAccessed) {
          oldParts.push(`访问 ${item.accessed || "—"}`);
          newParts.push(`访问 ${timeForm.accessed.replace("T", " ")}`);
        }
        if (timeForm.readonly !== "unchanged") {
          oldParts.push(`只读 ${item.readonly ? "是" : "否"}`);
          newParts.push(`只读 ${timeForm.readonly === "on" ? "是" : "否"}`);
        }
        if (timeForm.hidden !== "unchanged") {
          oldParts.push(`隐藏 ${item.hidden ? "是" : "否"}`);
          newParts.push(`隐藏 ${timeForm.hidden === "on" ? "是" : "否"}`);
        }
        return {
          source: item.path,
          old: item.exists ? oldParts.join(" / ") : "路径不存在",
          new: item.exists ? newParts.join(" / ") : "—",
          status: item.exists ? "ready" : "error",
          reason: "",
        };
      });
      const errorCount = preview.rows.filter((row) => row.status === "error").length;
      preview.summary = {
        ready: preview.rows.length - errorCount,
        conflict: 0,
        error: errorCount,
        unchanged: 0,
        skipped: 0,
      };
    }
  } catch (error) {
    if (sequence === livePreviewSequence) {
      preview.error = errorText(error);
      preview.rows = [];
      preview.summary = { ...EMPTY_SUMMARY };
    }
  } finally {
    if (sequence === livePreviewSequence) {
      preview.loading = false;
    }
  }
}

/* ----------------------------- rename flow -------------------------- */

function renameFilters() {
  const split = (value: string) =>
    value
      .split(/[;,\r\n]+/)
      .map((item) => item.trim())
      .filter(Boolean);
  const include = split(rename.includeFilter);
  const exclude = split(rename.excludeFilter);
  const includeRegex = rename.filterIncludeRegex
    .split(/\r?\n/)
    .map((item) => item.trim())
    .filter(Boolean);
  const excludeRegex = rename.filterExcludeRegex
    .split(/\r?\n/)
    .map((item) => item.trim())
    .filter(Boolean);
  const extensions = split(rename.filterExtensions).map((item) => item.replace(/^\./, ""));
  const minSizeMb = Number(rename.filterMinSizeMb);
  const maxSizeMb = Number(rename.filterMaxSizeMb);
  const toUnix = (value: string, endOfDay: boolean) => {
    if (!value) return 0;
    const timestamp = new Date(`${value}T${endOfDay ? "23:59:59" : "00:00:00"}`).getTime();
    return Number.isFinite(timestamp) ? Math.floor(timestamp / 1000) : 0;
  };
  const filters: Filters = {};
  if (include.length > 0) filters.include = include;
  if (exclude.length > 0) filters.exclude = exclude;
  if (includeRegex.length > 0) filters.include_regex = includeRegex;
  if (excludeRegex.length > 0) filters.exclude_regex = excludeRegex;
  if (extensions.length > 0) filters.extensions = extensions;
  if (Number.isFinite(minSizeMb) && minSizeMb > 0) {
    filters.min_size = Math.round(minSizeMb * 1024 * 1024);
  }
  if (Number.isFinite(maxSizeMb) && maxSizeMb > 0) {
    filters.max_size = Math.round(maxSizeMb * 1024 * 1024);
  }
  const modifiedAfter = toUnix(rename.filterModifiedAfter, false);
  const modifiedBefore = toUnix(rename.filterModifiedBefore, true);
  if (modifiedAfter > 0) filters.modified_after = modifiedAfter;
  if (modifiedBefore > 0) filters.modified_before = modifiedBefore;
  if (rename.filterReadonly) filters.readonly = true;
  if (rename.filterHidden) filters.hidden = true;
  return Object.keys(filters).length > 0 ? filters : undefined;
}

async function executeRename() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要改名的${itemNoun.value}`);
    return;
  }
  if (sampleInvalid.value) {
    ElMessage.warning(sampleInvalidNotice.value);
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
  if (rename.tab === "clean" && rename.cleanMode === "split_template") {
    if (!rename.splitDelimiter) {
      ElMessage.warning("请输入分隔符");
      return;
    }
    if (!rename.splitTemplate.trim()) {
      ElMessage.warning("请输入重组模板，例如 {1}-{0}");
      return;
    }
  }
  if (rename.numbering.enabled && rename.numbering.seed.trim().length > 64) {
    ElMessage.warning("随机种子不能超过 64 个字符");
    return;
  }
  const rules = currentRules.value;
  if (rules.length === 0) {
    ElMessage.warning("当前没有启用的规则，请先设置改名方式或启用规则");
    return;
  }
  const outputProblem = validateRenameOutput();
  if (outputProblem) {
    ElMessage.warning(outputProblem);
    return;
  }
  if (preview.loading || preview.rows.length === 0) {
    await runLivePreview();
  }
  if (preview.error) {
    ElMessage.warning(preview.error);
    return;
  }
  if (preview.summary.conflict > 0 || preview.summary.error > 0) {
    ElMessage.warning(`存在 ${blockerCount.value} 项冲突或错误，请先调整右侧设置或处理列表中的问题项`);
    return;
  }
  if (preview.summary.ready === 0) {
    ElMessage.info("当前列表没有可执行的改名项");
    return;
  }
  const actionLabel =
    rename.saveMode === "move" ? "改名并移动" : rename.saveMode === "copy" ? "改名并另存" : "改名";
  const sampleSuffix = sampleReduced.value
    ? `（${sampleNotice.value}）`
    : "";
  try {
    await ElMessageBox.confirm(
      `将执行 ${preview.summary.ready} 项${actionLabel}${sampleSuffix}${rename.saveMode === "inplace" ? "" : `，目标目录：${rename.saveDir.trim()}`}。执行后可撤销，是否继续？`,
      "确认执行改名",
      {
        confirmButtonText: "执行改名",
        cancelButtonText: "再检查一下",
        type: "warning",
        distinguishCancelAndClose: true,
      },
    );
  } catch {
    return;
  }
  const paths = effectiveItems.value.map((item) => item.path);
  applying.value = true;
  try {
    const job = await applyChanges(
      paths,
      rules,
      renameFilters(),
      itemKind.value,
      renameOutput(),
      renameConflict(),
      { ...preview.overrides },
    );
    lastJob.value = job;
    if (job.state === "succeeded") {
      resultText.value = `已完成 ${job.summary.done ?? 0} 项${actionLabel}${job.summary.unchanged ? `，${job.summary.unchanged} 项未变化` : ""}`;
      ElMessage.success(resultText.value);
      items.value = [];
      resetListOrder();
      preview.overrides = {};
    } else if (job.state === "partial") {
      resultText.value = `部分完成：成功 ${job.summary.done ?? 0} 项，失败 ${job.summary.failed ?? 0} 项`;
      ElMessage.warning(resultText.value);
    } else {
      resultText.value = `改名失败：${job.summary.failed ?? 0} 项`;
      ElMessage.error(resultText.value);
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    applying.value = false;
  }
}

/* ------------------------------ time flow --------------------------- */

function localDateTimeInput(date: Date): string {
  const pad = (value: number) => String(value).padStart(2, "0");
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())}T${pad(date.getHours())}:${pad(date.getMinutes())}`;
}

const timeForm = reactive({
  setCreated: false,
  setAccessed: false,
  setModified: true,
  created: localDateTimeInput(new Date()),
  accessed: localDateTimeInput(new Date()),
  modified: localDateTimeInput(new Date()),
  readonly: "unchanged" as "unchanged" | "on" | "off",
  hidden: "unchanged" as "unchanged" | "on" | "off",
});

async function executeTime() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要修改时间属性的${itemNoun.value}`);
    return;
  }
  if (sampleInvalid.value) {
    ElMessage.warning(sampleInvalidNotice.value);
    return;
  }
  const attributeChanged =
    timeForm.readonly !== "unchanged" || timeForm.hidden !== "unchanged";
  if (
    !timeForm.setCreated &&
    !timeForm.setAccessed &&
    !timeForm.setModified &&
    !attributeChanged
  ) {
    ElMessage.warning("请至少勾选一个要修改的时间或文件属性");
    return;
  }
  if (preview.loading || preview.rows.length === 0) {
    await runLivePreview();
  }
  if (preview.summary.error > 0) {
    ElMessage.warning(`有 ${preview.summary.error} 项路径不存在或无法读取，无法修改`);
    return;
  }
  if (preview.summary.ready === 0) {
    ElMessage.info("当前列表没有可修改的项目");
    return;
  }
  try {
    const sampleSuffix = sampleReduced.value ? `（${sampleNotice.value}）` : "";
    await ElMessageBox.confirm(
      `将修改 ${preview.summary.ready} 项${itemNoun.value}的时间或文件属性${sampleSuffix}；修改后不可撤销，是否继续？`,
      "确认修改属性",
      { confirmButtonText: "应用修改", cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  const paths = effectiveItems.value.map((item) => item.path);
  applying.value = true;
  try {
    const requestBody: {
      paths: string[];
      set_created?: boolean;
      set_accessed?: boolean;
      set_modified?: boolean;
      created?: string;
      accessed?: string;
      modified?: string;
      readonly?: "unchanged" | "on" | "off";
      hidden?: "unchanged" | "on" | "off";
    } = { paths };
    if (timeForm.setCreated) {
      requestBody.set_created = true;
      requestBody.created = timeForm.created;
    }
    if (timeForm.setModified) {
      requestBody.set_modified = true;
      requestBody.modified = timeForm.modified;
    }
    if (timeForm.setAccessed) {
      requestBody.set_accessed = true;
      requestBody.accessed = timeForm.accessed;
    }
    requestBody.readonly = timeForm.readonly;
    requestBody.hidden = timeForm.hidden;
    const applied = (await timeAttributes(requestBody)) as {
      updated: number;
      failed: { path: string; message: string }[];
    };
    resultText.value = `已更新 ${applied.updated} 项时间/文件属性${applied.failed.length ? `，${applied.failed.length} 项失败` : ""}`;
    if (applied.failed.length > 0) ElMessage.warning(resultText.value);
    else ElMessage.success(resultText.value);
    await runLivePreview();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    applying.value = false;
  }
}

/* ----------------------------- extract flow ------------------------- */

const EXTRACT_FORMATS = [
  {
    value: "csv",
    label: "CSV（Excel 可直接打开）",
    hint: "导出为 UTF-8 CSV（含 BOM），可直接用 Excel/WPS 打开。",
  },
  {
    value: "txt",
    label: "TXT（制表符分隔，UTF-8）",
    hint: "导出为 UTF-8 TXT（含 BOM，制表符分隔），可用 Excel/WPS 导入或用文本编辑器打开。",
  },
  {
    value: "xlsx",
    label: "XLSX（Excel/WPS 工作簿）",
    hint: "导出为 XLSX 工作簿（首个工作表，所有列以文本写入），可直接用 Excel/WPS 打开。",
  },
] as const;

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

const extractFormatLabel = computed(() => {
  const format = (extract.format || "csv").toLowerCase();
  return format === "txt" ? "TXT" : format === "xlsx" ? "XLSX" : "CSV";
});

const extractHint = computed(
  () =>
    EXTRACT_FORMATS.find((item) => item.value === extract.format)?.hint ??
    EXTRACT_FORMATS[0].hint,
);

function extractFormatFromFile(file: string): string {
  const dot = file.lastIndexOf(".");
  const extension = dot >= 0 ? file.slice(dot + 1).toLowerCase() : "";
  if (extension === "txt") return "TXT";
  if (extension === "xlsx") return "XLSX";
  if (extension === "csv") return "CSV";
  return extractFormatLabel.value;
}

// The banner always describes the file that was actually written, derived
// from its extension rather than the currently selected dropdown value.
const extractResultFormat = computed(() =>
  extractResult.value ? extractFormatFromFile(extractResult.value.file) : extractFormatLabel.value,
);

async function startExtract() {
  if (items.value.length === 0) {
    ElMessage.warning(`请先添加要提取的${itemNoun.value}`);
    return;
  }
  if (!extract.outputDir.trim()) {
    ElMessage.warning("请填写输出目录");
    return;
  }
  if (sampleInvalid.value) {
    ElMessage.warning(sampleInvalidNotice.value);
    return;
  }
  extracting.value = true;
  try {
    const format = (extract.format || "csv").toLowerCase();
    const result = await extractNames({
      paths: effectiveItems.value.map((item) => item.path),
      include_extension: extract.includeExtension && !isFolderMode.value,
      include_path: extract.includePath,
      include_created: extract.includeCreated,
      include_modified: extract.includeModified,
      kind: isFolderMode.value ? "folder" : "file",
      output_dir: extract.outputDir.trim(),
      file_name: extract.fileName.trim() || (isFolderMode.value ? "文件夹名称提取" : "文件名提取"),
      format,
    });
    extractResult.value = result;
    const sampleSuffix = sampleReduced.value ? ` · ${sampleNotice.value}` : "";
    resultText.value = `已导出 ${result.count} 条记录（${extractFormatFromFile(result.file)}）${sampleSuffix}`;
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
  kind: "folder" as "folder" | "file",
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
    kind: mkdir.kind,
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

async function executeMkdir() {
  if (!mkdir.parent.trim()) {
    ElMessage.warning("请选择创建目录");
    return;
  }
  await refreshMkdirPreview();
  if (mkdirPreview.value.length === 0) {
    ElMessage.warning("请检查创建名称、数量与编号设置");
    return;
  }
  const itemLabel = mkdir.kind === "file" ? "空文件" : "文件夹";
  const readyCount = mkdirPreview.value.filter((entry) => !entry.exists).length;
  if (readyCount === 0) {
    ElMessage.info(`目标目录中已存在全部同名${itemLabel}，无需创建`);
    return;
  }
  try {
    await ElMessageBox.confirm(
      `将在 ${mkdir.parent.trim()} 创建 ${readyCount} 个${itemLabel}；已存在的同名项会被跳过。是否继续？`,
      `确认新建${itemLabel}`,
      { confirmButtonText: `创建${itemLabel}`, cancelButtonText: "取消", type: "warning" },
    );
  } catch {
    return;
  }
  applying.value = true;
  try {
    const result = await makeFolders(mkdirRequest(false));
    resultText.value = `已创建 ${result.created?.length ?? 0} 个${itemLabel}${result.existing?.length ? `，${result.existing.length} 个已存在` : ""}`;
    ElMessage.success(resultText.value);
    await refreshMkdirPreview();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    applying.value = false;
  }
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
const ruleOrder = ref<string[]>([]);
const ruleDisabled = ref<string[]>([]);

const orderedManualEntries = computed(() => {
  const entries = buildRenameRuleEntries();
  const keys = entries.map((entry) => entry.key);
  const orderedKeys = [
    ...ruleOrder.value.filter((key) => keys.includes(key)),
    ...keys.filter((key) => !ruleOrder.value.includes(key)),
  ];
  return orderedKeys
    .map((key) => entries.find((entry) => entry.key === key))
    .filter((entry): entry is { key: string; rule: ApiRule } => Boolean(entry));
});

const currentRuleItems = computed<
  Array<{ key: string; rule: ApiRule; disabled: boolean; editable: boolean }>
>(() => {
  if (presetName.value && presetRules.value && presetRules.value.length > 0) {
    return presetRules.value.map((rule, index) => ({
      key: `preset:${index}`,
      rule,
      disabled: false,
      editable: false,
    }));
  }
  return orderedManualEntries.value.map((entry) => ({
    key: entry.key,
    rule: entry.rule,
    disabled: ruleDisabled.value.includes(entry.key),
    editable: true,
  }));
});

const currentRules = computed<ApiRule[]>(() =>
  currentRuleItems.value.filter((item) => !item.disabled).map((item) => item.rule),
);

const currentRuleSource = computed(() => {
  if (presetName.value && presetRules.value && presetRules.value.length > 0) {
    return `模板「${presetName.value}」`;
  }
  return currentRuleItems.value.length > 0 ? "手动设置" : "未设置";
});

function moveRuleKey(key: string, delta: number) {
  const keys = orderedManualEntries.value.map((entry) => entry.key);
  const index = keys.indexOf(key);
  const target = index + delta;
  if (index < 0 || target < 0 || target >= keys.length) return;
  const [moved] = keys.splice(index, 1);
  keys.splice(target, 0, moved);
  ruleOrder.value = keys;
}

function toggleRuleDisabled(key: string) {
  if (ruleDisabled.value.includes(key)) {
    ruleDisabled.value = ruleDisabled.value.filter((item) => item !== key);
  } else {
    ruleDisabled.value = [...ruleDisabled.value, key];
  }
}

function applyPreset(preset: RulePreset) {
  presetRules.value = preset.rules as PresetRule[];
  presetName.value = preset.name;
  ruleOrder.value = [];
  ruleDisabled.value = [];
  rename.tab = "templates";
  if (items.value.length === 0) {
    ElMessage.success(`已套用模板：${preset.name}，请先添加文件`);
    return;
  }
  ElMessage.success(`已套用模板：${preset.name}`);
  void runLivePreview();
}

async function applySelectionFromHub() {
  try {
    const pending = await getSelection();
    await clearPendingSelection();
    if (pending.paths && pending.paths.length > 0) {
      // A new Explorer handoff replaces the current list so a second
      // right-click action does not silently merge with old items.
      items.value = [];
      resetListOrder();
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
      const all: BatchItem[] = page.entries.map((entry) => batchItemFromEntry(entry));
      addBatchItems(all);
    } else if (isFolderMode.value) {
      const folders: BatchItem[] = page.entries
        .filter((entry) => entry.is_directory)
        .map((entry) => batchItemFromEntry(entry, true));
      addBatchItems(folders);
    } else {
      const files: BatchItem[] = page.entries
        .filter((entry) => !entry.is_directory)
        .map((entry) => batchItemFromEntry(entry, false));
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
  void runLivePreview();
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
    mkdir.kind,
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
    rename.tab,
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
    rename.importMode,
    rename.caseMode,
    rename.chineseMode,
    rename.pinyinMode,
    rename.numbering.enabled,
    rename.numbering.onlyNumber,
    rename.numbering.position,
    rename.numbering.mode,
    rename.numbering.start,
    rename.numbering.step,
    rename.numbering.padding,
    rename.numbering.separator,
    rename.numbering.format,
    rename.numbering.seed,
    rename.numbering.counterScope,
    rename.extension.enabled,
    rename.extension.mode,
    rename.extension.text,
    rename.includeFilter,
    rename.excludeFilter,
    rename.filterIncludeRegex,
    rename.filterExcludeRegex,
    rename.filterExtensions,
    rename.filterMinSizeMb,
    rename.filterMaxSizeMb,
    rename.filterModifiedAfter,
    rename.filterModifiedBefore,
    rename.filterReadonly,
    rename.filterHidden,
    rename.saveMode,
    rename.saveDir,
    rename.verifyHash,
    rename.conflictPolicy,
    rename.cleanMode,
    rename.cleanPattern,
    rename.cleanReplacement,
    rename.splitDelimiter,
    rename.splitTemplate,
    rename.splitTrim,
    rename.cleanTrimMode,
  ],
  () => {
    // Switching tabs is a settings change too: a template only stays active
    // while its own "模板" tab is shown, so moving to another tab falls back
    // to manual rules; switching to "模板" (e.g. while applying one) keeps it.
    if (presetRules.value && rename.tab !== "templates") {
      presetRules.value = null;
      presetName.value = "";
    }
    preview.overrides = {};
    scheduleLivePreview();
  },
);

watch(
  [presetRules, presetName, ruleOrder, ruleDisabled],
  () => {
    preview.overrides = {};
    scheduleLivePreview();
  },
  { deep: true },
);

watch(
  items,
  () => {
    if (items.value.length === 0) {
      resetListOrder();
    }
    preview.overrides = {};
    scheduleLivePreview();
  },
  { deep: true },
);

// Sorting and sampling redefine the effective list, so recompute immediately
// and drop any stale preview rows. Per-item overrides are keyed by source
// path and intentionally survive re-ordering/sampling.
watch([sortMode, sampleLimit], () => {
  window.clearTimeout(livePreviewTimer);
  preview.rows = [];
  preview.summary = { ...EMPTY_SUMMARY };
  if (isMkdir.value) return;
  void runLivePreview();
});

watch(
  () => extract.format,
  () => {
    extractResult.value = null;
    if (isExtract.value && resultText.value.startsWith("已导出")) {
      resultText.value = "";
    }
    if (isExtract.value && items.value.length > 0) {
      void runLivePreview();
    }
  },
);

watch(
  timeForm,
  () => {
    scheduleLivePreview();
  },
  { deep: true },
);

watch(
  () => route.name,
  () => {
    if (isMkdir.value) void refreshMkdirPreview();
  },
);

onBeforeUnmount(() => {
  window.clearTimeout(mkdirTimer);
  window.clearTimeout(livePreviewTimer);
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
            <span v-else-if="!isMkdir && items.length > 0" class="center-sub">共 {{ items.length }} 项 · 调整右侧设置即实时预览，确认后执行</span>
          </div>
          <div class="center-actions">
            <template v-if="!isMkdir">
              <label class="subfolder-toggle" title="添加文件夹时同时包含子文件夹">
                <el-checkbox v-model="includeSubfolders" size="small" />
                <span>包含子文件夹</span>
              </label>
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
              :loading="extracting || mkdirLoading || applying"
              @click="runPrimary"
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
          <span class="extract-format-tag">{{ extractResultFormat }}</span>
          <span class="extract-file" :title="extractResult.file">已导出 {{ extractResult.count }} 条 → {{ extractResult.file }}</span>
          <el-button size="small" :icon="CopyDocument" @click="copyText(extractResult.file, '文件路径')">复制路径</el-button>
          <el-button size="small" @click="openOutputFolder">打开目录</el-button>
        </div>

        <!-- sort & sampling toolbar: drives list, live preview, execute and export -->
        <div v-if="!isMkdir && items.length > 0" class="list-toolbar">
          <div class="list-toolbar-main">
            <label class="toolbar-label" for="sortMode">排序</label>
            <select id="sortMode" v-model="sortMode" class="toolbar-select" aria-label="列表排序方式">
              <option v-for="option in SORT_MODES" :key="option.value" :value="option.value">{{ option.label }}</option>
            </select>
            <label class="toolbar-label" for="sampleCount">抽样</label>
            <input
              id="sampleCount"
              v-model="sampleInput"
              type="text"
              class="toolbar-input"
              inputmode="numeric"
              placeholder="全部"
              aria-label="抽样数量（仅前 N 项，留空或输入“全部”处理全部）"
              title="仅处理前 N 项；留空或输入“全部”处理全部"
            />
            <span class="toolbar-hint">仅前 N 项；留空或填“全部”处理全部</span>
          </div>
          <div class="list-toolbar-status">
            <span v-if="sampleNotice" class="sample-notice">{{ sampleNotice }}</span>
            <span v-else-if="sampleInvalidNotice" class="sample-notice is-warning">{{ sampleInvalidNotice }}</span>
          </div>
        </div>

        <!-- live preview summary (rename / time / extract) -->
        <div v-if="!isMkdir && items.length > 0" class="live-bar" :class="{ 'is-loading': preview.loading }">
          <div class="preview-summary">
            <span class="summary-pill is-ready">{{ preview.summary.ready }} {{ isTime ? "可修改" : isExtract ? "待提取" : "可执行" }}</span>
            <span v-if="preview.summary.unchanged" class="summary-pill is-muted">{{ preview.summary.unchanged }} 未变化</span>
            <span v-if="preview.summary.conflict" class="summary-pill is-conflict">{{ preview.summary.conflict }} 冲突</span>
            <span v-if="preview.summary.error" class="summary-pill is-error">{{ preview.summary.error }} 错误</span>
            <span v-if="preview.summary.skipped" class="summary-pill is-muted">{{ preview.summary.skipped }} 已过滤</span>
            <span v-if="preview.loading" class="live-loading"><el-icon class="is-loading"><Loading /></el-icon>正在计算预览…</span>
          </div>
          <div v-if="preview.error" class="live-error">
            <el-icon><Warning /></el-icon>
            <span>{{ preview.error }}</span>
          </div>
          <div v-if="isRename && preview.rules.length > 0" class="preview-rules">
            <span class="preview-rules-label">执行规则</span>
            <span v-for="(rule, index) in preview.rules" :key="index" class="rule-chip">
              <span class="rule-chip-index">{{ index + 1 }}</span>
              <RuleSummary :rule="rule" />
            </span>
            <span class="preview-rules-source">来源：{{ preview.ruleSource }}</span>
          </div>
          <div v-else-if="isRename && !preview.loading && preview.rules.length === 0" class="live-hint">
            在右侧选择模板或设置改名规则，列表会实时显示新名称；可直接在“新名称”列修改单项。
          </div>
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
              <span class="col-index">#</span>
              <span class="col-name">文件夹名称</span>
              <span class="col-path">位置</span>
              <span class="col-status">状态</span>
            </div>
            <div v-for="(entry, index) in mkdirPreview" :key="entry.name" class="batch-row">
              <span class="col-index">{{ index + 1 }}</span>
              <span class="col-name"><el-icon class="row-icon"><Folder /></el-icon>{{ entry.name }}</span>
              <span class="col-path" :title="mkdir.parent">{{ mkdir.parent }}</span>
              <span class="col-status">
                <span class="status-tag" :class="entry.exists ? 'is-info' : 'is-success'">{{ entry.exists ? "已存在" : "待创建" }}</span>
              </span>
            </div>
          </div>
        </template>

        <!-- live batch list with inline new names -->
        <template v-else>
          <div v-if="items.length === 0" class="empty-zone" :class="{ 'is-dragging': dragging }" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <span class="empty-art"><el-icon><component :is="isFolderMode ? FolderOpened : isMixed ? FolderChecked : Document" /></el-icon></span>
            <strong>点击添加 / 拖拽{{ itemNoun }}到此区域</strong>
            <p>
              {{ isFolderMode ? "选择要批量处理的文件夹；" : isMixed ? "可同时选择文件和文件夹，按同一套规则一起改名；" : "选择要批量处理的文件；" }}
              {{ isExtract ? `提取结果将导出为 ${extractFormatLabel} 文件。` : isTime ? "添加后会在列表中实时显示新的时间与属性。" : isMixed ? "文件和文件夹可改成同一名称（如文件 报告.pdf 与文件夹 报告）。" : "支持插入、替换、删除、编号与导入名称表；列表实时预览新名称。" }}
            </p>
            <div class="empty-actions">
              <el-button v-if="!isFolderMode" type="primary" plain :icon="Plus" @click="openBrowser('file')">添加文件</el-button>
              <el-button type="primary" plain :icon="FolderAdd" @click="openBrowser(isFolderMode || isMixed ? 'folder' : 'folder-files')">
                {{ isFolderMode || isMixed ? "添加文件夹" : "添加文件夹中的文件" }}
              </el-button>
            </div>
          </div>
          <div v-else class="batch-table live-table" :class="{ 'is-dragging': dragging }" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <div class="batch-row is-head live-row">
              <span class="col-index">#</span>
              <span class="col-old">原名称</span>
              <span v-if="isTime" class="col-current">当前时间 / 属性</span>
              <span v-if="isTime" class="col-new">新时间 / 属性</span>
              <span v-else-if="isExtract" class="col-new">提取内容</span>
              <span v-else class="col-new">新名称</span>
              <span class="col-status">状态</span>
              <span class="col-action">操作</span>
            </div>
            <div
              v-for="(item, index) in effectiveItems"
              :key="item.path"
              class="batch-row live-row preview-row"
              :class="previewRowClass(item.path)"
            >
              <span class="col-index">{{ index + 1 }}</span>
              <span class="col-old" :title="item.path">
                <el-icon class="row-icon"><component :is="item.is_directory ? Folder : Document" /></el-icon>
                <span class="old-copy">
                  <span class="name-text" :title="item.name">{{ item.name }}</span>
                  <span class="name-sub" :title="item.path">{{ item.path }}</span>
                  <span v-if="itemMeta(item)" class="name-meta" :title="itemMeta(item)">{{ itemMeta(item) }}</span>
                </span>
              </span>
              <span v-if="isTime" class="col-current" :title="previewRowFor(item.path)?.old || ''">{{ previewRowFor(item.path)?.old || "—" }}</span>
              <span class="col-new" :title="inlineNewValue(item)">
                <el-input
                  v-if="isPreviewEditable(item)"
                  v-model="inlineRow(item)!.new"
                  size="small"
                  class="preview-name-input"
                  @change="onInlineNameChange(item, inlineRow(item)!.new)"
                />
                <span v-else class="new-text" :class="{ 'is-muted': previewRowFor(item.path)?.status === 'skipped' }">{{ inlineNewValue(item) }}</span>
              </span>
              <span class="col-status">
                <span class="status-tag" :class="inlineStatusClass(item.path)">{{ inlineStatusLabel(item.path) }}</span>
                <span v-if="previewRowFor(item.path)?.reason" class="status-reason" :title="previewRowFor(item.path)?.reason">{{ previewRowFor(item.path)?.reason }}</span>
                <span v-else-if="preview.loading" class="status-reason">计算中…</span>
              </span>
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
            <div v-if="currentRuleItems.length > 0" class="current-rules-list">
              <span
                v-for="(item, index) in currentRuleItems"
                :key="item.key"
                class="rule-chip"
                :class="{ 'is-disabled': item.disabled }"
              >
                <el-checkbox
                  v-if="item.editable"
                  :model-value="!item.disabled"
                  size="small"
                  :aria-label="item.disabled ? '启用规则' : '停用规则'"
                  @change="toggleRuleDisabled(item.key)"
                />
                <span class="rule-chip-index">{{ index + 1 }}</span>
                <RuleSummary :rule="item.rule" />
                <span v-if="item.disabled" class="rule-disabled-tag">已停用</span>
                <span v-if="item.editable" class="rule-order-actions">
                  <button
                    type="button"
                    class="rule-order-button"
                    :disabled="index === 0"
                    aria-label="上移规则"
                    title="上移规则"
                    @click="moveRuleKey(item.key, -1)"
                  >
                    ↑
                  </button>
                  <button
                    type="button"
                    class="rule-order-button"
                    :disabled="index === currentRuleItems.length - 1"
                    aria-label="下移规则"
                    title="下移规则"
                    @click="moveRuleKey(item.key, 1)"
                  >
                    ↓
                  </button>
                </span>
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
                  <el-button type="primary" plain size="small" :loading="preview.loading" @click="runLivePreview">刷新预览</el-button>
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
              <p class="p-hint">
                支持变量：{name} 原名、{ext} 扩展名、{parent} 父文件夹名、{ancestor} 上上级文件夹名、{depth} 目录深度、{relpath} 相对目录路径、{index} 序号、{counter} 计数器、{counter:parent} 按目录重置的计数器、{uuid} 随机 UUID、{date} 日期、{size} 大小、{pinyin} 拼音、{meta:title} 标题、{meta:author} 作者、{meta:created} 创建日期。
              </p>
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
                  <el-option label="按分隔符拆分并重组（高级）" value="split_template" />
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
              <template v-else-if="rename.cleanMode === 'split_template'">
                <div class="p-field">
                  <label class="p-label" for="splitDelimiter">分隔符</label>
                  <el-input id="splitDelimiter" v-model="rename.splitDelimiter" maxlength="16" placeholder="例如 - 或 _ 或 、" clearable />
                  <p class="p-hint">按字面分隔符拆分文件名主体；连续分隔符会保留空字段，例如 a--b 拆成 {0}=a、{1}=空、{2}=b。</p>
                </div>
                <div class="p-field">
                  <label class="p-label" for="splitTemplate">重组模板</label>
                  <el-input id="splitTemplate" v-model="rename.splitTemplate" class="mono-input" placeholder="例如 {1}-{0}" clearable />
                  <p class="p-hint">用 {0}、{1}、{2}… 引用拆分后的字段，支持任意多段。例如 项目-报告-2026 → {1}-{0} 得到 报告-项目-2026。</p>
                </div>
                <label class="p-check">
                  <el-checkbox v-model="rename.splitTrim" />
                  <span>去除每个字段首尾空格</span>
                </label>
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
              <div class="p-field">
                <label class="p-label" for="importMode">导入方式</label>
                <el-select id="importMode" v-model="rename.importMode">
                  <el-option label="按顺序对应（每行一个新名称）" value="list" />
                  <el-option label="按旧名映射（每行 旧名=>新名）" value="map" />
                </el-select>
              </div>
              <label class="p-label" for="importNames">导入内容</label>
              <el-input
                id="importNames"
                v-model="rename.importNames"
                type="textarea"
                :rows="7"
                resize="none"
                :placeholder="rename.importMode === 'map' ? '每行：旧名=>新名，例如 001-报告.pdf=>报告.pdf' : '每行一个名称，按列表顺序对应文件'"
              />
              <p class="p-hint">
                支持 CSV / TXT / XLSX / JSON：单列按顺序对应；两列（旧名、新名）自动按旧名映射；JSON 支持字符串数组或 {"旧名":"新名"}。
              </p>
              <el-button :icon="Upload" @click="importFromText">导入 CSV / TXT / XLSX / JSON</el-button>
              <input ref="importFileInput" type="file" accept=".csv,.txt,.xlsx,.json,text/csv,text/plain,application/json" hidden @change="onImportFileChange" />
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
                <el-select v-model="rename.pinyinMode">
                  <el-option label="不改变" value="none" />
                  <el-option label="全拼（报告 → baogao）" value="full" />
                  <el-option label="首字母（报告 → bg）" value="initials" />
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
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="uuid" /><span>UUID</span></label>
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
                <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'alpha'" class="p-field">
                  <label class="p-label" for="numCounterScope">计数范围</label>
                  <el-select id="numCounterScope" v-model="rename.numbering.counterScope">
                    <el-option label="全局连续编号" value="global" />
                    <el-option label="按父目录重置（每个目录从起始值开始）" value="parent" />
                  </el-select>
                  <p class="p-hint">按父目录重置时，同一目录内从起始值重新计数；可在自定义模板中用 {counter} 与 {counter:parent} 组合多个计数器。</p>
                </div>
                <div v-if="rename.numbering.mode === 'random' || rename.numbering.mode === 'uuid'" class="p-field">
                  <label class="p-label" for="numSeed">随机种子（可选）</label>
                  <el-input id="numSeed" v-model="rename.numbering.seed" maxlength="64" placeholder="留空按内置序列稳定生成；填写后同一任务可复现" clearable />
                  <p class="p-hint">UUID 生成标准 v4 格式；同一批任务内预览与执行使用相同种子和顺序，结果一致。</p>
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
              <div class="p-field">
                <label class="p-label" for="filterIncludeRegex">名称正则包含（每行一条）</label>
                <el-input id="filterIncludeRegex" v-model="rename.filterIncludeRegex" type="textarea" :rows="2" resize="none" placeholder="例如 ^项目[A-Z]-\d{4}" />
              </div>
              <div class="p-field">
                <label class="p-label" for="filterExcludeRegex">名称正则排除（每行一条）</label>
                <el-input id="filterExcludeRegex" v-model="rename.filterExcludeRegex" type="textarea" :rows="2" resize="none" placeholder="例如 (草稿|备份)$" />
              </div>
              <div class="p-field">
                <label class="p-label" for="filterExtensions">扩展名（; 分隔，不带点）</label>
                <el-input id="filterExtensions" v-model="rename.filterExtensions" placeholder="例如 pdf;docx;xlsx" clearable />
              </div>
              <div class="p-grid-2">
                <div class="p-field">
                  <label class="p-label" for="filterMinSize">最小大小（MB）</label>
                  <el-input id="filterMinSize" v-model="rename.filterMinSizeMb" placeholder="例如 1" clearable />
                </div>
                <div class="p-field">
                  <label class="p-label" for="filterMaxSize">最大大小（MB）</label>
                  <el-input id="filterMaxSize" v-model="rename.filterMaxSizeMb" placeholder="例如 100" clearable />
                </div>
              </div>
              <div class="p-grid-2">
                <div class="p-field">
                  <label class="p-label" for="filterAfter">修改时间从</label>
                  <input id="filterAfter" v-model="rename.filterModifiedAfter" class="date-input" type="date" />
                </div>
                <div class="p-field">
                  <label class="p-label" for="filterBefore">修改时间到</label>
                  <input id="filterBefore" v-model="rename.filterModifiedBefore" class="date-input" type="date" />
                </div>
              </div>
              <div class="filter-checks">
                <label class="p-radio"><input v-model="rename.filterReadonly" type="checkbox" /><span>仅只读文件</span></label>
                <label class="p-radio"><input v-model="rename.filterHidden" type="checkbox" /><span>仅隐藏文件</span></label>
              </div>
              <p class="p-hint">扩展名/大小/时间/属性筛选只作用于文件；文件夹仅按名称包含/排除。</p>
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
            <div class="save-mode-row">
              <label class="p-label" for="conflictPolicy">冲突处理</label>
              <el-select id="conflictPolicy" v-model="rename.conflictPolicy" class="save-mode-select">
                <el-option label="默认失败（不覆盖）" value="fail" />
                <el-option label="跳过已存在" value="skip" />
                <el-option label="自动加序号" value="suffix" />
                <el-option label="备份后替换" value="replace" />
              </el-select>
            </div>
            <p v-if="rename.conflictPolicy === 'replace'" class="p-hint">
              覆盖前会把已存在的目标文件备份到数据目录 backups/&lt;任务号&gt;，撤销时可恢复。
            </p>
            <template v-if="rename.saveMode !== 'inplace'">
              <div class="save-dir-row">
                <el-input
                  v-model="rename.saveDir"
                  :placeholder="rename.saveMode === 'move' ? '选择要移动到的目标目录' : '选择要另存到的目标目录'"
                  clearable
                />
                <el-button @click="openBrowser('dir-pick', undefined, 'save')">选择</el-button>
              </div>
              <label v-if="rename.saveMode === 'copy'" class="p-check">
                <el-checkbox v-model="rename.verifyHash" />
                <span>复制后校验 SHA-256（不一致则删除副本并报错）</span>
              </label>
              <p class="p-hint">
                {{
                  rename.saveMode === "move"
                    ? "按新名称移动到目标目录（不同子文件夹的文件会放到同一目录，即展平），原位置不再保留；可在任务记录中撤销。"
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
              <p class="p-hint">选择要修改的时间或文件属性并填写新值。修改前会先预览当前值与新值。</p>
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
              <label class="p-check">
                <el-checkbox v-model="timeForm.setAccessed" />
                <span class="p-check-title">访问时间</span>
              </label>
              <el-input v-model="timeForm.accessed" type="datetime-local" :disabled="!timeForm.setAccessed" />
              <div class="p-field">
                <label class="p-label" for="timeReadonly">只读属性</label>
                <el-select id="timeReadonly" v-model="timeForm.readonly">
                  <el-option label="不改变" value="unchanged" />
                  <el-option label="设为只读" value="on" />
                  <el-option label="取消只读" value="off" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="timeHidden">隐藏属性</label>
                <el-select id="timeHidden" v-model="timeForm.hidden">
                  <el-option label="不改变" value="unchanged" />
                  <el-option label="设为隐藏" value="on" />
                  <el-option label="取消隐藏" value="off" />
                </el-select>
              </div>
              <p class="p-hint is-warning"><el-icon><Warning /></el-icon> 时间与文件属性修改后不可撤销。</p>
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
                  <el-option
                    v-for="option in EXTRACT_FORMATS"
                    :key="option.value"
                    :label="option.label"
                    :value="option.value"
                  />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="extractOutput">输出目录</label>
                <div class="p-input-row">
                  <el-input id="extractOutput" v-model="extract.outputDir" placeholder="选择输出目录" />
                  <el-button @click="openBrowser('dir-pick', undefined, 'extract')">选择</el-button>
                </div>
              </div>
              <p class="p-hint">{{ extractHint }}</p>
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
                <label class="p-label" for="mkdirKind">创建类型</label>
                <el-select id="mkdirKind" v-model="mkdir.kind">
                  <el-option label="文件夹" value="folder" />
                  <el-option label="空文件" value="file" />
                </el-select>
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

.subfolder-toggle {
  display: inline-flex;
  align-items: center;
  gap: 2px;
  color: var(--rh-muted);
  font-size: 11.5px;
  white-space: nowrap;
  cursor: pointer;
}

.date-input {
  width: 100%;
  height: 32px;
  padding: 0 8px;
  color: var(--rh-ink);
  font-size: 12px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 6px;
}

.filter-checks {
  display: flex;
  align-items: center;
  gap: 16px;
  margin-top: 2px;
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

.result-banner > .extract-format-tag {
  flex: 0 0 auto;
  padding: 1px 7px;
  font-size: 10.5px;
  font-weight: 600;
  letter-spacing: 0.02em;
  background: var(--rh-surface);
  border: 1px solid var(--rh-accent-border);
  border-radius: 999px;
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
  grid-template-columns: 38px minmax(180px, 1fr) minmax(200px, 2fr) 100px;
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

.current-rules-list .rule-chip.is-disabled {
  opacity: 0.55;
}

.rule-disabled-tag {
  color: var(--rh-faint);
  font-size: 10px;
}

.rule-order-actions {
  display: inline-flex;
  align-items: center;
  gap: 2px;
  margin-left: auto;
}

.rule-order-button {
  display: inline-grid;
  place-items: center;
  width: 18px;
  height: 18px;
  padding: 0;
  color: var(--rh-muted);
  font-size: 11px;
  line-height: 1;
  background: transparent;
  border: 1px solid transparent;
  border-radius: 4px;
  cursor: pointer;
}

.rule-order-button:hover:not(:disabled) {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
}

.rule-order-button:disabled {
  cursor: not-allowed;
  opacity: 0.3;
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
}

.preview-rules {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 5px;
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

/* Sort & sampling toolbar */
.list-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 6px 12px;
  padding: 7px 10px;
  margin-top: 10px;
  font-size: 11.5px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.list-toolbar-main {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  min-width: 0;
}

.toolbar-label {
  color: var(--rh-muted);
  font-size: 11.5px;
  white-space: nowrap;
}

.toolbar-select,
.toolbar-input {
  height: 28px;
  padding: 0 8px;
  color: var(--rh-ink);
  font-size: 12px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 6px;
  outline: none;
}

.toolbar-select {
  min-width: 132px;
  cursor: pointer;
}

.toolbar-input {
  width: 84px;
}

.toolbar-select:focus,
.toolbar-input:focus {
  border-color: var(--rh-accent);
  box-shadow: 0 0 0 2px var(--rh-accent-soft);
}

.toolbar-hint {
  color: var(--rh-faint);
  font-size: 11px;
  white-space: nowrap;
}

.list-toolbar-status {
  min-width: 0;
}

.sample-notice {
  display: inline-flex;
  align-items: center;
  padding: 2px 8px;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  white-space: nowrap;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 999px;
}

.sample-notice.is-warning {
  color: var(--rh-warning-ink);
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

/* Live preview bar + inline list */
.live-bar {
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 10px 12px;
  margin-top: 10px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.live-bar.is-loading {
  border-color: var(--rh-accent-border);
}

.live-loading {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-muted);
  font-size: 11.5px;
}

.live-error {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding: 7px 10px;
  color: var(--rh-danger-ink);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 5px;
}

.live-error .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
}

.live-hint {
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.5;
}

.live-table {
  margin-top: 10px;
}

.live-row {
  grid-template-columns: 38px minmax(140px, 1.02fr) minmax(160px, 1.25fr) 124px 42px;
}

.tool-page.mode-time-files .live-row,
.tool-page.mode-time-folders .live-row {
  grid-template-columns: 38px minmax(130px, 0.9fr) minmax(130px, 1.02fr) minmax(140px, 1.05fr) 112px 42px;
}

.tool-page.mode-extract-files .live-row,
.tool-page.mode-extract-folders .live-row {
  grid-template-columns: 38px minmax(170px, 1.4fr) minmax(100px, 0.75fr) 124px 42px;
}

.col-index {
  color: var(--rh-faint);
  font-size: 11.5px;
  font-variant-numeric: tabular-nums;
  text-align: right;
}

.col-old {
  display: flex;
  align-items: center;
  gap: 7px;
  min-width: 0;
}

.old-copy {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.old-copy .name-text {
  color: var(--rh-ink);
  font-weight: 500;
}

.name-sub {
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 10.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.name-meta {
  overflow: hidden;
  color: var(--rh-faint);
  font-size: 10px;
  line-height: 1.3;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-new {
  min-width: 0;
}

.col-new .new-text {
  display: block;
  overflow: hidden;
  color: var(--rh-accent-strong);
  font-weight: 550;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.col-new .new-text.is-muted {
  color: var(--rh-faint);
  font-weight: 400;
}

.col-current {
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preview-name-input :deep(.el-input__wrapper) {
  padding: 1px 8px;
  background: var(--rh-surface);
}

.preview-name-input :deep(.el-input__inner) {
  height: 26px;
  color: var(--rh-accent-strong);
  font-size: 12px;
  font-weight: 550;
}

.col-status {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 2px;
  min-width: 0;
}

.status-reason {
  max-width: 100%;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 10.5px;
  line-height: 1.35;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.live-row.preview-row-error {
  background: var(--rh-danger-soft);
}

.live-row.preview-row-conflict {
  background: var(--rh-warning-soft);
}

.live-row.preview-row-skipped {
  background: var(--rh-surface-2);
}

.live-row.preview-row-skipped .name-text,
.live-row.preview-row-skipped .col-new .new-text {
  color: var(--rh-faint);
  font-weight: 400;
}

.live-row.preview-row-ready:hover,
.live-row.preview-row-unchanged:hover,
.live-row.preview-row-skipped:hover {
  background: var(--rh-row-hover);
}

@media (max-width: 1120px) {
  .tool-panel {
    width: 360px;
  }

  .live-row {
    grid-template-columns: 32px minmax(110px, 0.95fr) minmax(120px, 1.1fr) 104px 38px;
  }

  .tool-page.mode-time-files .live-row,
  .tool-page.mode-time-folders .live-row {
    grid-template-columns: 32px minmax(100px, 0.85fr) minmax(100px, 0.95fr) minmax(100px, 0.95fr) 96px 38px;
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

  .tool-page.mode-mkdir .batch-row {
    grid-template-columns: 32px minmax(140px, 1fr) 84px;
  }

  .live-row,
  .tool-page.mode-time-files .live-row,
  .tool-page.mode-time-folders .live-row,
  .tool-page.mode-extract-files .live-row,
  .tool-page.mode-extract-folders .live-row {
    grid-template-columns: 28px minmax(120px, 1fr) minmax(130px, 1.15fr) 92px 36px;
  }

  .live-row .col-current {
    display: none;
  }

  .live-row .name-sub {
    display: none;
  }

  .live-row .name-meta {
    display: none;
  }
}
</style>
