import type { ApiRule, RuleType } from "./api";

export interface RuleItem {
  id: string;
  type: RuleType;
  pattern: string;
  replacement: string;
  search: string;
  replace: string;
  match: "all" | "first";
  caseSensitive: boolean;
  mode: string;
  text: string;
  start: number;
  step: number;
  padding: number;
  separator: string;
  position: "prefix" | "suffix" | "only";
  format: string;
  seed: string;
  counterScope: "global" | "parent";
  delimiter: string;
  trimFields: boolean;
}

export interface RuleTypeOption {
  value: RuleType;
  label: string;
  hint: string;
  example: string;
}

export interface RuleTypeGroup {
  label: string;
  options: RuleTypeOption[];
}

// Tiers: 常用 (plain-language tasks most users need), 更多 (occasional
// cleanup), 高级 (regex / custom template). Every option carries a concrete
// before → after example so users can recognise the outcome without knowing
// the rule jargon.
export const RULE_TYPE_GROUPS: RuleTypeGroup[] = [
  {
    label: "常用",
    options: [
      {
        value: "strip_prefix",
        label: "去掉开头编号",
        hint: "自动去掉文件名开头的 001-、02_ 等编号和分隔符。",
        example: "001-报告.pdf → 报告.pdf",
      },
      {
        value: "parent_name",
        label: "按文件夹名重命名",
        hint: "用所在文件夹的名称替换文件名，保留扩展名。",
        example: "报告.pdf → 项目A.pdf",
      },
      {
        value: "add_prefix",
        label: "加前缀",
        hint: "在文件名前统一加一段文字，例如项目名或日期。",
        example: "报告.pdf → 2026-报告.pdf",
      },
      {
        value: "add_suffix",
        label: "加后缀",
        hint: "在文件名末尾、扩展名前统一加一段文字。",
        example: "报告.pdf → 报告-终版.pdf",
      },
      {
        value: "find_replace",
        label: "查找替换",
        hint: "把文件名中的某段文字替换成另一段。",
        example: "旧项目-报告.pdf → 新项目-报告.pdf",
      },
      {
        value: "numbering",
        label: "批量编号",
        hint: "按当前顺序给文件加上 001、002 这样的编号。",
        example: "报告.pdf → 001-报告.pdf",
      },
    ],
  },
  {
    label: "更多",
    options: [
      {
        value: "strip_suffix",
        label: "去掉结尾编号/版本",
        hint: "去掉文件名末尾的 -v2、_20260112 等编号或版本号。",
        example: "报告-v2.pdf → 报告.pdf",
      },
      {
        value: "trim",
        label: "去掉首尾空格",
        hint: "清理文件名首尾多余的空格和制表符。",
        example: "  报告 .pdf → 报告.pdf",
      },
      {
        value: "date",
        label: "加日期",
        hint: "按文件修改日期加日期前缀或后缀。",
        example: "报告.pdf → 20261229-报告.pdf",
      },
      {
        value: "case",
        label: "英文大小写",
        hint: "把英文及常见扩展拉丁字母（如 é/É、ü/Ü、ñ/Ñ、ß）统一成小写、大写、标题式或首字母大写。",
        example: "report.PDF → Report.pdf",
      },
    ],
  },
  {
    label: "高级",
    options: [
      {
        value: "regex_replace",
        label: "正则替换",
        hint: "用正则表达式和 $1、$2 捕获组重排或改写名称，适合复杂格式。",
        example: "001-报告.pdf → 报告-001.pdf",
      },
      {
        value: "template",
        label: "自定义模板",
        hint: "用 {name}、{ext}、{parent}、{ancestor}、{depth}、{relpath}、{counter}、{uuid} 等组合出完整文件名。",
        example: "报告.pdf → 项目A-报告-01.pdf",
      },
    ],
  },
];

export const RULE_LABELS: Record<RuleType, string> = {
  strip_prefix: "去掉开头编号",
  strip_suffix: "去掉结尾编号",
  trim: "去掉首尾空格",
  find_replace: "查找替换",
  regex_replace: "正则替换",
  add_prefix: "加前缀",
  add_suffix: "加后缀",
  case: "英文大小写",
  numbering: "批量编号",
  date: "加日期",
  template: "自定义模板",
  parent_name: "按文件夹名重命名",
  name_list: "导入名称表",
  name_map: "按名称映射表",
  delete_position: "按位置删除",
  chinese_convert: "简繁体转换",
  pinyin: "中文转拼音",
  extension: "修改扩展名",
  split_template: "按分隔符拆分重组",
};

