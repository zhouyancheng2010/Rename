"use strict";

const { contextBridge, ipcRenderer, webUtils } = require("electron");

contextBridge.exposeInMainWorld(
  "renamehubDesktop",
  Object.freeze({
    isDesktop: true,
    openPath: (target) => ipcRenderer.invoke("renamehub:open-path", target),
    openFolder: (target) => ipcRenderer.invoke("renamehub:open-folder", target),
    pickFiles: () => ipcRenderer.invoke("renamehub:pick-files"),
    pickFolders: () => ipcRenderer.invoke("renamehub:pick-folders"),
    serviceStatus: () => ipcRenderer.invoke("renamehub:service-status"),
    serviceAction: (action, options) =>
      ipcRenderer.invoke("renamehub:service-action", action, options),
    getPathForFile: (file) => {
      try {
        return webUtils.getPathForFile(file) || "";
      } catch {
        return "";
      }
    },
  }),
);
