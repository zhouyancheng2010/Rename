import { computed, createApp, reactive } from "vue";
import ElementPlus from "element-plus";
import en from "element-plus/es/locale/lang/en";
import zhCn from "element-plus/es/locale/lang/zh-cn";
import "element-plus/dist/index.css";
import "element-plus/theme-chalk/dark/css-vars.css";
import App from "./App.vue";
import router from "./router";
import { initLocale, locale } from "./i18n";
import { initTheme } from "./theme";
import "./styles.css";

initTheme();
initLocale();

// Element Plus reads its locale from the global config; wrapping it in a
// reactive object keeps its built-in strings (pagination, message boxes, …)
// in sync when the interface language changes in Settings.
const elementConfig = reactive({
  locale: computed(() => (locale.value === "en" ? en : zhCn)),
});

const app = createApp(App);
app.use(router);
app.use(ElementPlus, elementConfig);
app.mount("#app");
