<script setup lang="ts">
import { useRouter } from "vue-router";
import { ElMessageBox } from "element-plus";
import {
  ArrowRight,
  CircleCheck,
  Collection,
  Document,
  InfoFilled,
  Lock,
  MagicStick,
  Operation,
} from "@element-plus/icons-vue";
import NameDiff from "../components/NameDiff.vue";
import RuleSummary from "../components/RuleSummary.vue";
import { RULE_PRESETS, type RulePreset } from "../presets";

const router = useRouter();

function hasWorkbenchDraft(): boolean {
  try {
    const raw = sessionStorage.getItem("renamehub.workbench.draft");
    if (!raw) return false;
    const parsed = JSON.parse(raw) as { rules?: unknown[] };
    return Array.isArray(parsed.rules) && parsed.rules.length > 0;
  } catch {
    return false;
  }
}

async function usePreset(preset: RulePreset) {
  if (hasWorkbenchDraft()) {
    try {
      await ElMessageBox.confirm(
        `工作台当前有未完成的规则配置，套用模板“${preset.name}”会替换它们，是否继续？`,
        "套用模板",
        { confirmButtonText: "套用模板", cancelButtonText: "取消", type: "warning" },
      );
    } catch {
      return;
    }
  }
  void router.push({ name: "workbench", query: { preset: preset.id } });
}

function openBlank() {
  void router.push({ name: "workbench" });
}
</script>

<template>
  <div class="templates-page">
    <div class="templates-toolbar">
      <span class="templates-toolbar-note">套用后进入工作台，由你确认文件与预览结果</span>
      <div class="page-head-actions">
        <el-button :icon="MagicStick" @click="openBlank">打开空白工作台</el-button>
      </div>
    </div>

    <section class="notice-card">
      <span class="notice-icon"><el-icon><InfoFilled /></el-icon></span>
      <div class="notice-copy">
        <strong>模板只提供规则配置，不会自动执行改名</strong>
        <p>
          套用后请先预览，确认没有冲突或错误再执行；默认不覆盖、不删除任何已有文件。
        </p>
      </div>
    </section>

    <div class="template-grid">
      <article v-for="preset in RULE_PRESETS" :key="preset.id" class="template-card" :class="`accent-${preset.accent}`">
        <div class="template-top">
          <span class="template-icon"><el-icon><Collection /></el-icon></span>
          <span class="template-scene">{{ preset.scenario }}</span>
        </div>

        <h3>{{ preset.name }}</h3>
        <p class="template-tagline">{{ preset.tagline }}</p>
        <p class="template-desc">{{ preset.description }}</p>

        <div class="template-tags">
          <span v-for="tag in preset.tags" :key="tag" class="rh-pill">{{ tag }}</span>
        </div>

        <div class="template-example">
          <div class="example-row">
            <span class="example-label">改名示例</span>
            <span class="example-file">
              <el-icon><Document /></el-icon>
              <NameDiff :old-name="preset.example.before" :new-name="preset.example.after" variant="old" />
              <span class="example-arrow">→</span>
              <NameDiff :old-name="preset.example.before" :new-name="preset.example.after" />
            </span>
          </div>
        </div>

        <div class="template-rules">
          <div v-for="(rule, index) in preset.rules" :key="index" class="template-rule">
            <span class="template-rule-index">{{ index + 1 }}</span>
            <RuleSummary :rule="rule" />
          </div>
        </div>

        <div class="template-footer">
          <span class="template-safety">
            <el-icon><Lock /></el-icon>
            仅配置规则，执行前需预览
          </span>
          <el-button type="primary" @click="usePreset(preset)">
            使用此模板
            <el-icon class="el-icon--right"><ArrowRight /></el-icon>
          </el-button>
        </div>
      </article>
    </div>

    <section class="rh-card tips-card">
      <div class="rh-card-head is-tight">
        <div>
          <div class="rh-eyebrow">执行说明</div>
          <h3 class="rh-card-title">规则如何生效</h3>
        </div>
      </div>
      <div class="tips-grid">
        <div class="tip">
          <span class="tip-icon"><el-icon><Operation /></el-icon></span>
          <strong>按顺序依次应用</strong>
          <p>规则从上到下依次作用于文件名，前一条的结果会作为后一条的输入。</p>
        </div>
        <div class="tip">
          <span class="tip-icon"><el-icon><CircleCheck /></el-icon></span>
          <strong>保留扩展名</strong>
          <p>去除前缀只修改名称开头部分；父目录命名会保留原扩展名。</p>
        </div>
        <div class="tip">
          <span class="tip-icon"><el-icon><Lock /></el-icon></span>
          <strong>冲突直接拦截</strong>
          <p>目标名称已存在或批内重名时，预览会标红并禁止执行，不会覆盖文件。</p>
        </div>
      </div>
    </section>
  </div>
