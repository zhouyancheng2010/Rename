<script setup lang="ts">
import { computed } from "vue";
import { Folder } from "@element-plus/icons-vue";

const props = withDefaults(
  defineProps<{
    name: string;
    isDirectory?: boolean;
    size?: "sm" | "md";
  }>(),
  { isDirectory: false, size: "md" },
);

interface TypeStyle {
  label: string;
  color: string;
  background: string;
}

const TYPE_MAP: Record<string, TypeStyle> = {
  pdf: { label: "PDF", color: "#dc2626", background: "#fef2f2" },
  doc: { label: "DOC", color: "#2563eb", background: "#eff6ff" },
  docx: { label: "DOC", color: "#2563eb", background: "#eff6ff" },
  xls: { label: "XLS", color: "#059669", background: "#ecfdf5" },
  xlsx: { label: "XLS", color: "#059669", background: "#ecfdf5" },
  csv: { label: "CSV", color: "#059669", background: "#ecfdf5" },
  ppt: { label: "PPT", color: "#ea580c", background: "#fff7ed" },
  pptx: { label: "PPT", color: "#ea580c", background: "#fff7ed" },
  txt: { label: "TXT", color: "#475569", background: "#f1f5f9" },
  md: { label: "MD", color: "#475569", background: "#f1f5f9" },
  zip: { label: "ZIP", color: "#b45309", background: "#fffbeb" },
  rar: { label: "RAR", color: "#b45309", background: "#fffbeb" },
  "7z": { label: "7Z", color: "#b45309", background: "#fffbeb" },
  png: { label: "IMG", color: "#7c3aed", background: "#f5f3ff" },
  jpg: { label: "IMG", color: "#7c3aed", background: "#f5f3ff" },
  jpeg: { label: "IMG", color: "#7c3aed", background: "#f5f3ff" },
  tif: { label: "IMG", color: "#7c3aed", background: "#f5f3ff" },
  tiff: { label: "IMG", color: "#7c3aed", background: "#f5f3ff" },
  dwg: { label: "DWG", color: "#0891b2", background: "#ecfeff" },
  dxf: { label: "DXF", color: "#0891b2", background: "#ecfeff" },
  mp4: { label: "VID", color: "#db2777", background: "#fdf2f8" },
  mov: { label: "VID", color: "#db2777", background: "#fdf2f8" },
};

const style = computed<TypeStyle>(() => {
  if (props.isDirectory) {
    return { label: "DIR", color: "#2f6bff", background: "rgba(47, 107, 255, 0.1)" };
  }
  const extension = props.name.includes(".")
    ? props.name.split(".").pop()?.toLowerCase() ?? ""
    : "";
  return TYPE_MAP[extension] ?? { label: "FILE", color: "#64748b", background: "#f1f5f9" };
});
</script>

<template>
  <span
    class="file-type"
    :class="[`file-type-${size}`, { 'is-directory': isDirectory }]"
    :style="{ color: style.color, background: style.background }"
    aria-hidden="true"
  >
    <el-icon v-if="isDirectory"><Folder /></el-icon>
    <span v-else class="file-type-label">{{ style.label }}</span>
  </span>
</template>

<style scoped>
.file-type {
  display: inline-grid;
  place-items: center;
  flex-shrink: 0;
  font-weight: 700;
  letter-spacing: 0.2px;
  border-radius: 9px;
}

.file-type-md {
  width: 34px;
  height: 34px;
  font-size: 10px;
}

.file-type-sm {
  width: 28px;
  height: 28px;
  font-size: 9px;
  border-radius: 8px;
}

.file-type .el-icon {
  font-size: 17px;
}

.file-type-sm .el-icon {
  font-size: 15px;
}
</style>
