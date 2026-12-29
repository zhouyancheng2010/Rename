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
  position: "prefix" | "suffix";
  format: string;
}

export interface RuleTypeOption {
  value: RuleType;
  label: string;
  hint: string;
}

export interface RuleTypeGroup {
  label: string;
  options: RuleTypeOption[];
}

export const RULE_TYPE_GROUPS: RuleTypeGroup[] = [
  {
    label: "清理",
    options: [
      {
        value: "strip_prefix",
        label: "去除前缀（正则）",
        hint: "匹配文件名开头的编号与分隔符并移除，例如 001-、02_ 等。",
      },
      {
        value: "strip_suffix",
        label: "去除后缀（正则）",
        hint: "匹配名称末尾的版本号、日期等并移除，例如 -v2、_20260112。",
      },
      {
        value: "trim",
        label: "去除首尾空白",
        hint: "移除文件名主体首尾的空格与制表符，不改变扩展名。",
      },
    ],
  },
  {
    label: "替换",
    options: [
      {
        value: "find_replace",
        label: "查找替换",
        hint: "按明文查找并替换，可选择全部替换或仅替换首个匹配。",
      },
      {
        value: "regex_replace",
        label: "正则替换（捕获组）",
        hint: "使用正则表达式与 $1、$2 捕获组重排或改写名称。",
      },
    ],
  },
  {
    label: "添加与大小写",
    options: [
      {
        value: "add_prefix",
        label: "添加前缀",
        hint: "在文件名主体前统一添加文本，例如项目编号、日期。",
      },
      {
        value: "add_suffix",
        label: "添加后缀",
        hint: "在文件名主体后、扩展名前统一添加文本，例如版本号。",
      },
      {
        value: "case",
        label: "大小写转换",
        hint: "将英文名称转为小写、大写、标题式或首字母大写。",
      },
    ],
  },
  {
    label: "编号与目录",
    options: [
      {
        value: "numbering",
        label: "序号编号",
        hint: "按当前选择顺序生成连续编号，支持起始值、步长、补零与位置。",
      },
      {
        value: "parent_name",
        label: "使用父目录名",
        hint: "保留扩展名，把文件名主体替换为所在文件夹的名称。",
      },
    ],
  },
  {
    label: "日期与模板",
    options: [
      {
        value: "date",
        label: "日期前缀/后缀",
        hint: "使用文件修改日期生成日期文本，可放在名称开头或末尾。",
      },
      {
        value: "template",
        label: "模板命名",
        hint: "用 {name}、{ext}、{parent}、{index}、{date}、{size} 组合出完整文件名。",
      },
    ],
  },
];

export const RULE_LABELS: Record<RuleType, string> = {
  strip_prefix: "去除前缀",
  strip_suffix: "去除后缀",
  trim: "去除首尾空白",
  find_replace: "查找替换",
  regex_replace: "正则替换",
  add_prefix: "添加前缀",
  add_suffix: "添加后缀",
  case: "大小写转换",
  numbering: "序号编号",
  date: "日期前缀/后缀",
  template: "模板命名",
  parent_name: "使用父目录名",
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
      break;
    case "date":
      rule.format = "yyyyMMdd";
      rule.position = "prefix";
      rule.separator = "-";
      break;
    case "template":
      rule.text = "{name}-{date:yyyyMMdd}{ext}";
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
      };
    case "date":
      return {
        type: rule.type,
        format: rule.format,
        position: rule.position,
        separator: rule.separator,
      };
    case "template":
      return { type: rule.type, text: rule.text };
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
    default:
      return null;
  }
}

const TEMPLATE_VARIABLES = new Set(["name", "ext", "parent", "index", "date", "size"]);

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
      const name = expression.split(":")[0];
      if (!TEMPLATE_VARIABLES.has(name)) {
        return `不支持的模板变量：{${expression}}`;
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
      return [
        { label: "起始", value: String(rule.start ?? 1) },
        { label: "步长", value: String(rule.step ?? 1) },
        { label: "补零", value: `${rule.padding ?? 0} 位` },
        { label: "分隔符", value: rule.separator ?? "-", code: true },
        { value: rule.position === "suffix" ? "放在末尾" : "放在开头" },
      ];
    case "date":
      return [
        { label: "格式", value: rule.format ?? "yyyyMMdd", code: true },
        { label: "分隔符", value: rule.separator ?? "-", code: true },
        { value: rule.position === "suffix" ? "放在末尾" : "放在开头" },
      ];
    case "template":
      return [{ label: "模板", value: rule.text ?? "", code: true }];
    case "parent_name":
      return [];
    default:
      return [];
  }
}