export function ruleTypeLabel(type: RuleType): string {
  return RULE_LABELS[type] ?? type;
}

export function ruleTypeHint(type: RuleType): string {
  for (const group of RULE_TYPE_GROUPS) {
    const option = group.options.find((item) => item.value === type);
    if (option) {
      return option.hint;
    }
  }
  return "";
}

export function ruleTypeExample(type: RuleType): string {
  for (const group of RULE_TYPE_GROUPS) {
    const option = group.options.find((item) => item.value === type);
    if (option) {
      return option.example;
    }
  }
  return "";
}

export function createRuleId(): string {
  if (typeof crypto !== "undefined" && "randomUUID" in crypto) {
    return crypto.randomUUID();
  }
  return `rule-${Date.now()}-${Math.random().toString(16).slice(2)}`;
}

const BASE_RULE: Omit<RuleItem, "id" | "type"> = {
  pattern: "",
  replacement: "",
  search: "",
  replace: "",
  match: "all",
  caseSensitive: true,
  mode: "lower",
  text: "",
  start: 1,
  step: 1,
  padding: 3,
  separator: "-",
  position: "prefix",
  format: "yyyyMMdd",
  seed: "",
  counterScope: "global",
  delimiter: "-",
  trimFields: false,
};

export function createRule(type: RuleType, overrides: Partial<RuleItem> = {}): RuleItem {
  const rule: RuleItem = { ...BASE_RULE, id: createRuleId(), type };
  switch (type) {
    case "strip_prefix":
      rule.pattern = "^[0-9]+[-_ ]+";
      break;
    case "strip_suffix":
      rule.pattern = "[-_ ][0-9]+$";
      break;
    case "trim":
      rule.mode = "both";
      break;
    case "case":
      rule.mode = "lower";
      break;
    case "numbering":
      rule.start = 1;
      rule.step = 1;
      rule.padding = 3;
      rule.separator = "-";
      rule.position = "prefix";
      rule.counterScope = "global";
      rule.seed = "";
      break;
    case "date":
      rule.format = "yyyyMMdd";
      rule.position = "prefix";
      rule.separator = "-";
      break;
    case "template":
      rule.text = "{name}-{date:yyyyMMdd}{ext}";
      break;
    case "split_template":
      rule.delimiter = "-";
      rule.text = "{1}-{0}";
      rule.trimFields = false;
      break;
    default:
      break;
  }
  return { ...rule, ...overrides, id: overrides.id ?? rule.id };
}

export function createRuleFromApi(api: ApiRule): RuleItem {
  const overrides: Partial<RuleItem> = { id: createRuleId(), type: api.type };
  if (api.pattern !== undefined) overrides.pattern = api.pattern;
  if (api.replacement !== undefined) overrides.replacement = api.replacement;
  if (api.search !== undefined) overrides.search = api.search;
  if (api.replace !== undefined) overrides.replace = api.replace;
  if (api.match !== undefined) overrides.match = api.match;
  if (api.case_sensitive !== undefined) overrides.caseSensitive = api.case_sensitive;
  if (api.mode !== undefined) overrides.mode = api.mode;
  if (api.text !== undefined) overrides.text = api.text;
  if (api.start !== undefined) overrides.start = api.start;
  if (api.step !== undefined) overrides.step = api.step;
  if (api.padding !== undefined) overrides.padding = api.padding;
  if (api.separator !== undefined) overrides.separator = api.separator;
  if (api.position !== undefined) overrides.position = api.position;
  if (api.format !== undefined) overrides.format = api.format;
  if (api.seed !== undefined) overrides.seed = api.seed;
  if (api.counter_scope !== undefined) overrides.counterScope = api.counter_scope;
  if (api.delimiter !== undefined) overrides.delimiter = api.delimiter;
  if (api.trim_fields !== undefined) overrides.trimFields = api.trim_fields;
  return createRule(api.type, overrides);
}

