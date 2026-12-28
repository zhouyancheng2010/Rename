import { defineConfig, type Plugin } from "vite";
import vue from "@vitejs/plugin-vue";
import http from "node:http";

const HUB_ORIGIN = process.env.RH_HUB_ORIGIN || "http://127.0.0.1:18420";

function fetchHubToken(): Promise<string> {
  return new Promise((resolve) => {
    const request = http.get(
      `${HUB_ORIGIN}/`,
      { timeout: 1200 },
      (response) => {
        let body = "";
        response.setEncoding("utf8");
        response.on("data", (chunk) => {
          body += chunk;
          if (body.length > 8192) {
            request.destroy();
          }
        });
        response.on("end", () => {
          const match = /name="rh-token" content="([0-9a-f]+)"/.exec(body);
          resolve(match ? match[1] : "");
        });
      },
    );
    request.on("timeout", () => {
      request.destroy();
      resolve("");
    });
    request.on("error", () => resolve(""));
  });
}

/**
 * The C++ Local Hub injects a per-process session token into index.html.
 * In Vite dev mode the page is served by Vite, so fetch the current token from
 * the hub and inject it into the dev HTML; API calls are proxied to the hub.
 */
function renamehubTokenPlugin(): Plugin {
  return {
    name: "renamehub-token",
    apply: "serve",
    async transformIndexHtml(html) {
      const token = await fetchHubToken();
      if (!token) {
        console.warn(
          `[renamehub] Local Hub is not reachable at ${HUB_ORIGIN}; API calls will fail until it starts.`,
        );
      }
      return html.replace("__RH_TOKEN__", token);
    },
  };
}

export default defineConfig({
  plugins: [vue(), renamehubTokenPlugin()],
  server: {
    host: "127.0.0.1",
    port: 5173,
    strictPort: true,
    proxy: {
      "/api": {
        target: HUB_ORIGIN,
        changeOrigin: true,
        headers: {
          Origin: HUB_ORIGIN,
        },
      },
    },
  },
  build: {
    outDir: "dist",
    emptyOutDir: true,
    target: "es2022",
    chunkSizeWarningLimit: 2000,
  },
});
