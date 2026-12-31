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
  Lock,
  MagicStick,
  Plus,
  Refresh,
  RefreshLeft,
  Search,
  Upload,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  ApiError,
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
  type PlanWarning,
  type TargetKind,
  type TimeAttributeItem,
} from "../api";
import RuleSummary from "../components/RuleSummary.vue";
import { findPreset, RULE_PRESETS, type PresetRule, type RulePreset } from "../presets";
import { locale, t } from "../i18n";
import {
  ASSISTANT_EXAMPLES,
  ASSISTANT_MAX_INSTRUCTION,
  parseInstruction,
  type AssistantResult,
} from "../assistant";
import { SCRIPT_MAX_BYTES, createRuleFromApi, validateRule, validateScriptText } from "../rules";
import { describeCode, errorText, formatBytes, formatFileTime, getParentPath, shortenId } from "../utils";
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
  isMixed.value ? t("wb.item.mixed") : isFolderMode.value ? t("wb.item.folder") : t("wb.item.file"),
);
const targetNoun = computed(() =>
  isMixed.value ? t("wb.target.mixed") : isFolderMode.value ? t("wb.target.folder") : t("wb.target.file"),
);
const primaryLabel = computed(() => {
  if (isRename.value) {
    if (preview.summary.ready > 0 && preview.summary.conflict === 0 && preview.summary.error === 0) {
      return t("wb.action.executeRename", { n: preview.summary.ready });
    }
    return t("wb.action.startRename");
  }
  if (isTime.value) {
    if (preview.summary.ready > 0 && preview.summary.error === 0) {
      return t("wb.action.executeTime", { n: preview.summary.ready });
    }
    return t("wb.action.startTime");
  }
  if (isExtract.value) return t("wb.action.startExtract");
  return t("wb.action.startMkdir");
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
  // SEL-003: folder the item was scanned from. When every selected item shares
  // one root it is sent as filters.base_dir so max_depth/exclude_dirs are
  // measured relative to the folder the user actually added.
  root?: string;
}

const items = ref<BatchItem[]>([]);
const includeSubfolders = ref(false);
const lastJob = ref<Job | null>(null);
const resultText = ref("");
const undoing = ref(false);
const homePath = ref("");
const loadingList = ref(false);
// Directory listings are fetched page by page (the Hub caps one page at 1000
// entries). 10k entries keeps the workbench responsive while still covering
// the UI-002 large-list target; larger folders are truncated with a warning.
const PATH_LOAD_LIMIT = 10000;

async function loadDirectoryPages(path: string): Promise<{ entries: DirectoryEntry[]; hasMore: boolean }> {
  const entries: DirectoryEntry[] = [];
  let offset = 0;
  let hasMore = false;
  while (entries.length < PATH_LOAD_LIMIT) {
    const limit = Math.min(1000, PATH_LOAD_LIMIT - entries.length);
    const page = await listDirectory(path, offset, limit);
    entries.push(...page.entries);
    hasMore = page.has_more;
    if (!page.has_more || page.entries.length === 0) break;
    offset = page.next_offset;
  }
  return { entries, hasMore };
}

async function directoryEntriesFor(path: string): Promise<DirectoryEntry[]> {
  const { entries, hasMore } = await loadDirectoryPages(path);
  if (hasMore) {
    ElMessage.warning(t("wb.warn.listTruncated", { n: PATH_LOAD_LIMIT }));
  }
  return entries;
}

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
  root?: string;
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
    root: meta?.root ?? (getParentPath(path) ?? ""),
  };
}

