import type { RuleType } from "./api";

export interface PresetRule {
  type: RuleType;
  pattern?: string;
}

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

export const RULE_PRESETS: RulePreset[] = [
  {
    id: "controlled-drawing",
    name: "受控图纸编号清理",
    tagline: "去除开头的序号前缀，保留受控文件主体名称",
    description:
      "适用于带 001-、02_ 等流水号的受控图纸与受控文档。仅移除名称开头的一段编号，不改动扩展名与后续内容。",
    scenario: "受控图纸 / 质量体系文件",
    tags: ["去前缀", "正则", "最常用"],
    rules: [{ type: "strip_prefix", pattern: "^[0-9]+[-_ ]+" }],
    example: {
      before: "001-内科项目-受控图纸-A0.pdf",
      after: "内科项目-受控图纸-A0.pdf",
    },
    accent: "blue",
  },
  {
    id: "project-parent-name",
    name: "项目资料按父目录命名",
    tagline: "用所在文件夹名统一文件名称，保留原扩展名",
    description:
      "适用于项目归档目录中的设备清单、验收记录等资料。同一目录下的文件会统一为父文件夹名称加扩展名，执行前会提示批内重名冲突。",
    scenario: "项目归档 / 交付资料",
    tags: ["父目录", "统一命名"],
    rules: [{ type: "parent_name" }],
    example: {
      before: "003-外科项目-设备清单.xlsx",
      after: "外科项目.xlsx",
    },
    accent: "violet",
  },
  {
    id: "scan-date-prefix",
    name: "扫描件日期前缀清理",
    tagline: "清理扫描件开头的日期流水号，如 20260112-",
    description:
      "适用于扫描仪批量生成的日期前缀文件。支持 20260112、2026-01-12、2026_01_12 等日期写法，仅处理位于名称开头且后面紧跟分隔符的情况。",
    scenario: "扫描件 / 影像资料",
    tags: ["去前缀", "日期"],
    rules: [{ type: "strip_prefix", pattern: "^(19|20)\\d{2}[-_.]?\\d{2}[-_.]?\\d{2}[-_ ]+" }],
    example: {
      before: "20260112-神经内科-临床路径说明.pdf",
      after: "神经内科-临床路径说明.pdf",
    },
    accent: "teal",
  },
  {
    id: "contract-code-prefix",
    name: "合同编号前缀清理",
    tagline: "清理合同、协议开头的编号与分隔符",
    description:
      "适用于 HT-2026-001-、CG20260012_ 等合同编号前缀。规则只匹配开头的大写字母与数字编号组合，不会误删中文主体名称。",
    scenario: "合同 / 商务文件",
    tags: ["去前缀", "合同编号"],
    rules: [{ type: "strip_prefix", pattern: "^[A-Z]{2,6}[-_]?[0-9]{3,}[-_ ]+" }],
    example: {
      before: "HT-2026-001-医疗设备-采购合同.pdf",
      after: "医疗设备-采购合同.pdf",
    },
    accent: "amber",
  },
];

export function findPreset(id: string): RulePreset | undefined {
  return RULE_PRESETS.find((preset) => preset.id === id);
}

export function describePresetRule(rule: PresetRule): string {
  if (rule.type === "parent_name") {
    return "使用父目录名";
  }
  return `去除前缀 ${rule.pattern ?? ""}`;
}
