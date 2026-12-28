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
    name: "workbench",
    component: () => import("./views/WorkbenchView.vue"),
    meta: {
      title: "重命名工作台",
      subtitle: "选择文件 → 配置规则 → 预览 → 执行 / 撤销",
    },
  },
  {
    path: "/jobs",
    name: "jobs",
    component: () => import("./views/JobsView.vue"),
    meta: {
      title: "任务记录",
      subtitle: "查看本机已经执行过的改名任务与结果",
    },
  },
];

export default createRouter({
  history: createWebHashHistory(),
  routes,
});
