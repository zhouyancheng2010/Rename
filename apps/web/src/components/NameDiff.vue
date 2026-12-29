<script setup lang="ts">
import { computed } from "vue";

const props = withDefaults(
  defineProps<{
    oldName: string;
    newName: string;
    variant?: "new" | "old";
  }>(),
  { variant: "new" },
);

interface Segment {
  text: string;
  kind: "same" | "removed" | "added";
}

interface Op {
  kind: "same" | "removed" | "added";
  char: string;
}

function diffChars(before: string, after: string): Op[] {
  const a = Array.from(before);
  const b = Array.from(after);
  const rows = a.length + 1;
  const cols = b.length + 1;
  const table: Uint16Array[] = [];
  for (let i = 0; i < rows; i += 1) {
    table.push(new Uint16Array(cols));
  }
  for (let i = a.length - 1; i >= 0; i -= 1) {
    for (let j = b.length - 1; j >= 0; j -= 1) {
      table[i][j] =
        a[i] === b[j]
          ? table[i + 1][j + 1] + 1
          : Math.max(table[i + 1][j], table[i][j + 1]);
    }
  }

  const ops: Op[] = [];
  let i = 0;
  let j = 0;
  while (i < a.length && j < b.length) {
    if (a[i] === b[j]) {
      ops.push({ kind: "same", char: a[i] });
      i += 1;
      j += 1;
    } else if (table[i + 1][j] >= table[i][j + 1]) {
      ops.push({ kind: "removed", char: a[i] });
      i += 1;
    } else {
      ops.push({ kind: "added", char: b[j] });
      j += 1;
    }
  }
  while (i < a.length) {
    ops.push({ kind: "removed", char: a[i] });
    i += 1;
  }
  while (j < b.length) {
    ops.push({ kind: "added", char: b[j] });
    j += 1;
  }
  return ops;
}

// "new" renders only the new name (added characters highlighted); "old" renders
// only the old name (removed characters struck through). Each column therefore
// contains exactly the filename it claims to show.
const segments = computed<Segment[]>(() => {
  const before = props.oldName ?? "";
  const after = props.newName ?? "";
  if (!after || before === after) {
    return [{ text: props.variant === "old" ? before || after : after || before, kind: "same" }];
  }
  const ops = diffChars(before, after);
  const skip = props.variant === "old" ? "added" : "removed";
  const result: Segment[] = [];
  for (const op of ops) {
    if (op.kind === skip) {
      continue;
    }
    const last = result[result.length - 1];
    if (last && last.kind === op.kind) {
      last.text += op.char;
    } else {
      result.push({ text: op.char, kind: op.kind });
    }
  }
  return result.length > 0 ? result : [{ text: props.variant === "old" ? before : after, kind: "same" }];
});
</script>

<template>
  <span class="name-diff" :title="`${oldName} → ${newName}`">
    <template v-for="(segment, index) in segments" :key="index">
      <span v-if="segment.kind === 'same'" class="diff-same">{{ segment.text }}</span>
      <span v-else-if="segment.kind === 'removed'" class="diff-removed">{{ segment.text }}</span>
      <span v-else class="diff-added">{{ segment.text }}</span>
    </template>
  </span>
</template>

<style scoped>
.name-diff {
  display: inline;
  line-height: 1.55;
  word-break: break-all;
}

.diff-same {
  color: var(--rh-ink);
}

.diff-removed {
  padding: 1px 1px;
  color: #b91c1c;
  text-decoration: line-through;
  text-decoration-thickness: 1px;
  background: rgba(239, 68, 68, 0.1);
  border-radius: 3px;
}

.diff-added {
  padding: 1px 2px;
  color: #047857;
  font-weight: 600;
  background: rgba(16, 185, 129, 0.12);
  border-radius: 3px;
}

:global(html.dark) .diff-same {
  color: #e2e8f0;
}

:global(html.dark) .diff-removed {
  color: #fca5a5;
  background: rgba(239, 68, 68, 0.18);
}

:global(html.dark) .diff-added {
  color: #6ee7b7;
  background: rgba(16, 185, 129, 0.18);
}
</style>
