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
    getPathForFile: (file) => {
      try {
        return webUtils.getPathForFile(file) || "";
      } catch {
        return "";
      }
    },
  }),
);
