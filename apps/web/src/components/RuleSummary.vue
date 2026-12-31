<script setup lang="ts">
import { computed } from "vue";
import type { ApiRule } from "../api";
import { ruleParameters, ruleTypeLabel } from "../rules";
import { t } from "../i18n";

const props = defineProps<{
  rule: ApiRule;
}>();

const label = computed(() => ruleTypeLabel(props.rule.type));
const params = computed(() => ruleParameters(props.rule));
</script>

<template>
  <span class="rule-summary">
    <span class="rule-summary-type">{{ label }}</span>
    <template v-for="(param, index) in params" :key="index">
      <span v-if="param.label" class="rule-summary-label">{{ param.label }}</span>
      <code v-if="param.code" class="code-chip">{{ param.value || t("rule.summary.empty") }}</code>
      <span v-else class="rule-summary-value">{{ param.value }}</span>
    </template>
  </span>
</template>

<style scoped>
.rule-summary {
  display: inline-flex;
  flex-wrap: wrap;
  align-items: center;
  gap: 5px;
  min-width: 0;
  font-size: 11.5px;
}

.rule-summary-type {
  color: var(--rh-ink-2);
  font-weight: 600;
}

.rule-summary-label {
  color: var(--rh-faint);
  font-size: 10.5px;
}

.rule-summary-value {
  color: var(--rh-muted);
  font-size: 11px;
}
</style>
