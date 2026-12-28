import { createRouter, createWebHashHistory, type RouteRecordRaw } from "vue-router";

declare module "vue-router" {
  interface RouteMeta {
    title: string;
    subtitle: string;
  }
}

const routes: RouteRecordRaw[] = [
  {
    path: "/",
    name: "overview",
    component: () => import("./views/DashboardView.vue"),
    meta: {
      title: "总览",
      subtitle: "本机文件命名治理工作台的状态与最近任务",
    },
  },
  {
    path: "/workbench",
    name: "workbench",
    component: () => import("./views/WorkbenchView.vue"),
    meta: {
      title: "重命名工作台",
      subtitle: "选择文件、配置规则、预览结果，确认后再执行",
    },
  },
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
    path: "/templates",
    name: "templates",
    component: () => import("./views/TemplatesView.vue"),
    meta: {
      title: "规则模板",
      subtitle: "针对常见命名场景的规则预设，一键带入工作台",
    },
  },
];

export default createRouter({
  history: createWebHashHistory(),
  routes,
});