</template>

<style scoped>
.templates-page {
  display: flex;
  flex-direction: column;
  gap: 14px;
}

.templates-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}

.templates-toolbar-note {
  color: var(--rh-muted);
  font-size: 12.5px;
}

.notice-card {
  display: flex;
  align-items: flex-start;
  gap: 10px;
  padding: 11px 14px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.notice-icon {
  display: grid;
  place-items: center;
  width: 32px;
  height: 32px;
  flex-shrink: 0;
  color: var(--rh-accent);
  font-size: 17px;
  background: var(--rh-surface);
  border: 1px solid var(--rh-accent-border);
  border-radius: 9px;
}

.notice-copy strong {
  display: block;
  color: var(--rh-ink);
  font-size: 13px;
  font-weight: 650;
}

.notice-copy p {
  margin: 3px 0 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.65;
}

.template-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(340px, 1fr));
  gap: 14px;
}

.template-card {
  position: relative;
  display: flex;
  flex-direction: column;
  padding: 18px 20px;
  overflow: hidden;
  background: var(--rh-surface);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
  box-shadow: var(--rh-shadow-sm);
  transition: transform 0.18s ease, box-shadow 0.18s ease, border-color 0.18s ease;
}

.template-card::before {
  display: none;
}

.template-card::after {
  display: none;
}

.template-card:hover {
  border-color: var(--rh-border-strong);
  box-shadow: var(--rh-shadow-md);
}