export function ruleToApi(rule: RuleItem): ApiRule {
  switch (rule.type) {
    case "strip_prefix":
    case "strip_suffix":
      return { type: rule.type, pattern: rule.pattern };
    case "parent_name":
      return { type: rule.type };
    case "find_replace":
      return {
        type: rule.type,
        search: rule.search,
        replace: rule.replace,
        match: rule.match,
        case_sensitive: rule.caseSensitive,
      };
    case "regex_replace":
      return { type: rule.type, pattern: rule.pattern, replacement: rule.replacement };
    case "case":
    case "trim":
      return { type: rule.type, mode: rule.mode };
    case "add_prefix":
    case "add_suffix":
      return { type: rule.type, text: rule.text };
    case "numbering":
      return {
        type: rule.type,
        start: rule.start,
        step: rule.step,
        padding: rule.padding,
        separator: rule.separator,
        position: rule.position,
        mode: rule.mode || "number",
        format: rule.format || "yyyyMMddHHmmss",
        ...(rule.seed.trim() ? { seed: rule.seed.trim() } : {}),
        ...(rule.counterScope === "parent" ? { counter_scope: "parent" as const } : {}),
      };
    case "name_list":
      return { type: rule.type, text: rule.text };
    case "name_map":
      return { type: rule.type, text: rule.text };
    case "delete_position":
      return {
        type: rule.type,
        start: rule.start,
        step: rule.step,
        position: rule.position === "suffix" ? "suffix" : "prefix",
      };
    case "chinese_convert":
      return { type: rule.type, mode: rule.mode || "simplified" };
    case "pinyin":
      return { type: rule.type, mode: rule.mode || "full" };
    case "extension":
      return { type: rule.type, mode: rule.mode || "set", text: rule.text };
    case "date":
      return {
        type: rule.type,
        format: rule.format,
        position: rule.position,
        separator: rule.separator,
      };
    case "template":
      return { type: rule.type, text: rule.text };
    case "split_template":
      return {
        type: rule.type,
        delimiter: rule.delimiter,
        text: rule.text,
        trim_fields: rule.trimFields,
      };
  }
}

export function validateRule(rule: RuleItem): string | null {
  switch (rule.type) {
    case "strip_prefix":
    case "strip_suffix": {
      if (!rule.pattern) {
        return "请输入正则表达式";
      }
      try {
        new RegExp(rule.pattern);
      } catch {
        return "正则表达式语法无效";
      }
      return null;
    }
    case "regex_replace": {
      if (!rule.pattern) {
        return "请输入正则表达式";
      }
      try {
        new RegExp(rule.pattern);
      } catch {
        return "正则表达式语法无效";
      }
      return null;
    }
    case "find_replace":
      return rule.search ? null : "请输入要查找的内容";
    case "add_prefix":
    case "add_suffix":
      return rule.text ? null : "请输入要添加的文本";
    case "numbering":
      if (rule.start < 0) {
        return "起始编号不能小于 0";
      }
      if (rule.step < 1) {
        return "步长必须大于等于 1";
      }
      if (rule.padding < 0 || rule.padding > 12) {
        return "补零位数必须在 0 到 12 之间";
      }
      if (rule.seed.trim().length > 64) {
        return "随机种子不能超过 64 个字符";
      }
      if (rule.counterScope !== "global" && rule.counterScope !== "parent") {
        return "计数范围只能是全局或按父目录";
      }
      return null;
    case "date":
      if (!rule.format) {
        return "请输入日期格式";
      }
      if (/[{}]/.test(rule.format)) {
        return "日期格式不能包含花括号";
      }
      return null;
    case "template":
      if (!rule.text) {
        return "请输入模板内容";
      }
      return validateTemplateText(rule.text);
    case "split_template": {
      if (!rule.delimiter) {
        return "请输入分隔符";
      }
      if (new TextEncoder().encode(rule.delimiter).length > 32) {
        return "分隔符不能超过 32 个字节";
      }
      return validateSplitTemplateText(rule.text);
    }
    case "name_list":
      return rule.text.trim() ? null : "请导入或输入名称列表";
    case "name_map":
      return rule.text.trim() ? null : "请导入或输入名称映射";
    case "delete_position":
      if (rule.start < 1) return "起始位置必须大于等于 1";
      if (rule.step < 1) return "删除字符数必须大于等于 1";
      return null;
    case "extension":
      return rule.text.trim() ? null : "请输入新扩展名";
    default:
      return null;
  }
}

const TEMPLATE_VARIABLES = new Set([
  "name",
  "ext",
  "parent",
  "ancestor",
  "depth",
  "relpath",
  "index",
  "counter",
  "uuid",
  "date",
  "size",
  "pinyin",
  "meta",
]);

const NO_ARG_TEMPLATE_VARIABLES = new Set([
  "name",
  "ext",
  "parent",
  "ancestor",
  "depth",
  "relpath",
  "size",
]);

