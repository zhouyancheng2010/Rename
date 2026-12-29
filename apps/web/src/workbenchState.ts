import { ref } from "vue";
import type { RuleType } from "./api";

// Cross-view handoff between the sidebar quick tools and the workbench.
export const pendingRuleType = ref<RuleType | null>(null);
export const pendingPath = ref<string | null>(null);
export const workbenchPath = ref("");
