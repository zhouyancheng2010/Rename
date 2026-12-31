import { createRouter, createWebHashHistory, type RouteRecordRaw } from "vue-router";
import { t, type MessageKey } from "./i18n";

export type ToolMode =
  | "files"
  | "folders"
  | "mixed"
  | "time-files"
  | "time-folders"
  | "extract-files"
  | "extract-folders"
  | "mkdir";

declare module "vue-router" {
  interface RouteMeta {
    title: string;
    subtitle: string;
    tool?: ToolMode;
    /** Renders the full-height workbench layout without the subpage header. */
    workspace?: boolean;
  }
}

interface ToolRoute {
  path: string;
  name: string;
  tool: ToolMode;
  titleKey: MessageKey;
  subtitleKey: MessageKey;
}

const toolRoutes: ToolRoute[] = [
  {
    path: "/files",
    name: "files",
    tool: "files",
    titleKey: "route.files.title",
    subtitleKey: "route.files.subtitle",
  },
  {
    path: "/folders",
    name: "folders",
    tool: "folders",
    titleKey: "route.folders.title",
    subtitleKey: "route.folders.subtitle",
  },
  {
    path: "/mixed",
    name: "mixed",
    tool: "mixed",
    titleKey: "route.mixed.title",
    subtitleKey: "route.mixed.subtitle",
  },
  {
    path: "/time/files",
    name: "time-files",
    tool: "time-files",
    titleKey: "route.timeFiles.title",
    subtitleKey: "route.timeFiles.subtitle",
  },
  {
    path: "/time/folders",
    name: "time-folders",
    tool: "time-folders",
    titleKey: "route.timeFolders.title",
    subtitleKey: "route.timeFolders.subtitle",
  },
  {
    path: "/extract/files",
    name: "extract-files",
    tool: "extract-files",
    titleKey: "route.extractFiles.title",
    subtitleKey: "route.extractFiles.subtitle",
  },
  {
    path: "/extract/folders",
    name: "extract-folders",
    tool: "extract-folders",
    titleKey: "route.extractFolders.title",
    subtitleKey: "route.extractFolders.subtitle",
  },
  {
    path: "/mkdir",
    name: "mkdir",
    tool: "mkdir",
    titleKey: "route.mkdir.title",
    subtitleKey: "route.mkdir.subtitle",
  },
];

// Route meta titles/subtitles are getters so they follow the active locale;
// vue-router keeps the meta object reference, so App.vue re-renders them when
// the language changes without a page reload.
const workspaceRoutes: RouteRecordRaw[] = [
  {
    path: "/collect",
    name: "collect",
    component: () => import("./views/CollectView.vue"),
    meta: {
      get title() {
        return t("route.collect.title");
      },
      get subtitle() {
        return t("route.collect.subtitle");
      },
      workspace: true,
    },
  },
  {
    path: "/flatten",
    name: "flatten",
    component: () => import("./views/FlattenView.vue"),
    meta: {
      get title() {
        return t("route.flatten.title");
      },
      get subtitle() {
        return t("route.flatten.subtitle");
      },
      workspace: true,
    },
  },
  {
    path: "/move-copy",
    name: "move-copy",
    component: () => import("./views/MoveCopyView.vue"),
    meta: {
      get title() {
        return t("route.moveCopy.title");
      },
      get subtitle() {
        return t("route.moveCopy.subtitle");
      },
      workspace: true,
    },
  },
];

const routes: RouteRecordRaw[] = [
  { path: "/", redirect: "/files" },
  ...toolRoutes.map((route) => ({
    path: route.path,
    name: route.name,
    component: () => import("./views/ToolWorkbench.vue"),
    meta: {
      get title() {
        return t(route.titleKey);
      },
      get subtitle() {
        return t(route.subtitleKey);
      },
      tool: route.tool,
    },
  })),
  ...workspaceRoutes,
  {
    path: "/jobs",
    name: "jobs",
    component: () => import("./views/JobsView.vue"),
    meta: {
      get title() {
        return t("route.jobs.title");
      },
      get subtitle() {
        return t("route.jobs.subtitle");
      },
    },
  },
  {
    path: "/settings",
    name: "settings",
    component: () => import("./views/SettingsView.vue"),
    meta: {
      get title() {
        return t("route.settings.title");
      },
      get subtitle() {
        return t("route.settings.subtitle");
      },
    },
  },
  {
    path: "/automation",
    name: "automation",
    component: () => import("./views/AutomationView.vue"),
    meta: {
      get title() {
        return t("route.automation.title");
      },
      get subtitle() {
        return t("route.automation.subtitle");
      },
    },
  },
  {
    path: "/templates",
    redirect: "/files?templates=1",
  },
  { path: "/:pathMatch(.*)*", redirect: "/files" },
];

export default createRouter({
  history: createWebHashHistory(),
  routes,
});
