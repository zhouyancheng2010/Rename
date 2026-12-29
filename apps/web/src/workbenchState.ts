import { ref } from "vue";

const RECENT_KEY = "renamehub.recent-dirs";

function loadRecent(): string[] {
  try {
    const raw = localStorage.getItem(RECENT_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed)
      ? parsed.filter((item) => typeof item === "string" && item.trim().length > 0).slice(0, 6)
      : [];
  } catch {
    return [];
  }
}

// Cross-view handoff between the sidebar and the workbench.
export const pendingPath = ref<string | null>(null);
export const workbenchPath = ref("");
export const recentDirs = ref<string[]>(loadRecent());

export function addRecentDir(path: string) {
  const value = (path || "").trim();
  if (!value) return;
  const next = [
    value,
    ...recentDirs.value.filter((item) => item.toLowerCase() !== value.toLowerCase()),
  ].slice(0, 6);
  recentDirs.value = next;
  try {
    localStorage.setItem(RECENT_KEY, JSON.stringify(next));
  } catch {
    // Local storage may be unavailable; recent folders are a convenience only.
  }
}
