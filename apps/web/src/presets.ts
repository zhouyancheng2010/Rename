import type { ApiRule } from "./api";
import { t, type MessageKey } from "./i18n";

export type PresetRule = ApiRule;

export interface RulePreset {
  id: string;
  name: string;
  tagline: string;
  description: string;
  scenario: string;
  tags: string[];
  rules: PresetRule[];
  example: { before: string; after: string };
  accent: "blue" | "violet" | "teal" | "amber";
}

interface RawPreset {
  id: string;
  tagCount: number;
  rules: PresetRule[];
  example: { before: string; after: string };
  accent: RulePreset["accent"];
}

// Localized fields are exposed as getters so the preset list follows the active
// interface language at render time while `id` stays a stable identity.
const RAW_PRESETS: RawPreset[] = [
  {
    id: "controlled-drawing",
    tagCount: 3,
    rules: [{ type: "strip_prefix", pattern: "^[0-9]+[-_ ]+" }],
    example: {
      before: "001-内科项目-受控图纸-A0.pdf",
      after: "内科项目-受控图纸-A0.pdf",
    },
    accent: "blue",
  },
  {
    id: "project-parent-name",
    tagCount: 2,
    rules: [{ type: "parent_name" }],
    example: {
      before: "003-外科项目-设备清单.xlsx",
      after: "外科项目.xlsx",
    },
    accent: "violet",
  },
  {
    id: "scan-date-prefix",
    tagCount: 2,
    rules: [{ type: "strip_prefix", pattern: "^(19|20)\\d{2}[-_.]?\\d{2}[-_.]?\\d{2}[-_ ]+" }],
    example: {
      before: "20260112-神经内科-临床路径说明.pdf",
      after: "神经内科-临床路径说明.pdf",
    },
    accent: "teal",
  },
  {
    id: "contract-code-prefix",
    tagCount: 2,
    rules: [{ type: "strip_prefix", pattern: "^[A-Z]{2,6}[-_]?[0-9]{3,}[-_ ]+" }],
    example: {
      before: "HT-2026-001-医疗设备-采购合同.pdf",
      after: "医疗设备-采购合同.pdf",
    },
    accent: "amber",
  },
  {
    id: "batch-numbering",
    tagCount: 3,
    rules: [
      {
        type: "numbering",
        start: 1,
        step: 1,
        padding: 3,
        separator: "-",
        position: "prefix",
      },
    ],
    example: {
      before: "资料扫描件.pdf",
      after: "001-资料扫描件.pdf",
    },
    accent: "blue",
  },
  {
    id: "filename-cleanup",
    tagCount: 3,
    rules: [
      { type: "trim", mode: "both" },
      { type: "find_replace", search: " ", replace: "", match: "all", case_sensitive: true },
    ],
    example: {
      before: " 项目 资料 2026 .pdf",
      after: "项目资料2026.pdf",
    },
    accent: "teal",
  },
  {
    id: "date-prefix-archive",
    tagCount: 3,
    rules: [{ type: "date", format: "yyyyMMdd", position: "prefix", separator: "-" }],
    example: {
      before: "临床路径说明.pdf",
      after: "20261228-临床路径说明.pdf",
    },
    accent: "amber",
  },
  {
    id: "template-project-file",
    tagCount: 3,
    rules: [
      {
        type: "template",
        text: "{parent}-{name}-{index:2}{ext}",
      },
    ],
    example: {
      before: "设备清单.xlsx",
      after: "外科项目-设备清单-01.xlsx",
    },
    accent: "violet",
  },
];

function presetKey(id: string, field: string): MessageKey {
  return `preset.${id}.${field}` as MessageKey;
}

export const RULE_PRESETS: RulePreset[] = RAW_PRESETS.map((raw) => ({
  id: raw.id,
  rules: raw.rules,
  example: raw.example,
  accent: raw.accent,
  get name() {
    return t(presetKey(raw.id, "name"));
  },
  get tagline() {
    return t(presetKey(raw.id, "tagline"));
  },
  get description() {
    return t(presetKey(raw.id, "description"));
  },
  get scenario() {
    return t(presetKey(raw.id, "scenario"));
  },
  get tags() {
    return Array.from({ length: raw.tagCount }, (_, index) =>
      t(presetKey(raw.id, `tag${index}`)),
    );
  },
}));

export function findPreset(id: string): RulePreset | undefined {
  return RULE_PRESETS.find((preset) => preset.id === id);
}
