import { createRouter, createWebHashHistory, type RouteRecordRaw } from "vue-router";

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
  }
}

const toolRoutes: Array<{
  path: string;
  name: string;
  tool: ToolMode;
  title: string;
  subtitle: string;
}> = [
  {
    path: "/files",
    name: "files",
    tool: "files",
    title: "文件重命名",
    subtitle: "批量修改文件名：插入、替换、删除、编号、导入名称表",
  },
  {
    path: "/folders",
    name: "folders",
    tool: "folders",
    title: "文件夹重命名",
    subtitle: "批量修改文件夹名称",
  },
  {
    path: "/mixed",
    name: "mixed",
    tool: "mixed",
    title: "文件+文件夹重命名",
    subtitle: "文件与文件夹混合选择、一起改名；可用同一名称规则",
  },
  {
    path: "/time/files",
    name: "time-files",
    tool: "time-files",
    title: "文件时间属性",
    subtitle: "批量修改文件的创建时间与修改时间",
  },
  {
    path: "/time/folders",
    name: "time-folders",
    tool: "time-folders",
    title: "文件夹时间属性",
    subtitle: "批量修改文件夹的创建时间与修改时间",
  },
  {
    path: "/extract/files",
    name: "extract-files",
    tool: "extract-files",
    title: "提取文件名称",
    subtitle: "提取文件名、路径与时间信息并导出为 CSV",
  },
  {
    path: "/extract/folders",
    name: "extract-folders",
    tool: "extract-folders",
    title: "提取文件夹名称",
    subtitle: "提取文件夹名称、路径与时间信息并导出为 CSV",
  },
  {
    path: "/mkdir",
    name: "mkdir",
    tool: "mkdir",
    title: "批量新建文件夹",
    subtitle: "按编号规则批量创建文件夹",
  },
];

const routes: RouteRecordRaw[] = [
  { path: "/", redirect: "/files" },
  ...toolRoutes.map((route) => ({
    path: route.path,
    name: route.name,
    component: () => import("./views/ToolWorkbench.vue"),
    meta: {
      title: route.title,
      subtitle: route.subtitle,
      tool: route.tool,
    },
  })),
  {
    path: "/jobs",
    name: "jobs",
    component: () => import("./views/JobsView.vue"),
    meta: {
      title: "任务记录",
      subtitle: "查看已执行任务的逐项结果，必要时撤销改名",
    },
  },
  {
    path: "/settings",
    name: "settings",
    component: () => import("./views/SettingsView.vue"),
    meta: {
      title: "设置",
      subtitle: "本机服务、界面语言、主题与数据目录",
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
