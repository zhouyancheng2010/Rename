import type { ApiRule, RuleType } from "./api";
import { t, type MessageKey } from "./i18n";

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
  // RULE-001 insert_at: zero-based code-point position (negative counts from
  // the end; "start"/"end" aliases accepted) and insert target.
  insertPosition: string;
  insertTarget: "stem" | "full";
  // RULE-010 date rule: timestamp source and time zone.
  dateSource: "modified" | "created" | "accessed";
  dateTimezone: "local" | "utc";
  // RULE-017: restricted sandbox script source (complete new file name must be
  // returned). Empty for every other rule type.
  script: string;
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

// Tiers: common (plain-language tasks most users need), more (occasional
// cleanup), advanced (regex / custom template). Every option carries a concrete
// before → after example so users can recognise the outcome without knowing
// the rule jargon. Labels/hints/examples are getters backed by i18n so the
// active locale is applied reactively while the exported shape stays stable.
export const RULE_TYPE_GROUPS: RuleTypeGroup[] = [
  {
    get label() {
      return t("rule.group.common");
    },
    options: [
      {
        value: "strip_prefix",
        get label() {
          return t("rule.type.strip_prefix.label");
        },
        get hint() {
          return t("rule.type.strip_prefix.hint");
        },
        get example() {
          return t("rule.type.strip_prefix.example");
        },
      },
      {
        value: "parent_name",
        get label() {
          return t("rule.type.parent_name.label");
        },
        get hint() {
          return t("rule.type.parent_name.hint");
        },
        get example() {
          return t("rule.type.parent_name.example");
        },
      },
      {
        value: "add_prefix",
        get label() {
          return t("rule.type.add_prefix.label");
        },
        get hint() {
          return t("rule.type.add_prefix.hint");
        },
        get example() {
          return t("rule.type.add_prefix.example");
        },
      },
      {
        value: "add_suffix",
        get label() {
          return t("rule.type.add_suffix.label");
        },
        get hint() {
          return t("rule.type.add_suffix.hint");
        },
        get example() {
          return t("rule.type.add_suffix.example");
        },
      },
      {
        value: "find_replace",
        get label() {
          return t("rule.type.find_replace.label");
        },
        get hint() {
          return t("rule.type.find_replace.hint");
        },
        get example() {
          return t("rule.type.find_replace.example");
        },
      },
      {
        value: "numbering",
        get label() {
          return t("rule.type.numbering.label");
        },
        get hint() {
          return t("rule.type.numbering.hint");
        },
        get example() {
          return t("rule.type.numbering.example");
        },
      },
    ],
  },
  {
    get label() {
      return t("rule.group.more");
    },
    options: [
      {
        value: "strip_suffix",
        get label() {
          return t("rule.type.strip_suffix.label");
        },
        get hint() {
          return t("rule.type.strip_suffix.hint");
        },
        get example() {
          return t("rule.type.strip_suffix.example");
        },
      },
      {
        value: "trim",
        get label() {
          return t("rule.type.trim.label");
        },
        get hint() {
          return t("rule.type.trim.hint");
        },
        get example() {
          return t("rule.type.trim.example");
        },
      },
      {
        value: "date",
        get label() {
          return t("rule.type.date.label");
        },
        get hint() {
          return t("rule.type.date.hint");
        },
        get example() {
          return t("rule.type.date.example");
        },
      },
      {
        value: "insert_at",
        get label() {
          return t("rule.type.insert_at.label");
        },
        get hint() {
          return t("rule.type.insert_at.hint");
        },
        get example() {
          return t("rule.type.insert_at.example");
        },
      },
      {
        value: "case",
        get label() {
          return t("rule.type.case.label");
        },
        get hint() {
          return t("rule.type.case.hint");
        },
        get example() {
          return t("rule.type.case.example");
        },
      },
    ],
  },
  {
    get label() {
      return t("rule.group.advanced");
    },
    options: [
      {
        value: "regex_replace",
        get label() {
          return t("rule.type.regex_replace.label");
        },
        get hint() {
          return t("rule.type.regex_replace.hint");
        },
        get example() {
          return t("rule.type.regex_replace.example");
        },
      },
      {
        value: "template",
        get label() {
          return t("rule.type.template.label");
        },
        get hint() {
          return t("rule.type.template.hint");
        },
        get example() {
          return t("rule.type.template.example");
        },
      },
      {
        value: "script",
        get label() {
          return t("rule.type.script.label");
        },
        get hint() {
          return t("rule.type.script.hint");
        },
        get example() {
          return t("rule.type.script.example");
        },
      },
    ],
  },
];