// Directory listings (`/fs/list`, `/fs/scan`) include size and a Windows
// FILETIME for the last write; keep both so the list can sort by them.
// `statPath` does not return these fields, so manually picked paths keep 0.
function batchItemFromEntry(
  entry: DirectoryEntry,
  isDirectory = entry.is_directory,
  root = "",
): BatchItem {
  return makeBatchItem(entry.path, isDirectory, {
    name: entry.name,
    is_directory: isDirectory,
    size: entry.size,
    modified_filetime: entry.modified_filetime,
    root,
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
  const next = items.value.slice();
  let changed = false;
  for (const addition of additions) {
    if (!addition.path || known.has(addition.path.toLowerCase())) continue;
    known.add(addition.path.toLowerCase());
    next.push(addition);
    changed = true;
  }
  if (changed) items.value = next;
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
          const result = await scanDirectory(
            path,
            true,
            true,
            false,
            5000,
            scanFilterOptions(),
          );
          for (const entry of result.entries) {
            additions.push(batchItemFromEntry(entry, false, path));
          }
          if (result.has_more) {
            toast.warning(t("wb.warn.subfolderTruncated"));
          }
        } else {
          const entries = await directoryEntriesFor(path);
          for (const entry of entries) {
            if (!entry.is_directory) {
              additions.push(batchItemFromEntry(entry, false));
            }
          }
        }
      } catch (error) {
        toast.warning(t("wb.warn.folderUnreadable", { name: baseName(path) }));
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
              const result = await scanDirectory(
                path,
                true,
                false,
                true,
                5000,
                scanFilterOptions(),
              );
              for (const entry of result.entries) {
                additions.push(batchItemFromEntry(entry, true, path));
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
            const result = await scanDirectory(
              path,
              true,
              true,
              true,
              5000,
              scanFilterOptions(),
            );
            for (const entry of result.entries) {
              additions.push(batchItemFromEntry(entry, entry.is_directory, path));
            }
          } catch {
            // Ignore unreadable directories.
          }
        }
      } else if (isDirectory) {
        try {
          if (includeSubfolders.value) {
            const result = await scanDirectory(
              path,
              true,
              true,
              false,
              5000,
              scanFilterOptions(),
            );
            for (const entry of result.entries) {
              additions.push(batchItemFromEntry(entry, false, path));
            }
          } else {
            const entries = await directoryEntriesFor(path);
            for (const entry of entries) {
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

const SORT_MODES = computed<Array<{ value: SortMode; label: string }>>(() => [
  { value: "manual", label: t("wb.sort.manual") },
  { value: "name", label: t("wb.sort.name") },
  { value: "natural", label: t("wb.sort.natural") },
  { value: "modified", label: t("wb.sort.modified") },
  { value: "size", label: t("wb.sort.size") },
]);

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
  if (limit >= total) return t("wb.sample.noticeAll", { n: limit, total });
  return t("wb.sample.notice", { n: limit, total });
});

const sampleInvalidNotice = computed(() =>
  sampleInvalid.value ? t("wb.sample.invalid") : "",
);

/* ----------------------------- virtual list -------------------------- */
// The live table only mounts the visible window plus a small overscan buffer.
// Row height is fixed in CSS (--rh-live-row-height) and mirrored here so the
// spacer height and the rendered window stay in lockstep. Small lists render
// every row (the window covers them), which keeps existing Playwright helpers
// that read `.preview-row` nodes working unchanged.
const VIRTUAL_ROW_HEIGHT = 64;
const VIRTUAL_OVERSCAN = 6;
const liveScrollRef = ref<HTMLElement | null>(null);
const liveHeadRef = ref<HTMLElement | null>(null);
const liveScrollTop = ref(0);
const liveViewportHeight = ref(600);
const liveHeadHeight = ref(34);
let liveResizeObserver: ResizeObserver | null = null;
let liveScrollFrame = 0;

function measureLiveViewport() {
  const element = liveScrollRef.value;
  if (!element) return;
  const height = element.clientHeight;
  if (height > 0) liveViewportHeight.value = height;
  liveHeadHeight.value = liveHeadRef.value?.offsetHeight || 34;
}

function onLiveScroll() {
  if (liveScrollFrame) return;
  liveScrollFrame = window.requestAnimationFrame(() => {
    liveScrollFrame = 0;
    const element = liveScrollRef.value;
    if (element) liveScrollTop.value = element.scrollTop;
  });
}

const virtualRange = computed(() => {
  const total = effectiveItems.value.length;
  if (total === 0) {
    return { start: 0, end: 0, offset: 0, totalHeight: 0, total: 0 };
  }
  const head = liveHeadHeight.value || 34;
  const viewport = Math.max(liveViewportHeight.value, head + VIRTUAL_ROW_HEIGHT);
  const visibleHeight = Math.max(VIRTUAL_ROW_HEIGHT, viewport - head);
  const startPx = Math.max(0, liveScrollTop.value - head);
  const visibleRows = Math.ceil(visibleHeight / VIRTUAL_ROW_HEIGHT);
  const windowRows = visibleRows + VIRTUAL_OVERSCAN * 2;
  let start = Math.max(0, Math.floor(startPx / VIRTUAL_ROW_HEIGHT) - VIRTUAL_OVERSCAN);
  start = Math.min(start, Math.max(0, total - windowRows));
  const end = Math.min(total, start + windowRows);
  return {
    start,
    end,
    offset: start * VIRTUAL_ROW_HEIGHT,
    totalHeight: total * VIRTUAL_ROW_HEIGHT,
    total,
  };
});

const visibleLiveItems = computed(() =>
  effectiveItems.value.slice(virtualRange.value.start, virtualRange.value.end),
);

watch(liveScrollRef, (element) => {
  liveResizeObserver?.disconnect();
  liveResizeObserver = null;
  if (!element) {
    liveScrollTop.value = 0;
    return;
  }
  measureLiveViewport();
  if (typeof ResizeObserver !== "undefined") {
    liveResizeObserver = new ResizeObserver(() => measureLiveViewport());
    liveResizeObserver.observe(element);
  }
});

watch(liveHeadRef, () => {
  measureLiveViewport();
});

// Removing/clearing items or shrinking the sampled list can leave the scroll
// offset past the new maximum; clamp it so the window never points at nothing.
watch(
  () => effectiveItems.value.length,
  async () => {
    await nextTick();
    const element = liveScrollRef.value;
    if (!element) {
      liveScrollTop.value = 0;
      return;
    }
    const max = Math.max(0, element.scrollHeight - element.clientHeight);
    if (element.scrollTop > max) element.scrollTop = max;
    liveScrollTop.value = element.scrollTop;
  },
);

async function undoLast() {
  if (!lastJob.value) return;
  const undoMode = lastJob.value.output_mode || "inplace";
  const undoMessage =
    undoMode === "copy"
      ? t("wb.confirm.undoCopyMsg")
      : undoMode === "move"
        ? t("wb.confirm.undoMoveMsg")
        : t("wb.confirm.undoRenameMsg");
  try {
    await ElMessageBox.confirm(
      undoMessage,
      t("wb.confirm.undoTitle"),
      { confirmButtonText: t("wb.confirm.undoOk"), cancelButtonText: t("wb.confirm.cancel"), type: "warning" },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(lastJob.value.id);
    lastJob.value = job;
    ElMessage.success(undoMode === "copy" ? t("wb.result.undoCopy") : t("wb.result.undoRename"));
    resultText.value = `${undoMode === "copy" ? t("wb.result.undoCopyShort") : t("wb.result.undoJobShort")} ${shortenId(job.id)}`;
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

/* ------------------------------ drag drop --------------------------- */

const dragging = ref(false);
const rowDragPath = ref("");
const rowDragOverPath = ref("");

function onDragOver(event: DragEvent) {
  if (rowDragPath.value) return;
  event.preventDefault();
  dragging.value = true;
}

function onDragLeave() {
  dragging.value = false;
}

async function onDrop(event: DragEvent) {
  if (rowDragPath.value) return;
  event.preventDefault();
  dragging.value = false;
  const files = Array.from(event.dataTransfer?.files ?? []);
  if (files.length === 0) return;
  const { paths, unresolved } = await resolveDroppedFiles(files);
  if (paths.length > 0) {
    await addPaths(paths, "auto");
    if (unresolved.length > 0) {
      ElMessage.warning(
        t("wb.warn.browserPathsSome", { names: unresolved.slice(0, 5).join("、") }),
      );
    }
    return;
  }
  ElMessage.warning({
    message: t("wb.warn.browserPaths", { names: files.map((file) => file.name).slice(0, 5).join("、") }),
    duration: 6000,
    showClose: true,
  });
}

function joinPath(directory: string, name: string): string {
  if (!directory) return name;
  return /[\\/]$/.test(directory) ? `${directory}${name}` : `${directory}\\${name}`;
}

// Browsers intentionally hide the full path of dropped files. The desktop
// preload bridge still returns it via getDesktopPath(); on the local web UI we
// fall back to matching the dropped file name against folders the workbench
// already knows (current list, browser, extract/mkdir targets, home). If no
// candidate exists we tell the user to use “添加文件” instead of silently
// dropping the drop.
async function resolveDroppedFiles(files: File[]): Promise<{ paths: string[]; unresolved: string[] }> {
  const direct = files.map((file) => getDesktopPath(file)).filter(Boolean);
  if (direct.length === files.length) {
    return { paths: Array.from(new Set(direct)), unresolved: [] };
  }
  const bases: string[] = [];
  const pushBase = (value: string) => {
    if (value && !bases.includes(value)) bases.push(value);
  };
  for (const item of items.value.slice(0, 200)) {
    pushBase(getParentPath(item.path) || "");
  }
  pushBase(browser.path);
  pushBase(extract.outputDir);
  pushBase(mkdir.parent);
  pushBase(homePath.value);
  const resolved: string[] = [...direct];
  const unresolved: string[] = [];
  for (const file of files) {
    if (getDesktopPath(file)) continue;
    let matched = "";
    for (const base of bases) {
      const candidate = joinPath(base, file.name);
      try {
        const stat = await statPath(candidate);
        if (stat.exists) {
          matched = candidate;
          break;
        }
      } catch {
        // Keep probing the remaining candidate folders.
      }
    }
    if (matched) resolved.push(matched);
    else unresolved.push(file.name);
  }
  return { paths: Array.from(new Set(resolved)), unresolved };
}

/* ------------------------------ browser ----------------------------- */

const browser = reactive({
  open: false,
  mode: "file" as "file" | "folder" | "folder-files" | "dir-pick",
  title: t("wb.browser.title.file"),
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
        const result = await scanDirectory(
          folder,
          true,
          true,
          false,
          5000,
          scanFilterOptions(),
        );
        for (const entry of result.entries) {
          additions.push(batchItemFromEntry(entry, false, folder));
        }
        if (result.has_more) {
          ElMessage.warning(t("wb.warn.subfolderTruncated"));
        }
      } catch (error) {
        ElMessage.warning(t("wb.warn.folderScan", { name: baseName(folder) }));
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
          scanFilterOptions(),
        );
        for (const entry of result.entries) {
          additions.push(batchItemFromEntry(entry, entry.is_directory, folder));
        }
        if (result.has_more) {
          ElMessage.warning(t("wb.warn.subfolderTruncated"));
        }
      } catch {
        ElMessage.warning(t("wb.warn.folderScan", { name: baseName(folder) }));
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
      ? t("wb.browser.title.file")
      : modeValue === "folder"
        ? t("wb.browser.title.folder")
        : modeValue === "folder-files"
          ? t("wb.browser.title.folderFiles")
          : t("wb.browser.title.dirPick");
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
      ElMessage.warning(t("wb.browser.pickFilesFirst"));
      return;
    }
    await addPaths(Array.from(browser.selected), "file", browserEntryMeta());
  } else if (browser.mode === "folder") {
    const picked = Array.from(browser.selected);
    if (picked.length === 0 && browser.path) picked.push(browser.path);
    if (picked.length === 0) {
      ElMessage.warning(t("wb.browser.pickFoldersFirst"));
      return;
    }
    await addPaths(picked, "folder", browserEntryMeta());
  } else if (browser.mode === "folder-files") {
    const picked = Array.from(browser.selected);
    if (picked.length === 0 && browser.path) picked.push(browser.path);
    if (picked.length === 0) {
      ElMessage.warning(t("wb.browser.pickFolderFirst"));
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
  insertPosition: "prefix" as "prefix" | "suffix" | "position",
  insertText: "",
  // RULE-001: zero-based code-point index (negative counts from the end;
  // "start"/"end" aliases accepted) and whether to insert into the stem or
  // the complete name including the extension.
  insertAt: "0",
  insertTarget: "stem" as "stem" | "full",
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
  importStatus: "",
  importError: "",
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
  filterMaxDepth: "",
  filterExcludeDirs: "",
  cleanMode: "strip_prefix" as
    | "strip_prefix"
    | "strip_suffix"
    | "trim"
    | "parent_name"
    | "date"
    | "regex_replace"
    | "split_template"
    | "script",
  cleanPattern: "",
  cleanReplacement: "",
  splitDelimiter: "-",
  splitTemplate: "{1}-{0}",
  splitTrim: false,
  cleanTrimMode: "both" as "both" | "start" | "end",
  // RULE-010: date rule options (cleanMode === "date").
  cleanDateSource: "modified" as "modified" | "created" | "accessed",
  cleanDateTimezone: "local" as "local" | "utc",
  cleanDateFormat: "yyyyMMdd",
  cleanDatePosition: "prefix" as "prefix" | "suffix",
  cleanDateSeparator: "-",
  scriptSource: "",
  saveMode: "inplace" as "inplace" | "move" | "copy",
  saveDir: "",
  verifyHash: false,
  conflictPolicy: "fail" as "fail" | "skip" | "suffix" | "replace",
});

const presetRules = ref<ApiRule[] | null>(null);
const presetName = ref("");
const importFileInput = ref<HTMLInputElement | null>(null);

// RULE-018: local deterministic AI rule assistant. The panel only generates
// controlled DSL rules; applying them adds them to the current rules and
// triggers the normal live preview. Nothing is executed and no file name or
// content is read or sent anywhere.
const assistant = reactive({
  open: false,
  instruction: "",
  result: null as AssistantResult | null,
  applied: false,
  appliedRules: [] as ApiRule[],
  error: "",
});

const assistantLocale = computed<"zh" | "en">(() => (locale.value === "en" ? "en" : "zh"));
const assistantExamples = computed(() =>
  ASSISTANT_EXAMPLES.map((example) => (assistantLocale.value === "en" ? example.en : example.zh)),
);
const assistantResultApplied = computed(
  () =>
    assistant.applied &&
    assistant.result?.ok === true &&
    JSON.stringify(assistant.result.rules) === JSON.stringify(assistant.appliedRules),
);

const scriptProblem = computed(() => {
  if (rename.cleanMode !== "script" || !rename.scriptSource.trim()) return null;
  return validateScriptText(rename.scriptSource);
});
const scriptByteCount = computed(() => new TextEncoder().encode(rename.scriptSource).length);
const scriptExamples = computed(() => [
  { label: t("wb.script.example1"), script: "return lower(name()) + ext();" },
  { label: t("wb.script.example2"), script: 'return pad(index() + 1, 3) + "-" + name() + ext();' },
  {
    label: t("wb.script.example3"),
    script: 'return regex(name(), "^([0-9]+)-(.+)$", "$2-$1") + ext();',
  },
]);

function toggleAssistant() {
  assistant.open = !assistant.open;
}

function generateAssistantRules() {
  assistant.error = "";
  const result = parseInstruction(assistant.instruction, assistantLocale.value);
  assistant.result = result;
  if (!result.ok) {
    assistant.error = result.error || t("wb.ai.error");
  }
}

function applyAssistantRules() {
  const result = assistant.result;
  if (!result || !result.ok || result.rules.length === 0) {
    assistant.error = t("wb.ai.noRules");
    return;
  }
  const problems = result.rules
    .map((rule) => validateRule(createRuleFromApi(rule)))
    .filter((problem): problem is string => Boolean(problem));
  if (problems.length > 0) {
    assistant.error = problems[0];
    ElMessage.warning(problems[0]);
    return;
  }
  // Applying replaces any active template: the AI rules become the current
  // rule set. They still require the normal preview and explicit execute.
  if (presetRules.value) {
    presetRules.value = null;
    presetName.value = "";
  }
  assistant.appliedRules = result.rules.map((rule) => ({ ...rule }));
  assistant.applied = true;
  assistant.error = "";
  preview.overrides = {};
  ElMessage.success(t("wb.ai.applied", { n: assistant.appliedRules.length }));
}

function unapplyAssistantRules() {
  assistant.applied = false;
  assistant.appliedRules = [];
  preview.overrides = {};
}

function clearAssistant() {
  assistant.instruction = "";
  assistant.result = null;
  assistant.applied = false;
  assistant.appliedRules = [];
  assistant.error = "";
  preview.overrides = {};
}

function useAssistantExample(example: string) {
  assistant.instruction = example;
  generateAssistantRules();
}

function useScriptExample(script: string) {
  rename.scriptSource = script;
}

const renameTabs = computed<Array<{ key: RenameTab; label: string }>>(() => [
  { key: "templates", label: t("wb.panel.tab.templates") },
  { key: "custom", label: t("wb.panel.tab.custom") },
  { key: "insert", label: t("wb.panel.tab.insert") },
  { key: "replace", label: t("wb.panel.tab.replace") },
  { key: "delete", label: t("wb.panel.tab.delete") },
  { key: "clean", label: t("wb.panel.tab.clean") },
  { key: "import", label: t("wb.panel.tab.import") },
]);

function resetRenamePanel() {
  rename.tab = "custom";
  rename.customName = "";
  rename.insertPosition = "prefix";
  rename.insertText = "";
  rename.insertAt = "0";
  rename.insertTarget = "stem";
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
  rename.importStatus = "";
  rename.importError = "";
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
  rename.filterMaxDepth = "";
  rename.filterExcludeDirs = "";
  rename.cleanMode = "strip_prefix";
  rename.cleanPattern = "";
  rename.cleanReplacement = "";
  rename.splitDelimiter = "-";
  rename.splitTemplate = "{1}-{0}";
  rename.splitTrim = false;
  rename.cleanTrimMode = "both";
  rename.cleanDateSource = "modified";
  rename.cleanDateTimezone = "local";
  rename.cleanDateFormat = "yyyyMMdd";
  rename.cleanDatePosition = "prefix";
  rename.cleanDateSeparator = "-";
  rename.scriptSource = "";
  rename.saveMode = "inplace";
  rename.saveDir = "";
  rename.verifyHash = false;
  rename.conflictPolicy = "fail";
  ruleOrder.value = [];
  ruleDisabled.value = [];
  presetRules.value = null;
  presetName.value = "";
  assistant.instruction = "";
  assistant.result = null;
  assistant.applied = false;
  assistant.appliedRules = [];
  assistant.error = "";
}

// SEL-003: scan options mirror the advanced filter inputs so "add folder"
// already prunes excluded directories and caps depth instead of loading them
// only to filter them out in the preview.
function scanFilterOptions(): { excludeDirs?: string[]; maxDepth?: number } | undefined {
  const excludeDirs = rename.filterExcludeDirs
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
  const depthText = rename.filterMaxDepth.trim();
  const depth = depthText === "" ? NaN : Number(depthText);
  const options: { excludeDirs?: string[]; maxDepth?: number } = {};
  if (excludeDirs.length > 0) options.excludeDirs = excludeDirs;
  if (Number.isInteger(depth) && depth >= 0 && depth <= 512) options.maxDepth = depth;
  return options.excludeDirs || options.maxDepth !== undefined ? options : undefined;
}

// SEL-003: base_dir for preview/execute/extract is the common scanned root.
// When items come from several folders (or from individual picks) it is
// omitted and the engine derives the deepest common ancestor.
function sourceRootForFilters(): string {
  const roots = new Set<string>();
  let first = "";
  for (const item of items.value) {
    const root = (item.root || "").trim();
    if (root) {
      roots.add(root.toLowerCase());
      if (!first) first = root;
    }
  }
  return roots.size === 1 ? first : "";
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
        if (rename.insertPosition === "position") {
          // RULE-001: insert at a code-point position; "start"/"end" are
          // passed through as string aliases, numeric text becomes an int.
          const positionText = rename.insertAt.trim() || "0";
          const numeric = /^-?[0-9]+$/.test(positionText);
          add("primary", {
            type: "insert_at",
            position: numeric
              ? Math.max(-10000, Math.min(10000, Number(positionText)))
              : positionText,
            text: rename.insertText,
            target: rename.insertTarget === "full" ? "full" : "stem",
          });
        } else {
          add("primary", {
            type: rename.insertPosition === "suffix" ? "add_suffix" : "add_prefix",
            text: rename.insertText,
          });
        }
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
      } else if (rename.cleanMode === "script") {
        if (rename.scriptSource.trim()) {
          add("primary", { type: "script", script: rename.scriptSource });
        }
      } else if (rename.cleanMode === "date") {
        // RULE-010: date rule with selectable timestamp source and time zone.
        add("primary", {
          type: "date",
          format: rename.cleanDateFormat.trim() || "yyyyMMdd",
          position: rename.cleanDatePosition,
          separator: rename.cleanDateSeparator,
          ...(rename.cleanDateSource !== "modified" ? { source: rename.cleanDateSource } : {}),
          ...(rename.cleanDateTimezone !== "local" ? { timezone: rename.cleanDateTimezone } : {}),
        });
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
  // RULE-018: applied AI rules are ordinary controlled DSL rules. They sit
  // after the tab's primary rule and before the shared modifiers, so the
  // live preview and execution use exactly the same engine path.
  if (assistant.applied && assistant.appliedRules.length > 0) {
    assistant.appliedRules.forEach((rule, index) => {
      add(`assistant:${index}`, rule);
    });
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
    return rename.saveMode === "move" ? t("wb.save.needMoveDir") : t("wb.save.needCopyDir");
  }
  if (!/^[A-Za-z]:[\\/]/.test(dir) && !dir.startsWith("\\\\")) {
    return t("wb.save.dirAbsolute");
  }
  return "";
}

function saveModeLabel(): string {
  if (rename.saveMode === "move") return t("wb.save.move");
  if (rename.saveMode === "copy") return t("wb.save.copy");
  return t("wb.save.inplace");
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
      // Keep empty rows so import diagnostics can report real line numbers.
      rows.push(row);
      row = [];
      field = "";
    } else if (character !== "\r") {
      field += character;
    }
  }
  row.push(field.trim());
  rows.push(row);
  return rows;
}

// ---------------------------------------------------------------------------
// RULE-016: name-table import. CSV/TXT/XLSX/JSON files are parsed here and
// validated with the same stable error codes the C++ engine returns for the
// pasted textarea path (name_map_duplicate_key, name_map_missing_column,
// name_map_missing_key/value, name_map_extra_columns, name_import_empty,
// name_import_invalid_utf8, name_import_invalid_json, name_import_invalid_xlsx).
// ---------------------------------------------------------------------------

interface ImportTableResult {
  mode: "list" | "map";
  lines: string[];
  count: number;
  skippedEmpty: number;
}

function importError(code: string, message: string): ApiError {
  return new ApiError(422, code, message);
}

function decodeUtf8Import(bytes: Uint8Array, label: string): string {
  if (
    bytes.length >= 2 &&
    ((bytes[0] === 0xff && bytes[1] === 0xfe) || (bytes[0] === 0xfe && bytes[1] === 0xff))
  ) {
    throw importError(
      "name_import_invalid_utf8",
      `${label} 看起来是 UTF-16 编码（检测到 BOM），请另存为 UTF-8 后重新导入`,
    );
  }
  let body = bytes;
  if (bytes.length >= 3 && bytes[0] === 0xef && bytes[1] === 0xbb && bytes[2] === 0xbf) {
    body = bytes.subarray(3);
  }
  let text = "";
  try {
    text = new TextDecoder("utf-8", { fatal: true }).decode(body);
  } catch {
    throw importError(
      "name_import_invalid_utf8",
      `${label} 不是有效的 UTF-8 编码（含非法字节序列），请另存为 UTF-8 后重新导入`,
    );
  }
  if (text.includes("\u0000")) {
    throw importError(
      "name_import_invalid_utf8",
      `${label} 含有空字节（可能不是文本文件），请另存为 UTF-8 后重新导入`,
    );
  }
  return text;
}

function parseImportTable(rows: string[][], label: string): ImportTableResult {
  const nonEmpty: Array<{ cells: string[]; line: number }> = [];
  let skippedEmpty = 0;
  rows.forEach((rawRow, index) => {
    const cells = rawRow.map((cell) => String(cell ?? "").replace(/\uFEFF/g, "").trim());
    if (cells.every((cell) => cell.length === 0)) {
      skippedEmpty += 1;
      return;
    }
    nonEmpty.push({ cells, line: index + 1 });
  });
  if (nonEmpty.length === 0) {
    throw importError("name_import_empty", `${label} 中没有可用的名称行（空文件或只有空行）`);
  }
  // Optional header row: "旧名/新名" (or old/new) for mapping tables, or a
  // single "名称/name" column for name lists.
  const header = nonEmpty[0].cells.map((cell) => cell.toLowerCase());
  const mapHeader =
    header.length >= 2 &&
    /旧名|原名|原名称|old|from|source/.test(header[0]) &&
    /新名|新名称|new|to|target/.test(header[1]);
  const listHeader =
    header.length === 1 && /^(名称|文件名|姓名|name|filename|file)$/.test(header[0]);
  const dataRows = nonEmpty.slice(mapHeader || listHeader ? 1 : 0);
  if (dataRows.length === 0) {
    throw importError("name_import_empty", `${label} 只有表头，没有可用的数据行`);
  }
  const looksLikeMap =
    mapHeader || dataRows.some((row) => row.cells.filter((cell) => cell.length > 0).length >= 2);
  if (!looksLikeMap) {
    const lines: string[] = [];
    for (const row of dataRows) {
      const cells = row.cells.filter((cell) => cell.length > 0);
      if (cells.length > 1) {
        throw importError(
          "name_list_column_mismatch",
          `第 ${row.line} 行有 ${cells.length} 列，名称列表每行只能有 1 列；多列请使用“按名称映射表”或添加旧名/新名表头`,
        );
      }
      lines.push(cells[0]);
    }
    if (lines.length === 0) {
      throw importError("name_import_empty", `${label} 中没有可用的名称`);
    }
    return { mode: "list", lines, count: lines.length, skippedEmpty };
  }
  const lines: string[] = [];
  const seen = new Map<string, number>();
  for (const row of dataRows) {
    if (row.cells.slice(2).some((cell) => cell.length > 0)) {
      throw importError(
        "name_map_extra_columns",
        `第 ${row.line} 行超过 2 列；映射表每行只能有“旧名、新名”两列`,
      );
    }
    if (row.cells.length < 2) {
      throw importError("name_map_missing_column", `第 ${row.line} 行只有 1 列，缺少新名列`);
    }
    const oldName = (row.cells[0] ?? "").trim();
    const newName = (row.cells[1] ?? "").trim();
    if (!oldName) {
      throw importError("name_map_missing_key", `第 ${row.line} 行缺少旧名（主键）`);
    }
    if (!newName) {
      throw importError("name_map_missing_value", `第 ${row.line} 行缺少新名`);
    }
    const firstLine = seen.get(oldName);
    if (firstLine !== undefined) {
      throw importError(
        "name_map_duplicate_key",
        `第 ${row.line} 行的旧名“${oldName}”与第 ${firstLine} 行重复（主键重复）`,
      );
    }
    seen.set(oldName, row.line);
    lines.push(`${oldName}=>${newName}`);
  }
  return { mode: "map", lines, count: lines.length, skippedEmpty };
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
  if (eocd < 0) {
    throw importError("name_import_invalid_xlsx", t("wb.xlsx.invalid"));
  }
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

function parseJsonImport(text: string, label: string): ImportTableResult {
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    throw importError(
      "name_import_invalid_json",
      `${label} 不是有效的 JSON 文件，请检查括号、引号与逗号`,
    );
  }
  if (Array.isArray(parsed)) {
    if (parsed.length === 0) {
      throw importError("name_import_empty", `${label} 中没有可用的名称`);
    }
    if (parsed.every((item) => typeof item === "string")) {
      const lines = parsed.map((item) => String(item).trim()).filter(Boolean);
      if (lines.length === 0) {
        throw importError("name_import_empty", `${label} 中没有可用的名称`);
      }
      return { mode: "list", lines, count: lines.length, skippedEmpty: parsed.length - lines.length };
    }
    const lines: string[] = [];
    const seen = new Map<string, number>();
    parsed.forEach((item, index) => {
      const line = index + 1;
      if (!item || typeof item !== "object" || Array.isArray(item)) {
        throw importError("name_map_missing_column", `第 ${line} 个条目不是“旧名→新名”对象`);
      }
      const record = item as Record<string, unknown>;
      const oldRaw = record.old ?? record.from ?? record.old_name ?? record.source ?? record.original;
      const newRaw = record.new ?? record.to ?? record.new_name ?? record.target ?? record.renamed;
      const oldName = oldRaw === undefined || oldRaw === null ? "" : String(oldRaw).trim();
      const newName = newRaw === undefined || newRaw === null ? "" : String(newRaw).trim();
      if (!oldName) {
        throw importError(
          "name_map_missing_key",
          `第 ${line} 个条目缺少旧名（old/from/old_name/source）`,
        );
      }
      if (!newName) {
        throw importError(
          "name_map_missing_value",
          `第 ${line} 个条目缺少新名（new/to/new_name/target）`,
        );
      }
      const firstLine = seen.get(oldName);
      if (firstLine !== undefined) {
        throw importError(
          "name_map_duplicate_key",
          `第 ${line} 个条目的旧名“${oldName}”与第 ${firstLine} 个条目重复（主键重复）`,
        );
      }
      seen.set(oldName, line);
      lines.push(`${oldName}=>${newName}`);
    });
    if (lines.length === 0) {
      throw importError("name_import_empty", `${label} 中没有可用的映射`);
    }
    return { mode: "map", lines, count: lines.length, skippedEmpty: 0 };
  }
  if (parsed && typeof parsed === "object") {
    const entries = Object.entries(parsed as Record<string, unknown>);
    if (entries.length === 0) {
      throw importError("name_import_empty", `${label} 中没有可用的映射`);
    }
    const lines: string[] = [];
    entries.forEach(([key, value], index) => {
      const oldName = key.trim();
      if (!oldName) {
        throw importError("name_map_missing_key", `第 ${index + 1} 个键为空`);
      }
      if (typeof value !== "string" || !value.trim()) {
        throw importError("name_map_missing_value", `键“${oldName}”缺少字符串形式的新名`);
      }
      lines.push(`${oldName}=>${value.trim()}`);
    });
    return { mode: "map", lines, count: lines.length, skippedEmpty: 0 };
  }
  throw importError("name_import_invalid_json", `${label} 的 JSON 顶层必须是数组或对象`);
}

async function onImportFileChange(event: Event) {
  const input = event.target as HTMLInputElement;
  const file = input.files?.[0];
  if (!file) return;
  rename.importError = "";
  rename.importStatus = "";
  try {
    const name = file.name.toLowerCase();
    let result: ImportTableResult;
    if (name.endsWith(".xlsx")) {
      try {
        result = parseImportTable(await readXlsxRows(file), file.name);
      } catch (error) {
        if (error instanceof ApiError) throw error;
        throw importError(
          "name_import_invalid_xlsx",
          `${file.name} 不是有效的 XLSX 文件，或工作表无法解析：${errorText(error)}`,
        );
      }
    } else if (name.endsWith(".json")) {
      result = parseJsonImport(decodeUtf8Import(new Uint8Array(await file.arrayBuffer()), file.name), file.name);
    } else {
      result = parseImportTable(
        parseCsvRows(decodeUtf8Import(new Uint8Array(await file.arrayBuffer()), file.name)),
        file.name,
      );
    }
    rename.importMode = result.mode;
    rename.importNames = result.lines.join("\n");
    rename.importStatus =
      result.mode === "map"
        ? t("wb.import.importedMap", { n: result.count, skipped: result.skippedEmpty })
        : t("wb.import.importedList", { n: result.count, skipped: result.skippedEmpty });
    ElMessage.success(
      result.mode === "map"
        ? t("wb.info.importedMap", { n: result.count })
        : t("wb.info.importedList", { n: result.count }),
    );
  } catch (error) {
    rename.importError = errorText(error);
    ElMessage.error(rename.importError);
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
  // SEL-007: non-blocking warnings returned by the preview plan.
  warnings: [] as PlanWarning[],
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

// SEL-007: mirror the engine's protected-location categories so the notice is
// visible even before the first preview response (for example while no rule
// is selected yet). Once the server returns warnings they take precedence.
function localProtectedLabel(rawPath: string, isDirectory: boolean): string {
  const path = rawPath.replace(/\//g, "\\").toLowerCase();
  if (/^[a-z]:\\?$/.test(path)) return "drive root";
  if (/^[a-z]:\\windows(\\|$)/.test(path)) return "Windows directory";
  if (/^[a-z]:\\program files( \(x86\))?(\\|$)/.test(path)) return "Program Files";
  if (/^[a-z]:\\programdata(\\|$)/.test(path)) return "ProgramData";
  if (/^[a-z]:\\users\\?$/.test(path)) return "user profiles root";
  if (isDirectory && /^[a-z]:\\users\\[^\\]+\\?$/.test(path)) return "user profile directory";
  if (/\\appdata(\\|$)/.test(path) && !/\\appdata\\local\\temp(\\|$)/.test(path)) {
    return "user AppData configuration";
  }
  if (/^[a-z]:\\(system volume information|\$recycle\.bin|recovery)(\\|$)/.test(path)) {
    return "system volume";
  }
  return "";
}

const activeWarnings = computed<PlanWarning[]>(() => {
  if (preview.warnings.length > 0) return preview.warnings;
  const buckets = new Map<string, string[]>();
  for (const item of items.value) {
    const label = localProtectedLabel(item.path, item.is_directory);
    if (!label) continue;
    const list = buckets.get(label) ?? [];
    if (list.length < 20) list.push(item.path);
    buckets.set(label, list);
  }
  return Array.from(buckets.entries()).map(([label, paths]) => ({
    code: "protected_path_warning",
    message: `selected paths include a protected system location: ${label}`,
    paths,
  }));
});

const protectedWarningPaths = computed(() => {
  const paths: string[] = [];
  for (const warning of activeWarnings.value) {
    for (const path of warning.paths) {
      if (paths.length >= 5) return paths;
      if (!paths.includes(path)) paths.push(path);
    }
  }
  return paths;
});
const protectedWarningTotal = computed(() =>
  activeWarnings.value.reduce((total, warning) => total + warning.paths.length, 0),
);

// RULE-016: a name list shorter than the selected batch still previews, with
// the extra items reporting name_list_exhausted. Surface the shortfall next to
// the import box so it is obvious before executing.
const importShortHint = computed(() => {
  if (rename.tab !== "import" || rename.importMode !== "list") return "";
  const count = rename.importNames
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean).length;
  const total = effectiveItems.value.length;
  if (count === 0 || total === 0 || count >= total) return "";
  return t("wb.import.shortHint", { n: count, total });
});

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
    if (isExtract.value) return t("wb.status.toExtract");
    return hasRules.value ? t("wb.status.calculating") : t("wb.status.pending");
  }
  switch (row.status) {
    case "ready":
      return t("wb.status.ready");
    case "conflict":
      return t("wb.status.conflict");
    case "error":
      return t("wb.status.error");
    case "unchanged":
      return t("wb.status.unchanged");
    case "skipped":
      return t("wb.status.skipped");
    default:
      return t("wb.status.pending");
  }
}

function inlineReason(path: string): string {
  const row = previewRowFor(path);
  if (row) return row.reason || (isTime.value ? row.old : "—");
  if (isExtract.value) return t("wb.reason.extract");
  return "—";
}

function inlineNewValue(item: BatchItem): string {
  const row = previewRowFor(item.path);
  if (row) return row.new;
  if (isExtract.value) return t("wb.new.export");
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
    preview.warnings = [];
    return;
  }
  if (isExtract.value) {
    preview.loading = false;
    preview.error = "";
    preview.rules = [];
    preview.ruleSource = "";
    preview.editable = false;
    preview.warnings = [];
    preview.rows = sourceItems.map((item) => ({
      source: item.path,
      old: item.name,
      new: t("wb.new.export"),
      status: "ready",
      reason: t("wb.reason.extractFormat", { format: extractFormatLabel.value }),
    }));
    preview.summary = { ready: sourceItems.length, conflict: 0, error: 0, unchanged: 0, skipped: 0 };
    return;
  }
  preview.loading = true;
  preview.error = "";
  preview.warnings = [];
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
          preview.warnings = [];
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
      preview.warnings = plan.warnings ?? [];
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
          oldParts.push(`${t("wb.timeAttr.created")} ${item.created || "—"}`);
          newParts.push(`${t("wb.timeAttr.created")} ${timeForm.created.replace("T", " ")}`);
        }
        if (timeForm.setModified) {
          oldParts.push(`${t("wb.timeAttr.modified")} ${item.modified || "—"}`);
          newParts.push(`${t("wb.timeAttr.modified")} ${timeForm.modified.replace("T", " ")}`);
        }
        if (timeForm.setAccessed) {
          oldParts.push(`${t("wb.timeAttr.accessed")} ${item.accessed || "—"}`);
          newParts.push(`${t("wb.timeAttr.accessed")} ${timeForm.accessed.replace("T", " ")}`);
        }
        if (timeForm.readonly !== "unchanged") {
          oldParts.push(`${t("wb.timeAttr.readonly")} ${item.readonly ? t("wb.timeAttr.yes") : t("wb.timeAttr.no")}`);
          newParts.push(`${t("wb.timeAttr.readonly")} ${timeForm.readonly === "on" ? t("wb.timeAttr.yes") : t("wb.timeAttr.no")}`);
        }
        if (timeForm.hidden !== "unchanged") {
          oldParts.push(`${t("wb.timeAttr.hidden")} ${item.hidden ? t("wb.timeAttr.yes") : t("wb.timeAttr.no")}`);
          newParts.push(`${t("wb.timeAttr.hidden")} ${timeForm.hidden === "on" ? t("wb.timeAttr.yes") : t("wb.timeAttr.no")}`);
        }
        return {
          source: item.path,
          old: item.exists ? oldParts.join(" / ") : t("wb.timeAttr.pathMissing"),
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
      preview.warnings = [];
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
  // SEL-003: depth/excluded-directory filters. base_dir is only sent when the
  // list came from one common scanned root, so max_depth stays relative to
  // the folder the user added.
  const excludeDirs = split(rename.filterExcludeDirs);
  if (excludeDirs.length > 0) filters.exclude_dirs = excludeDirs;
  const depthText = rename.filterMaxDepth.trim();
  if (depthText !== "") {
    const depth = Number(depthText);
    if (Number.isInteger(depth) && depth >= 0 && depth <= 512) {
      filters.max_depth = depth;
    }
  }
  if (filters.max_depth !== undefined || (filters.exclude_dirs?.length ?? 0) > 0) {
    const root = sourceRootForFilters();
    if (root) filters.base_dir = root;
  }
  return Object.keys(filters).length > 0 ? filters : undefined;
}

// SEL-003: /extract only understands exclude_dirs/max_depth/base_dir, so send
// just those fields to keep the request minimal and consistent with preview.
function extractFilters(): Filters | undefined {
  const excludeDirs = rename.filterExcludeDirs
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
  const filters: Filters = {};
  if (excludeDirs.length > 0) filters.exclude_dirs = excludeDirs;
  const depthText = rename.filterMaxDepth.trim();
  if (depthText !== "") {
    const depth = Number(depthText);
    if (Number.isInteger(depth) && depth >= 0 && depth <= 512) {
      filters.max_depth = depth;
    }
  }
  if (filters.max_depth !== undefined || (filters.exclude_dirs?.length ?? 0) > 0) {
    const root = sourceRootForFilters();
    if (root) filters.base_dir = root;
  }
  return Object.keys(filters).length > 0 ? filters : undefined;
}

async function executeRename() {
  if (items.value.length === 0) {
    ElMessage.warning(t("wb.warn.addFirst", { items: itemNoun.value }));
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
    ElMessage.warning(t("wb.warn.cleanRegex"));
    return;
  }
  if (rename.tab === "clean" && rename.cleanMode === "split_template") {
    if (!rename.splitDelimiter) {
      ElMessage.warning(t("wb.warn.splitDelimiter"));
      return;
    }
    if (!rename.splitTemplate.trim()) {
      ElMessage.warning(t("wb.warn.splitTemplate"));
      return;
    }
  }
  if (rename.numbering.enabled && rename.numbering.seed.trim().length > 64) {
    ElMessage.warning(t("wb.warn.seedLength"));
    return;
  }
  const rules = currentRules.value;
  if (rules.length === 0) {
    ElMessage.warning(t("wb.warn.noRules"));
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
    ElMessage.warning(t("wb.warn.conflicts", { n: blockerCount.value }));
    return;
  }
  if (preview.summary.ready === 0) {
    ElMessage.info(t("wb.info.noRenameItems"));
    return;
  }
  const actionLabel =
    rename.saveMode === "move"
      ? t("wb.result.actionMove")
      : rename.saveMode === "copy"
        ? t("wb.result.actionCopy")
        : t("wb.result.actionRename");
  const sampleSuffix = sampleReduced.value
    ? t("wb.confirm.sampleSuffix", { notice: sampleNotice.value })
    : "";
  const targetSuffix =
    rename.saveMode === "inplace"
      ? ""
      : t("wb.confirm.targetSuffix", { dir: rename.saveDir.trim() });
  try {
    await ElMessageBox.confirm(
      t("wb.confirm.renameMsg", {
        n: preview.summary.ready,
        action: actionLabel,
        sample: sampleSuffix,
        target: targetSuffix,
      }),
      t("wb.confirm.renameTitle"),
      {
        confirmButtonText: t("wb.confirm.renameOk"),
        cancelButtonText: t("wb.confirm.renameCancel"),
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
      resultText.value = t("wb.result.done", {
        n: job.summary.done ?? 0,
        action: actionLabel,
        unchanged: job.summary.unchanged
          ? t("wb.result.unchangedSuffix", { n: job.summary.unchanged })
          : "",
      });
      ElMessage.success(resultText.value);
      items.value = [];
      resetListOrder();
      preview.overrides = {};
    } else if (job.state === "partial") {
      resultText.value = t("wb.result.partial", {
        done: job.summary.done ?? 0,
        failed: job.summary.failed ?? 0,
      });
      ElMessage.warning(resultText.value);
    } else {
      resultText.value = t("wb.result.failed", { n: job.summary.failed ?? 0 });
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
    ElMessage.warning(t("wb.warn.addFirstTime", { items: itemNoun.value }));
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
    ElMessage.warning(t("wb.warn.pickTime"));
    return;
  }
  if (preview.loading || preview.rows.length === 0) {
    await runLivePreview();
  }
  if (preview.summary.error > 0) {
    ElMessage.warning(t("wb.warn.noTimeItems", { n: preview.summary.error }));
    return;
  }
  if (preview.summary.ready === 0) {
    ElMessage.info(t("wb.info.noTimeItems"));
    return;
  }
  try {
    const sampleSuffix = sampleReduced.value
      ? t("wb.confirm.sampleSuffix", { notice: sampleNotice.value })
      : "";
    await ElMessageBox.confirm(
      t("wb.confirm.timeMsg", {
        n: preview.summary.ready,
        items: itemNoun.value,
        sample: sampleSuffix,
      }),
      t("wb.confirm.timeTitle"),
      {
        confirmButtonText: t("wb.confirm.timeOk"),
        cancelButtonText: t("wb.confirm.cancel"),
        type: "warning",
      },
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
    resultText.value = t("wb.info.timeDone", {
      n: applied.updated,
      failed: applied.failed.length
        ? t("wb.info.timeDoneFailed", { n: applied.failed.length })
        : "",
    });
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

const EXTRACT_FORMATS = computed(() => [
  {
    value: "csv",
    label: t("wb.extract.format.csv"),
    hint: t("wb.extract.hint.csv"),
  },
  {
    value: "txt",
    label: t("wb.extract.format.txt"),
    hint: t("wb.extract.hint.txt"),
  },
  {
    value: "xlsx",
    label: t("wb.extract.format.xlsx"),
    hint: t("wb.extract.hint.xlsx"),
  },
]);

const extract = reactive({
  includeExtension: true,
  includePath: false,
  includeCreated: false,
  includeModified: false,
  fileName: t("wb.extract.defaultFileName"),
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
    EXTRACT_FORMATS.value.find((item) => item.value === extract.format)?.hint ??
    EXTRACT_FORMATS.value[0].hint,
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
    ElMessage.warning(t("wb.warn.addFirstExtract", { items: itemNoun.value }));
    return;
  }
  if (!extract.outputDir.trim()) {
    ElMessage.warning(t("wb.warn.extractOutput"));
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
      file_name:
        extract.fileName.trim() ||
        (isFolderMode.value ? t("wb.extract.defaultFolderName") : t("wb.extract.defaultFileName")),
      format,
      filters: extractFilters(),
    });
    extractResult.value = result;
    const sampleSuffix = sampleReduced.value
      ? t("wb.info.extractDoneSample", { notice: sampleNotice.value })
      : "";
    resultText.value = t("wb.info.extractDone", {
      n: result.count,
      format: extractFormatFromFile(result.file),
      sample: sampleSuffix,
    });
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
    ElMessage.success(t("wb.info.copied", { label }));
  } catch {
    ElMessage.warning(t("wb.warn.copyFailed"));
  }
}

async function openOutputFolder() {
  if (!extractResult.value) return;
  const folder = extractResult.value.file.replace(/[\\/][^\\/]+$/, "");
  const bridge = window.renamehubDesktop;
  if (bridge?.openFolder) {
    const result = await bridge.openFolder(folder);
    if (result) ElMessage.error(t("wb.warn.openFolderFailed", { error: result }));
  } else {
    await copyText(folder, t("wb.label.dirPath"));
  }
}

/* ------------------------------ mkdir flow -------------------------- */

const mkdir = reactive({
  parent: "",
  kind: "folder" as "folder" | "file",
  name: t("wb.mkdir.defaultName"),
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
    ElMessage.warning(t("wb.warn.mkdirParent"));
    return;
  }
  await refreshMkdirPreview();
  if (mkdirPreview.value.length === 0) {
    ElMessage.warning(t("wb.warn.mkdirParams"));
    return;
  }
  const itemLabel = mkdir.kind === "file" ? t("wb.mkdir.file") : t("wb.mkdir.folder");
  const readyCount = mkdirPreview.value.filter((entry) => !entry.exists).length;
  if (readyCount === 0) {
    ElMessage.info(t("wb.info.mkdirExists", { item: itemLabel }));
    return;
  }
  try {
    await ElMessageBox.confirm(
      t("wb.confirm.mkdirMsg", {
        parent: mkdir.parent.trim(),
        n: readyCount,
        item: itemLabel,
      }),
      t("wb.confirm.mkdirTitle", { item: itemLabel }),
      {
        confirmButtonText: t("wb.confirm.mkdirOk", { item: itemLabel }),
        cancelButtonText: t("wb.confirm.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  applying.value = true;
  try {
    const result = await makeFolders(mkdirRequest(false));
    resultText.value = t("wb.info.mkdirDone", {
      n: result.created?.length ?? 0,
      item: itemLabel,
      existing: result.existing?.length
        ? t("wb.info.mkdirExisting", { n: result.existing.length })
        : "",
    });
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
  assistant.applied = false;
  assistant.appliedRules = [];
  ruleOrder.value = [];
  ruleDisabled.value = [];
  ElMessage.success(t("wb.info.presetApplied", { name: preset.name }));
  void router.replace({ name: "files" });
}

const activePreset = computed(
  () => RULE_PRESETS.find((preset) => preset.name === presetName.value) || null,
);

// The single source of truth shown to the user: what will actually run.
// A template simply fills this list with its pre-configured rules.
const RULE_STATE_STORAGE_KEY = "renamehub.ruleState.v1";

function readStoredRuleState(): { order: string[]; disabled: string[] } {
  try {
    const raw = localStorage.getItem(RULE_STATE_STORAGE_KEY);
    if (!raw) return { order: [], disabled: [] };
    const parsed = JSON.parse(raw) as Record<string, { order?: unknown; disabled?: unknown }>;
    const entry = parsed?.[mode.value];
    const order = Array.isArray(entry?.order)
      ? entry.order.filter((item): item is string => typeof item === "string")
      : [];
    const disabled = Array.isArray(entry?.disabled)
      ? entry.disabled.filter((item): item is string => typeof item === "string")
      : [];
    return { order, disabled };
  } catch {
    return { order: [], disabled: [] };
  }
}

function writeStoredRuleState() {
  try {
    const raw = localStorage.getItem(RULE_STATE_STORAGE_KEY);
    const parsed = raw ? (JSON.parse(raw) as Record<string, unknown>) : {};
    parsed[mode.value] = { order: ruleOrder.value, disabled: ruleDisabled.value };
    localStorage.setItem(RULE_STATE_STORAGE_KEY, JSON.stringify(parsed));
  } catch {
    // Private mode or blocked storage: keep the in-memory order only.
  }
}

const storedRuleState = readStoredRuleState();
const ruleOrder = ref<string[]>(storedRuleState.order);
const ruleDisabled = ref<string[]>(storedRuleState.disabled);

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
    return t("wb.rules.sourceTemplate", { name: presetName.value });
  }
  if (assistant.applied && assistant.appliedRules.length > 0) {
    return t("wb.rules.sourceAssistant");
  }
  return currentRuleItems.value.length > 0 ? t("wb.rules.sourceManual") : t("wb.rules.sourceNone");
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

const ruleDragKey = ref("");
const ruleDragOverKey = ref("");

function onRuleDragStart(event: DragEvent, key: string) {
  if (!orderedManualEntries.value.some((entry) => entry.key === key)) {
    event.preventDefault();
    return;
  }
  ruleDragKey.value = key;
  ruleDragOverKey.value = "";
  if (event.dataTransfer) {
    event.dataTransfer.effectAllowed = "move";
    event.dataTransfer.setData("text/plain", key);
  }
}

function onRuleDragOver(event: DragEvent, key: string) {
  if (!ruleDragKey.value || ruleDragKey.value === key) return;
  event.preventDefault();
  if (event.dataTransfer) event.dataTransfer.dropEffect = "move";
  if (ruleDragOverKey.value !== key) ruleDragOverKey.value = key;
}

function onRuleDragLeave(event: DragEvent, key: string) {
  const next = event.relatedTarget as Node | null;
  const current = event.currentTarget as HTMLElement | null;
  if (next && current?.contains(next)) return;
  if (ruleDragOverKey.value === key) ruleDragOverKey.value = "";
}

function reorderRuleKey(dragKey: string, targetKey: string) {
  if (!dragKey || dragKey === targetKey) return;
  const keys = orderedManualEntries.value.map((entry) => entry.key);
  const from = keys.indexOf(dragKey);
  const to = keys.indexOf(targetKey);
  if (from < 0 || to < 0) return;
  const [moved] = keys.splice(from, 1);
  // Inserting at the original target index places the dragged rule after the
  // target when moving down, and before it when moving up.
  keys.splice(to, 0, moved);
  ruleOrder.value = keys;
}

function onRuleDrop(event: DragEvent, targetKey: string) {
  if (!ruleDragKey.value) return;
  event.preventDefault();
  const dragKey = ruleDragKey.value;
  ruleDragKey.value = "";
  ruleDragOverKey.value = "";
  reorderRuleKey(dragKey, targetKey);
}

function onRuleDragEnd() {
  ruleDragKey.value = "";
  ruleDragOverKey.value = "";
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
  assistant.applied = false;
  assistant.appliedRules = [];
  ruleOrder.value = [];
  ruleDisabled.value = [];
  rename.tab = "templates";
  if (items.value.length === 0) {
    ElMessage.success(t("wb.info.presetAppliedAdd", { name: preset.name }));
    return;
  }
  ElMessage.success(t("wb.info.presetApplied", { name: preset.name }));
  void runLivePreview();
}

/* --------------------------- row drag sort --------------------------- */

function reorderItemPath(dragPath: string, targetPath: string) {
  if (!dragPath || dragPath === targetPath) return;
  const next = items.value.slice();
  const from = next.findIndex((item) => item.path === dragPath);
  const to = next.findIndex((item) => item.path === targetPath);
  if (from < 0 || to < 0) return;
  const [moved] = next.splice(from, 1);
  next.splice(to, 0, moved);
  items.value = next;
}

function onRowDragStart(event: DragEvent, path: string) {
  if (sortMode.value !== "manual") return;
  rowDragPath.value = path;
  rowDragOverPath.value = "";
  if (event.dataTransfer) {
    event.dataTransfer.effectAllowed = "move";
    event.dataTransfer.setData("text/plain", path);
  }
}

function onRowDragOver(event: DragEvent, path: string) {
  if (!rowDragPath.value || rowDragPath.value === path) return;
  event.preventDefault();
  event.stopPropagation();
  if (event.dataTransfer) event.dataTransfer.dropEffect = "move";
  if (rowDragOverPath.value !== path) rowDragOverPath.value = path;
}

function onRowDragDrop(event: DragEvent, path: string) {
  if (!rowDragPath.value) return;
  event.preventDefault();
  event.stopPropagation();
  const dragPath = rowDragPath.value;
  rowDragPath.value = "";
  rowDragOverPath.value = "";
  reorderItemPath(dragPath, path);
}

function onRowDragEnd() {
  rowDragPath.value = "";
  rowDragOverPath.value = "";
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
  loadingList.value = true;
  try {
    const { entries, hasMore } = await loadDirectoryPages(path);
    if (hasMore) {
      ElMessage.warning(t("wb.warn.listTruncated", { n: PATH_LOAD_LIMIT }));
    }
    if (isMixed.value) {
      const all: BatchItem[] = entries.map((entry) => batchItemFromEntry(entry));
      addBatchItems(all);
    } else if (isFolderMode.value) {
      const folders: BatchItem[] = entries
        .filter((entry) => entry.is_directory)
        .map((entry) => batchItemFromEntry(entry, true));
      addBatchItems(folders);
    } else {
      const files: BatchItem[] = entries
        .filter((entry) => !entry.is_directory)
        .map((entry) => batchItemFromEntry(entry, false));
      addBatchItems(files);
    }
  } catch {
    // Ignore missing path hints.
  } finally {
    loadingList.value = false;
  }
}

onMounted(async () => {
  try {
    const home = await getHomeDirectory();
    homePath.value = home.path;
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
    rename.insertAt,
    rename.insertTarget,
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
    rename.filterMaxDepth,
    rename.filterExcludeDirs,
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
    rename.cleanDateSource,
    rename.cleanDateTimezone,
    rename.cleanDateFormat,
    rename.cleanDatePosition,
    rename.cleanDateSeparator,
    rename.scriptSource,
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
    writeStoredRuleState();
    preview.overrides = {};
    scheduleLivePreview();
  },
  { deep: true },
);

// Applying, replacing or clearing AI rules changes the current rule set, so
// refresh the live preview through the same debounced path as manual edits.
watch(
  () => [assistant.applied, assistant.appliedRules],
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
    if (
      isExtract.value &&
      resultText.value &&
      (resultText.value.startsWith("已导出") || resultText.value.startsWith("Exported"))
    ) {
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
  liveResizeObserver?.disconnect();
  liveResizeObserver = null;
  if (liveScrollFrame) {
    window.cancelAnimationFrame(liveScrollFrame);
    liveScrollFrame = 0;
  }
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
            <h1>{{ isMkdir ? t("wb.item.folder") : itemNoun }} <span class="count">{{ isMkdir ? mkdirPreview.length : items.length }}</span></h1>
            <span v-if="isMkdir && mkdir.parent" class="center-sub" :title="mkdir.parent">{{ mkdir.parent }}</span>
            <span v-else-if="!isMkdir && items.length > 0" class="center-sub">{{ t("wb.center.summary", { count: items.length }) }}</span>
          </div>
          <div class="center-actions">
            <template v-if="!isMkdir">
              <label class="subfolder-toggle" :title="t('wb.subfolder')">
                <el-checkbox v-model="includeSubfolders" size="small" />
                <span>{{ t("wb.subfolder") }}</span>
              </label>
              <el-tooltip :content="t('wb.action.clear')" placement="bottom">
                <el-button :icon="Delete" :disabled="items.length === 0" :aria-label="t('wb.action.clear')" @click="clearItems" />
              </el-tooltip>
              <el-tooltip v-if="!isFolderMode" :content="t('wb.action.addFile')" placement="bottom">
                <el-button :icon="Plus" :aria-label="t('wb.action.addFile')" @click="openBrowser('file')" />
              </el-tooltip>
              <el-tooltip :content="isFolderMode || isMixed ? t('wb.action.addFolder') : t('wb.action.addFolderFiles')" placement="bottom">
                <el-button :icon="FolderAdd" :aria-label="isFolderMode || isMixed ? t('wb.action.addFolder') : t('wb.action.addFolderFiles')" @click="openBrowser(isFolderMode || isMixed ? 'folder' : 'folder-files')" />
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
            {{ t("wb.action.undo") }}
          </el-button>
          <el-button v-if="lastJob" size="small" text @click="router.push({ name: 'jobs', query: { job: lastJob.id } })">{{ t("wb.action.jobDetail") }}</el-button>
          <button type="button" class="banner-close" :aria-label="t('wb.action.closeBanner')" @click="resultText = ''">×</button>
        </div>

        <div v-if="isExtract && extractResult" class="result-banner is-info">
          <el-icon><Document /></el-icon>
          <span class="extract-format-tag">{{ extractResultFormat }}</span>
          <span class="extract-file" :title="extractResult.file">{{ t("wb.extract.exported", { count: extractResult.count, file: extractResult.file }) }}</span>
          <el-button size="small" :icon="CopyDocument" @click="copyText(extractResult.file, t('wb.label.filePath'))">{{ t("wb.action.copyPath") }}</el-button>
          <el-button size="small" @click="openOutputFolder">{{ t("wb.action.openFolder") }}</el-button>
        </div>

        <!-- sort & sampling toolbar: drives list, live preview, execute and export -->
        <div v-if="!isMkdir && items.length > 0" class="list-toolbar">
          <div class="list-toolbar-main">
            <label class="toolbar-label" for="sortMode">{{ t("wb.sort.label") }}</label>
            <select id="sortMode" v-model="sortMode" class="toolbar-select" :aria-label="t('wb.sort.aria')">
              <option v-for="option in SORT_MODES" :key="option.value" :value="option.value">{{ option.label }}</option>
            </select>
            <label class="toolbar-label" for="sampleCount">{{ t("wb.sample.label") }}</label>
            <input
              id="sampleCount"
              v-model="sampleInput"
              type="text"
              class="toolbar-input"
              inputmode="numeric"
              :placeholder="t('wb.sample.placeholder')"
              :aria-label="t('wb.sample.aria')"
              :title="t('wb.sample.title')"
            />
            <span class="toolbar-hint">{{ t("wb.sample.hint") }}</span>
          </div>
          <div class="list-toolbar-status">
            <span v-if="sampleNotice" class="sample-notice">{{ sampleNotice }}</span>
            <span v-else-if="sampleInvalidNotice" class="sample-notice is-warning">{{ sampleInvalidNotice }}</span>
          </div>
        </div>

        <!-- live preview summary (rename / time / extract) -->
        <div v-if="!isMkdir && items.length > 0" class="live-bar" :class="{ 'is-loading': preview.loading }">
          <div class="preview-summary">
            <span class="summary-pill is-ready">{{ preview.summary.ready }} {{ isTime ? t("wb.live.readyTime") : isExtract ? t("wb.live.readyExtract") : t("wb.live.readyRename") }}</span>
            <span v-if="preview.summary.unchanged" class="summary-pill is-muted">{{ preview.summary.unchanged }} {{ t("wb.live.unchanged") }}</span>
            <span v-if="preview.summary.conflict" class="summary-pill is-conflict">{{ preview.summary.conflict }} {{ t("wb.live.conflict") }}</span>
            <span v-if="preview.summary.error" class="summary-pill is-error">{{ preview.summary.error }} {{ t("wb.live.error") }}</span>
            <span v-if="preview.summary.skipped" class="summary-pill is-muted">{{ preview.summary.skipped }} {{ t("wb.live.skipped") }}</span>
            <span v-if="preview.loading" class="live-loading"><el-icon class="is-loading"><Loading /></el-icon>{{ t("wb.live.loading") }}</span>
          </div>
          <div v-if="preview.error" class="live-error">
            <el-icon><Warning /></el-icon>
            <span>{{ preview.error }}</span>
          </div>
          <!-- SEL-007: protected system locations are allowed but must stand out. -->
          <div
            v-if="activeWarnings.length > 0"
            class="protected-warning"
            role="alert"
            data-testid="protected-warning"
          >
            <el-icon><Warning /></el-icon>
            <div class="protected-warning-body">
              <strong>{{ t("wb.warn.protectedTitle") }}</strong>
              <span>{{ t("wb.warn.protectedBody") }}</span>
              <div class="protected-warning-paths">
                <code v-for="(path, index) in protectedWarningPaths" :key="index" class="protected-path">{{ path }}</code>
                <span v-if="protectedWarningTotal > protectedWarningPaths.length" class="protected-more">…</span>
              </div>
            </div>
          </div>
          <div v-if="isRename && preview.rules.length > 0" class="preview-rules">
            <span class="preview-rules-label">{{ t("wb.live.rulesLabel") }}</span>
            <span v-for="(rule, index) in preview.rules" :key="index" class="rule-chip">
              <span class="rule-chip-index">{{ index + 1 }}</span>
              <RuleSummary :rule="rule" />
            </span>
            <span class="preview-rules-source">{{ t("wb.live.rulesSource", { source: preview.ruleSource }) }}</span>
          </div>
          <div v-else-if="isRename && !preview.loading && preview.rules.length === 0" class="live-hint">
            {{ t("wb.live.noRulesHint") }}
          </div>
        </div>

        <!-- mkdir preview list -->
        <template v-if="isMkdir">
          <div v-if="mkdirPreview.length === 0" class="empty-zone is-mkdir">
            <span class="empty-art"><el-icon><FolderAdd /></el-icon></span>
            <strong>{{ t("wb.empty.mkdirTitle") }}</strong>
            <p>{{ t("wb.empty.mkdirBody") }}</p>
          </div>
          <div v-else class="batch-table">
            <div class="batch-row is-head">
              <span class="col-index">#</span>
              <span class="col-name">{{ t("wb.mkdir.colName") }}</span>
              <span class="col-path">{{ t("wb.mkdir.colPath") }}</span>
              <span class="col-status">{{ t("wb.mkdir.colStatus") }}</span>
            </div>
            <div v-for="(entry, index) in mkdirPreview" :key="entry.name" class="batch-row">
              <span class="col-index">{{ index + 1 }}</span>
              <span class="col-name"><el-icon class="row-icon"><Folder /></el-icon>{{ entry.name }}</span>
              <span class="col-path" :title="mkdir.parent">{{ mkdir.parent }}</span>
              <span class="col-status">
                <span class="status-tag" :class="entry.exists ? 'is-info' : 'is-success'">{{ entry.exists ? t("wb.mkdir.exists") : t("wb.mkdir.pending") }}</span>
              </span>
            </div>
          </div>
        </template>

        <!-- live batch list with inline new names -->
        <template v-else>
          <div v-if="items.length === 0" class="empty-zone" :class="{ 'is-dragging': dragging }" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <span class="empty-art"><el-icon><component :is="isFolderMode ? FolderOpened : isMixed ? FolderChecked : Document" /></el-icon></span>
            <strong>{{ loadingList ? t("wb.empty.loading") : t("wb.empty.dropTitle", { items: itemNoun }) }}</strong>
            <p>
              {{ isFolderMode ? t("wb.empty.body.folder") : isMixed ? t("wb.empty.body.mixed") : t("wb.empty.body.file") }}
              {{ isExtract ? t("wb.empty.body.extract", { format: extractFormatLabel }) : isTime ? t("wb.empty.body.time") : isMixed ? t("wb.empty.body.mixedRename") : t("wb.empty.body.rename") }}
            </p>
            <div class="empty-actions">
              <el-button v-if="!isFolderMode" type="primary" plain :icon="Plus" @click="openBrowser('file')">{{ t("wb.empty.addFile") }}</el-button>
              <el-button type="primary" plain :icon="FolderAdd" @click="openBrowser(isFolderMode || isMixed ? 'folder' : 'folder-files')">
                {{ isFolderMode || isMixed ? t("wb.empty.addFolder") : t("wb.empty.addFolderFiles") }}
              </el-button>
            </div>
          </div>
          <div v-else ref="liveScrollRef" class="batch-table live-table" :class="{ 'is-dragging': dragging }" @scroll.passive="onLiveScroll" @dragover="onDragOver" @dragleave="onDragLeave" @drop="onDrop">
            <div ref="liveHeadRef" class="batch-row is-head live-row">
              <span class="col-index">#</span>
              <span class="col-old">{{ t("wb.col.old") }}</span>
              <span v-if="isTime" class="col-current">{{ t("wb.col.current") }}</span>
              <span v-if="isTime" class="col-new">{{ t("wb.col.newTime") }}</span>
              <span v-else-if="isExtract" class="col-new">{{ t("wb.col.extract") }}</span>
              <span v-else class="col-new">{{ t("wb.col.newName") }}</span>
              <span class="col-status">{{ t("wb.col.status") }}</span>
              <span class="col-action">{{ t("wb.col.action") }}</span>
            </div>
            <div class="virtual-spacer" :style="{ height: `${virtualRange.totalHeight}px` }">
              <div class="virtual-window" :style="{ transform: `translate3d(0, ${virtualRange.offset}px, 0)` }">
                <div
                  v-for="(item, index) in visibleLiveItems"
                  :key="item.path"
                  class="batch-row live-row preview-row"
                  :class="[previewRowClass(item.path), { 'is-row-dragging': rowDragPath === item.path, 'is-row-drag-over': rowDragOverPath === item.path }]"
                  :data-row-index="virtualRange.start + index"
                  :data-row-number="virtualRange.start + index + 1"
                  :style="{ height: `${VIRTUAL_ROW_HEIGHT}px` }"
                  @dragover="onRowDragOver($event, item.path)"
                  @drop="onRowDragDrop($event, item.path)"
                >
                  <span class="col-index">{{ virtualRange.start + index + 1 }}</span>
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
                    <span v-else-if="preview.loading" class="status-reason">{{ t("wb.reason.loading") }}</span>
                  </span>
                  <span class="col-action">
                    <el-tooltip v-if="sortMode === 'manual'" :content="t('wb.action.dragRow')" placement="top">
                      <button
                        type="button"
                        class="row-drag"
                        draggable="true"
                        :aria-label="t('wb.action.dragRow')"
                        @dragstart.stop="onRowDragStart($event, item.path)"
                        @dragend.stop="onRowDragEnd"
                      >⋮⋮</button>
                    </el-tooltip>
                    <el-tooltip :content="t('wb.action.remove')" placement="top">
                      <button type="button" class="row-remove" :aria-label="t('wb.action.remove')" @click="removeItem(item.path)">
                        <el-icon><Delete /></el-icon>
                      </button>
                    </el-tooltip>
                  </span>
                </div>
              </div>
            </div>
          </div>
        </template>
      </section>

      <aside class="tool-panel">
        <div class="panel-head">
          <div class="panel-title">
            <el-icon><component :is="isMkdir ? FolderAdd : isExtract ? Download : isTime ? Clock : VideoPlay" /></el-icon>
            <span>{{ isMkdir ? t("wb.panel.mkdir") : isExtract ? t("wb.panel.extract") : isTime ? t("wb.panel.time", { items: itemNoun }) : t("wb.panel.workbench") }}</span>
          </div>
          <button
            v-if="isRename"
            type="button"
            class="panel-ai-entry"
            :class="{ 'is-active': assistant.open }"
            :aria-expanded="assistant.open"
            aria-controls="aiAssistantPanel"
            @click="toggleAssistant"
          >
            <el-icon><MagicStick /></el-icon>
            <span>{{ t("wb.ai.entry") }}</span>
          </button>
          <el-tooltip v-if="isRename" :content="t('wb.panel.reset')" placement="bottom">
            <button type="button" class="panel-reset" :aria-label="t('wb.panel.reset')" @click="resetRenamePanel">
              <el-icon><Refresh /></el-icon>
            </button>
          </el-tooltip>
        </div>

        <!-- Rename workbench -->
        <template v-if="isRename">
          <div v-if="assistant.open" id="aiAssistantPanel" class="ai-panel">
            <div class="ai-panel-head">
              <span class="ai-panel-title">
                <el-icon><MagicStick /></el-icon>
                {{ t("wb.ai.title") }}
              </span>
              <span class="ai-panel-badge">{{ t("wb.ai.localBadge") }}</span>
              <button type="button" class="ai-panel-close" :aria-label="t('wb.ai.close')" :title="t('wb.ai.close')" @click="assistant.open = false">×</button>
            </div>
            <p class="p-hint ai-panel-hint">{{ t("wb.ai.hint") }}</p>
            <el-input
              id="aiInstruction"
              v-model="assistant.instruction"
              type="textarea"
              :rows="3"
              resize="none"
              :maxlength="ASSISTANT_MAX_INSTRUCTION"
              :placeholder="t('wb.ai.placeholder')"
              @keydown.ctrl.enter.prevent="generateAssistantRules"
            />
            <div class="ai-examples">
              <span class="ai-examples-label">{{ t("wb.ai.examples") }}</span>
              <button
                v-for="example in assistantExamples"
                :key="example"
                type="button"
                class="ai-example-chip"
                @click="useAssistantExample(example)"
              >
                {{ example }}
              </button>
            </div>
            <div class="ai-actions">
              <el-button
                type="primary"
                size="small"
                :icon="MagicStick"
                :disabled="!assistant.instruction.trim()"
                @click="generateAssistantRules"
              >
                {{ assistant.result ? t("wb.ai.regenerate") : t("wb.ai.generate") }}
              </el-button>
              <el-button size="small" :disabled="!assistant.result?.ok" @click="applyAssistantRules">
                {{ t("wb.ai.apply") }}
              </el-button>
              <el-button size="small" :disabled="!assistant.instruction && !assistant.result && !assistant.applied" @click="clearAssistant">
                {{ t("wb.ai.clear") }}
              </el-button>
            </div>
            <p class="ai-privacy">
              <el-icon><Lock /></el-icon>
              <span>{{ t("wb.ai.privacy") }} · {{ t("wb.ai.remoteNote") }}</span>
            </p>
            <p v-if="assistant.error" class="ai-error" role="alert">{{ assistant.error }}</p>
            <p v-if="!assistant.result && !assistant.error" class="p-hint ai-empty">{{ t("wb.ai.empty") }}</p>
            <div v-if="assistant.result" class="ai-result">
              <template v-if="assistant.result.ok">
                <div class="ai-result-head">
                  <span class="ai-result-title">{{ t("wb.ai.rulesTitle") }} · {{ t("wb.ai.ruleCount", { n: assistant.result.rules.length }) }}</span>
                  <span v-if="assistantResultApplied" class="ai-applied-tag">{{ t("wb.ai.appliedTag") }}</span>
                  <span v-else-if="assistant.applied" class="ai-pending-note">{{ t("wb.ai.notApplied") }}</span>
                </div>
                <div class="ai-rule-list">
                  <div v-for="(rule, index) in assistant.result.rules" :key="`g${index}`" class="ai-rule-row">
                    <span class="rule-chip-index">{{ index + 1 }}</span>
                    <RuleSummary :rule="rule" />
                  </div>
                </div>
                <div class="ai-explain">
                  <span class="ai-explain-title">{{ t("wb.ai.explainTitle") }}</span>
                  <ol>
                    <li v-for="(line, index) in assistant.result.explanations" :key="`e${index}`">{{ line }}</li>
                  </ol>
                </div>
                <p v-for="(note, index) in assistant.result.notes" :key="`n${index}`" class="p-hint">{{ note }}</p>
              </template>
              <template v-else>
                <p class="ai-error" role="alert">{{ t("wb.ai.error") }}：{{ assistant.result.error }}</p>
                <div class="ai-suggestions">
                  <span class="ai-explain-title">{{ t("wb.ai.suggestions") }}</span>
                  <button
                    v-for="example in assistant.result.suggestions"
                    :key="example"
                    type="button"
                    class="ai-example-chip"
                    @click="useAssistantExample(example)"
                  >
                    {{ example }}
                  </button>
                </div>
              </template>
            </div>
            <div v-if="assistant.applied && assistant.appliedRules.length > 0" class="ai-applied">
              <div class="ai-result-head">
                <span class="ai-result-title">{{ t("wb.ai.appliedRulesTitle") }} · {{ t("wb.ai.ruleCount", { n: assistant.appliedRules.length }) }}</span>
                <button type="button" class="btn-link" @click="unapplyAssistantRules">{{ t("wb.ai.clear") }}</button>
              </div>
              <div class="ai-rule-list">
                <div v-for="(rule, index) in assistant.appliedRules" :key="`a${index}`" class="ai-rule-row">
                  <span class="rule-chip-index">{{ index + 1 }}</span>
                  <RuleSummary :rule="rule" />
                </div>
              </div>
            </div>
          </div>
          <div v-if="presetName" class="preset-banner">
            <el-icon><InfoFilled /></el-icon>
            <span>{{ t("wb.panel.presetBanner", { name: presetName }) }}</span>
            <button type="button" class="banner-close" @click="clearPreset">×</button>
          </div>
          <div class="panel-tabs" role="tablist" :aria-label="t('wb.panel.tabsAria')">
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
              <span class="current-rules-label">{{ t("wb.rules.current") }}</span>
              <span class="current-rules-source">{{ currentRuleSource }}</span>
              <span class="current-rules-count">{{ t("wb.rules.count", { n: currentRules.length }) }}</span>
            </div>
            <div v-if="currentRuleItems.length > 0" class="current-rules-list">
              <span
                v-for="(item, index) in currentRuleItems"
                :key="item.key"
                class="rule-chip"
                :class="{
                  'is-disabled': item.disabled,
                  'is-dragging': ruleDragKey === item.key,
                  'is-drag-over': ruleDragOverKey === item.key && ruleDragKey !== item.key,
                }"
                :draggable="item.editable"
                :title="item.editable ? t('wb.rules.dragHint') : undefined"
                @dragstart="onRuleDragStart($event, item.key)"
                @dragover="onRuleDragOver($event, item.key)"
                @dragleave="onRuleDragLeave($event, item.key)"
                @drop="onRuleDrop($event, item.key)"
                @dragend="onRuleDragEnd"
              >
                <el-checkbox
                  v-if="item.editable"
                  :model-value="!item.disabled"
                  size="small"
                  :aria-label="item.disabled ? t('wb.rules.enable') : t('wb.rules.disable')"
                  @change="toggleRuleDisabled(item.key)"
                />
                <span class="rule-chip-index">{{ index + 1 }}</span>
                <RuleSummary :rule="item.rule" />
                <span v-if="item.disabled" class="rule-disabled-tag">{{ t("wb.rules.disabledTag") }}</span>
                <span v-if="item.editable" class="rule-order-actions">
                  <button
                    type="button"
                    class="rule-order-button"
                    :disabled="index === 0"
                    :aria-label="t('wb.rules.moveUp')"
                    :title="t('wb.rules.moveUp')"
                    @click="moveRuleKey(item.key, -1)"
                  >
                    ↑
                  </button>
                  <button
                    type="button"
                    class="rule-order-button"
                    :disabled="index === currentRuleItems.length - 1"
                    :aria-label="t('wb.rules.moveDown')"
                    :title="t('wb.rules.moveDown')"
                    @click="moveRuleKey(item.key, 1)"
                  >
                    ↓
                  </button>
                </span>
              </span>
            </div>
            <p v-else class="current-rules-empty">{{ t("wb.rules.empty") }}</p>
          </div>

          <div class="panel-scroll">
            <div v-if="rename.tab === 'templates'" class="panel-section template-panel">
              <p class="p-hint">
                {{ t("wb.templates.hint") }}
              </p>
              <div v-if="activePreset" class="template-active">
                <div class="template-active-head">
                  <strong>{{ t("wb.rules.templateActive", { name: activePreset.name }) }}</strong>
                  <button type="button" class="btn-link" @click="clearPreset">{{ t("wb.rules.templateCancel") }}</button>
                </div>
                <div class="template-active-rules">
                  <span v-for="(rule, index) in activePreset.rules" :key="index" class="rule-chip">
                    <span class="rule-chip-index">{{ index + 1 }}</span>
                    <RuleSummary :rule="rule" />
                  </span>
                </div>
                <div class="template-active-actions">
                  <el-button type="primary" plain size="small" :loading="preview.loading" @click="runLivePreview">{{ t("wb.rules.templateRefresh") }}</el-button>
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
                  <span class="template-item-cta">{{ presetName === preset.name ? t("wb.rules.templateReuse") : t("wb.rules.templateUse") }}</span>
                </button>
              </div>
            </div>

            <div v-else-if="rename.tab === 'custom'" class="panel-section">
              <label class="p-label" for="customName">{{ t("wb.field.newName") }}</label>
              <el-input
                id="customName"
                v-model="rename.customName"
                type="textarea"
                :rows="3"
                resize="none"
                :placeholder="t('wb.field.newNamePlaceholder')"
              />
              <p class="p-hint">
                {{ t("wb.field.varsHint") }}
              </p>
              <label class="p-check">
                <el-checkbox v-model="rename.numbering.onlyNumber" :disabled="!rename.numbering.enabled" />
                <span>{{ t("wb.field.onlyNumber") }}</span>
              </label>
            </div>

            <div v-else-if="rename.tab === 'insert'" class="panel-section">
              <div class="p-label">{{ t("wb.field.position") }}</div>
              <div class="p-radio-row p-radio-wrap">
                <label class="p-radio"><input v-model="rename.insertPosition" type="radio" value="prefix" /><span>{{ t("wb.field.start") }}</span></label>
                <label class="p-radio"><input v-model="rename.insertPosition" type="radio" value="suffix" /><span>{{ t("wb.field.end") }}</span></label>
                <label class="p-radio"><input v-model="rename.insertPosition" type="radio" value="position" /><span>{{ t("wb.insert.atPosition") }}</span></label>
              </div>
              <template v-if="rename.insertPosition === 'position'">
                <div class="p-grid-2">
                  <div class="p-field">
                    <label class="p-label" for="insertAt">{{ t("wb.insert.index") }}</label>
                    <el-input id="insertAt" v-model="rename.insertAt" :placeholder="t('wb.insert.indexPlaceholder')" clearable />
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="insertTarget">{{ t("wb.insert.target") }}</label>
                    <el-select id="insertTarget" v-model="rename.insertTarget">
                      <el-option :label="t('wb.insert.targetStem')" value="stem" />
                      <el-option :label="t('wb.insert.targetFull')" value="full" />
                    </el-select>
                  </div>
                </div>
                <p class="p-hint">{{ t("wb.insert.hint") }}</p>
              </template>
              <label class="p-label" for="insertText">{{ t("wb.field.insertText") }}</label>
              <el-input id="insertText" v-model="rename.insertText" type="textarea" :rows="3" resize="none" :placeholder="t('wb.field.insertPlaceholder')" />
            </div>

            <div v-else-if="rename.tab === 'replace'" class="panel-section">
              <div class="p-field">
                <label class="p-label" for="findText">{{ t("wb.field.find") }}</label>
                <el-input id="findText" v-model="rename.findText" :placeholder="t('wb.field.findPlaceholder')" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="replaceText">{{ t("wb.field.replace") }}</label>
                <el-input id="replaceText" v-model="rename.replaceText" :placeholder="t('wb.field.replacePlaceholder')" clearable />
              </div>
              <label class="p-check">
                <el-checkbox v-model="rename.swapDelimiter" />
                <span>{{ t("wb.field.swapDelimiter") }}</span>
              </label>
              <div v-if="rename.swapDelimiter" class="p-field">
                <label class="p-label" for="swapSeparator">{{ t("wb.field.delimiter") }}</label>
                <el-input id="swapSeparator" v-model="rename.swapSeparator" maxlength="8" :placeholder="t('wb.field.delimiterPlaceholder')" />
                <p class="p-hint">{{ t("wb.field.swapHint") }}</p>
              </div>
            </div>

            <div v-else-if="rename.tab === 'delete'" class="panel-section">
              <div class="p-label">{{ t("wb.field.deleteMode") }}</div>
              <div class="p-radio-row">
                <label class="p-radio"><input v-model="rename.deleteMode" type="radio" value="content" /><span>{{ t("wb.field.deleteContent") }}</span></label>
                <label class="p-radio"><input v-model="rename.deleteMode" type="radio" value="position" /><span>{{ t("wb.field.deletePosition") }}</span></label>
              </div>
              <template v-if="rename.deleteMode === 'content'">
                <label class="p-label" for="deleteContent">{{ t("wb.field.deleteText") }}</label>
                <el-input id="deleteContent" v-model="rename.deleteContent" type="textarea" :rows="3" resize="none" :placeholder="t('wb.field.deleteTextPlaceholder')" />
              </template>
              <template v-else>
                <div class="p-grid-2">
                  <div class="p-field">
                    <label class="p-label" for="deleteStart">{{ t("wb.field.deleteStart") }}</label>
                    <el-input-number id="deleteStart" v-model="rename.deleteStart" :min="1" :max="9999" controls-position="right" />
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="deleteLength">{{ t("wb.field.deleteLength") }}</label>
                    <el-input-number id="deleteLength" v-model="rename.deleteLength" :min="1" :max="9999" controls-position="right" />
                  </div>
                </div>
                <p class="p-hint">{{ t("wb.field.deletePositionHint") }}</p>
              </template>
            </div>

            <div v-else-if="rename.tab === 'clean'" class="panel-section">
              <div class="p-field">
                <label class="p-label" for="cleanMode">{{ t("wb.field.cleanMode") }}</label>
                <el-select id="cleanMode" v-model="rename.cleanMode">
                  <el-option :label="t('wb.clean.stripPrefix')" value="strip_prefix" />
                  <el-option :label="t('wb.clean.stripSuffix')" value="strip_suffix" />
                  <el-option :label="t('wb.clean.trim')" value="trim" />
                  <el-option :label="t('wb.clean.parentName')" value="parent_name" />
                  <el-option :label="t('rule.type.date.label')" value="date" />
                  <el-option :label="t('wb.clean.splitTemplate')" value="split_template" />
                  <el-option :label="t('wb.clean.regex')" value="regex_replace" />
                  <el-option :label="t('rule.type.script.label')" value="script" />
                </el-select>
              </div>
              <template v-if="rename.cleanMode === 'strip_prefix' || rename.cleanMode === 'strip_suffix'">
                <p class="p-hint">
                  {{ rename.cleanMode === "strip_prefix" ? t("wb.clean.stripPrefixHint") : t("wb.clean.stripSuffixHint") }}
                </p>
                <div class="p-field">
                  <label class="p-label" for="cleanPattern">{{ t("wb.clean.patternOptional") }}</label>
                  <el-input id="cleanPattern" v-model="rename.cleanPattern" class="mono-input" :placeholder="t('wb.clean.patternPlaceholder')" clearable />
                </div>
              </template>
              <template v-else-if="rename.cleanMode === 'trim'">
                <div class="p-field">
                  <div class="p-label">{{ t("wb.clean.trimPosition") }}</div>
                  <div class="p-radio-row">
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="both" /><span>{{ t("wb.clean.both") }}</span></label>
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="start" /><span>{{ t("wb.clean.start") }}</span></label>
                    <label class="p-radio"><input v-model="rename.cleanTrimMode" type="radio" value="end" /><span>{{ t("wb.clean.end") }}</span></label>
                  </div>
                </div>
              </template>
              <template v-else-if="rename.cleanMode === 'parent_name'">
                <p class="p-hint">{{ t("wb.clean.parentHint") }}</p>
              </template>
              <template v-else-if="rename.cleanMode === 'date'">
                <div class="p-grid-2">
                  <div class="p-field">
                    <label class="p-label" for="cleanDateSource">{{ t("wb.date.source") }}</label>
                    <el-select id="cleanDateSource" v-model="rename.cleanDateSource">
                      <el-option :label="t('wb.date.sourceModified')" value="modified" />
                      <el-option :label="t('wb.date.sourceCreated')" value="created" />
                      <el-option :label="t('wb.date.sourceAccessed')" value="accessed" />
                    </el-select>
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="cleanDateTimezone">{{ t("wb.date.timezone") }}</label>
                    <el-select id="cleanDateTimezone" v-model="rename.cleanDateTimezone">
                      <el-option :label="t('wb.date.timezoneLocal')" value="local" />
                      <el-option :label="t('wb.date.timezoneUtc')" value="utc" />
                    </el-select>
                  </div>
                </div>
                <div class="p-field">
                  <label class="p-label" for="cleanDateFormat">{{ t("wb.date.format") }}</label>
                  <el-input id="cleanDateFormat" v-model="rename.cleanDateFormat" class="mono-input" placeholder="yyyyMMdd" clearable />
                </div>
                <div class="p-grid-2">
                  <div class="p-field">
                    <div class="p-label">{{ t("wb.field.position") }}</div>
                    <div class="p-radio-row">
                      <label class="p-radio"><input v-model="rename.cleanDatePosition" type="radio" value="prefix" /><span>{{ t("wb.field.start") }}</span></label>
                      <label class="p-radio"><input v-model="rename.cleanDatePosition" type="radio" value="suffix" /><span>{{ t("wb.field.end") }}</span></label>
                    </div>
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="cleanDateSeparator">{{ t("wb.date.separator") }}</label>
                    <el-input id="cleanDateSeparator" v-model="rename.cleanDateSeparator" maxlength="8" :placeholder="t('wb.field.delimiterPlaceholder')" />
                  </div>
                </div>
                <p class="p-hint">{{ t("wb.date.hint") }}</p>
              </template>
              <template v-else-if="rename.cleanMode === 'split_template'">
                <div class="p-field">
                  <label class="p-label" for="splitDelimiter">{{ t("wb.field.delimiter") }}</label>
                  <el-input id="splitDelimiter" v-model="rename.splitDelimiter" maxlength="16" :placeholder="t('wb.clean.splitDelimiterPlaceholder')" clearable />
                  <p class="p-hint">{{ t("wb.clean.splitDelimiterHint") }}</p>
                </div>
                <div class="p-field">
                  <label class="p-label" for="splitTemplate">{{ t("wb.clean.splitTemplateLabel") }}</label>
                  <el-input id="splitTemplate" v-model="rename.splitTemplate" class="mono-input" :placeholder="t('wb.clean.splitTemplatePlaceholder')" clearable />
                  <p class="p-hint">{{ t("wb.clean.splitTemplateHint") }}</p>
                </div>
                <label class="p-check">
                  <el-checkbox v-model="rename.splitTrim" />
                  <span>{{ t("wb.clean.splitTrim") }}</span>
                </label>
              </template>
              <template v-else-if="rename.cleanMode === 'script'">
                <p class="p-hint">{{ t("wb.script.hint") }}</p>
                <div class="p-field">
                  <label class="p-label" for="scriptSource">{{ t("wb.script.source") }}</label>
                  <el-input
                    id="scriptSource"
                    v-model="rename.scriptSource"
                    class="mono-input"
                    type="textarea"
                    :rows="5"
                    resize="none"
                    :placeholder="t('wb.script.placeholder')"
                  />
                  <div class="script-meta">
                    <span :class="{ 'is-over': scriptByteCount > SCRIPT_MAX_BYTES }">{{ t("wb.script.bytes", { n: scriptByteCount }) }}</span>
                    <span>{{ t("wb.script.returnNote") }}</span>
                  </div>
                  <p v-if="scriptProblem" class="p-hint is-warning" role="alert">{{ scriptProblem }}</p>
                </div>
                <div class="script-examples">
                  <span class="ai-examples-label">{{ t("wb.script.examples") }}</span>
                  <button
                    v-for="example in scriptExamples"
                    :key="example.label"
                    type="button"
                    class="ai-example-chip"
                    @click="useScriptExample(example.script)"
                  >
                    {{ example.label }}
                  </button>
                </div>
                <div class="script-docs">
                  <div class="script-docs-title">{{ t("wb.script.docsTitle") }}</div>
                  <p>{{ t("wb.script.syntax") }}</p>
                  <p>{{ t("wb.script.functions") }}</p>
                  <p>{{ t("wb.script.limits") }}</p>
                </div>
              </template>
              <template v-else>
                <div class="p-field">
                  <label class="p-label" for="cleanRegex">{{ t("wb.clean.regexLabel") }}</label>
                  <el-input id="cleanRegex" v-model="rename.cleanPattern" class="mono-input" :placeholder="t('wb.clean.regexPlaceholder')" clearable />
                </div>
                <div class="p-field">
                  <label class="p-label" for="cleanReplacement">{{ t("wb.clean.replacement") }}</label>
                  <el-input id="cleanReplacement" v-model="rename.cleanReplacement" class="mono-input" :placeholder="t('wb.clean.replacementPlaceholder')" clearable />
                </div>
                <p class="p-hint">{{ t("wb.clean.regexHint") }}</p>
                <p class="p-hint">{{ t("wb.clean.namedGroupHint") }}</p>
              </template>
            </div>

            <div v-else class="panel-section">
              <div class="p-field">
                <label class="p-label" for="importMode">{{ t("wb.import.mode") }}</label>
                <el-select id="importMode" v-model="rename.importMode">
                  <el-option :label="t('wb.import.modeList')" value="list" />
                  <el-option :label="t('wb.import.modeMap')" value="map" />
                </el-select>
              </div>
              <label class="p-label" for="importNames">{{ t("wb.import.content") }}</label>
              <el-input
                id="importNames"
                v-model="rename.importNames"
                type="textarea"
                :rows="7"
                resize="none"
                :placeholder="rename.importMode === 'map' ? t('wb.import.placeholderMap') : t('wb.import.placeholderList')"
              />
              <p class="p-hint">
                {{ t("wb.import.hint") }}
              </p>
              <p v-if="rename.importStatus" class="import-status" role="status">{{ rename.importStatus }}</p>
              <p v-if="rename.importError" class="import-error" role="alert">{{ rename.importError }}</p>
              <p v-if="importShortHint" class="p-hint is-warning" role="alert">{{ importShortHint }}</p>
              <el-button :icon="Upload" @click="importFromText">{{ t("wb.import.button") }}</el-button>
              <input ref="importFileInput" type="file" accept=".csv,.txt,.xlsx,.json,text/csv,text/plain,application/json" hidden @change="onImportFileChange" />
            </div>

            <div class="panel-divider"></div>

            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="caseMode">{{ t("wb.field.case") }}</label>
                <el-select id="caseMode" v-model="rename.caseMode">
                  <el-option :label="t('wb.case.none')" value="none" />
                  <el-option :label="t('wb.case.lower')" value="lower" />
                  <el-option :label="t('wb.case.upper')" value="upper" />
                  <el-option :label="t('wb.case.title')" value="title" />
                  <el-option :label="t('wb.case.capitalize')" value="capitalize" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="chineseMode">{{ t("wb.field.chinese") }}</label>
                <el-select id="chineseMode" v-model="rename.chineseMode">
                  <el-option :label="t('wb.chinese.none')" value="none" />
                  <el-option :label="t('wb.chinese.simplified')" value="simplified" />
                  <el-option :label="t('wb.chinese.traditional')" value="traditional" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label">{{ t("wb.field.pinyin") }}</label>
                <el-select v-model="rename.pinyinMode">
                  <el-option :label="t('wb.pinyin.none')" value="none" />
                  <el-option :label="t('wb.pinyin.full')" value="full" />
                  <el-option :label="t('wb.pinyin.initials')" value="initials" />
                </el-select>
              </div>
            </div>

            <div class="panel-divider"></div>

            <div class="panel-section">
              <label class="p-check">
                <el-checkbox v-model="rename.numbering.enabled" />
                <span class="p-check-title">{{ t("wb.numbering.title") }}</span>
              </label>
              <template v-if="rename.numbering.enabled">
                <div class="p-field">
                  <div class="p-label">{{ t("wb.field.position") }}</div>
                  <div class="p-radio-row">
                    <label class="p-radio"><input v-model="rename.numbering.position" type="radio" value="prefix" :disabled="rename.tab === 'custom' && rename.numbering.onlyNumber" /><span>{{ t("wb.field.start") }}</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.position" type="radio" value="suffix" :disabled="rename.tab === 'custom' && rename.numbering.onlyNumber" /><span>{{ t("wb.field.end") }}</span></label>
                  </div>
                </div>
                <div class="p-field">
                  <div class="p-label">{{ t("wb.numbering.type") }}</div>
                  <div class="p-radio-row p-radio-wrap">
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="number" /><span>{{ t("wb.numbering.number") }}</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="alpha" /><span>{{ t("wb.numbering.alpha") }}</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="random" /><span>{{ t("wb.numbering.random") }}</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="time" /><span>{{ t("wb.numbering.time") }}</span></label>
                    <label class="p-radio"><input v-model="rename.numbering.mode" type="radio" value="uuid" /><span>UUID</span></label>
                  </div>
                </div>
                <div class="p-grid-3">
                  <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'alpha' || rename.numbering.mode === 'random'" class="p-field">
                    <label class="p-label" for="numStart">{{ t("wb.numbering.start") }}</label>
                    <el-input-number id="numStart" v-model="rename.numbering.start" :min="0" :max="999999" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'random'" class="p-field">
                    <label class="p-label" for="numPadding">{{ rename.numbering.mode === "random" ? t("wb.numbering.digits") : t("wb.numbering.padding") }}</label>
                    <el-input-number id="numPadding" v-model="rename.numbering.padding" :min="0" :max="12" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'number'" class="p-field">
                    <label class="p-label" for="numStep">{{ t("wb.numbering.step") }}</label>
                    <el-input-number id="numStep" v-model="rename.numbering.step" :min="1" :max="10000" controls-position="right" />
                  </div>
                  <div v-if="rename.numbering.mode === 'time'" class="p-field p-span-2">
                    <label class="p-label" for="numFormat">{{ t("wb.numbering.format") }}</label>
                    <el-input id="numFormat" v-model="rename.numbering.format" placeholder="yyyyMMdd" />
                  </div>
                  <div v-if="rename.numbering.mode !== 'time' && rename.numbering.mode !== 'alpha'" class="p-field">
                    <label class="p-label" for="numSeparator">{{ t("wb.numbering.separator") }}</label>
                    <el-input id="numSeparator" v-model="rename.numbering.separator" maxlength="8" :placeholder="t('wb.field.delimiterPlaceholder')" />
                  </div>
                </div>
                <div v-if="rename.numbering.mode === 'number' || rename.numbering.mode === 'alpha'" class="p-field">
                  <label class="p-label" for="numCounterScope">{{ t("wb.numbering.counterScope") }}</label>
                  <el-select id="numCounterScope" v-model="rename.numbering.counterScope">
                    <el-option :label="t('wb.numbering.global')" value="global" />
                    <el-option :label="t('wb.numbering.parent')" value="parent" />
                  </el-select>
                  <p class="p-hint">{{ t("wb.numbering.counterHint") }}</p>
                </div>
                <div v-if="rename.numbering.mode === 'random' || rename.numbering.mode === 'uuid'" class="p-field">
                  <label class="p-label" for="numSeed">{{ t("wb.numbering.seed") }}</label>
                  <el-input id="numSeed" v-model="rename.numbering.seed" maxlength="64" :placeholder="t('wb.numbering.seedPlaceholder')" clearable />
                  <p class="p-hint">{{ t("wb.numbering.seedHint") }}</p>
                </div>
              </template>
            </div>

            <template v-if="!isFolderMode">
              <div class="panel-divider"></div>
              <div class="panel-section">
                <label class="p-check">
                  <el-checkbox v-model="rename.extension.enabled" />
                  <span class="p-check-title">{{ t("wb.extension.title") }}</span>
                </label>
                <template v-if="rename.extension.enabled">
                  <div class="p-field">
                    <div class="p-label">{{ t("wb.extension.type") }}</div>
                    <div class="p-radio-row">
                      <label class="p-radio"><input v-model="rename.extension.mode" type="radio" value="set" /><span>{{ t("wb.extension.custom") }}</span></label>
                      <label class="p-radio"><input v-model="rename.extension.mode" type="radio" value="replace" /><span>{{ t("wb.extension.replace") }}</span></label>
                    </div>
                  </div>
                  <div class="p-field">
                    <label class="p-label" for="extText">{{ t("wb.extension.new") }}</label>
                    <el-input id="extText" v-model="rename.extension.text" :placeholder="t('wb.extension.placeholder')" clearable />
                  </div>
                </template>
              </div>
            </template>

            <details class="panel-details">
              <summary>{{ t("wb.advanced.summary") }}</summary>
              <div class="p-field">
                <label class="p-label" for="includeFilter">{{ t("wb.filter.include") }}</label>
                <el-input id="includeFilter" v-model="rename.includeFilter" :placeholder="t('wb.filter.includePlaceholder')" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="excludeFilter">{{ t("wb.filter.exclude") }}</label>
                <el-input id="excludeFilter" v-model="rename.excludeFilter" :placeholder="t('wb.filter.excludePlaceholder')" clearable />
              </div>
              <div class="p-grid-2">
                <div class="p-field">
                  <label class="p-label" for="filterMaxDepth">{{ t("wb.filter.maxDepth") }}</label>
                  <el-input id="filterMaxDepth" v-model="rename.filterMaxDepth" :placeholder="t('wb.filter.maxDepthPlaceholder')" clearable />
                </div>
                <div class="p-field">
                  <label class="p-label" for="filterExcludeDirs">{{ t("wb.filter.excludeDirs") }}</label>
                  <el-input id="filterExcludeDirs" v-model="rename.filterExcludeDirs" :placeholder="t('wb.filter.excludeDirsPlaceholder')" clearable />
                </div>
              </div>
              <p class="p-hint">{{ t("wb.filter.depthHint") }}</p>
              <div class="p-field">
                <label class="p-label" for="filterIncludeRegex">{{ t("wb.filter.includeRegex") }}</label>
                <el-input id="filterIncludeRegex" v-model="rename.filterIncludeRegex" type="textarea" :rows="2" resize="none" :placeholder="t('wb.filter.includeRegexPlaceholder')" />
              </div>
              <div class="p-field">
                <label class="p-label" for="filterExcludeRegex">{{ t("wb.filter.excludeRegex") }}</label>
                <el-input id="filterExcludeRegex" v-model="rename.filterExcludeRegex" type="textarea" :rows="2" resize="none" :placeholder="t('wb.filter.excludeRegexPlaceholder')" />
              </div>
              <div class="p-field">
                <label class="p-label" for="filterExtensions">{{ t("wb.filter.extensions") }}</label>
                <el-input id="filterExtensions" v-model="rename.filterExtensions" :placeholder="t('wb.filter.extensionsPlaceholder')" clearable />
              </div>
              <div class="p-grid-2">
                <div class="p-field">
                  <label class="p-label" for="filterMinSize">{{ t("wb.filter.minSize") }}</label>
                  <el-input id="filterMinSize" v-model="rename.filterMinSizeMb" :placeholder="t('wb.filter.minSizePlaceholder')" clearable />
                </div>
                <div class="p-field">
                  <label class="p-label" for="filterMaxSize">{{ t("wb.filter.maxSize") }}</label>
                  <el-input id="filterMaxSize" v-model="rename.filterMaxSizeMb" :placeholder="t('wb.filter.maxSizePlaceholder')" clearable />
                </div>
              </div>
              <div class="p-grid-2">
                <div class="p-field">
                  <label class="p-label" for="filterAfter">{{ t("wb.filter.after") }}</label>
                  <input id="filterAfter" v-model="rename.filterModifiedAfter" class="date-input" type="date" />
                </div>
                <div class="p-field">
                  <label class="p-label" for="filterBefore">{{ t("wb.filter.before") }}</label>
                  <input id="filterBefore" v-model="rename.filterModifiedBefore" class="date-input" type="date" />
                </div>
              </div>
              <div class="filter-checks">
                <label class="p-radio"><input v-model="rename.filterReadonly" type="checkbox" /><span>{{ t("wb.filter.readonly") }}</span></label>
                <label class="p-radio"><input v-model="rename.filterHidden" type="checkbox" /><span>{{ t("wb.filter.hidden") }}</span></label>
              </div>
              <p class="p-hint">{{ t("wb.filter.hint") }}</p>
            </details>
          </div>
          <div class="panel-footer">
            <div class="save-mode-row">
              <label class="p-label" for="saveMode">{{ t("wb.save.mode") }}</label>
              <el-select id="saveMode" v-model="rename.saveMode" class="save-mode-select">
                <el-option :label="t('wb.save.inplace')" value="inplace" />
                <el-option :label="t('wb.save.move')" value="move" />
                <el-option :label="t('wb.save.copy')" value="copy" />
              </el-select>
            </div>
            <div class="save-mode-row">
              <label class="p-label" for="conflictPolicy">{{ t("wb.save.conflict") }}</label>
              <el-select id="conflictPolicy" v-model="rename.conflictPolicy" class="save-mode-select">
                <el-option :label="t('wb.save.conflictFail')" value="fail" />
                <el-option :label="t('wb.save.conflictSkip')" value="skip" />
                <el-option :label="t('wb.save.conflictSuffix')" value="suffix" />
                <el-option :label="t('wb.save.conflictReplace')" value="replace" />
              </el-select>
            </div>
            <p v-if="rename.conflictPolicy === 'replace'" class="p-hint">
              {{ t("wb.save.replaceHint") }}
            </p>
            <template v-if="rename.saveMode !== 'inplace'">
              <div class="save-dir-row">
                <el-input
                  v-model="rename.saveDir"
                  :placeholder="rename.saveMode === 'move' ? t('wb.save.dirMovePlaceholder') : t('wb.save.dirCopyPlaceholder')"
                  clearable
                />
                <el-button @click="openBrowser('dir-pick', undefined, 'save')">{{ t("wb.save.select") }}</el-button>
              </div>
              <label v-if="rename.saveMode === 'copy'" class="p-check">
                <el-checkbox v-model="rename.verifyHash" />
                <span>{{ t("wb.save.verifyHash") }}</span>
              </label>
              <p class="p-hint">
                {{ rename.saveMode === "move" ? t("wb.save.moveHint") : t("wb.save.copyHint") }}
              </p>
            </template>
            <p v-else class="p-hint">{{ t("wb.save.inplaceHint") }}</p>
          </div>
        </template>

        <!-- Time attributes panel -->
        <template v-else-if="isTime">
          <div class="panel-scroll">
            <div class="panel-section">
              <p class="p-hint">{{ t("wb.time.hint") }}</p>
              <label class="p-check">
                <el-checkbox v-model="timeForm.setCreated" />
                <span class="p-check-title">{{ t("wb.time.created") }}</span>
              </label>
              <el-input v-model="timeForm.created" type="datetime-local" :disabled="!timeForm.setCreated" />
              <label class="p-check">
                <el-checkbox v-model="timeForm.setModified" />
                <span class="p-check-title">{{ t("wb.time.modified") }}</span>
              </label>
              <el-input v-model="timeForm.modified" type="datetime-local" :disabled="!timeForm.setModified" />
              <label class="p-check">
                <el-checkbox v-model="timeForm.setAccessed" />
                <span class="p-check-title">{{ t("wb.time.accessed") }}</span>
              </label>
              <el-input v-model="timeForm.accessed" type="datetime-local" :disabled="!timeForm.setAccessed" />
              <div class="p-field">
                <label class="p-label" for="timeReadonly">{{ t("wb.time.readonly") }}</label>
                <el-select id="timeReadonly" v-model="timeForm.readonly">
                  <el-option :label="t('wb.time.unchanged')" value="unchanged" />
                  <el-option :label="t('wb.time.setOn', { label: t('wb.time.readonlyShort') })" value="on" />
                  <el-option :label="t('wb.time.setOff', { label: t('wb.time.readonlyShort') })" value="off" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="timeHidden">{{ t("wb.time.hidden") }}</label>
                <el-select id="timeHidden" v-model="timeForm.hidden">
                  <el-option :label="t('wb.time.unchanged')" value="unchanged" />
                  <el-option :label="t('wb.time.setOn', { label: t('wb.time.hiddenShort') })" value="on" />
                  <el-option :label="t('wb.time.setOff', { label: t('wb.time.hiddenShort') })" value="off" />
                </el-select>
              </div>
              <p class="p-hint is-warning"><el-icon><Warning /></el-icon> {{ t("wb.time.warning") }}</p>
            </div>
          </div>
        </template>

        <!-- Extract panel -->
        <template v-else-if="isExtract">
          <div class="panel-scroll">
            <div class="panel-section">
              <div class="p-label">{{ t("wb.extract.content") }}</div>
              <label v-if="!isFolderMode" class="p-check">
                <el-checkbox v-model="extract.includeExtension" />
                <span>{{ t("wb.extract.includeExtension") }}</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includePath" />
                <span>{{ t("wb.extract.includePath") }}</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includeCreated" />
                <span>{{ t("wb.extract.includeCreated") }}</span>
              </label>
              <label class="p-check">
                <el-checkbox v-model="extract.includeModified" />
                <span>{{ t("wb.extract.includeModified") }}</span>
              </label>
            </div>
            <div class="panel-divider"></div>
            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="extractMaxDepth">{{ t("wb.filter.maxDepth") }}</label>
                <el-input id="extractMaxDepth" v-model="rename.filterMaxDepth" :placeholder="t('wb.filter.maxDepthPlaceholder')" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="extractExcludeDirs">{{ t("wb.filter.excludeDirs") }}</label>
                <el-input id="extractExcludeDirs" v-model="rename.filterExcludeDirs" :placeholder="t('wb.filter.excludeDirsPlaceholder')" clearable />
              </div>
              <p class="p-hint">{{ t("wb.filter.depthHint") }}</p>
            </div>
            <div class="panel-divider"></div>
            <div class="panel-section">
              <div class="p-field">
                <label class="p-label" for="extractName">{{ t("wb.extract.name") }}</label>
                <el-input id="extractName" v-model="extract.fileName" :placeholder="t('wb.extract.namePlaceholder')" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="extractFormat">{{ t("wb.extract.format") }}</label>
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
                <label class="p-label" for="extractOutput">{{ t("wb.extract.output") }}</label>
                <div class="p-input-row">
                  <el-input id="extractOutput" v-model="extract.outputDir" :placeholder="t('wb.extract.outputPlaceholder')" />
                  <el-button @click="openBrowser('dir-pick', undefined, 'extract')">{{ t("wb.save.select") }}</el-button>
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
                <label class="p-label" for="mkdirParent">{{ t("wb.mkdir.parent") }}</label>
                <div class="p-input-row">
                  <el-input id="mkdirParent" v-model="mkdir.parent" :placeholder="t('wb.mkdir.parentPlaceholder')" />
                  <el-button @click="openBrowser('dir-pick', undefined, 'mkdir')">{{ t("wb.save.select") }}</el-button>
                </div>
              </div>
              <div class="p-field">
                <label class="p-label" for="mkdirKind">{{ t("wb.mkdir.kind") }}</label>
                <el-select id="mkdirKind" v-model="mkdir.kind">
                  <el-option :label="t('wb.mkdir.folder')" value="folder" />
                  <el-option :label="t('wb.mkdir.file')" value="file" />
                </el-select>
              </div>
              <div class="p-field">
                <label class="p-label" for="mkdirName">{{ t("wb.mkdir.name") }}</label>
                <el-input id="mkdirName" v-model="mkdir.name" :disabled="mkdir.onlyNumber" :placeholder="t('wb.mkdir.namePlaceholder')" clearable />
              </div>
              <div class="p-field">
                <label class="p-label" for="mkdirCount">{{ t("wb.mkdir.count") }}</label>
                <el-input-number id="mkdirCount" v-model="mkdir.count" :min="1" :max="1000" controls-position="right" />
              </div>
            </div>
            <div class="panel-divider"></div>
            <div class="panel-section">
              <label class="p-check">
                <el-checkbox v-model="mkdir.onlyNumber" />
                <span class="p-check-title">{{ t("wb.mkdir.onlyNumber") }}</span>
              </label>
              <div class="p-field">
                <div class="p-label">{{ t("wb.field.position") }}</div>
                <div class="p-radio-row">
                  <label class="p-radio"><input v-model="mkdir.position" type="radio" value="prefix" :disabled="mkdir.onlyNumber" /><span>{{ t("wb.field.start") }}</span></label>
                  <label class="p-radio"><input v-model="mkdir.position" type="radio" value="suffix" :disabled="mkdir.onlyNumber" /><span>{{ t("wb.field.end") }}</span></label>
                </div>
              </div>
              <div class="p-field">
                <div class="p-label">{{ t("wb.numbering.type") }}</div>
                <div class="p-radio-row p-radio-wrap">
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="number" /><span>{{ t("wb.numbering.number") }}</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="alpha" /><span>{{ t("wb.numbering.alpha") }}</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="random" /><span>{{ t("wb.numbering.random") }}</span></label>
                  <label class="p-radio"><input v-model="mkdir.mode" type="radio" value="time" /><span>{{ t("wb.numbering.time") }}</span></label>
                </div>
              </div>
              <div class="p-grid-3">
                <div v-if="mkdir.mode !== 'time'" class="p-field">
                  <label class="p-label" for="mkdirStart">{{ t("wb.numbering.start") }}</label>
                  <el-input-number id="mkdirStart" v-model="mkdir.start" :min="0" :max="999999" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'number' || mkdir.mode === 'random'" class="p-field">
                  <label class="p-label" for="mkdirPadding">{{ mkdir.mode === "random" ? t("wb.numbering.digits") : t("wb.numbering.padding") }}</label>
                  <el-input-number id="mkdirPadding" v-model="mkdir.padding" :min="0" :max="12" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'number'" class="p-field">
                  <label class="p-label" for="mkdirStep">{{ t("wb.numbering.step") }}</label>
                  <el-input-number id="mkdirStep" v-model="mkdir.step" :min="1" :max="10000" controls-position="right" />
                </div>
                <div v-if="mkdir.mode === 'time'" class="p-field p-span-2">
                  <label class="p-label" for="mkdirFormat">{{ t("wb.numbering.format") }}</label>
                  <el-input id="mkdirFormat" v-model="mkdir.format" placeholder="yyyyMMdd" />
                </div>
                <div v-if="mkdir.mode !== 'time' && mkdir.mode !== 'alpha'" class="p-field">
                  <label class="p-label" for="mkdirSeparator">{{ t("wb.numbering.separator") }}</label>
                  <el-input id="mkdirSeparator" v-model="mkdir.separator" maxlength="8" :placeholder="t('wb.field.delimiterPlaceholder')" />
                </div>
              </div>
              <p class="p-hint">{{ t("wb.mkdir.hint") }}</p>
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
          <button type="button" class="modal-close" :aria-label="t('wb.browser.close')" @click="browserClose">×</button>
        </div>
        <div class="browser-bar">
          <el-select v-model="browser.path" class="browser-drive" :placeholder="t('wb.browser.drivePlaceholder')" @change="loadBrowser">
            <el-option
              v-for="drive in browser.drives"
              :key="drive.root"
              :label="t('wb.browser.driveLabel', { letter: drive.letter, label: drive.letter.toUpperCase() === 'C' ? t('wb.browser.systemDrive') : drive.label || t('wb.browser.localDisk'), free: formatBytes(drive.free_bytes) })"
              :value="drive.root"
            />
          </el-select>
          <el-input
            v-model="browserInput"
            class="browser-path"
            :placeholder="t('wb.browser.pathPlaceholder')"
            @keyup.enter="loadBrowser(browserInput)"
          />
          <el-button type="primary" @click="loadBrowser(browserInput)">{{ t("wb.browser.open") }}</el-button>
          <el-button :icon="ArrowUp" :disabled="!getParentPath(browser.path)" :aria-label="t('wb.browser.up')" @click="browserUp" />
        </div>
        <div class="browser-tools">
          <span class="browser-crumbs" :title="browser.path">{{ browser.path }}</span>
          <el-input v-model="browserFilterInput" class="browser-filter" :placeholder="t('wb.browser.filterPlaceholder')" clearable :prefix-icon="Search" @input="browser.filter = browserFilterInput" />
          <el-button text type="primary" @click="browserSelectAll">{{ t("wb.browser.selectAll") }}</el-button>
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
            <span class="browser-meta">{{ entry.is_directory ? t("wb.browser.folder") : formatBytes(entry.size) }}</span>
          </div>
          <div v-if="browserVisibleEntries.length === 0" class="browser-empty">
            {{ browser.filter ? t("wb.browser.emptyFiltered") : t("wb.browser.emptyFolder") }}
          </div>
        </div>
        <div class="modal-foot">
          <span class="browser-note">
            {{ browser.mode === "dir-pick" ? t("wb.browser.currentDir", { path: browser.path }) : t("wb.browser.selectedCount", { n: browser.selected.size }) }}
          </span>
          <el-button @click="browserClose">{{ t("wb.browser.cancel") }}</el-button>
          <el-button type="primary" @click="browserConfirm">
            {{ browser.mode === "dir-pick" ? t("wb.browser.confirmDir") : browser.mode === "file" ? t("wb.browser.confirmFile") : t("wb.browser.confirmFolder") }}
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
  display: flex;
  align-items: center;
  justify-content: flex-end;
  gap: 2px;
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

.row-drag {
  display: inline-grid;
  place-items: center;
  width: 24px;
  height: 26px;
  padding: 0;
  color: var(--rh-faint);
  font-size: 12px;
  line-height: 1;
  letter-spacing: -2px;
  cursor: grab;
  background: transparent;
  border: 0;
  border-radius: 5px;
}

.row-drag:hover {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
}

.row-drag:active {
  cursor: grabbing;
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

.current-rules-list .rule-chip[draggable="true"] {
  cursor: grab;
}

.current-rules-list .rule-chip[draggable="true"]:active {
  cursor: grabbing;
}

.current-rules-list .rule-chip.is-dragging {
  opacity: 0.45;
}

.current-rules-list .rule-chip.is-drag-over {
  outline: 2px dashed var(--rh-accent);
  outline-offset: 1px;
  background: var(--rh-accent-soft);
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

/* SEL-007: prominent but non-blocking notice for protected system locations. */
.protected-warning {
  display: flex;
  align-items: flex-start;
  gap: 8px;
  padding: 9px 11px;
  color: var(--rh-warning-ink);
  font-size: 12px;
  line-height: 1.55;
  background: var(--rh-warning-soft, rgba(245, 158, 11, 0.12));
  border: 1px solid var(--rh-warning-border, rgba(245, 158, 11, 0.55));
  border-left: 4px solid var(--rh-warning-ink);
  border-radius: 5px;
}

.protected-warning > .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
  font-size: 15px;
}

.protected-warning-body {
  display: flex;
  flex-direction: column;
  gap: 3px;
  min-width: 0;
}

.protected-warning-body strong {
  font-weight: 700;
}

.protected-warning-paths {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  min-width: 0;
}

.protected-path {
  max-width: 100%;
  padding: 1px 6px;
  overflow: hidden;
  font-family: var(--rh-font-mono, ui-monospace, Consolas, monospace);
  font-size: 11px;
  text-overflow: ellipsis;
  white-space: nowrap;
  background: rgba(255, 255, 255, 0.55);
  border: 1px solid var(--rh-warning-border, rgba(245, 158, 11, 0.45));
  border-radius: 4px;
}

.protected-more {
  color: var(--rh-warning-ink);
  font-weight: 600;
}

.import-status {
  margin: 6px 0 0;
  color: var(--rh-success-ink, var(--rh-muted));
  font-size: 12px;
  line-height: 1.5;
}

.import-error {
  margin: 6px 0 0;
  padding: 6px 9px;
  color: var(--rh-danger-ink);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 5px;
}

.live-hint {
  color: var(--rh-faint);
  font-size: 11.5px;
  line-height: 1.5;
}

.live-table {
  margin-top: 10px;
  overflow-anchor: none;
}

.live-row {
  grid-template-columns: 38px minmax(140px, 1.02fr) minmax(160px, 1.25fr) 124px 64px;
}

.tool-page.mode-time-files .live-row,
.tool-page.mode-time-folders .live-row {
  grid-template-columns: 38px minmax(130px, 0.9fr) minmax(130px, 1.02fr) minmax(140px, 1.05fr) 112px 64px;
}

.tool-page.mode-extract-files .live-row,
.tool-page.mode-extract-folders .live-row {
  grid-template-columns: 38px minmax(170px, 1.4fr) minmax(100px, 0.75fr) 124px 64px;
}

/* Virtualized live table: fixed 64px rows (mirrored by VIRTUAL_ROW_HEIGHT in
   the script), a spacer for the full scroll height and an absolutely
   positioned window translated to the first visible row. */
.live-table .batch-row.is-head.live-row {
  height: 34px;
  padding: 0 12px;
}

.live-table .virtual-spacer {
  position: relative;
  width: 100%;
}

.live-table .virtual-window {
  position: absolute;
  top: 0;
  right: 0;
  left: 0;
  will-change: transform;
}

.live-table .virtual-window .batch-row.live-row {
  height: 64px;
  padding: 6px 12px;
  overflow: hidden;
}

.live-table .virtual-window .batch-row:last-child {
  border-bottom: 1px solid var(--rh-border-soft);
}

.live-row.is-row-dragging {
  opacity: 0.45;
}

.live-row.is-row-drag-over {
  box-shadow: inset 0 2px 0 var(--rh-accent);
  background: var(--rh-accent-soft);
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
    grid-template-columns: 32px minmax(110px, 0.95fr) minmax(120px, 1.1fr) 104px 64px;
  }

  .tool-page.mode-time-files .live-row,
  .tool-page.mode-time-folders .live-row {
    grid-template-columns: 32px minmax(100px, 0.85fr) minmax(100px, 0.95fr) minmax(100px, 0.95fr) 96px 64px;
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
    grid-template-columns: 28px minmax(120px, 1fr) minmax(130px, 1.15fr) 92px 64px;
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

/* RULE-018 AI assistant panel + RULE-017 restricted script editor */
.panel-ai-entry {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  height: 26px;
  margin-left: auto;
  padding: 0 10px;
  color: var(--rh-accent-strong);
  font-size: 11.5px;
  font-weight: 600;
  white-space: nowrap;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 13px;
  cursor: pointer;
}

.panel-ai-entry .el-icon {
  font-size: 13px;
}

.panel-ai-entry:hover,
.panel-ai-entry.is-active {
  color: #fff;
  background: var(--rh-accent);
  border-color: var(--rh-accent);
}

.ai-panel {
  display: flex;
  flex-direction: column;
  gap: 8px;
  flex-shrink: 0;
  max-height: 52vh;
  padding: 10px 14px 12px;
  overflow-y: auto;
  background: var(--rh-surface-2);
  border-bottom: 1px solid var(--rh-border-soft);
}

.ai-panel-head {
  display: flex;
  align-items: center;
  gap: 6px;
}

.ai-panel-title {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-ink);
  font-size: 12.5px;
  font-weight: 600;
}

.ai-panel-title .el-icon {
  color: var(--rh-accent);
  font-size: 14px;
}

.ai-panel-badge {
  padding: 1px 7px;
  color: var(--rh-accent-strong);
  font-size: 10px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 8px;
}

.ai-panel-close {
  width: 22px;
  height: 22px;
  margin-left: auto;
  padding: 0;
  color: var(--rh-muted);
  font-size: 15px;
  line-height: 1;
  background: transparent;
  border: 0;
  border-radius: 5px;
  cursor: pointer;
}

.ai-panel-close:hover {
  color: var(--rh-ink);
  background: var(--rh-surface-3);
}

.ai-panel-hint,
.ai-empty {
  margin: 0;
}

.ai-examples,
.script-examples {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  align-items: center;
}

.ai-examples-label {
  flex-basis: 100%;
  color: var(--rh-faint);
  font-size: 10.5px;
}

.ai-example-chip {
  max-width: 100%;
  padding: 2px 8px;
  color: var(--rh-ink-2);
  font-size: 11px;
  line-height: 1.5;
  text-align: left;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 10px;
  cursor: pointer;
}

.ai-example-chip:hover {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.ai-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
}

.ai-privacy {
  display: flex;
  align-items: flex-start;
  gap: 5px;
  margin: 0;
  color: var(--rh-faint);
  font-size: 10.5px;
  line-height: 1.5;
}

.ai-privacy .el-icon {
  flex-shrink: 0;
  margin-top: 2px;
  color: var(--rh-accent);
}

.ai-error {
  margin: 0;
  padding: 5px 8px;
  color: var(--rh-danger-ink);
  font-size: 11.5px;
  line-height: 1.5;
  background: var(--rh-danger-soft);
  border: 1px solid var(--rh-danger-border);
  border-radius: 5px;
}

.ai-result,
.ai-applied {
  display: flex;
  flex-direction: column;
  gap: 6px;
  padding: 8px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 7px;
}

.ai-result-head {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  font-size: 11px;
}

.ai-result-title {
  color: var(--rh-ink-2);
  font-weight: 600;
}

.ai-applied-tag {
  padding: 1px 7px;
  color: var(--rh-success-ink);
  font-size: 10px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 8px;
}

.ai-pending-note {
  color: var(--rh-warning-ink);
  font-size: 10.5px;
}

.ai-rule-list {
  display: flex;
  flex-direction: column;
  gap: 4px;
}

.ai-rule-row {
  display: flex;
  align-items: center;
  gap: 6px;
  min-width: 0;
  padding: 4px 6px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 5px;
}

.ai-rule-row .rule-chip-index {
  flex-shrink: 0;
  width: 16px;
  height: 16px;
  color: var(--rh-accent-strong);
  font-size: 10px;
  line-height: 16px;
  text-align: center;
  background: var(--rh-accent-soft);
  border-radius: 50%;
}

.ai-explain {
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.ai-explain-title {
  color: var(--rh-faint);
  font-size: 10.5px;
  font-weight: 600;
}

.ai-explain ol {
  margin: 0;
  padding-left: 16px;
  color: var(--rh-muted);
  font-size: 11px;
  line-height: 1.6;
}

.ai-suggestions {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  align-items: center;
}

.script-meta {
  display: flex;
  flex-wrap: wrap;
  gap: 4px 10px;
  margin-top: 4px;
  color: var(--rh-faint);
  font-size: 10.5px;
  line-height: 1.5;
}

.script-meta .is-over {
  color: var(--rh-danger);
  font-weight: 600;
}

.script-docs {
  display: flex;
  flex-direction: column;
  gap: 3px;
  padding: 7px 9px;
  color: var(--rh-muted);
  font-size: 10.5px;
  line-height: 1.55;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.script-docs-title {
  color: var(--rh-ink-2);
  font-size: 11px;
  font-weight: 600;
}

.script-docs p {
  margin: 0;
}
</style>
