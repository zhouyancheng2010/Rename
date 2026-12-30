import { ref } from "vue";
import { ApiError, getHealth, type Health } from "./api";

export type HealthState = "checking" | "online" | "offline";

/**
 * Authentication state for the Local Hub.
 *
 * - `loopback`: the historical local mode (token embedded in the page).
 * - `authenticated`: LAN mode with a valid HttpOnly session cookie.
 * - `login-required`: LAN mode without a session; the shell renders a login form.
 * - `unknown`: the first `/api/v1/auth/status` probe is still in flight.
 */
export type AuthState = "unknown" | "loopback" | "authenticated" | "login-required";

export interface AuthStatus {
  status?: string;
  component?: string;
  version?: string;
  git_commit?: string;
  db?: string;
  uptime_s?: number;
  mode: "loopback" | "lan";
  auth_required: boolean;
  authenticated: boolean;
  username?: string;
  setup_pending?: boolean;
  bind_address?: string;
  port?: number;
  tls?: string;
  tls_proxy?: boolean;
  credentials_file?: string;
}

export interface LoginOutcome {
  ok: boolean;
  code?: string;
  message?: string;
  retryAfter?: number;
}

/** Shared local-service health so the topbar and the settings page stay in sync. */
export const health = ref<Health | null>(null);
export const healthState = ref<HealthState>("checking");
export const healthError = ref("");
export const healthCheckedAt = ref<Date | null>(null);

/** Shared auth state for the shell (login gate, logout button, LAN status). */
export const authState = ref<AuthState>("unknown");
export const authStatus = ref<AuthStatus | null>(null);
export const authError = ref("");
export const authCheckedAt = ref<Date | null>(null);

let inflight: Promise<void> | null = null;
let authInflight: Promise<void> | null = null;

function applyAuthStatus(status: AuthStatus) {
  authStatus.value = status;
  if (!status.auth_required) {
    authState.value = "loopback";
  } else if (status.authenticated) {
    authState.value = "authenticated";
  } else {
    authState.value = "login-required";
  }
  authError.value = "";
}

/**
 * Probes `/api/v1/auth/status` (public). Used on boot, by the login gate and by
 * the shell's periodic session check so an expired LAN session returns to the
 * login form instead of leaving the workbench in a broken state.
 */
export async function refreshAuthStatus(): Promise<AuthStatus | null> {
  if (authInflight) {
    await authInflight;
    return authStatus.value;
  }
  authInflight = (async () => {
    try {
      const response = await fetch("/api/v1/auth/status", {
        credentials: "same-origin",
        headers: { Accept: "application/json" },
        cache: "no-store",
      });
      let payload: any = null;
      try {
        payload = await response.json();
      } catch {
        payload = null;
      }
      if (response.status === 404) {
        // Older Hub builds do not expose /api/v1/auth/status; keep the
        // historical loopback behaviour instead of leaving the boot screen up.
        authStatus.value = {
          mode: "loopback",
          auth_required: false,
          authenticated: true,
        };
        authState.value = "loopback";
        authError.value = "";
        return;
      }
      if (!response.ok || !payload?.ok || !payload?.data) {
        throw new Error(String(payload?.message ?? `HTTP ${response.status}`));
      }
      applyAuthStatus(payload.data as AuthStatus);
    } catch (error) {
      authError.value = error instanceof Error ? error.message : String(error);
    } finally {
      authCheckedAt.value = new Date();
      authInflight = null;
    }
  })();
  await authInflight;
  return authStatus.value;
}

/** Signs in to a LAN-enabled Hub; the session arrives as an HttpOnly cookie. */
export async function login(username: string, password: string): Promise<LoginOutcome> {
  try {
    const response = await fetch("/api/v1/auth/login", {
      method: "POST",
      credentials: "same-origin",
      headers: { "Content-Type": "application/json", Accept: "application/json" },
      body: JSON.stringify({ username, password }),
    });
    let payload: any = null;
    try {
      payload = await response.json();
    } catch {
      payload = null;
    }
    if (response.ok && payload?.ok) {
      const data = payload.data ?? {};
      authStatus.value = {
        ...(authStatus.value ?? { mode: "lan", auth_required: true, authenticated: true }),
        mode: "lan",
        auth_required: true,
        authenticated: true,
        username: typeof data.username === "string" ? data.username : authStatus.value?.username,
        setup_pending: false,
      };
      authState.value = "authenticated";
      authError.value = "";
      return { ok: true };
    }
    const code = String(payload?.code ?? "login_failed");
    const retryAfter =
      typeof payload?.retry_after === "number" && Number.isFinite(payload.retry_after)
        ? payload.retry_after
        : undefined;
    return {
      ok: false,
      code,
      message: String(payload?.message ?? `HTTP ${response.status}`),
      retryAfter,
    };
  } catch (error) {
    return {
      ok: false,
      code: "network_error",
      message: error instanceof Error ? error.message : String(error),
    };
  }
}

/** Ends the LAN session (no-op in loopback mode) and resets shared state. */
export async function logout(): Promise<void> {
  try {
    await fetch("/api/v1/auth/logout", {
      method: "POST",
      credentials: "same-origin",
      headers: { "Content-Type": "application/json", Accept: "application/json" },
      body: "{}",
    });
  } catch {
    // Logging out locally must still clear the UI state if the Hub is gone.
  }
  health.value = null;
  healthState.value = "checking";
  healthError.value = "";
  if (authStatus.value) {
    authStatus.value = { ...authStatus.value, authenticated: false, username: undefined };
    authState.value = authStatus.value.auth_required ? "login-required" : "loopback";
  } else {
    authState.value = "login-required";
  }
}

/**
 * Probes `/api/v1/health`. Concurrent callers (shell + settings page) share one
 * request, and a failed probe clears stale data so offline states stay honest.
 * A 401 in LAN mode means the session expired, so the login gate is shown.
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
      if (error instanceof ApiError && error.status === 401) {
        if (authStatus.value?.auth_required || authState.value === "authenticated") {
          authState.value = "login-required";
          if (authStatus.value) {
            authStatus.value = { ...authStatus.value, authenticated: false, username: undefined };
          }
        }
      }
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