export const RULE_LABELS: Record<RuleType, string> = {
  get strip_prefix() {
    return t("rule.type.strip_prefix.label");
  },
  get strip_suffix() {
    return t("rule.type.strip_suffix.label");
  },
  get trim() {
    return t("rule.type.trim.label");
  },
  get find_replace() {
    return t("rule.type.find_replace.label");
  },
  get regex_replace() {
    return t("rule.type.regex_replace.label");
  },
  get add_prefix() {
    return t("rule.type.add_prefix.label");
  },
  get add_suffix() {
    return t("rule.type.add_suffix.label");
  },
  get case() {
    return t("rule.type.case.label");
  },
  get numbering() {
    return t("rule.type.numbering.label");
  },
  get date() {
    return t("rule.type.date.label");
  },
  get template() {
    return t("rule.type.template.label");
  },
  get parent_name() {
    return t("rule.type.parent_name.label");
  },
  get name_list() {
    return t("rule.type.name_list.label");
  },
  get name_map() {
    return t("rule.type.name_map.label");
  },
  get delete_position() {
    return t("rule.type.delete_position.label");
  },
  get chinese_convert() {
    return t("rule.type.chinese_convert.label");
  },
  get pinyin() {
    return t("rule.type.pinyin.label");
  },
  get extension() {
    return t("rule.type.extension.label");
  },
  get split_template() {
    return t("rule.type.split_template.label");
  },
  get insert_at() {
    return t("rule.type.insert_at.label");
  },
  get script() {
    return t("rule.type.script.label");
  },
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
  insertPosition: "0",
  insertTarget: "stem",
  dateSource: "modified",
  dateTimezone: "local",
  script: "",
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
      rule.dateSource = "modified";
      rule.dateTimezone = "local";
      break;
    case "insert_at":
      rule.insertPosition = "0";
      rule.insertTarget = "stem";
      rule.text = "";
      break;
    case "template":
      rule.text = "{name}-{date:yyyyMMdd}{ext}";
      break;
    case "split_template":
      rule.delimiter = "-";
      rule.text = "{1}-{0}";
      rule.trimFields = false;
      break;
    case "script":
      rule.script = "return lower(name()) + ext();";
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
  if (api.position === "prefix" || api.position === "suffix" || api.position === "only") {
    overrides.position = api.position;
  }
  if (api.format !== undefined) overrides.format = api.format;
  if (api.seed !== undefined) overrides.seed = api.seed;
  if (api.counter_scope !== undefined) overrides.counterScope = api.counter_scope;
  if (api.delimiter !== undefined) overrides.delimiter = api.delimiter;
  if (api.trim_fields !== undefined) overrides.trimFields = api.trim_fields;
  if (api.type === "insert_at" && api.position !== undefined) {
    overrides.insertPosition = String(api.position);
  }
  if (api.target !== undefined) overrides.insertTarget = api.target;
  if (api.source !== undefined) overrides.dateSource = api.source;
  if (api.timezone !== undefined) overrides.dateTimezone = api.timezone;
  if (api.script !== undefined) overrides.script = api.script;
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
    case "insert_at": {
      // Numeric strings become JSON integers; "start"/"end" stay strings.
      const positionText = rule.insertPosition.trim();
      const numeric = /^-?[0-9]+$/.test(positionText);
      const position: number | string = numeric
        ? Math.max(-10000, Math.min(10000, Number(positionText)))
        : positionText || "0";
      return {
        type: rule.type,
        position,
        text: rule.text,
        target: rule.insertTarget === "full" ? "full" : "stem",
      };
    }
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
        ...(rule.dateSource !== "modified" ? { source: rule.dateSource } : {}),
        ...(rule.dateTimezone !== "local" ? { timezone: rule.dateTimezone } : {}),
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
    case "script":
      return { type: rule.type, script: rule.script };
  }
}