function validateCounterArgument(argument: string): string | null {
  if (!argument || argument === "global" || argument === "parent") {
    return null;
  }
  let mode = "global";
  let paddingText = argument;
  const colon = argument.indexOf(":");
  if (colon >= 0) {
    mode = argument.slice(0, colon);
    paddingText = argument.slice(colon + 1);
    if (mode !== "global" && mode !== "parent") {
      return "计数器范围只能是 global 或 parent";
    }
    if (!paddingText) {
      return "计数器补零位数必须是数字";
    }
  }
  if (!/^[0-9]+$/.test(paddingText)) {
    return "计数器补零位数必须是数字";
  }
  const padding = Number(paddingText);
  if (!Number.isFinite(padding) || padding < 1 || padding > 12) {
    return "计数器补零位数必须在 1 到 12 之间";
  }
  return null;
}

function validateTemplateText(text: string): string | null {
  let index = 0;
  while (index < text.length) {
    const character = text[index];
    if (character === "{") {
      const close = text.indexOf("}", index + 1);
      if (close < 0) {
        return "模板变量未闭合";
      }
      const expression = text.slice(index + 1, close);
      const colon = expression.indexOf(":");
      const name = colon < 0 ? expression : expression.slice(0, colon);
      const argument = colon < 0 ? "" : expression.slice(colon + 1);
      if (!TEMPLATE_VARIABLES.has(name)) {
        return `不支持的模板变量：{${expression}}`;
      }
      if (NO_ARG_TEMPLATE_VARIABLES.has(name) && colon >= 0) {
        return `模板变量 {${name}} 不接受参数`;
      }
      if (name === "index" && argument) {
        if (!/^[0-9]+$/.test(argument)) {
          return "序号补零位数必须是数字";
        }
        const padding = Number(argument);
        if (!Number.isFinite(padding) || padding < 1 || padding > 12) {
          return "序号补零位数必须在 1 到 12 之间";
        }
      }
      if (name === "counter") {
        const problem = validateCounterArgument(argument);
        if (problem) return problem;
      }
      if (name === "uuid" && argument.length > 64) {
        return "UUID 种子不能超过 64 个字符";
      }
      index = close + 1;
    } else if (character === "}") {
      return "模板中存在多余的 }";
    } else {
      index += 1;
    }
  }
  return null;
}

function validateSplitTemplateText(text: string): string | null {
  if (!text) {
    return "请输入重组模板";
  }
  let index = 0;
  let sawField = false;
  while (index < text.length) {
    const character = text[index];
    if (character === "{") {
      const close = text.indexOf("}", index + 1);
      if (close < 0) {
        return "字段变量未闭合";
      }
      const expression = text.slice(index + 1, close);
      if (!/^[0-9]+$/.test(expression)) {
        return `字段变量必须写成 {0}、{1} 这样的形式：{${expression}}`;
      }
      if (Number(expression) > 999) {
        return "字段序号不能超过 999";
      }
      sawField = true;
      index = close + 1;
    } else if (character === "}") {
      return "模板中存在多余的 }";
    } else {
      index += 1;
    }
  }
  if (!sawField) {
    return "模板至少要引用一个字段，例如 {1}-{0}";
  }
  return null;
}

export interface RuleParameter {
  label?: string;
  value: string;
  code?: boolean;
}

const CASE_MODES: Record<string, string> = {
  lower: "小写",
  upper: "大写",
  title: "标题式",
  capitalize: "首字母大写",
};

const TRIM_MODES: Record<string, string> = {
  both: "首尾",
  start: "开头",
  end: "结尾",
};

const NUMBER_MODES: Record<string, string> = {
  number: "数字",
  alpha: "字母",
  random: "随机字符",
  time: "时间",
  uuid: "UUID v4",
};

const CHINESE_MODES: Record<string, string> = {
  simplified: "繁体转简体",
  traditional: "简体转繁体",
};