.template-card.accent-blue {
  --template-accent: linear-gradient(90deg, #b03a3c, #94070a);
  --template-glow: rgba(148, 7, 10, 0.1);
  --template-ink: #94070a;
  --template-soft: #fdf2f2;
  --template-border: #f3d6d6;
}

.template-card.accent-violet {
  --template-accent: linear-gradient(90deg, #a78bfa, #7c3aed);
  --template-glow: rgba(124, 58, 237, 0.12);
  --template-ink: #6d28d9;
  --template-soft: #f5f3ff;
  --template-border: #e4dcff;
}

.template-card.accent-teal {
  --template-accent: linear-gradient(90deg, #2dd4bf, #0d9488);
  --template-glow: rgba(13, 148, 136, 0.12);
  --template-ink: #0f766e;
  --template-soft: #f0fdfa;
  --template-border: #c5f2ec;
}

.template-card.accent-amber {
  --template-accent: linear-gradient(90deg, #fbbf24, #d97706);
  --template-glow: rgba(217, 119, 6, 0.12);
  --template-ink: #b45309;
  --template-soft: #fffbeb;
  --template-border: #fde8b8;
}

.template-top {
  position: relative;
  z-index: 1;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  margin-bottom: 14px;
}

.template-icon {
  display: grid;
  place-items: center;
  width: 34px;
  height: 34px;
  color: var(--rh-muted);
  font-size: 17px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border);
  border-radius: 8px;
}

.template-scene {
  color: var(--rh-muted);
  font-size: 11px;
  font-weight: 550;
}

.template-card h3 {
  position: relative;
  z-index: 1;
  margin: 0;
  color: var(--rh-ink);
  font-size: 16px;
  font-weight: 650;
  letter-spacing: -0.2px;
}

.template-tagline {
  position: relative;
  z-index: 1;
  margin: 5px 0 0;
  color: var(--rh-ink-2);
  font-size: 12.5px;
  font-weight: 500;
}

.template-desc {
  position: relative;
  z-index: 1;
  margin: 8px 0 0;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.65;
}

.template-tags {
  position: relative;
  z-index: 1;
  display: flex;
  flex-wrap: wrap;
  gap: 6px;
  margin-top: 12px;
}

.template-example {
  position: relative;
  z-index: 1;
  margin-top: 14px;
  padding: 11px 12px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 10px;
}

.example-row {
  display: flex;
  flex-direction: column;
  gap: 5px;
}

.example-label {
  color: var(--rh-faint);
  font-size: 10px;
  font-weight: 700;
  letter-spacing: 0.06em;
  text-transform: uppercase;
}

.example-file {
  display: flex;
  align-items: baseline;
  flex-wrap: wrap;
  gap: 7px;
  color: var(--rh-muted);
  font-size: 12px;
  line-height: 1.6;
}

.example-file .el-icon {
  margin-top: 2px;
  flex-shrink: 0;
  color: var(--rh-muted);
}

.example-arrow {
  color: var(--rh-faint);
  font-size: 12px;
}

.template-rules {
  position: relative;
  z-index: 1;
  display: flex;
  flex-direction: column;
  gap: 6px;
  margin-top: 12px;
}

.template-rule {
  display: flex;
  align-items: center;
  gap: 7px;
  color: var(--rh-ink-2);
  font-size: 11.5px;
}

.template-rule-index {
  display: inline-grid;
  place-items: center;
  width: 18px;
  height: 18px;
  flex-shrink: 0;
  color: var(--template-ink);
  font-size: 9.5px;
  font-weight: 700;
  background: var(--template-soft);
  border-radius: 5px;
}

.template-rule-text {
  font-family: "Cascadia Code", "JetBrains Mono", Consolas, monospace;
  font-size: 11px;
  word-break: break-all;
}

.template-footer {
  position: relative;
  z-index: 1;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  margin-top: 18px;
  padding-top: 14px;
  border-top: 1px solid var(--rh-border-soft);
}

.template-safety {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  color: var(--rh-muted);
  font-size: 11px;
}

.template-safety .el-icon {
  color: var(--rh-success);
}

.tips-card {
  margin-top: 2px;
}

.tips-grid {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 16px;
}

.tip {
  display: flex;
  flex-direction: column;
  gap: 4px;
  padding: 14px;
  background: var(--rh-surface-2);
  border: 1px solid var(--rh-border-soft);
  border-radius: 12px;
}

.tip-icon {
  display: grid;
  place-items: center;
  width: 30px;
  height: 30px;
  margin-bottom: 4px;
  color: var(--rh-accent);
  font-size: 15px;
  background: var(--rh-accent-soft);
  border: 1px solid var(--rh-accent-border);
  border-radius: 9px;
}

.tip strong {
  color: var(--rh-ink-2);
  font-size: 12.5px;
  font-weight: 650;
}

.tip p {
  margin: 0;
  color: var(--rh-muted);
  font-size: 11.5px;
  line-height: 1.6;
}

:global(html.dark) .template-card.accent-blue {
  --template-ink: #f2a3a5;
  --template-soft: rgba(224, 106, 109, 0.16);
  --template-border: rgba(224, 106, 109, 0.3);
}

:global(html.dark) .template-card.accent-violet {
  --template-ink: #c4b5fd;
  --template-soft: rgba(139, 92, 246, 0.16);
  --template-border: rgba(167, 139, 250, 0.28);
}

:global(html.dark) .template-card.accent-teal {
  --template-ink: #5eead4;
  --template-soft: rgba(13, 148, 136, 0.16);
  --template-border: rgba(45, 212, 191, 0.28);
}

:global(html.dark) .template-card.accent-amber {
  --template-ink: #fcd34d;
  --template-soft: rgba(217, 119, 6, 0.16);
  --template-border: rgba(251, 191, 36, 0.28);
}

@media (max-width: 1120px) {
  .template-grid {
    grid-template-columns: minmax(0, 1fr);
  }

  .tips-grid {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