export function validateRule(rule: RuleItem): string | null {
  switch (rule.type) {
    case "strip_prefix":
    case "strip_suffix": {
      if (!rule.pattern) {
        return t("rule.validate.regexRequired");
      }
      try {
        new RegExp(rule.pattern);
      } catch {
        return t("rule.validate.regexInvalid");
      }
      return null;
    }
    case "regex_replace": {
      if (!rule.pattern) {
        return t("rule.validate.regexRequired");
      }
      try {
        new RegExp(rule.pattern);
      } catch {
        return t("rule.validate.regexInvalid");
      }
      return null;
    }
    case "find_replace":
      return rule.search ? null : t("rule.validate.searchRequired");
    case "add_prefix":
    case "add_suffix":
      return rule.text ? null : t("rule.validate.textRequired");
    case "insert_at": {
      if (!rule.text) {
        return t("rule.validate.insertTextRequired");
      }
      const positionText = rule.insertPosition.trim();
      if (positionText === "start" || positionText === "end") {
        return null;
      }
      if (!/^-?[0-9]+$/.test(positionText)) {
        return t("rule.validate.insertPosition");
      }
      const position = Number(positionText);
      if (!Number.isFinite(position) || position < -10000 || position > 10000) {
        return t("rule.validate.insertPositionRange");
      }
      if (rule.insertTarget !== "stem" && rule.insertTarget !== "full") {
        return t("rule.validate.insertTarget");
      }
      return null;
    }
    case "numbering":
      if (rule.start < 0) {
        return t("rule.validate.startNonNegative");
      }
      if (rule.step < 1) {
        return t("rule.validate.stepMin");
      }
      if (rule.padding < 0 || rule.padding > 12) {
        return t("rule.validate.paddingRange");
      }
      if (rule.seed.trim().length > 64) {
        return t("rule.validate.seedTooLong");
      }
      if (rule.counterScope !== "global" && rule.counterScope !== "parent") {
        return t("rule.validate.counterScope");
      }
      return null;
    case "date":
      if (!rule.format) {
        return t("rule.validate.dateFormatRequired");
      }
      if (/[{}]/.test(rule.format)) {
        return t("rule.validate.dateFormatBraces");
      }
      if (!["modified", "created", "accessed"].includes(rule.dateSource)) {
        return t("rule.validate.dateSource");
      }
      if (!["local", "utc"].includes(rule.dateTimezone)) {
        return t("rule.validate.dateTimezone");
      }
      return null;
    case "template":
      if (!rule.text) {
        return t("rule.validate.templateRequired");
      }
      return validateTemplateText(rule.text);
    case "split_template": {
      if (!rule.delimiter) {
        return t("rule.validate.delimiterRequired");
      }
      if (new TextEncoder().encode(rule.delimiter).length > 32) {
        return t("rule.validate.delimiterTooLong");
      }
      return validateSplitTemplateText(rule.text);
    }
    case "name_list":
      return rule.text.trim() ? null : t("rule.validate.nameListRequired");
    case "name_map":
      return rule.text.trim() ? null : t("rule.validate.nameMapRequired");
    case "delete_position":
      if (rule.start < 1) return t("rule.validate.startPosition");
      if (rule.step < 1) return t("rule.validate.deleteCount");
      return null;
    case "extension":
      return rule.text.trim() ? null : t("rule.validate.extensionRequired");
    case "script":
      return validateScriptText(rule.script);
    default:
      return null;
  }
}