export function ruleParameters(rule: ApiRule): RuleParameter[] {
  switch (rule.type) {
    case "strip_prefix":
    case "strip_suffix":
      return [{ label: "正则", value: rule.pattern ?? "", code: true }];
    case "regex_replace":
      return [
        { label: "正则", value: rule.pattern ?? "", code: true },
        { label: "替换为", value: rule.replacement ?? "", code: true },
      ];
    case "find_replace":
      return [
        { label: "查找", value: rule.search ?? "", code: true },
        { label: "替换为", value: rule.replace ?? "", code: true },
        { value: rule.match === "first" ? "仅首个" : "全部" },
        ...(rule.case_sensitive === false ? [{ value: "忽略大小写" }] : []),
      ];
    case "case":
      return [{ value: CASE_MODES[rule.mode ?? "lower"] ?? rule.mode ?? "小写" }];
    case "trim":
      return [{ value: TRIM_MODES[rule.mode ?? "both"] ?? rule.mode ?? "首尾" }];
    case "add_prefix":
    case "add_suffix":
      return [{ label: "文本", value: rule.text ?? "", code: true }];
    case "numbering":
      if (rule.mode === "uuid") {
        return [
          { value: "UUID v4" },
          ...(rule.seed ? [{ label: "种子", value: rule.seed, code: true }] : []),
          { value: rule.position === "only" ? "仅用编号" : rule.position === "suffix" ? "放在末尾" : "放在开头" },
        ];
      }
      if ((rule.mode ?? "number") !== "number") {
        return [
          { value: NUMBER_MODES[rule.mode ?? "number"] ?? rule.mode ?? "数字" },
          ...(rule.mode === "time"
            ? [{ label: "格式", value: rule.format ?? "yyyyMMdd", code: true }]
            : []),
          ...(rule.mode === "random"
            ? [
                { label: "位数", value: String(rule.random_length || rule.padding || 6) },
                ...(rule.seed ? [{ label: "种子", value: rule.seed, code: true }] : []),
              ]
            : []),
          ...(rule.mode === "alpha" && rule.counter_scope === "parent"
            ? [{ value: "按父目录重置" }]
            : []),
          { value: rule.position === "only" ? "仅用编号" : rule.position === "suffix" ? "放在末尾" : "放在开头" },
        ];
      }
      return [
        { label: "起始", value: String(rule.start ?? 1) },
        { label: "步长", value: String(rule.step ?? 1) },
        { label: "补零", value: `${rule.padding ?? 0} 位` },
        { label: "分隔符", value: rule.separator ?? "-", code: true },
        ...(rule.counter_scope === "parent" ? [{ value: "按父目录重置" }] : []),
        ...(rule.seed ? [{ label: "种子", value: rule.seed, code: true }] : []),
        { value: rule.position === "only" ? "仅用编号" : rule.position === "suffix" ? "放在末尾" : "放在开头" },
      ];
    case "date":
      return [
        { label: "格式", value: rule.format ?? "yyyyMMdd", code: true },
        { label: "分隔符", value: rule.separator ?? "-", code: true },
        { value: rule.position === "suffix" ? "放在末尾" : "放在开头" },
      ];
    case "template":
      return [{ label: "模板", value: rule.text ?? "", code: true }];
    case "split_template":
      return [
        { label: "分隔符", value: rule.delimiter ?? "", code: true },
        { label: "模板", value: rule.text ?? "", code: true },
        ...(rule.trim_fields ? [{ value: "去除字段首尾空格" }] : []),
      ];
    case "parent_name":
      return [];
    case "name_list": {
      const names = (rule.text ?? "")
        .split(/\r?\n/)
        .map((line) => line.trim())
        .filter(Boolean);
      return [
        { label: "名称表", value: `${names.length} 个名称` },
        ...(names.length > 0 ? [{ value: names.slice(0, 3).join("、") + (names.length > 3 ? "…" : "") }] : []),
      ];
    }
    case "name_map": {
      const lines = (rule.text ?? "")
        .split(/\r?\n/)
        .map((line) => line.trim())
        .filter(Boolean);
      return [
        { label: "映射表", value: `${lines.length} 条` },
        ...(lines.length > 0 ? [{ value: lines.slice(0, 2).join("；") + (lines.length > 2 ? "…" : "") }] : []),
      ];
    }
    case "delete_position":
      return [
        { label: "起始", value: String(rule.start ?? 1) },
        { label: "字符数", value: String(rule.step ?? 1) },
        { value: rule.position === "suffix" ? "从末尾删除" : "从开头删除" },
      ];
    case "chinese_convert":
      return [{ value: CHINESE_MODES[rule.mode ?? "simplified"] ?? rule.mode ?? "繁体转简体" }];
    case "pinyin":
      return [{ value: rule.mode === "initials" ? "首字母" : "全拼" }];
    case "extension":
      return [
        { label: "新扩展名", value: rule.text ?? "", code: true },
        { value: rule.mode === "replace" ? "替换" : "自定义" },
      ];
    default:
      return [];
  }
}
