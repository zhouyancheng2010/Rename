"use strict";

const tokenMeta = document.querySelector('meta[name="rh-token"]');
const token = tokenMeta ? tokenMeta.content : "";
const apiBase = "/api/v1";

const state = {
  entries: [],
  selected: new Set(),
  lastJobId: "",
};

const elements = {
  health: document.getElementById("health"),
  drives: document.getElementById("drives"),
  path: document.getElementById("path"),
  refresh: document.getElementById("refresh"),
  pathHint: document.getElementById("pathHint"),
  listing: document.getElementById("listing"),
  selectionInfo: document.getElementById("selectionInfo"),
  enablePrefix: document.getElementById("enablePrefix"),
  pattern: document.getElementById("pattern"),
  parentName: document.getElementById("parentName"),
  preview: document.getElementById("preview"),
  apply: document.getElementById("apply"),
  undo: document.getElementById("undo"),
  selectAllFiles: document.getElementById("selectAllFiles"),
  output: document.getElementById("output"),
};

function log(value) {
  elements.output.textContent =
    typeof value === "string" ? value : JSON.stringify(value, null, 2);
}

async function api(path, options = {}) {
  const headers = new Headers(options.headers || {});
  headers.set("X-RH-Token", token);
  if (options.body && !headers.has("Content-Type")) {
    headers.set("Content-Type", "application/json");
  }
  const response = await fetch(apiBase + path, { ...options, headers });
  const body = await response.json();
  if (!response.ok || !body.ok) {
    const detail = body.message || `HTTP ${response.status}`;
    throw new Error(body.code ? `${body.code}: ${detail}` : detail);
  }
  return body.data;
}

function formatBytes(bytes) {
  if (!bytes) return "0 B";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let value = bytes;
  let index = 0;
  while (value >= 1024 && index < units.length - 1) {
    value /= 1024;
    index += 1;
  }
  return `${value.toFixed(index === 0 ? 0 : 1)} ${units[index]}`;
}

function rules() {
  const result = [];
  if (elements.enablePrefix.checked) {
    result.push({ type: "strip_prefix", pattern: elements.pattern.value });
  }
  if (elements.parentName.checked) {
    result.push({ type: "parent_name" });
  }
  return result;
}

function selectedPaths() {
  return state.entries
    .filter((entry) => state.selected.has(entry.path) && !entry.is_directory)
    .map((entry) => entry.path);
}

function updateSelectionInfo() {
  elements.selectionInfo.textContent = `已选 ${selectedPaths().length} 个文件`;
}

function renderDrives(drives) {
  elements.drives.textContent = "";
  for (const drive of drives) {
    const option = document.createElement("option");
    option.value = drive.root;
    const label = drive.label ? ` (${drive.label})` : "";
    option.textContent = `${drive.letter}: ${drive.type}${label} · 可用 ${formatBytes(drive.free_bytes)}`;
    elements.drives.appendChild(option);
  }
  if (drives.length > 0 && !elements.path.value) {
    elements.path.value = drives[0].root;
  }
}

function renderListing(entries, hasMore) {
  elements.listing.textContent = "";
  state.entries = entries;
  state.selected = new Set();
  for (const entry of entries) {
    const row = document.createElement("tr");
    const checkCell = document.createElement("td");
    const checkbox = document.createElement("input");
    checkbox.type = "checkbox";
    checkbox.disabled = entry.is_directory;
    checkbox.addEventListener("change", () => {
      if (checkbox.checked) state.selected.add(entry.path);
      else state.selected.delete(entry.path);
      updateSelectionInfo();
    });
    checkCell.appendChild(checkbox);
    row.appendChild(checkCell);

    const nameCell = document.createElement("td");
    const nameButton = document.createElement("button");
    nameButton.type = "button";
    nameButton.className = "link-button";
    nameButton.textContent = entry.name;
    if (entry.is_directory) {
      nameButton.addEventListener("click", () => openDirectory(entry.path));
    } else {
      nameButton.addEventListener("click", () => {
        checkbox.checked = !checkbox.checked;
        checkbox.dispatchEvent(new Event("change"));
      });
    }
    nameCell.appendChild(nameButton);
    row.appendChild(nameCell);

    const typeCell = document.createElement("td");
    typeCell.textContent = entry.is_directory ? "目录" : "文件";
    row.appendChild(typeCell);

    const sizeCell = document.createElement("td");
    sizeCell.textContent = entry.is_directory ? "-" : formatBytes(entry.size);
    row.appendChild(sizeCell);
    elements.listing.appendChild(row);
  }
  elements.pathHint.textContent = hasMore
    ? "目录条目较多，本页仅显示前 200 条（完整分页将在正式版提供）。"
    : `当前目录 ${entries.length} 项。`;
  updateSelectionInfo();
}

