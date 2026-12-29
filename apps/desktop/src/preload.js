"use strict";

const { contextBridge, ipcRenderer, webUtils } = require("electron");

contextBridge.exposeInMainWorld(
  "renamehubDesktop",
  Object.freeze({
    isDesktop: true,
    openPath: (target) => ipcRenderer.invoke("renamehub:open-path", target),
    openFolder: (target) => ipcRenderer.invoke("renamehub:open-folder", target),
    getPathForFile: (file) => {
      try {
        return webUtils.getPathForFile(file) || "";
      } catch {
        return "";
      }
    },
  }),
);
