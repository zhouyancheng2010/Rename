import { ref } from "vue";
import { getHealth, type Health } from "./api";

export type HealthState = "checking" | "online" | "offline";

/** Shared local-service health so the topbar and the settings page stay in sync. */
export const health = ref<Health | null>(null);
export const healthState = ref<HealthState>("checking");
export const healthError = ref("");
export const healthCheckedAt = ref<Date | null>(null);

let inflight: Promise<void> | null = null;

/**
 * Probes `/api/v1/health`. Concurrent callers (shell + settings page) share one
 * request, and a failed probe clears stale data so offline states stay honest.
 */
export function refreshHealth(): Promise<void> {
  if (inflight) {
    return inflight;
  }
  if (!health.value) {
    healthState.value = "checking";
  }
  inflight = (async () => {
    try {
      health.value = await getHealth();
      healthState.value = "online";
      healthError.value = "";
    } catch (error) {
      health.value = null;
      healthState.value = "offline";
      healthError.value = error instanceof Error ? error.message : String(error);
    } finally {
      healthCheckedAt.value = new Date();
      inflight = null;
    }
  })();
  return inflight;
}