async function openDirectory(path) {
  if (!path) return;
  try {
    const data = await api(`/fs/list?path=${encodeURIComponent(path)}&limit=200`);
    elements.path.value = data.path;
    elements.pathHint.textContent = `当前目录 ${data.entries.length} 项。`;
    renderListing(data.entries, data.has_more);
  } catch (error) {
    log(String(error.message || error));
  }
}

async function refresh() {
  try {
    const drives = await api("/drives");
    renderDrives(drives.drives);
    const initialPath =
      elements.path.value || (drives.drives.length > 0 ? drives.drives[0].root : "");
    if (initialPath) {
      elements.path.value = initialPath;
      await openDirectory(initialPath);
    }
  } catch (error) {
    log(String(error.message || error));
  }
}

async function preview() {
  const paths = selectedPaths();
  if (paths.length === 0) {
    log("请先勾选至少一个文件。");
    return;
  }
  try {
    const data = await api("/preview", {
      method: "POST",
      body: JSON.stringify({ paths, rules: rules() }),
    });
    log({
      summary: data.summary,
      preview: data.items.map((item) => ({
        old: item.old_name,
        new: item.new_name,
        status: item.status,
        code: item.code,
      })),
    });
  } catch (error) {
    log(String(error.message || error));
  }
}

async function apply() {
  const paths = selectedPaths();
  if (paths.length === 0) {
    log("请先勾选至少一个文件。");
    return;
  }
  try {
    const job = await api("/jobs", {
      method: "POST",
      body: JSON.stringify({ paths, rules: rules() }),
    });
    state.lastJobId = job.id;
    elements.undo.disabled = !job.can_undo;
    log({ message: "已执行", job });
    await openDirectory(elements.path.value);
  } catch (error) {
    log(String(error.message || error));
  }
}

async function undo() {
  if (!state.lastJobId) return;
  try {
    const job = await api(`/jobs/${state.lastJobId}/undo`, { method: "POST" });
    elements.undo.disabled = !job.can_undo;
    log({ message: "已撤销", job });
    await openDirectory(elements.path.value);
  } catch (error) {
    log(String(error.message || error));
  }
}

async function init() {
  try {
    const health = await fetch(apiBase + "/health").then((response) => response.json());
    elements.health.textContent = health.ok
      ? `本地 Hub ${health.data.version} · db ${health.data.db}`
      : "本地 Hub 不可用";
    await refresh();
  } catch (error) {
    elements.health.textContent = "本地 Hub 不可用";
    log(String(error.message || error));
  }
}

elements.refresh.addEventListener("click", () => openDirectory(elements.path.value));
elements.drives.addEventListener("change", () => {
  elements.path.value = elements.drives.value;
  openDirectory(elements.path.value);
});
elements.preview.addEventListener("click", preview);
elements.apply.addEventListener("click", apply);
elements.undo.addEventListener("click", undo);
elements.selectAllFiles.addEventListener("click", () => {
  const boxes = elements.listing.querySelectorAll('input[type="checkbox"]:not(:disabled)');
  for (const box of boxes) {
    box.checked = true;
    box.dispatchEvent(new Event("change"));
  }
});
elements.pattern.addEventListener("change", () => {
  if (elements.pattern.value.trim() === "") {
    elements.pattern.value = "^[0-9]+[-_ ]+";
  }
});

init();
