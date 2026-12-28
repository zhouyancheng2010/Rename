import { ref } from "vue";

export type Theme = "light" | "dark";

const STORAGE_KEY = "renamehub.theme";

export const theme = ref<Theme>("light");

function applyTheme(value: Theme) {
  document.documentElement.classList.toggle("dark", value === "dark");
  document.documentElement.style.colorScheme = value;
  const themeColor = document.querySelector<HTMLMetaElement>('meta[name="theme-color"]');
  if (themeColor) {
    themeColor.content = value === "dark" ? "#0b1220" : "#f3f6fb";
  }
}

export function initTheme() {
  let stored: string | null = null;
  try {
    stored = localStorage.getItem(STORAGE_KEY);
  } catch {
    stored = null;
  }
  theme.value = stored === "dark" ? "dark" : "light";
  applyTheme(theme.value);
}

export function toggleTheme() {
  theme.value = theme.value === "light" ? "dark" : "light";
  applyTheme(theme.value);
  try {
    localStorage.setItem(STORAGE_KEY, theme.value);
  } catch {
  }
}