// ---------------------------------------------------------------------------
// RULE-017 client-side script checks. The C++ engine is authoritative (it
// parses the full restricted subset and enforces budgets); these checks only
// give fast feedback in the editor. String literals and comments are stripped
// first so a literal such as "process" is not flagged.
// ---------------------------------------------------------------------------

export const SCRIPT_MAX_BYTES = 4096;

const SCRIPT_FORBIDDEN_TOKENS = [
  "eval",
  "Function",
  "require",
  "process",
  "fetch",
  "globalThis",
  "window",
  "document",
  "console",
  "setTimeout",
  "setInterval",
  "setImmediate",
  "XMLHttpRequest",
  "WebSocket",
  "Deno",
  "Bun",
  "constructor",
  "__proto__",
  "prototype",
  "module",
  "exports",
  "__dirname",
  "__filename",
  "child_process",
  "Reflect",
  "Proxy",
  "import",
  "export",
  "new",
  "this",
  "function",
  "class",
  "async",
  "await",
  "try",
  "catch",
  "throw",
  "delete",
  "typeof",
  "void",
];

function stripScriptStringsAndComments(source: string): string {
  return source
    .replace(/\/\*[\s\S]*?\*\//g, " ")
    .replace(/\/\/[^\n\r]*/g, " ")
    .replace(/"(?:\\.|[^"\\])*"/g, "\"\"")
    .replace(/'(?:\\.|[^'\\])*'/g, "''")
    .replace(/`(?:\\.|[^`\\])*`/g, "``");
}

export function validateScriptText(script: string): string | null {
  if (!script.trim()) {
    return t("wb.script.validateRequired");
  }
  if (new TextEncoder().encode(script).length > SCRIPT_MAX_BYTES) {
    return t("wb.script.validateTooLong");
  }
  const code = stripScriptStringsAndComments(script);
  if (!/\breturn\b/.test(code)) {
    return t("wb.script.validateReturn");
  }
  for (const token of SCRIPT_FORBIDDEN_TOKENS) {
    const pattern = new RegExp(`(^|[^A-Za-z0-9_$])${token.replace("$", "\\$")}([^A-Za-z0-9_$]|$)`);
    if (pattern.test(code)) {
      return t("wb.script.validateForbidden", { name: token });
    }
  }
  if (code.includes("=>")) {
    return t("wb.script.validateForbidden", { name: "=>" });
  }
  return null;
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
      return t("rule.validate.counterArgScope");
    }
    if (!paddingText) {
      return t("rule.validate.counterPaddingNumber");
    }
  }
  if (!/^[0-9]+$/.test(paddingText)) {
    return t("rule.validate.counterPaddingNumber");
  }
  const padding = Number(paddingText);
  if (!Number.isFinite(padding) || padding < 1 || padding > 12) {
    return t("rule.validate.counterPaddingRange");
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
        return t("rule.validate.templateUnclosed");
      }
      const expression = text.slice(index + 1, close);
      const colon = expression.indexOf(":");
      const name = colon < 0 ? expression : expression.slice(0, colon);
      const argument = colon < 0 ? "" : expression.slice(colon + 1);
      if (!TEMPLATE_VARIABLES.has(name)) {
        return t("rule.validate.templateUnknownVar", { variable: `{${expression}}` });
      }
      if (NO_ARG_TEMPLATE_VARIABLES.has(name) && colon >= 0) {
        return t("rule.validate.templateNoArg", { variable: `{${name}}` });
      }
      if (name === "index" && argument) {
        if (!/^[0-9]+$/.test(argument)) {
          return t("rule.validate.indexPaddingNumber");
        }
        const padding = Number(argument);
        if (!Number.isFinite(padding) || padding < 1 || padding > 12) {
          return t("rule.validate.indexPaddingRange");
        }
      }
      if (name === "counter") {
        const problem = validateCounterArgument(argument);
        if (problem) return problem;
      }
      if (name === "uuid" && argument.length > 64) {
        return t("rule.validate.uuidSeedTooLong");
      }
      index = close + 1;
    } else if (character === "}") {
      return t("rule.validate.templateExtraBrace");
    } else {
      index += 1;
    }
  }
  return null;
}

function validateSplitTemplateText(text: string): string | null {
  if (!text) {
    return t("rule.validate.splitTemplateRequired");
  }
  let index = 0;
  let sawField = false;
  while (index < text.length) {
    const character = text[index];
    if (character === "{") {
      const close = text.indexOf("}", index + 1);
      if (close < 0) {
        return t("rule.validate.fieldUnclosed");
      }
      const expression = text.slice(index + 1, close);
      if (!/^[0-9]+$/.test(expression)) {
        return t("rule.validate.fieldFormat", { variable: `{${expression}}` });
      }
      if (Number(expression) > 999) {
        return t("rule.validate.fieldIndexMax");
      }
      sawField = true;
      index = close + 1;
    } else if (character === "}") {
      return t("rule.validate.templateExtraBrace");
    } else {
      index += 1;
    }
  }
  if (!sawField) {
    return t("rule.validate.fieldRequired");
  }
  return null;
}

export interface RuleParameter {
  label?: string;
  value: string;
  code?: boolean;
}

function modeLabel(mode: string | undefined, fallback: string): string {
  const value = mode ?? fallback;
  const key = `rule.param.mode.${value}` as MessageKey;
  const text = t(key);
  return text === key ? value : text;
}

function positionLabel(position: string | number | undefined): string {
  if (position === "only") return t("rule.param.position.only");
  if (position === "suffix") return t("rule.param.position.suffix");
  return t("rule.param.position.prefix");
}

export function ruleParameters(rule: ApiRule): RuleParameter[] {
  switch (rule.type) {
    case "strip_prefix":
    case "strip_suffix":
      return [{ label: t("rule.param.regex"), value: rule.pattern ?? "", code: true }];
    case "regex_replace":
      return [
        { label: t("rule.param.regex"), value: rule.pattern ?? "", code: true },
        { label: t("rule.param.replaceWith"), value: rule.replacement ?? "", code: true },
      ];
    case "find_replace":
      return [
        { label: t("rule.param.find"), value: rule.search ?? "", code: true },
        { label: t("rule.param.replaceWith"), value: rule.replace ?? "", code: true },
        { value: rule.match === "first" ? t("rule.param.firstOnly") : t("rule.param.all") },
        ...(rule.case_sensitive === false ? [{ value: t("rule.param.ignoreCase") }] : []),
      ];
    case "case":
      return [{ value: modeLabel(rule.mode, "lower") }];
    case "trim":
      return [{ value: modeLabel(rule.mode, "both") }];
    case "add_prefix":
    case "add_suffix":
      return [{ label: t("rule.param.text"), value: rule.text ?? "", code: true }];
    case "insert_at":
      return [
        { label: t("rule.param.position"), value: String(rule.position ?? 0) },
        {
          value:
            rule.target === "full"
              ? t("rule.param.insertTargetFull")
              : t("rule.param.insertTargetStem"),
        },
        { label: t("rule.param.text"), value: rule.text ?? "", code: true },
      ];
    case "numbering":
      if (rule.mode === "uuid") {
        return [
          { value: t("rule.param.mode.uuid") },
          ...(rule.seed ? [{ label: t("rule.param.seed"), value: rule.seed, code: true }] : []),
          { value: positionLabel(rule.position) },
        ];
      }
      if ((rule.mode ?? "number") !== "number") {
        return [
          { value: modeLabel(rule.mode, "number") },
          ...(rule.mode === "time"
            ? [{ label: t("rule.param.format"), value: rule.format ?? "yyyyMMdd", code: true }]
            : []),
          ...(rule.mode === "random"
            ? [
                { label: t("rule.param.length"), value: String(rule.random_length || rule.padding || 6) },
                ...(rule.seed ? [{ label: t("rule.param.seed"), value: rule.seed, code: true }] : []),
              ]
            : []),
          ...(rule.mode === "alpha" && rule.counter_scope === "parent"
            ? [{ value: t("rule.param.parentReset") }]
            : []),
          { value: positionLabel(rule.position) },
        ];
      }
      return [
        { label: t("rule.param.start"), value: String(rule.start ?? 1) },
        { label: t("rule.param.step"), value: String(rule.step ?? 1) },
        { label: t("rule.param.padding"), value: t("rule.param.paddingValue", { n: rule.padding ?? 0 }) },
        { label: t("rule.param.separator"), value: rule.separator ?? "-", code: true },
        ...(rule.counter_scope === "parent" ? [{ value: t("rule.param.parentReset") }] : []),
        ...(rule.seed ? [{ label: t("rule.param.seed"), value: rule.seed, code: true }] : []),
        { value: positionLabel(rule.position) },
      ];
    case "date":
      return [
        { label: t("rule.param.format"), value: rule.format ?? "yyyyMMdd", code: true },
        ...(rule.source && rule.source !== "modified"
          ? [
              {
                label: t("rule.param.dateSource"),
                value:
                  rule.source === "created"
                    ? t("rule.param.dateSourceCreated")
                    : t("rule.param.dateSourceAccessed"),
              },
            ]
          : []),
        ...(rule.timezone === "utc" ? [{ value: t("rule.param.dateTimezoneUtc") }] : []),
        { label: t("rule.param.separator"), value: rule.separator ?? "-", code: true },
        { value: rule.position === "suffix" ? t("rule.param.position.suffix") : t("rule.param.position.prefix") },
      ];
    case "template":
      return [{ label: t("rule.param.template"), value: rule.text ?? "", code: true }];
    case "split_template":
      return [
        { label: t("rule.param.separator"), value: rule.delimiter ?? "", code: true },
        { label: t("rule.param.template"), value: rule.text ?? "", code: true },
        ...(rule.trim_fields ? [{ value: t("rule.param.trimFields") }] : []),
      ];
    case "parent_name":
      return [];
    case "name_list": {
      const names = (rule.text ?? "")
        .split(/\r?\n/)
        .map((line) => line.trim())
        .filter(Boolean);
      return [
        { label: t("rule.param.nameList"), value: t("rule.param.nameCount", { n: names.length }) },
        ...(names.length > 0
          ? [
              {
                value:
                  names.slice(0, 3).join(t("rule.param.nameSeparator")) + (names.length > 3 ? "…" : ""),
              },
            ]
          : []),
      ];
    }
    case "name_map": {
      const lines = (rule.text ?? "")
        .split(/\r?\n/)
        .map((line) => line.trim())
        .filter(Boolean);
      return [
        { label: t("rule.param.mapTable"), value: t("rule.param.mapCount", { n: lines.length }) },
        ...(lines.length > 0
          ? [
              {
                value:
                  lines.slice(0, 2).join(t("rule.param.mapSeparator")) + (lines.length > 2 ? "…" : ""),
              },
            ]
          : []),
      ];
    }
    case "delete_position":
      return [
        { label: t("rule.param.start"), value: String(rule.start ?? 1) },
        { label: t("rule.param.count"), value: String(rule.step ?? 1) },
        {
          value:
            rule.position === "suffix"
              ? t("rule.param.deleteFromEnd")
              : t("rule.param.deleteFromStart"),
        },
      ];
    case "chinese_convert":
      return [{ value: modeLabel(rule.mode, "simplified") }];
    case "pinyin":
      return [{ value: rule.mode === "initials" ? t("rule.param.mode.initials") : t("rule.param.mode.full") }];
    case "extension":
      return [
        { label: t("rule.param.newExtension"), value: rule.text ?? "", code: true },
        { value: rule.mode === "replace" ? t("rule.param.mode.replace") : t("rule.param.mode.set") },
      ];
    case "script":
      return [{ label: t("rule.param.script"), value: rule.script ?? "", code: true }];
    default:
      return [];
  }
}
