<script setup lang="ts">
import { computed, nextTick, onBeforeUnmount, onMounted, ref, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { ElMessage, ElMessageBox } from "element-plus";
import {
  ArrowDown,
  ArrowRight,
  ArrowUp,
  CircleCheck,
  Clock,
  Delete,
  Document,
  Folder,
  MagicStick,
  Refresh,
  RefreshLeft,
  Search,
  VideoPlay,
  Warning,
} from "@element-plus/icons-vue";
import {
  applyChanges,
  clearSelection as clearPendingSelection,
  getDrives,
  getHomeDirectory,
  getSelection,
  listDirectory,
  previewChanges,
  undoJob,
  type DirectoryEntry,
  type DriveInfo,
  type Filters,
  type Job,
  type PlanResult,
  type RuleType,
} from "../api";
import FileTypeIcon from "../components/FileTypeIcon.vue";
import NameDiff from "../components/NameDiff.vue";
import { findPreset, type PresetRule } from "../presets";
import {
  createRule,
  createRuleFromApi,
  RULE_LABELS,
  RULE_TYPE_GROUPS,
  ruleToApi,
  ruleTypeExample,
  ruleTypeHint,
  validateRule,
  type RuleItem,
} from "../rules";
import {
  describeCode,
  driveRootOf,
  errorText,
  formatBytes,
  formatFileTime,
  getParentPath,
  planStatusLabel,
  planStatusType,
  shortenId,
  stateLabel,
} from "../utils";
import { addRecentDir, pendingPath, workbenchPath } from "../workbenchState";
import { t } from "../i18n";

interface Crumb {
  label: string;
  path: string;
}

const route = useRoute();
const router = useRouter();

const drives = ref<DriveInfo[]>([]);
const selectedDrive = ref("");
const pathInput = ref("");
const currentPath = ref("");
const entries = ref<DirectoryEntry[]>([]);
const hasMore = ref(false);
const nextOffset = ref(0);
const filterText = ref("");
const loadingDir = ref(false);
const loadingMore = ref(false);
const tableRef = ref<any>(null);
const viewportHeight = ref(typeof window !== "undefined" ? window.innerHeight : 900);
const fileTableHeight = computed(() => (viewportHeight.value <= 820 ? 360 : 440));

const selectedPaths = ref<string[]>([]);
const externalPaths = ref<string[]>([]);

const rules = ref<RuleItem[]>([]);
const filterInclude = ref("");
const filterExclude = ref("");
const currentStep = ref<1 | 2 | 3>(1);
const methodPickerOpen = ref(false);
const showMoreMethods = ref(false);

const previewResult = ref<PlanResult | null>(null);
const previewLoading = ref(false);
const applying = ref(false);
const undoing = ref(false);
const lastJob = ref<Job | null>(null);
const previewCardRef = ref<HTMLElement | null>(null);

const commonMethods = computed(() => RULE_TYPE_GROUPS[0]?.options ?? []);
const moreMethods = computed(() => RULE_TYPE_GROUPS.slice(1).flatMap((group) => group.options));

const wizardSteps = computed(() => [
  { n: 1 as const, title: t("workbench.step.files.title"), desc: t("workbench.step.files.desc") },
  { n: 2 as const, title: t("workbench.step.method.title"), desc: t("workbench.step.method.desc") },
  { n: 3 as const, title: t("workbench.step.preview.title"), desc: t("workbench.step.preview.desc") },
]);

let previewSequence = 0;
let selectionSyncSuppressed = false;

function rulesFromPreset(presetRules: PresetRule[]): RuleItem[] {
  return presetRules.map((rule) => createRuleFromApi(rule));
}

const filteredEntries = computed(() => {
  const keyword = filterText.value.trim().toLowerCase();
  const list = keyword
    ? entries.value.filter((entry) => entry.name.toLowerCase().includes(keyword))
    : entries.value;
  return [...list].sort((a, b) => {
    if (a.is_directory !== b.is_directory) {
      return a.is_directory ? -1 : 1;
    }
    return a.name.localeCompare(b.name, "zh-CN", { numeric: true });
  });
});

const visibleFiles = computed(() => filteredEntries.value.filter((entry) => !entry.is_directory));
const effectiveSelectedPaths = computed(() =>
  Array.from(new Set([...selectedPaths.value, ...externalPaths.value])),
);
const selectedBytes = computed(() =>
  entries.value
    .filter((entry) => effectiveSelectedPaths.value.includes(entry.path))
    .reduce((sum, entry) => sum + entry.size, 0),
);
const hiddenSelectedCount = computed(() => {
  const visible = new Set(visibleFiles.value.map((entry) => entry.path));
  return selectedPaths.value.filter((path) => !visible.has(path)).length;
});
const allVisibleSelected = computed(
  () =>
    visibleFiles.value.length > 0 &&
    visibleFiles.value.every((entry) => selectedPaths.value.includes(entry.path)),
);
const canGoUp = computed(() => getParentPath(currentPath.value) !== null);
const blockerCount = computed(() => {
  const summary = previewResult.value?.summary;
  return summary ? summary.conflict + summary.error : 0;
});
const canExecute = computed(() => {
  const summary = previewResult.value?.summary;
  return Boolean(
    summary && summary.ready > 0 && summary.conflict === 0 && summary.error === 0 && !applying.value,
  );
});
const executeLabel = computed(() => {
  const ready = previewResult.value?.summary.ready ?? 0;
  return ready > 0 ? t("workbench.executeReady", { n: ready }) : t("workbench.execute");
});

const crumbs = computed<Crumb[]>(() => {
  const value = currentPath.value;
  if (!value) return [];
  if (value.startsWith("\\\\")) return [{ label: value, path: value }];
  const parts = value.replace(/[\\/]+$/, "").split(/[\\/]/).filter(Boolean);
  const result: Crumb[] = [];
  let accumulated = "";
  for (const part of parts) {
    if (/^[A-Za-z]:$/.test(part)) {
      accumulated = `${part}\\`;
      result.push({ label: part, path: accumulated });
    } else {
      accumulated = accumulated.endsWith("\\") ? accumulated + part : `${accumulated}\\${part}`;
      result.push({ label: part, path: accumulated });
    }
  }
  return result;
});

const previewItems = computed(() => {
  const items = previewResult.value?.items ?? [];
  const priority: Record<string, number> = { conflict: 0, error: 1, ready: 2, unchanged: 3, skipped: 4 };
  return [...items].sort((left, right) => {
    const diff = (priority[left.status] ?? 9) - (priority[right.status] ?? 9);
    return diff !== 0 ? diff : left.index - right.index;
  });
});
const previewTableHeight = computed(() => {
  const rows = previewItems.value.length;
  return Math.min(460, Math.max(180, rows * 50 + 56));
});

function invalidatePreview() {
  previewSequence += 1;
  previewResult.value = null;
}

function ruleError(rule: RuleItem): string {
  return validateRule(rule) || "";
}

function ruleTitle(rule: RuleItem): string {
  return RULE_LABELS[rule.type] ?? t("workbench.ruleFallback");
}

const TEMPLATE_HINTS = computed(() => [
  { token: "{name}", desc: t("workbench.tpl.name") },
  { token: "{ext}", desc: t("workbench.tpl.ext") },
  { token: "{parent}", desc: t("workbench.tpl.parent") },
  { token: "{index}", desc: t("workbench.tpl.index") },
  { token: "{index:3}", desc: t("workbench.tpl.indexPad") },
  { token: "{date}", desc: t("workbench.tpl.date") },
  { token: "{date:yyyy-MM-dd}", desc: t("workbench.tpl.dateCustom") },
  { token: "{size}", desc: t("workbench.tpl.size") },
]);

function insertTemplateToken(rule: RuleItem, token: string) {
  const active = document.activeElement as HTMLTextAreaElement | null;
  if (active && active.tagName === "TEXTAREA" && active.dataset.ruleId === rule.id) {
    const start = active.selectionStart ?? rule.text.length;
    const end = active.selectionEnd ?? start;
    rule.text = rule.text.slice(0, start) + token + rule.text.slice(end);
    void nextTick(() => {
      active.focus();
      const position = start + token.length;
      active.setSelectionRange(position, position);
    });
    return;
  }
  rule.text += token;
}

function splitPatterns(value: string): string[] {
  return value
    .split(/[;,\r\n]+/)
    .map((item) => item.trim())
    .filter(Boolean);
}

function filtersToApi(): Filters | undefined {
  const include = splitPatterns(filterInclude.value);
  const exclude = splitPatterns(filterExclude.value);
  if (include.length === 0 && exclude.length === 0) return undefined;
  return { include, exclude };
}

function driveLabel(drive: DriveInfo): string {
  const free = formatBytes(drive.free_bytes);
  if (drive.letter.toUpperCase() === "C") {
    return t("workbench.drive.system", { letter: drive.letter, free });
  }
  const kind =
    drive.type === "fixed"
      ? t("workbench.drive.fixed")
      : drive.type === "removable"
        ? t("workbench.drive.removable")
        : drive.type === "remote"
          ? t("workbench.drive.remote")
          : drive.type === "cdrom"
            ? t("workbench.drive.cdrom")
            : t("workbench.drive.disk");
  const label = drive.label ? ` ${drive.label}` : "";
  return t("workbench.drive.other", { letter: drive.letter, kind, label, free });
}

function updateSelectedDrive(path: string) {
  const root = driveRootOf(path);
  if (root && drives.value.some((drive) => drive.root.toUpperCase() === root)) {
    selectedDrive.value = root;
  }
}

function isSelectable(row: DirectoryEntry): boolean {
  return !row.is_directory;
}

function handleSelectionChange(rows: DirectoryEntry[]) {
  if (selectionSyncSuppressed) return;
  selectedPaths.value = rows.filter((row) => !row.is_directory).map((row) => row.path);
}

function toggleFileSelection(row: DirectoryEntry) {
  if (row.is_directory) return;
  const alreadySelected = selectedPaths.value.includes(row.path);
  tableRef.value?.toggleRowSelection(row, !alreadySelected);
}

function toggleSelectAll() {
  if (visibleFiles.value.length === 0) return;
  if (allVisibleSelected.value) {
    tableRef.value?.clearSelection();
    return;
  }
  tableRef.value?.clearSelection();
  for (const entry of visibleFiles.value) {
    tableRef.value?.toggleRowSelection(entry, true);
  }
}

function clearSelection() {
  tableRef.value?.clearSelection();
  selectedPaths.value = [];
  externalPaths.value = [];
}

function clearExternalSelection() {
  externalPaths.value = [];
}

function handleFilterChange() {
  invalidatePreview();
  selectionSyncSuppressed = true;
  void nextTick(() => {
    tableRef.value?.clearSelection();
    for (const entry of visibleFiles.value) {
      if (selectedPaths.value.includes(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
      }
    }
    void nextTick(() => {
      selectionSyncSuppressed = false;
    });
  });
}

async function loadMore() {
  if (!hasMore.value || loadingMore.value) return;
  loadingMore.value = true;
  try {
    const data = await listDirectory(currentPath.value, nextOffset.value, 200);
    entries.value = [...entries.value, ...data.entries];
    hasMore.value = data.has_more;
    nextOffset.value = data.next_offset;
    await nextTick();
    const selected = new Set(selectedPaths.value);
    tableRef.value?.clearSelection();
    for (const entry of entries.value) {
      if (selected.has(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
      }
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    loadingMore.value = false;
  }
}

async function openDirectory(path: string) {
  const target = path.trim();
  if (!target) {
    ElMessage.warning(t("workbench.msg.enterPath"));
    return;
  }
  loadingDir.value = true;
  try {
    const data = await listDirectory(target, 0, 200);
    currentPath.value = data.path;
    workbenchPath.value = data.path;
    pathInput.value = data.path;
    entries.value = data.entries;
    hasMore.value = data.has_more;
    nextOffset.value = data.next_offset;
    filterText.value = "";
    selectedPaths.value = [];
    invalidatePreview();
    updateSelectedDrive(data.path);
    addRecentDir(data.path);
    await nextTick();
    tableRef.value?.clearSelection();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    loadingDir.value = false;
  }
}

async function openCurrentPath() {
  await openDirectory(pathInput.value);
}

async function refreshCurrent() {
  if (currentPath.value) {
    await openDirectory(currentPath.value);
  }
}

async function goUp() {
  const parent = getParentPath(currentPath.value);
  if (parent) {
    await openDirectory(parent);
  }
}

async function onDriveChange(value: string) {
  pathInput.value = value;
  await openDirectory(value);
}

/* ---------------------------- wizard flow --------------------------- */

function goToStep(step: 1 | 2 | 3) {
  if (step === 3 && !previewResult.value) {
    void runPreview(true);
    return;
  }
  currentStep.value = step;
  window.scrollTo({ top: 0, behavior: "smooth" });
}

function goNextFromFiles() {
  if (effectiveSelectedPaths.value.length === 0) {
    ElMessage.warning(t("workbench.msg.selectFirst"));
    return;
  }
  currentStep.value = 2;
  window.scrollTo({ top: 0, behavior: "smooth" });
}

function openMethodPicker(replace: boolean) {
  methodPickerOpen.value = true;
  showMoreMethods.value = false;
  if (replace) {
    rules.value = [];
  }
}

function chooseMethod(type: RuleType) {
  if (rules.value.length === 0 || methodPickerOpen.value) {
    rules.value.push(createRule(type));
  }
  methodPickerOpen.value = false;
  showMoreMethods.value = false;
  void nextTick(() => {
    window.scrollTo({ top: 0, behavior: "smooth" });
  });
}

function removeRule(index: number) {
  rules.value.splice(index, 1);
  if (rules.value.length === 0) {
    methodPickerOpen.value = true;
  }
}

function moveRule(index: number, delta: number) {
  const target = index + delta;
  if (target < 0 || target >= rules.value.length) return;
  const copy = [...rules.value];
  const [rule] = copy.splice(index, 1);
  copy.splice(target, 0, rule);
  rules.value = copy;
}

function rulesToApi() {
  return rules.value.map((rule) => ruleToApi(rule));
}

async function runPreview(autoStep: boolean) {
  if (effectiveSelectedPaths.value.length === 0) {
    ElMessage.warning(t("workbench.msg.selectFirstGeneric"));
    currentStep.value = 1;
    return;
  }
  if (rules.value.length === 0) {
    ElMessage.warning(t("workbench.msg.chooseMethod"));
    currentStep.value = 2;
    methodPickerOpen.value = true;
    return;
  }
  for (let index = 0; index < rules.value.length; index += 1) {
    const problem = validateRule(rules.value[index]);
    if (problem) {
      ElMessage.warning(t("workbench.msg.ruleError", { index: index + 1, problem }));
      currentStep.value = 2;
      return;
    }
  }
  const sequence = ++previewSequence;
  previewLoading.value = true;
  try {
    const result = await previewChanges(effectiveSelectedPaths.value, rulesToApi(), filtersToApi());
    if (sequence !== previewSequence) return;
    previewResult.value = result;
    if (result.summary.ready === 0 && result.summary.conflict === 0 && result.summary.error === 0) {
      ElMessage.info(t("workbench.msg.noChange"));
    }
    if (autoStep) {
      currentStep.value = 3;
      await nextTick();
      window.scrollTo({ top: 0, behavior: "smooth" });
    } else {
      await nextTick();
      previewCardRef.value?.scrollIntoView({ behavior: "smooth", block: "start" });
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    if (sequence === previewSequence) {
      previewLoading.value = false;
    }
  }
}

async function previewChangesClicked() {
  await runPreview(false);
}

async function executeChanges() {
  if (!previewResult.value || !canExecute.value) return;
  try {
    await ElMessageBox.confirm(
      t("workbench.confirm.executeMessage", { ready: previewResult.value.summary.ready }),
      t("workbench.confirm.executeTitle"),
      {
        confirmButtonText: t("workbench.confirm.executeOk"),
        cancelButtonText: t("workbench.confirm.reviewAgain"),
        type: "warning",
        distinguishCancelAndClose: true,
      },
    );
  } catch {
    return;
  }
  const paths = [...effectiveSelectedPaths.value];
  const apiRules = rulesToApi();
  applying.value = true;
  try {
    const job = await applyChanges(paths, apiRules, filtersToApi());
    lastJob.value = job;
    if (job.state === "succeeded") {
      ElMessage.success(
        t("workbench.result.success", {
          done: job.summary.done ?? 0,
          unchanged: job.summary.unchanged
            ? t("workbench.result.unchanged", { n: job.summary.unchanged })
            : "",
        }),
      );
    } else if (job.state === "partial") {
      ElMessage.warning(
        t("workbench.result.partial", { done: job.summary.done ?? 0, failed: job.summary.failed ?? 0 }),
      );
    } else {
      ElMessage.error(t("workbench.result.failed", { failed: job.summary.failed ?? 0 }));
    }
    externalPaths.value = [];
    await refreshCurrent();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    applying.value = false;
  }
}

async function undoLast() {
  if (!lastJob.value) return;
  try {
    await ElMessageBox.confirm(
      t("workbench.undo.message"),
      t("workbench.undo.title"),
      {
        confirmButtonText: t("workbench.undo.ok"),
        cancelButtonText: t("workbench.undo.cancel"),
        type: "warning",
      },
    );
  } catch {
    return;
  }
  undoing.value = true;
  try {
    const job = await undoJob(lastJob.value.id);
    lastJob.value = job;
    if (job.state === "undone") {
      ElMessage.success(t("workbench.undo.done"));
    } else if (job.state === "undo_partial") {
      ElMessage.warning(t("workbench.undo.partial"));
    }
    await refreshCurrent();
  } catch (error) {
    ElMessage.error(errorText(error));
  } finally {
    undoing.value = false;
  }
}

function startNewTask() {
  lastJob.value = null;
  rules.value = [];
  methodPickerOpen.value = false;
  currentStep.value = 1;
  window.scrollTo({ top: 0, behavior: "smooth" });
}

function goTemplates() {
  void router.push({ name: "templates" });
}

function goJobs() {
  if (lastJob.value) {
    void router.push({ name: "jobs", query: { job: lastJob.value.id } });
  } else {
    void router.push({ name: "jobs" });
  }
}

function previewRowClass({ row }: { row: PlanResult["items"][number] }): string {
  return `preview-row-${row.status}`;
}

/* -------------------------- selection handoff ----------------------- */

async function applyPendingSelection(): Promise<boolean> {
  try {
    const pending = await getSelection();
    await clearPendingSelection();
    const paths = pending.paths ?? [];
    if (paths.length === 0) return false;
    externalPaths.value = paths;
    const firstParent = getParentPath(paths[0]) || drives.value[0]?.root || "";
    if (!firstParent) return false;
    await openDirectory(firstParent);
    await nextTick();
    for (const entry of entries.value) {
      if (entry.is_directory) continue;
      if (externalPaths.value.includes(entry.path)) {
        tableRef.value?.toggleRowSelection(entry, true);
        externalPaths.value = externalPaths.value.filter((item) => item !== entry.path);
      }
    }
    return true;
  } catch (error) {
    ElMessage.error(errorText(error));
    return false;
  }
}

watch(
  () => route.query.t,
  async () => {
    if (route.query.selection === "1") {
      currentStep.value = 1;
      await nextTick();
      await applyPendingSelection();
    }
  },
);

watch(
  () => route.query.path,
  async (value) => {
    if (typeof value === "string" && value && value !== currentPath.value) {
      await openDirectory(value);
      currentStep.value = 1;
    }
  },
);

watch(
  pendingPath,
  async (path) => {
    if (!path) return;
    pendingPath.value = null;
    if (effectiveSelectedPaths.value.length > 0 || previewResult.value) {
      try {
        await ElMessageBox.confirm(
          t("workbench.confirm.switchMessage"),
          t("workbench.confirm.switchTitle"),
          {
            confirmButtonText: t("workbench.confirm.switchOk"),
            cancelButtonText: t("workbench.undo.cancel"),
            type: "warning",
          },
        );
      } catch {
        return;
      }
    }
    await openDirectory(path);
    currentStep.value = 1;
  },
  { immediate: true },
);

/* ------------------------------- draft ------------------------------ */

const DRAFT_KEY = "renamehub.workbench.draft";

interface WorkbenchDraft {
  rules?: RuleItem[];
  filterInclude?: string;
  filterExclude?: string;
  path?: string;
  selectedPaths?: string[];
  externalPaths?: string[];
  step?: number;
}

function readDraft(): WorkbenchDraft | null {
  try {
    const raw = sessionStorage.getItem(DRAFT_KEY);
    if (!raw) return null;
    const parsed = JSON.parse(raw);
    return parsed && typeof parsed === "object" ? (parsed as WorkbenchDraft) : null;
  } catch {
    return null;
  }
}

function saveDraft() {
  try {
    sessionStorage.setItem(
      DRAFT_KEY,
      JSON.stringify({
        rules: rules.value,
        filterInclude: filterInclude.value,
        filterExclude: filterExclude.value,
        path: currentPath.value,
        selectedPaths: selectedPaths.value,
        externalPaths: externalPaths.value,
        step: currentStep.value,
      } satisfies WorkbenchDraft),
    );
  } catch {
    // Session storage may be unavailable; drafts are a convenience only.
  }
}

watch(
  rules,
  () => {
    invalidatePreview();
    saveDraft();
  },
  { deep: true },
);
watch(selectedPaths, () => {
  invalidatePreview();
  saveDraft();
});
watch(externalPaths, () => {
  invalidatePreview();
  saveDraft();
});
watch([filterInclude, filterExclude], () => {
  invalidatePreview();
  saveDraft();
});
watch(currentPath, () => saveDraft());
watch(currentStep, () => saveDraft());

onMounted(async () => {
  window.addEventListener("resize", onViewportResize);
  try {
    drives.value = await getDrives();
    const draft = readDraft();
    const presetId = typeof route.query.preset === "string" ? route.query.preset : "";
    const preset = presetId ? findPreset(presetId) : undefined;
    if (preset) {
      rules.value = rulesFromPreset(preset.rules);
      ElMessage.success(t("workbench.msg.presetApplied", { name: preset.name }));
    } else if (
      draft &&
      Array.isArray(draft.rules) &&
      draft.rules.length > 0 &&
      route.query.selection !== "1" &&
      !route.query.path
    ) {
      rules.value = draft.rules;
      filterInclude.value = draft.filterInclude || "";
      filterExclude.value = draft.filterExclude || "";
    }
    let handledSelection = false;
    if (route.query.selection === "1") {
      handledSelection = await applyPendingSelection();
    }
    const queryPath = typeof route.query.path === "string" ? route.query.path : "";
    const restorePath = queryPath || (!handledSelection ? draft?.path || "" : "");
    if (restorePath) {
      await openDirectory(restorePath);
    } else if (!handledSelection && !currentPath.value) {
      let initialPath = "";
      try {
        const home = await getHomeDirectory();
        initialPath = home.path || "";
      } catch {
        initialPath = "";
      }
      if (!initialPath) {
        initialPath =
          drives.value.find((drive) => drive.letter.toUpperCase() !== "C")?.root ||
          drives.value[0]?.root ||
          "";
      }
      if (!initialPath) {
        ElMessage.warning(t("workbench.msg.noDrives"));
      } else {
        await openDirectory(initialPath);
      }
    }
    if (
      restorePath &&
      draft &&
      !queryPath &&
      route.query.selection !== "1" &&
      Array.isArray(draft.selectedPaths) &&
      draft.selectedPaths.length > 0
    ) {
      await nextTick();
      const wanted = new Set(draft.selectedPaths);
      for (const entry of entries.value) {
        if (!entry.is_directory && wanted.has(entry.path)) {
          tableRef.value?.toggleRowSelection(entry, true);
          selectedPaths.value = [...selectedPaths.value, entry.path];
        }
      }
      if (Array.isArray(draft.externalPaths)) {
        externalPaths.value = draft.externalPaths;
      }
    }
    if (preset) {
      currentStep.value = effectiveSelectedPaths.value.length > 0 ? 2 : 1;
      void router.replace({
        name: "workbench",
        query: queryPath ? { path: queryPath } : {},
      });
    } else if (handledSelection) {
      currentStep.value = 1;
    } else if (draft && !queryPath && typeof draft.step === "number") {
      currentStep.value = draft.step >= 2 ? 2 : 1;
    }
  } catch (error) {
    ElMessage.error(errorText(error));
  }
});

function onViewportResize() {
  viewportHeight.value = window.innerHeight;
}

onBeforeUnmount(() => {
  window.removeEventListener("resize", onViewportResize);
});
</script>

<template>
  <div class="workbench">
    <div class="wizard-head">
      <div class="wizard-steps" role="list" :aria-label="t('workbench.stepsAria')">
        <template v-for="(step, index) in wizardSteps" :key="step.n">
          <button
            type="button"
            class="wizard-step"
            :class="{ 'is-active': currentStep === step.n, 'is-done': currentStep > step.n }"
            :aria-current="currentStep === step.n ? 'step' : undefined"
            @click="goToStep(step.n)"
          >
            <span class="wizard-step-index">
              <el-icon v-if="currentStep > step.n"><CircleCheck /></el-icon>
              <template v-else>{{ step.n }}</template>
            </span>
            <span class="wizard-step-copy">
              <strong>{{ step.title }}</strong>
              <span>{{ step.desc }}</span>
            </span>
          </button>
          <span v-if="index < wizardSteps.length - 1" class="wizard-line" :class="{ 'is-done': currentStep > step.n }"></span>
        </template>
      </div>
      <div class="wizard-selection">
        <span v-if="effectiveSelectedPaths.length > 0" class="rh-pill is-accent">
          {{ t("workbench.selectedCount", { n: effectiveSelectedPaths.length, size: formatBytes(selectedBytes) }) }}
        </span>
        <span v-else-if="lastJob" class="rh-pill is-success">{{ t("workbench.taskDone") }}</span>
        <span v-else class="rh-pill">{{ t("workbench.noFilesSelected") }}</span>
      </div>
    </div>

    <div v-if="externalPaths.length > 0" class="external-selection">
      <el-icon><FolderOpened /></el-icon>
      <span>{{ t("workbench.externalNotice", { n: externalPaths.length }) }}</span>
      <el-button text type="primary" size="small" @click="clearExternalSelection">{{ t("workbench.remove") }}</el-button>
    </div>

    <!-- Step 1: files -->
    <template v-if="currentStep === 1">
      <section class="rh-card file-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">{{ t("workbench.files.title") }}</h3>
            <p class="rh-card-sub">{{ t("workbench.files.subtitle") }}</p>
          </div>
        </div>

        <div class="path-row">
          <el-select
            v-model="selectedDrive"
            class="drive-select"
            :placeholder="t('workbench.placeholder.drive')"
            @change="onDriveChange"
          >
            <el-option
              v-for="drive in drives"
              :key="drive.root"
              :label="driveLabel(drive)"
              :value="drive.root"
            />
          </el-select>
          <el-input
            v-model="pathInput"
            class="path-input"
            :placeholder="t('workbench.placeholder.path')"
            clearable
            @keyup.enter="openCurrentPath"
          >
            <template #prefix>
              <el-icon><Folder /></el-icon>
            </template>
          </el-input>
          <el-button type="primary" @click="openCurrentPath">{{ t("workbench.open") }}</el-button>
          <el-tooltip :content="t('workbench.refreshDir')" placement="top">
            <el-button :icon="Refresh" class="refresh-button" :aria-label="t('workbench.refreshDir')" @click="refreshCurrent" />
          </el-tooltip>
        </div>

        <div class="browser-bar">
          <div class="crumbs">
            <el-tooltip :content="t('workbench.up')" placement="top">
              <button
                type="button"
                class="crumb-up"
                :disabled="!canGoUp"
                :aria-label="t('workbench.up')"
                @click="goUp"
              >
                <el-icon><ArrowUp /></el-icon>
              </button>
            </el-tooltip>
            <template v-if="crumbs.length > 0">
              <template v-for="(crumb, index) in crumbs" :key="crumb.path">
                <span v-if="index > 0" class="crumb-sep">/</span>
                <button
                  type="button"
                  class="crumb"
                  :class="{ 'is-current': index === crumbs.length - 1 }"
                  @click="openDirectory(crumb.path)"
                >
                  {{ crumb.label }}
                </button>
              </template>
            </template>
            <span v-else class="crumb is-current">{{ t("workbench.noDir") }}</span>
          </div>
          <div class="browser-tools">
            <el-input
              v-model="filterText"
              class="filter-input"
              :placeholder="t('workbench.placeholder.filter')"
              clearable
              :prefix-icon="Search"
              @input="handleFilterChange"
            />
            <el-button text type="primary" :disabled="visibleFiles.length === 0" @click="toggleSelectAll">
              {{ allVisibleSelected ? t("workbench.unselectAll") : t("workbench.selectAll") }}
            </el-button>
          </div>
        </div>

        <div class="table-shell file-table-shell">
          <el-table
            ref="tableRef"
            v-loading="loadingDir"
            :data="filteredEntries"
            row-key="path"
            :height="fileTableHeight"
            class="rh-table file-table"
            @selection-change="handleSelectionChange"
          >
            <el-table-column type="selection" width="42" :selectable="isSelectable" />
            <el-table-column :label="t('workbench.col.name')" min-width="190">
              <template #default="{ row }">
                <button
                  type="button"
                  class="file-name"
                  :title="row.is_directory ? t('workbench.openFolderTitle', { name: row.name }) : row.name"
                  @click="row.is_directory ? openDirectory(row.path) : toggleFileSelection(row)"
                >
                  <FileTypeIcon :name="row.name" :is-directory="row.is_directory" />
                  <span class="file-name-text">{{ row.name }}</span>
                </button>
              </template>
            </el-table-column>
            <el-table-column :label="t('workbench.col.type')" width="64">
              <template #default="{ row }">
                <span class="cell-muted">{{ row.is_directory ? t("workbench.kind.folder") : t("workbench.kind.file") }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('workbench.col.size')" width="76" align="right">
              <template #default="{ row }">
                <span class="cell-muted cell-num">{{ row.is_directory ? "—" : formatBytes(row.size) }}</span>
              </template>
            </el-table-column>
            <el-table-column :label="t('workbench.col.modified')" width="140">
              <template #default="{ row }">
                <span class="cell-muted cell-num">{{ formatFileTime(row.modified_filetime) }}</span>
              </template>
            </el-table-column>
            <template #empty>
              <div class="empty-state">
                <span class="empty-art">
                  <el-icon><Folder /></el-icon>
                </span>
                <strong>{{ filterText ? t("workbench.empty.noMatch") : t("workbench.empty.folder") }}</strong>
                <p>
                  {{ filterText ? t("workbench.empty.noMatchHint") : t("workbench.empty.folderHint") }}
                </p>
              </div>
            </template>
          </el-table>
        </div>

        <div class="list-footer">
          <span>
            {{ filterText ? t("workbench.footer.filtered", { n: filteredEntries.length }) : t("workbench.footer.current", { n: entries.length }) }}
            <template v-if="effectiveSelectedPaths.length > 0"> · {{ t("workbench.footer.selected", { n: effectiveSelectedPaths.length }) }}</template>
            <template v-if="hiddenSelectedCount > 0">{{ t("workbench.footer.hidden", { n: hiddenSelectedCount }) }}</template>
          </span>
          <div class="list-footer-actions">
            <el-button v-if="effectiveSelectedPaths.length > 0" text @click="clearSelection">{{ t("workbench.clearSelection") }}</el-button>
            <el-button v-if="hasMore" link type="primary" :loading="loadingMore" @click="loadMore">{{ t("workbench.loadMore") }}</el-button>
          </div>
        </div>
      </section>

      <div class="step-actions">
        <span class="step-hint">
          {{ effectiveSelectedPaths.length > 0 ? t("workbench.nextHint.selected", { n: effectiveSelectedPaths.length }) : t("workbench.nextHint.pick") }}
        </span>
        <el-button type="primary" :disabled="effectiveSelectedPaths.length === 0" @click="goNextFromFiles">
          {{ t("workbench.nextMethod") }}
          <el-icon class="el-icon--right"><ArrowRight /></el-icon>
        </el-button>
      </div>
    </template>

    <!-- Step 2: method -->
    <template v-else-if="currentStep === 2">
      <section class="rh-card method-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">{{ t("workbench.method.title") }}</h3>
            <p class="rh-card-sub">{{ t("workbench.method.subtitle") }}</p>
          </div>
          <el-button text type="primary" @click="goTemplates">{{ t("workbench.method.templates") }}</el-button>
        </div>

        <div v-if="rules.length === 0 || methodPickerOpen" class="method-picker">
          <div class="method-grid">
            <button
              v-for="option in commonMethods"
              :key="option.value"
              type="button"
              class="method-option"
              :title="option.hint"
              @click="chooseMethod(option.value)"
            >
              <span class="method-option-label">{{ option.label }}</span>
              <span class="method-option-example">{{ option.example }}</span>
            </button>
          </div>
          <button type="button" class="method-more" :aria-expanded="showMoreMethods" @click="showMoreMethods = !showMoreMethods">
            <span>{{ showMoreMethods ? t("workbench.method.less") : t("workbench.method.more") }}</span>
            <el-icon :class="{ 'is-open': showMoreMethods }"><ArrowDown /></el-icon>
          </button>
          <div v-if="showMoreMethods" class="method-grid method-grid-more">
            <button
              v-for="option in moreMethods"
              :key="option.value"
              type="button"
              class="method-option"
              :title="option.hint"
              @click="chooseMethod(option.value)"
            >
              <span class="method-option-label">{{ option.label }}</span>
              <span class="method-option-example">{{ option.example }}</span>
            </button>
          </div>
        </div>

        <div v-else class="rule-editor">
          <div class="rule-list">
            <div
              v-for="(rule, index) in rules"
              :key="rule.id"
              class="rule-card"
              :class="{ 'is-invalid': Boolean(ruleError(rule)) }"
            >
              <div class="rule-rail">
                <span class="rule-index">{{ index + 1 }}</span>
                <span v-if="index < rules.length - 1" class="rule-connector"></span>
              </div>
              <div class="rule-body">
                <div class="rule-head">
                  <div class="rule-type-line">
                    <span class="rule-type-name">{{ ruleTitle(rule) }}</span>
                  </div>
                  <div class="rule-actions">
                    <el-tooltip :content="t('workbench.rule.moveUp')" placement="top">
                      <button
                        type="button"
                        class="rule-action"
                        :disabled="index === 0"
                        :aria-label="t('workbench.rule.moveUpAria')"
                        @click="moveRule(index, -1)"
                      >
                        <el-icon><ArrowUp /></el-icon>
                      </button>
                    </el-tooltip>
                    <el-tooltip :content="t('workbench.rule.moveDown')" placement="top">
                      <button
                        type="button"
                        class="rule-action"
                        :disabled="index === rules.length - 1"
                        :aria-label="t('workbench.rule.moveDownAria')"
                        @click="moveRule(index, 1)"
                      >
                        <el-icon><ArrowDown /></el-icon>
                      </button>
                    </el-tooltip>
                    <el-tooltip :content="t('workbench.rule.delete')" placement="top">
                      <button
                        type="button"
                        class="rule-action is-danger"
                        :aria-label="t('workbench.rule.deleteAria')"
                        @click="removeRule(index)"
                      >
                        <el-icon><Delete /></el-icon>
                      </button>
                    </el-tooltip>
                  </div>
                </div>

                <p class="rule-example">{{ t("workbench.rule.example", { example: ruleTypeExample(rule.type) }) }}</p>

                <template v-if="rule.type === 'strip_prefix' || rule.type === 'strip_suffix'">
                  <p class="rule-hint">{{ t("workbench.rule.stripHint") }}</p>
                  <details class="rule-advanced">
                    <summary>{{ t("workbench.rule.advancedPattern") }}</summary>
                    <el-input
                      v-model="rule.pattern"
                      class="pattern-input mono field-gap"
                      spellcheck="false"
                      :placeholder="rule.type === 'strip_prefix' ? t('workbench.placeholder.stripPrefix') : t('workbench.placeholder.stripSuffix')"
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="pattern-prefix">{{ t("workbench.prefix.regex") }}</span></template>
                    </el-input>
                  </details>
                </template>

                <template v-else-if="rule.type === 'find_replace'">
                  <div class="field-row">
                    <el-input
                      v-model="rule.search"
                      :placeholder="t('workbench.placeholder.find')"
                      clearable
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="field-prefix">{{ t("workbench.prefix.find") }}</span></template>
                    </el-input>
                    <el-input
                      v-model="rule.replace"
                      :placeholder="t('workbench.placeholder.replace')"
                      clearable
                      @keyup.enter="previewChangesClicked"
                    >
                      <template #prefix><span class="field-prefix">{{ t("workbench.prefix.replace") }}</span></template>
                    </el-input>
                  </div>
                  <div class="field-row field-row-options">
                    <el-select v-model="rule.match" class="compact-select">
                      <el-option :label="t('workbench.opt.replaceAll')" value="all" />
                      <el-option :label="t('workbench.opt.replaceFirst')" value="first" />
                    </el-select>
                    <el-checkbox v-model="rule.caseSensitive">{{ t("workbench.opt.caseSensitive") }}</el-checkbox>
                  </div>
                </template>

                <template v-else-if="rule.type === 'regex_replace'">
                  <el-input
                    v-model="rule.pattern"
                    class="pattern-input mono"
                    spellcheck="false"
                    :placeholder="t('workbench.placeholder.regexPattern')"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">{{ t("workbench.prefix.regex") }}</span></template>
                  </el-input>
                  <el-input
                    v-model="rule.replacement"
                    class="pattern-input mono field-gap"
                    spellcheck="false"
                    :placeholder="t('workbench.placeholder.regexReplacement')"
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix><span class="pattern-prefix">{{ t("workbench.prefix.replace") }}</span></template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'case'">
                  <el-select v-model="rule.mode" class="mode-select">
                    <el-option :label="t('workbench.opt.lower')" value="lower" />
                    <el-option :label="t('workbench.opt.upper')" value="upper" />
                    <el-option :label="t('workbench.opt.title')" value="title" />
                    <el-option :label="t('workbench.opt.capitalize')" value="capitalize" />
                  </el-select>
                </template>

                <template v-else-if="rule.type === 'add_prefix' || rule.type === 'add_suffix'">
                  <el-input
                    v-model="rule.text"
                    :placeholder="rule.type === 'add_prefix' ? t('workbench.placeholder.addPrefix') : t('workbench.placeholder.addSuffix')"
                    clearable
                    @keyup.enter="previewChangesClicked"
                  >
                    <template #prefix>
                      <span class="pattern-prefix">{{ rule.type === "add_prefix" ? t("workbench.prefix.prefix") : t("workbench.prefix.suffix") }}</span>
                    </template>
                  </el-input>
                </template>

                <template v-else-if="rule.type === 'trim'">
                  <el-select v-model="rule.mode" class="mode-select">
                    <el-option :label="t('workbench.opt.trimBoth')" value="both" />
                    <el-option :label="t('workbench.opt.trimStart')" value="start" />
                    <el-option :label="t('workbench.opt.trimEnd')" value="end" />
                  </el-select>
                </template>

                <template v-else-if="rule.type === 'numbering'">
                  <div class="number-grid">
                    <label class="number-field">
                      <span>{{ t("workbench.num.start") }}</span>
                      <el-input-number v-model="rule.start" :min="0" :max="999999" :controls="false" />
                    </label>
                    <label class="number-field">
                      <span>{{ t("workbench.num.padding") }}</span>
                      <el-input-number v-model="rule.padding" :min="0" :max="12" :controls="false" />
                    </label>
                    <label class="number-field number-field-wide">
                      <span>{{ t("workbench.num.position") }}</span>
                      <el-select v-model="rule.position">
                        <el-option :label="t('workbench.num.prefix')" value="prefix" />
                        <el-option :label="t('workbench.num.suffix')" value="suffix" />
                      </el-select>
                    </label>
                  </div>
                  <details class="rule-advanced">
                    <summary>{{ t("workbench.num.advancedStepSep") }}</summary>
                    <div class="number-grid">
                      <label class="number-field">
                        <span>{{ t("workbench.num.step") }}</span>
                        <el-input-number v-model="rule.step" :min="1" :max="10000" :controls="false" />
                      </label>
                      <label class="number-field">
                        <span>{{ t("workbench.num.separator") }}</span>
                        <el-input v-model="rule.separator" maxlength="16" />
                      </label>
                    </div>
                  </details>
                </template>

                <template v-else-if="rule.type === 'date'">
                  <div class="date-grid">
                    <label class="number-field">
                      <span>{{ t("workbench.date.format") }}</span>
                      <el-input v-model="rule.format" class="pattern-input mono" placeholder="yyyyMMdd" />
                    </label>
                    <label class="number-field">
                      <span>{{ t("workbench.num.position") }}</span>
                      <el-select v-model="rule.position">
                        <el-option :label="t('workbench.num.prefix')" value="prefix" />
                        <el-option :label="t('workbench.num.suffix')" value="suffix" />
                      </el-select>
                    </label>
                  </div>
                  <details class="rule-advanced">
                    <summary>{{ t("workbench.date.advancedSep") }}</summary>
                    <div class="number-grid">
                      <label class="number-field">
                        <span>{{ t("workbench.num.separator") }}</span>
                        <el-input v-model="rule.separator" maxlength="16" />
                      </label>
                    </div>
                  </details>
                </template>

                <template v-else-if="rule.type === 'template'">
                  <el-input
                    v-model="rule.text"
                    type="textarea"
                    :rows="2"
                    resize="none"
                    class="pattern-input mono"
                    spellcheck="false"
                    :placeholder="t('workbench.placeholder.template')"
                    :data-rule-id="rule.id"
                  />
                  <div class="template-vars">
                    <button
                      v-for="item in TEMPLATE_HINTS"
                      :key="item.token"
                      type="button"
                      class="template-var"
                      :title="item.desc"
                      @mousedown.prevent
                      @click="insertTemplateToken(rule, item.token)"
                    >
                      {{ item.token }}
                    </button>
                  </div>
                </template>

                <div v-else class="rule-note">
                  <el-icon><Document /></el-icon>
                  {{ t("workbench.rule.parentNote") }}
                </div>
                <p
                  v-if="rule.type !== 'parent_name' && rule.type !== 'strip_prefix' && rule.type !== 'strip_suffix'"
                  class="rule-hint"
                >
                  {{ ruleTypeHint(rule.type) }}
                </p>
                <p v-if="ruleError(rule)" class="rule-error" role="alert">{{ ruleError(rule) }}</p>
              </div>
            </div>
          </div>

          <div class="rule-editor-actions">
            <el-button text @click="openMethodPicker(true)">{{ t("workbench.rule.changeMethod") }}</el-button>
            <el-button text type="primary" @click="openMethodPicker(false)">{{ t("workbench.rule.addAnother") }}</el-button>
          </div>
        </div>

        <details class="advanced-box">
          <summary>{{ t("workbench.filter.title") }}</summary>
          <p class="advanced-box-hint">{{ t("workbench.filter.hint") }}</p>
          <div class="filter-row">
            <el-input v-model="filterInclude" :placeholder="t('workbench.placeholder.include')" clearable>
              <template #prefix><span class="pattern-prefix">{{ t("workbench.prefix.include") }}</span></template>
            </el-input>
            <el-input v-model="filterExclude" :placeholder="t('workbench.placeholder.exclude')" clearable>
              <template #prefix><span class="pattern-prefix">{{ t("workbench.prefix.exclude") }}</span></template>
            </el-input>
          </div>
        </details>
      </section>

      <div class="step-actions">
        <el-button @click="goToStep(1)">{{ t("workbench.prevFiles") }}</el-button>
        <div class="step-actions-right">
          <span class="step-hint">
            {{ rules.length === 0 ? t("workbench.stepHint.pickMethod") : t("workbench.stepHint.rules", { files: effectiveSelectedPaths.length, rules: rules.length }) }}
          </span>
          <el-button
            type="primary"
            :icon="VideoPlay"
            :loading="previewLoading"
            :disabled="effectiveSelectedPaths.length === 0 || rules.length === 0"
            @click="runPreview(true)"
          >
            {{ t("workbench.nextPreview") }}
          </el-button>
        </div>
      </div>
    </template>

    <!-- Step 3: preview & execute -->
    <template v-else>
      <section ref="previewCardRef" class="rh-card preview-card">
        <div class="rh-card-head">
          <div>
            <h3 class="rh-card-title">{{ t("workbench.preview.title") }}</h3>
            <p class="rh-card-sub">{{ t("workbench.preview.subtitle") }}</p>
          </div>
          <div class="preview-head-actions">
            <span v-if="previewResult" class="rh-pill" :class="blockerCount > 0 ? 'is-warning' : 'is-success'">
              {{ blockerCount > 0 ? t("workbench.preview.blockers", { n: blockerCount }) : t("workbench.preview.ready", { n: previewResult.summary.ready }) }}
            </span>
            <span v-else-if="lastJob" class="rh-pill is-success">{{ t("workbench.preview.done") }}</span>
            <span v-else class="rh-pill">{{ t("workbench.preview.waiting") }}</span>
            <el-button
              v-if="previewResult"
              :icon="Refresh"
              :loading="previewLoading"
              @click="previewChangesClicked"
            >
              {{ t("workbench.preview.reRun") }}
            </el-button>
            <el-button
              v-if="previewResult"
              type="primary"
              :loading="applying"
              :disabled="!canExecute"
              @click="executeChanges"
            >
              {{ executeLabel }}
            </el-button>
          </div>
        </div>

        <div v-if="lastJob" class="job-result" :class="`is-${lastJob.state}`">
          <span class="job-result-icon">
            <el-icon v-if="lastJob.state === 'succeeded'"><CircleCheck /></el-icon>
            <el-icon v-else-if="lastJob.state === 'undone'"><RefreshLeft /></el-icon>
            <el-icon v-else><Warning /></el-icon>
          </span>
          <div class="job-result-copy">
            <strong>
              {{ lastJob.state === "undone" ? t("workbench.job.undone") : t("workbench.job.state", { state: stateLabel(lastJob.state) }) }}
              <span class="mono job-result-id">{{ shortenId(lastJob.id) }}</span>
            </strong>
            <span>
              {{ t("workbench.job.done", { n: lastJob.summary.done ?? 0 }) }}
              <template v-if="lastJob.summary.unchanged">{{ t("workbench.job.unchanged", { n: lastJob.summary.unchanged }) }}</template>
              <template v-if="lastJob.summary.skipped">{{ t("workbench.job.skipped", { n: lastJob.summary.skipped }) }}</template>
              <template v-if="lastJob.summary.failed">{{ t("workbench.job.failed", { n: lastJob.summary.failed }) }}</template>
              <template v-if="lastJob.summary.undone">{{ t("workbench.job.undoneCount", { n: lastJob.summary.undone }) }}</template>
            </span>
          </div>
          <div class="job-result-actions">
            <el-button size="small" :icon="Clock" @click="goJobs">{{ t("workbench.job.details") }}</el-button>
            <el-button
              v-if="lastJob.can_undo"
              size="small"
              type="primary"
              plain
              :icon="RefreshLeft"
              :loading="undoing"
              @click="undoLast"
            >
              {{ t("workbench.job.undo") }}
            </el-button>
          </div>
        </div>

        <template v-if="previewResult">
          <div class="preview-summary">
            <div class="preview-tile is-ready">
              <span class="tile-value">{{ previewResult.summary.ready }}</span>
              <span class="tile-label">{{ t("workbench.tile.ready") }}</span>
            </div>
            <div class="preview-tile is-unchanged">
              <span class="tile-value">{{ previewResult.summary.unchanged }}</span>
              <span class="tile-label">{{ t("workbench.tile.unchanged") }}</span>
            </div>
            <div class="preview-tile is-conflict">
              <span class="tile-value">{{ previewResult.summary.conflict }}</span>
              <span class="tile-label">{{ t("workbench.tile.conflict") }}</span>
            </div>
            <div class="preview-tile is-error">
              <span class="tile-value">{{ previewResult.summary.error }}</span>
              <span class="tile-label">{{ t("workbench.tile.error") }}</span>
            </div>
            <div class="preview-tile is-skipped">
              <span class="tile-value">{{ previewResult.summary.skipped }}</span>
              <span class="tile-label">{{ t("workbench.tile.skipped") }}</span>
            </div>
          </div>

          <el-alert
            v-if="blockerCount > 0"
            class="preview-alert"
            type="warning"
            :closable="false"
            show-icon
            :title="t('workbench.alert.title', { n: blockerCount })"
            :description="t('workbench.alert.desc')"
          />

          <div class="table-shell preview-table-shell">
            <el-table
              :data="previewItems"
              row-key="index"
              :height="previewTableHeight"
              class="rh-table preview-table"
              :row-class-name="previewRowClass"
            >
              <el-table-column :label="t('workbench.col.oldName')" min-width="150">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" variant="old" />
                </template>
              </el-table-column>
              <el-table-column :label="t('workbench.col.newName')" min-width="170">
                <template #default="{ row }">
                  <NameDiff :old-name="row.old_name" :new-name="row.new_name" />
                </template>
              </el-table-column>
              <el-table-column :label="t('workbench.col.note')" min-width="170">
                <template #default="{ row }">
                  <span v-if="row.code" class="status-reason" :title="row.message">
                    {{ describeCode(row.code, row.message) }}
                  </span>
                  <span v-else class="cell-muted">—</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('workbench.col.status')" width="92">
                <template #default="{ row }">
                  <span class="status-tag" :class="`is-${planStatusType(row.status)}`">
                    {{ planStatusLabel(row.status) }}
                  </span>
                </template>
              </el-table-column>
            </el-table>
          </div>
        </template>

        <div v-else-if="lastJob" class="done-panel">
          <span class="empty-art"><el-icon><CircleCheck /></el-icon></span>
          <strong>{{ lastJob.state === "undone" ? t("workbench.done.undone") : t("workbench.done.done") }}</strong>
          <p>{{ t("workbench.done.hint") }}</p>
          <div class="done-actions">
            <el-button type="primary" @click="startNewTask">{{ t("workbench.done.continue") }}</el-button>
            <el-button @click="goJobs">{{ t("workbench.done.viewJobs") }}</el-button>
          </div>
        </div>

        <div v-else class="empty-state preview-empty">
          <span class="empty-art"><el-icon><MagicStick /></el-icon></span>
          <strong>{{ t("workbench.previewEmpty.title") }}</strong>
          <p>{{ t("workbench.previewEmpty.body") }}</p>
          <el-button type="primary" plain @click="goToStep(2)">{{ t("workbench.previewEmpty.action") }}</el-button>
        </div>
      </section>

      <div class="step-actions">
        <el-button @click="goToStep(2)">{{ t("workbench.prevMethod") }}</el-button>
        <span class="step-hint">
          {{ previewResult ? t("workbench.stepHint.check") : t("workbench.stepHint.rePreview") }}
        </span>
      </div>
    </template>
  </div>
</template>

<style scoped>
.workbench {
  display: flex;
  flex-direction: column;
  gap: 14px;
}

/* Wizard header */
.wizard-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 10px 18px;
  padding: 12px 16px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.wizard-steps {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 8px;
}

.wizard-step {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  padding: 4px 8px;
  color: var(--rh-muted);
  text-align: left;
  background: transparent;
  border: 0;
  border-radius: 6px;
  cursor: pointer;
}

.wizard-step:hover {
  background: var(--rh-surface-2);
}

.wizard-step-index {
  display: grid;
  place-items: center;
  width: 24px;
  height: 24px;
  flex-shrink: 0;
  color: var(--rh-muted);
  font-size: 11.5px;
  font-weight: 600;
  background: var(--rh-surface-3);
  border-radius: 50%;
}

.wizard-step-copy {
  display: flex;
  flex-direction: column;
  line-height: 1.3;
}

.wizard-step-copy strong {
  color: var(--rh-ink-2);
  font-size: 12.5px;
  font-weight: 600;
}

.wizard-step-copy span {
  color: var(--rh-faint);
  font-size: 10.5px;
}

.wizard-step.is-active .wizard-step-index {
  color: #fff;
  background: var(--rh-accent);
}

.wizard-step.is-active .wizard-step-copy strong {
  color: var(--rh-ink);
}

.wizard-step.is-done .wizard-step-index {
  color: var(--rh-success-ink);
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
}

.wizard-line {
  width: 26px;
  height: 1px;
  background: var(--rh-border);
}

.wizard-line.is-done {
  background: var(--rh-success-border);
}

.wizard-selection {
  display: flex;
  align-items: center;
  gap: 8px;
}

.external-selection {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 8px 10px;
  color: var(--rh-accent-strong);
  font-size: 12px;
  line-height: 1.5;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 8px;
}

.external-selection .el-icon {
  flex-shrink: 0;
  font-size: 14px;
}

.external-selection > span {
  flex: 1;
  min-width: 0;
}

/* Step actions */
.step-actions {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 10px;
  padding: 12px 16px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.step-actions-right {
  display: flex;
  align-items: center;
  gap: 10px;
  flex-wrap: wrap;
}

.step-hint {
  color: var(--rh-muted);
  font-size: 12px;
}

/* File step */
.file-card {
  min-width: 0;
}

.path-row {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-bottom: 10px;
}

.drive-select {
  width: 250px;
  flex-shrink: 0;
}

.path-input {
  flex: 1;
  min-width: 140px;
}

.browser-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  margin-bottom: 10px;
}

.crumbs {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 2px;
  min-width: 0;
  font-size: 12px;
}

.crumb-up {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  margin-right: 4px;
  color: var(--rh-muted);
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 6px;
  cursor: pointer;
}

.crumb-up:disabled {
  cursor: not-allowed;
  opacity: 0.45;
}

.crumb {
  padding: 2px 6px;
  color: var(--rh-muted);
  font-size: 12px;
  background: transparent;
  border: 0;
  border-radius: 4px;
  cursor: pointer;
}

.crumb:hover {
  color: var(--rh-accent);
  background: var(--rh-accent-soft);
}

.crumb.is-current {
  color: var(--rh-ink);
  font-weight: 550;
  cursor: default;
}

.crumb.is-current:hover {
  background: transparent;
}

.crumb-sep {
  color: var(--rh-faint);
}

.browser-tools {
  display: flex;
  align-items: center;
  gap: 4px;
  flex-shrink: 0;
}

.filter-input {
  width: 190px;
}

.file-table-shell {
  position: relative;
}

.file-name {
  display: flex;
  align-items: center;
  gap: 8px;
  max-width: 100%;
  padding: 0;
  color: var(--rh-ink);
  font-size: 12.5px;
  text-align: left;
  background: transparent;
  border: 0;
  cursor: pointer;
}

.file-name:hover .file-name-text {
  color: var(--rh-accent);
}

.file-name-text {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.cell-muted {
  color: var(--rh-muted);
}

.cell-num {
  font-variant-numeric: tabular-nums;
}

.list-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding-top: 10px;
  color: var(--rh-muted);
  font-size: 12px;
}

.list-footer-actions {
  display: flex;
  align-items: center;
  gap: 4px;
}

/* Method step */
.method-card {
  min-width: 0;
}

.method-picker {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.method-grid {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 10px;
}

.method-option {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 4px;
  padding: 12px 14px;
  text-align: left;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
  cursor: pointer;
  transition: border-color 0.15s ease, background-color 0.15s ease, box-shadow 0.15s ease;
}

.method-option:hover {
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
  box-shadow: var(--rh-shadow-sm);
}

.method-option-label {
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
}

.method-option-example {
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.45;
}

.method-more {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  padding: 8px 10px;
  color: var(--rh-muted);
  font-size: 12px;
  text-align: left;
  background: var(--rh-surface-2);
  border: 1px dashed var(--rh-border);
  border-radius: 6px;
  cursor: pointer;
}

.method-more:hover {
  color: var(--rh-accent-strong);
  border-color: var(--rh-accent-border);
}

.method-more .el-icon {
  font-size: 12px;
  transition: transform 0.16s ease;
}

.method-more .el-icon.is-open {
  transform: rotate(180deg);
}

.method-grid-more {
  margin-top: 2px;
}

.rule-editor {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.rule-editor-actions {
  display: flex;
  align-items: center;
  gap: 6px;
}

.rule-list {
  display: grid;
  gap: 10px;
}

.rule-card {
  display: flex;
  gap: 10px;
  padding: 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.rule-card.is-invalid {
  background: var(--rh-danger-soft);
  border-color: var(--rh-danger-border);
}

.rule-rail {
  display: flex;
  flex-direction: column;
  align-items: center;
  flex-shrink: 0;
  width: 24px;
}

.rule-index {
  display: grid;
  place-items: center;
  width: 24px;
  height: 24px;
  flex-shrink: 0;
  color: var(--rh-accent-strong);
  font-size: 11px;
  font-weight: 600;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 6px;
}

.rule-connector {
  width: 1px;
  flex: 1;
  min-height: 10px;
  margin-top: 4px;
  background: var(--rh-border);
}

.rule-body {
  flex: 1;
  min-width: 0;
}

.rule-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 8px;
  margin-bottom: 4px;
}

.rule-type-line {
  display: flex;
  align-items: center;
  gap: 8px;
  min-width: 0;
}

.rule-type-name {
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 600;
}

.rule-actions {
  display: flex;
  align-items: center;
  gap: 2px;
}

.rule-action {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  color: var(--rh-muted);
  font-size: 13px;
  background: transparent;
  border: 1px solid transparent;
  border-radius: 6px;
  cursor: pointer;
}

.rule-action:hover:not(:disabled) {
  color: var(--rh-accent);
  background: var(--rh-accent-soft);
}

.rule-action.is-danger:hover:not(:disabled) {
  color: var(--rh-danger-ink);
  background: var(--rh-danger-soft);
}

.rule-action:disabled {
  cursor: not-allowed;
  opacity: 0.35;
}

.rule-example {
  margin: 0 0 8px;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.5;
}

.pattern-input :deep(.el-input__inner),
.pattern-input :deep(.el-textarea__inner) {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 12px;
}

.pattern-prefix {
  color: var(--rh-faint);
  font-family: var(--el-font-family);
  font-size: 11px;
}

.field-prefix {
  color: var(--rh-faint);
  font-size: 11px;
}

.field-row {
  display: flex;
  gap: 8px;
}

.field-row > * {
  flex: 1;
  min-width: 0;
}

.field-row-options {
  align-items: center;
  margin-top: 8px;
}

.compact-select {
  width: 130px;
  flex: 0 0 auto;
}

.mode-select {
  width: 240px;
}

.field-gap {
  margin-top: 8px;
}

.number-grid,
.date-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(110px, 1fr));
  gap: 8px;
}

.number-field {
  display: flex;
  flex-direction: column;
  gap: 4px;
  min-width: 0;
}

.number-field > span {
  color: var(--rh-muted);
  font-size: 11px;
}

.number-field-wide {
  grid-column: span 2;
}

.template-vars {
  display: flex;
  flex-wrap: wrap;
  gap: 4px;
  margin-top: 6px;
}

.template-var {
  padding: 2px 6px;
  color: var(--rh-ink-2);
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 10.5px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 4px;
  cursor: pointer;
}

.template-var:hover {
  color: var(--rh-accent-strong);
  background: var(--rh-accent-soft);
  border-color: var(--rh-accent-border);
}

.rule-note {
  display: flex;
  align-items: flex-start;
  gap: 6px;
  padding: 7px 9px;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.6;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border-soft);
  border-radius: 6px;
}

.rule-note .el-icon {
  margin-top: 2px;
  color: var(--rh-accent);
}

.rule-hint {
  margin: 7px 2px 0;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.55;
}

.rule-error {
  margin: 6px 2px 0;
  color: var(--rh-danger-ink);
  font-size: 11.5px;
  line-height: 1.5;
}

.rule-advanced {
  margin-top: 8px;
  font-size: 11.5px;
}

.rule-advanced summary {
  color: var(--rh-muted);
  cursor: pointer;
  user-select: none;
}

.rule-advanced summary:hover {
  color: var(--rh-accent-strong);
}

.rule-advanced .number-grid {
  margin-top: 8px;
}

.advanced-box {
  margin-top: 12px;
  padding: 10px 12px;
  font-size: 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.advanced-box summary {
  color: var(--rh-ink-2);
  font-weight: 550;
  cursor: pointer;
  user-select: none;
}

.advanced-box-hint {
  margin: 6px 0 8px;
  color: var(--rh-faint);
  font-size: 11px;
  line-height: 1.5;
}

/* Preview step */
.preview-card {
  min-width: 0;
  scroll-margin-top: 80px;
}

.preview-head-actions {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  justify-content: flex-end;
  gap: 8px;
}

.job-result {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 11px 13px;
  margin-bottom: 14px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 8px;
}

.job-result.is-partial,
.job-result.is-failed,
.job-result.is-undo_partial {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.job-result.is-undone {
  background: var(--rh-surface-2);
  border-color: var(--rh-border);
}

.job-result-icon {
  display: grid;
  place-items: center;
  width: 32px;
  height: 32px;
  flex-shrink: 0;
  color: var(--rh-success-ink);
  font-size: 17px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-success-border);
  border-radius: 8px;
}

.job-result.is-partial .job-result-icon,
.job-result.is-failed .job-result-icon,
.job-result.is-undo_partial .job-result-icon {
  color: var(--rh-warning-ink);
  border-color: var(--rh-warning-border);
}

.job-result.is-undone .job-result-icon {
  color: var(--rh-muted);
  border-color: var(--rh-border);
}

.job-result-copy {
  display: flex;
  flex: 1;
  flex-direction: column;
  gap: 2px;
  min-width: 0;
}

.job-result-copy strong {
  display: flex;
  align-items: center;
  gap: 7px;
  color: var(--rh-ink);
  font-size: 12.5px;
  font-weight: 600;
}

.job-result-id {
  color: var(--rh-muted);
  font-size: 10.5px;
  font-weight: 400;
}

.job-result-copy > span {
  color: var(--rh-muted);
  font-size: 11px;
}

.job-result-actions {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}

.preview-summary {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 8px;
  margin-bottom: 12px;
}

.preview-tile {
  display: flex;
  flex-direction: column;
  gap: 3px;
  padding: 9px 11px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 8px;
}

.tile-value {
  color: var(--rh-ink);
  font-size: 19px;
  font-weight: 600;
  font-variant-numeric: tabular-nums;
  line-height: 1.15;
}

.tile-label {
  color: var(--rh-muted);
  font-size: 10.5px;
}

.preview-tile.is-ready {
  background: var(--rh-success-soft);
  border-color: var(--rh-success-border);
}

.preview-tile.is-ready .tile-value {
  color: var(--rh-success-ink);
}

.preview-tile.is-conflict {
  background: var(--rh-warning-soft);
  border-color: var(--rh-warning-border);
}

.preview-tile.is-conflict .tile-value {
  color: var(--rh-warning-ink);
}

.preview-tile.is-error {
  background: var(--rh-danger-soft);
  border-color: var(--rh-danger-border);
}

.preview-tile.is-error .tile-value {
  color: var(--rh-danger-ink);
}

.preview-tile.is-skipped .tile-value,
.preview-tile.is-unchanged .tile-value {
  color: var(--rh-muted);
}

.preview-alert {
  margin-bottom: 12px;
  border-radius: 8px;
}

.preview-table-shell {
  position: relative;
}

.status-reason {
  display: block;
  overflow: hidden;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.45;
  text-overflow: ellipsis;
  white-space: nowrap;
}

:deep(.preview-row-conflict) {
  --el-table-tr-bg-color: var(--rh-row-conflict-bg);
}

:deep(.preview-row-error) {
  --el-table-tr-bg-color: var(--rh-row-error-bg);
}

.done-panel {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 8px;
  padding: 34px 18px;
  text-align: center;
}

.done-panel .empty-art {
  display: grid;
  place-items: center;
  width: 44px;
  height: 44px;
  color: var(--rh-success-ink);
  font-size: 22px;
  background: var(--rh-success-soft);
  border: 1px solid var(--rh-success-border);
  border-radius: 12px;
}

.done-panel strong {
  color: var(--rh-ink);
  font-size: 14px;
  font-weight: 600;
}

.done-panel p {
  margin: 0;
  color: var(--rh-muted);
  font-size: 12px;
}

.done-actions {
  display: flex;
  gap: 8px;
  margin-top: 6px;
}

.preview-empty {
  padding: 36px 18px;
}

/* Responsive */
@media (max-width: 900px) {
  .wizard-head {
    padding: 10px 12px;
  }

  .wizard-step-copy span {
    display: none;
  }

  .wizard-line {
    width: 12px;
  }

  .method-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .path-row,
  .browser-bar {
    flex-wrap: wrap;
  }

  .drive-select {
    width: 100%;
  }

  .browser-tools {
    width: 100%;
  }

  .filter-input {
    flex: 1;
    width: auto;
  }

  .step-actions {
    flex-direction: column;
    align-items: stretch;
  }

  .step-actions-right {
    justify-content: space-between;
  }

  .preview-head-actions {
    width: 100%;
    justify-content: flex-start;
  }

  .job-result {
    flex-wrap: wrap;
  }

  .job-result-actions {
    width: 100%;
    justify-content: flex-end;
  }
}

@media (max-width: 560px) {
  .method-grid {
    grid-template-columns: minmax(0, 1fr);
  }

  .preview-summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .number-field-wide {
    grid-column: auto;
  }

  .field-row {
    flex-direction: column;
  }
}
</style>
