"use strict";

const { contextBridge, ipcRenderer } = require("electron");

contextBridge.exposeInMainWorld(
  "renamehubDesktop",
  Object.freeze({
    isDesktop: true,
    openPath: (target) => ipcRenderer.invoke("renamehub:open-path", target),
  }),
);
