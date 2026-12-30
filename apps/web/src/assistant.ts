import type { ApiRule } from "./api";

// RULE-018: deterministic local natural-language -> controlled rule DSL parser.
//
// Privacy contract: this module is pure and offline. It never reads file
// names, file contents, paths or metadata; the only input is the instruction
// text the user typed. Nothing is sent over the network. The result is a list
// of ordinary ApiRule objects that the user must explicitly apply; applying
// only feeds the existing preview pipeline, so nothing is executed until the
// user confirms the preview.
//
// Safety contract: only the controlled rule DSL is emitted (never a script
// rule, never raw code, never a file operation). Every emitted rule is passed
// through validateRule() by the UI before it can be applied.

export type AssistantLocale = "zh" | "en";

export interface AssistantResult {
  ok: boolean;
  instruction: string;
  rules: ApiRule[];
  explanations: string[];
  matched: string[];
  notes: string[];
  error?: string;
  suggestions: string[];
  source: "local";
}

export const ASSISTANT_MAX_INSTRUCTION = 500;

export const ASSISTANT_EXAMPLES: Array<{ zh: string; en: string }> = [
  { zh: "去掉开头的数字编号并转小写", en: "remove leading numbers and lowercase" },
  { zh: "把空格替换成下划线并转大写", en: "replace spaces with underscores and uppercase" },
  { zh: "在文件名前加上 项目A- 并加日期前缀", en: "add prefix ProjectA- and a date prefix" },
  { zh: "按序号重命名，从 1 开始，补零 3 位", en: "number the files starting at 1, zero-padded to 3 digits" },
  { zh: "把中文转成拼音", en: "convert Chinese to pinyin" },
  { zh: "把扩展名改成 pdf", en: "change extension to pdf" },
  { zh: "交换连字符分隔的两部分", en: "swap the two parts separated by hyphen" },
  { zh: "把文件名改成 {parent}-{name}{ext}", en: "rename to {parent}-{name}{ext}" },
];

function pick(locale: AssistantLocale, zh: string, en: string): string {
  return locale === "en" ? en : zh;
}

function escapeRegex(value: string): string {
  return value.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
}

// Common words the user may use for literal characters.
const TOKEN_MAP: Record<string, string> = {
  空格: " ",
  空白: " ",
  空: "",
  空字符串: "",
  下划线: "_",
  连字符: "-",
  短横线: "-",
  横杠: "-",
  减号: "-",
  点: ".",
  句点: ".",
  句号: ".",
  space: " ",
  spaces: " ",
  whitespace: " ",
  "white space": " ",
  underscore: "_",
  underscores: "_",
  underline: "_",
  underlines: "_",
  hyphen: "-",
  hyphens: "-",
  dash: "-",
  dashes: "-",
  dot: ".",
  dots: ".",
  period: ".",
  periods: ".",
  nothing: "",
  empty: "",
  "empty string": "",
  none: "",
};

function resolveToken(raw: string): string {
  const trimmed = raw
    .trim()
    .replace(/^["'“「‘]|["'”」’]$/g, "")
    .replace(/[。.，,；;]$/g, "")
    .trim();
  if (Object.prototype.hasOwnProperty.call(TOKEN_MAP, trimmed)) {
    return TOKEN_MAP[trimmed];
  }
  const lowerToken = trimmed.toLowerCase();
  if (Object.prototype.hasOwnProperty.call(TOKEN_MAP, lowerToken)) {
    return TOKEN_MAP[lowerToken];
  }
  return trimmed;
}

function stripPunctuation(raw: string): string {
  return raw
    .trim()
    .replace(/^[：:\s]+/g, "")
    .replace(/[。.，,；;：:\s]+$/g, "")
    .trim();
}

// Cuts a Chinese literal at a clause boundary ("并转小写", "然后...", ...).
function cleanChineseLiteral(raw: string): string {
  return stripPunctuation(
    raw
      .split(/(?:并|然后|同时|再|且|，|,|；|;|。)/)[0]
      .replace(/^["'“「‘]|["'”」’]$/g, "")
      .trim(),
  );
}

// Cuts an English literal at a clause boundary ("and then", "then", "and").
function cleanEnglishLiteral(raw: string): string {
  return stripPunctuation(
    raw
      .split(/\s+(?:and\s+then|then|and)\s+|[,;.]/i)[0]
      .replace(/^["']|["']$/g, "")
      .trim(),
  );
}

const GENERIC_PREFIX_TOKENS = [
  "数字",
  "编号",
  "序号",
  "前导",
  "前缀",
  "字符",
  "内容",
  "部分",
  "number",
  "numbers",
  "numbering",
  "numeric",
  "digit",
  "digits",
  "index",
  "serial",
  "prefix",
  "character",
  "characters",
  "chars",
  "char",
  "leading",
  "it",
  "them",
  "the",
];

const GENERIC_SUFFIX_TOKENS = [
  "数字",
  "编号",
  "序号",
  "版本",
  "版本号",
  "后缀",
  "字符",
  "内容",
  "部分",
  "number",
  "numbers",
  "version",
  "versions",
  "suffix",
  "digit",
  "digits",
  "index",
  "serial",
  "character",
  "characters",
  "chars",
  "char",
  "trailing",
  "ending",
  "it",
  "them",
  "the",
];

function isGenericToken(raw: string, table: string[]): boolean {
  const token = raw.trim().toLowerCase();
  if (!token) {
    return true;
  }
  return table.some((word) => token === word || token.startsWith(word) || token.includes(word));
}

const CHINESE_NUMERALS: Record<string, number> = {
  一: 1,
  二: 2,
  两: 2,
  三: 3,
  四: 4,
  五: 5,
  六: 6,
  七: 7,
  八: 8,
  九: 9,
  十: 10,
};

function parseCount(raw: string): number | null {
  if (/^\d+$/.test(raw)) {
    return Number(raw);
  }
  return CHINESE_NUMERALS[raw] ?? null;
}

function parseQuotedPairs(text: string): Array<[string, string]> {
  const pairs: Array<[string, string]> = [];
  const pattern =
    /["'“「‘]([^"'”」’]*)["'”」’]\s*(?:全部|都)?\s*(?:替换|换|改)(?:成|为)\s*["'“「‘]([^"'”」’]*)["'”」’]/g;
  let match: RegExpExecArray | null;
  while ((match = pattern.exec(text)) !== null) {
    pairs.push([match[1], match[2]]);
  }
  return pairs;
}

function firstQuoted(text: string): string | null {
  const match = text.match(/["'“「‘]([^"'”」’]+)["'”」’]/);
  return match ? match[1] : null;
}

function validateTemplateCandidate(text: string): boolean {
  const variables = new Set([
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
  let index = 0;
  let sawVariable = false;
  while (index < text.length) {
    const character = text[index];
    if (character === "{") {
      const close = text.indexOf("}", index + 1);
      if (close < 0) {
        return false;
      }
      const expression = text.slice(index + 1, close);
      const colon = expression.indexOf(":");
      const name = colon < 0 ? expression : expression.slice(0, colon);
      if (!variables.has(name)) {
        return false;
      }
      sawVariable = true;
      index = close + 1;
    } else if (character === "}") {
      return false;
    } else {
      index += 1;
    }
  }
  return sawVariable;
}

function resolveDelimiter(text: string): string | null {
  const quoted = text.match(
    /(?:按|以|用|分隔符(?:为|是)?|separated\s+by|split\s+(?:by|on|at)|around|by)\s*["'“「‘]([^"'”」’]{1,3})["'”」’]/i,
  );
  if (quoted) {
    return resolveToken(quoted[1]);
  }
  const quotedBefore = text.match(/["'“「‘]([^"'”」’]{1,3})["'”」’]\s*(?:分隔|分割|拆分)/);
  if (quotedBefore) {
    return resolveToken(quotedBefore[1]);
  }
  if (/下划线/.test(text) || /underscore/i.test(text)) {
    return "_";
  }
  if (/(?:连字符|短横线|横杠|减号)/.test(text) || /(?:hyphen|dash)/i.test(text)) {
    return "-";
  }
  if (/空格分隔|以空格/.test(text) || /space/i.test(text)) {
    return " ";
  }
  return null;
}

export function parseInstruction(
  input: string,
  locale: AssistantLocale = "zh",
): AssistantResult {
  const raw = (input ?? "").replace(/\u0000/g, "").trim();
  const truncated = raw.length > ASSISTANT_MAX_INSTRUCTION;
  const instruction = raw.slice(0, ASSISTANT_MAX_INSTRUCTION);
  const text = instruction.replace(/\s+/g, " ");
  const lower = text.toLowerCase();
  const notes: string[] = [];
  const suggestions = ASSISTANT_EXAMPLES.map((example) => pick(locale, example.zh, example.en));
  if (truncated) {
    notes.push(pick(locale, "指令过长，仅使用前 500 个字符。", "Instruction was too long; only the first 500 characters were used."));
  }
  if (!text) {
    return {
      ok: false,
      instruction: "",
      rules: [],
      explanations: [],
      matched: [],
      notes,
      error: pick(locale, "请输入改名指令。", "Enter a rename instruction."),
      suggestions,
      source: "local",
    };
  }

  interface Pending {
    order: number;
    rule: ApiRule;
    zh: string;
    en: string;
    key: string;
  }
  const pending: Pending[] = [];
  const add = (order: number, key: string, rule: ApiRule, zh: string, en: string) => {
    pending.push({ order, key, rule, zh, en });
  };

  const regexIntent = /正则|regex|regular\s+expression/i.test(text);
  let stripPrefixMatched = false;
  let stripSuffixMatched = false;
  let trimMatched = false;
  let deletePositionMatched = false;

  // -------------------------------------------------------------------------
  // 1. delete_position: "删除开头的 3 个字符" / "remove the first 3 characters"
  // -------------------------------------------------------------------------
  {
    let handled = false;
    let match = text.match(
      /(?:删除|删掉|去掉|去除|移除|清除)\s*(?:文件名|名称)?(?:中?的)?\s*(?:开头|前面|最前|前)\s*(?:的)?\s*(\d+|[一二两三四五六七八九十]+)\s*个?字符/,
    );
    if (match) {
      const count = parseCount(match[1]);
      if (count && count >= 1 && count <= 9999) {
        add(
          14,
          "delete_position",
          { type: "delete_position", start: 1, step: count, position: "prefix" },
          `删除开头的 ${count} 个字符`,
          `Delete the first ${count} characters`,
        );
        handled = true;
      }
    }
    if (!handled) {
      match = text.match(
        /(?:删除|删掉|去掉|去除|移除|清除)\s*(?:文件名|名称)?(?:中?的)?\s*(?:末尾|结尾|最后|后面)\s*(?:的)?\s*(\d+|[一二两三四五六七八九十]+)\s*个?字符/,
      );
      if (match) {
        const count = parseCount(match[1]);
        if (count && count >= 1 && count <= 9999) {
          add(
            14,
            "delete_position",
            { type: "delete_position", start: 1, step: count, position: "suffix" },
            `删除末尾的 ${count} 个字符`,
            `Delete the last ${count} characters`,
          );
          handled = true;
        }
      }
    }
    if (!handled) {
      const en = lower.match(/(?:delete|remove|drop|strip)\s+(?:the\s+)?(?:first|leading)\s+(\d+)\s+char(?:acter)?s?/);
      if (en) {
        const count = Number(en[1]);
        if (count >= 1 && count <= 9999) {
          add(
            14,
            "delete_position",
            { type: "delete_position", start: 1, step: count, position: "prefix" },
            `删除开头的 ${count} 个字符`,
            `Delete the first ${count} characters`,
          );
          handled = true;
        }
      }
    }
    if (!handled) {
      const en = lower.match(/(?:delete|remove|drop|strip)\s+(?:the\s+)?(?:last|trailing)\s+(\d+)\s+char(?:acter)?s?/);
      if (en) {
        const count = Number(en[1]);
        if (count >= 1 && count <= 9999) {
          add(
            14,
            "delete_position",
            { type: "delete_position", start: 1, step: count, position: "suffix" },
            `删除末尾的 ${count} 个字符`,
            `Delete the last ${count} characters`,
          );
          handled = true;
        }
      }
    }
    deletePositionMatched = handled;
  }

  // -------------------------------------------------------------------------
  // 2. trim: "去掉首尾空格" / "trim spaces"
  // -------------------------------------------------------------------------
  {
    let mode: "both" | "start" | "end" | null = null;
    if (/(?:去掉|去除|删除|清理|清除|删掉)\s*(?:文件名|名称)?(?:中?的)?\s*(?:首尾|两端|前后|开头和结尾|开头和末尾|首尾两端)\s*(?:的)?\s*(?:空格|空白)/.test(text)) {
      mode = "both";
    } else if (/(?:去掉|去除|删除|清理|清除|删掉)\s*(?:文件名|名称)?(?:中?的)?\s*(?:开头|前面|最前)\s*(?:的)?\s*(?:空格|空白)/.test(text)) {
      mode = "start";
    } else if (/(?:去掉|去除|删除|清理|清除|删掉)\s*(?:文件名|名称)?(?:中?的)?\s*(?:结尾|末尾|最后|后面)\s*(?:的)?\s*(?:空格|空白)/.test(text)) {
      mode = "end";
    } else if (/(?:trim|strip)\s+(?:the\s+)?(?:leading|start|left)\s+(?:spaces?|whitespace)/.test(lower)) {
      mode = "start";
    } else if (/(?:trim|strip)\s+(?:the\s+)?(?:trailing|end|right)\s+(?:spaces?|whitespace)/.test(lower)) {
      mode = "end";
    } else if (/(?:trim|strip)\s+(?:the\s+)?(?:both\s+)?(?:spaces?|whitespace)/.test(lower) || /(?:remove|delete)\s+(?:the\s+)?(?:leading\s+and\s+trailing|extra|surrounding)\s+(?:spaces?|whitespace)/.test(lower)) {
      mode = "both";
    }
    if (mode) {
      const zhMode = mode === "both" ? "首尾" : mode === "start" ? "开头" : "末尾";
      const enMode = mode === "both" ? "leading and trailing" : mode;
      add(
        12,
        "trim",
        { type: "trim", mode },
        `去掉${zhMode}空格`,
        `Trim ${enMode} spaces`,
      );
      trimMatched = true;
    }
  }

  // -------------------------------------------------------------------------
  // 3. strip_prefix / strip_suffix
  // -------------------------------------------------------------------------
  if (!regexIntent && !trimMatched && !deletePositionMatched) {
    let literal: string | null = null;
    const quotedCn = text.match(
      /(?:去掉|去除|删除|删掉|移除|清除|剥离)\s*(?:文件名|名称)?(?:中?的)?\s*(?:开头|前面|最前|前缀|前)\s*(?:的|中的)?\s*["'“「‘]([^"'”」’]+)["'”」’]/,
    );
    if (quotedCn) {
      literal = quotedCn[1];
    }
    const quotedEn = text.match(
      /(?:remove|strip|delete|drop|trim)\s+(?:the\s+)?(?:leading|prefix|starting|beginning)\s+["']([^"']+)["']/i,
    );
    if (!literal && quotedEn) {
      literal = quotedEn[1];
    }
    const fromStart = text.match(
      /(?:remove|strip|delete|drop)\s+["']([^"']+)["']\s+from\s+(?:the\s+)?(?:beginning|start|front)/i,
    );
    if (!literal && fromStart) {
      literal = fromStart[1];
    }
    let matched = literal !== null;
    if (!matched) {
      const cn = text.match(
        /(?:去掉|去除|删除|删掉|移除|清除|剥离)\s*(?:文件名|名称)?(?:中?的)?\s*(?:开头|前面|最前|前缀|前)\s*(?:的|中的)?\s*([^\s，,。;；]+)/,
      );
      if (cn) {
        const token = cleanChineseLiteral(cn[1]);
        if (token && !isGenericToken(token, GENERIC_PREFIX_TOKENS) && !/^[个位]/.test(token)) {
          literal = token;
        }
        matched = true;
      }
    }
    if (!matched) {
      const en = text.match(
        /(?:remove|strip|delete|drop|trim)\s+(?:the\s+)?(?:leading|prefix|starting|beginning)(?:\s+([^\s,;]+))?/i,
      );
      if (en) {
        matched = true;
        if (en[1]) {
          const token = cleanEnglishLiteral(en[1]);
          if (token && !isGenericToken(token, GENERIC_PREFIX_TOKENS)) {
            literal = token;
          }
        }
      }
    }
    if (!matched && /(?:前导|前缀).*(?:去掉|去除|删除|移除|清除|剥离)|(?:去掉|去除|删除|移除|清除|剥离).*(?:前导)/.test(text)) {
      matched = true;
    }
    if (matched) {
      const pattern = literal !== null ? `^${escapeRegex(literal)}` : "^[0-9]+[-_ ]+";
      add(
        10,
        "strip_prefix",
        { type: "strip_prefix", pattern },
        literal !== null ? `去掉开头的“${literal}”` : "去掉开头的数字编号（默认匹配开头数字和分隔符）",
        literal !== null
          ? `Remove the leading "${literal}"`
          : "Remove the leading number prefix (digits plus separator)",
      );
      stripPrefixMatched = true;
    }
  }

  if (!regexIntent && !trimMatched && !deletePositionMatched) {
    let literal: string | null = null;
    const quotedCn = text.match(
      /(?:去掉|去除|删除|删掉|移除|清除|剥离)\s*(?:文件名|名称)?(?:中?的)?\s*(?:结尾|末尾|最后|后面|后缀)\s*(?:的|中的)?\s*["'“「‘]([^"'”」’]+)["'”」’]/,
    );
    if (quotedCn) {
      literal = quotedCn[1];
    }
    const quotedEn = text.match(
      /(?:remove|strip|delete|drop|trim)\s+(?:the\s+)?(?:trailing|suffix|ending|end)\s+["']([^"']+)["']/i,
    );
    if (!literal && quotedEn) {
      literal = quotedEn[1];
    }
    const fromEnd = text.match(
      /(?:remove|strip|delete|drop)\s+["']([^"']+)["']\s+from\s+(?:the\s+)?(?:end|tail|back)/i,
    );
    if (!literal && fromEnd) {
      literal = fromEnd[1];
    }
    let matched = literal !== null;
    if (!matched) {
      const cn = text.match(
        /(?:去掉|去除|删除|删掉|移除|清除|剥离)\s*(?:文件名|名称)?(?:中?的)?\s*(?:结尾|末尾|最后|后面|后缀)\s*(?:的|中的)?\s*([^\s，,。;；]+)/,
      );
      if (cn) {
        const token = cleanChineseLiteral(cn[1]);
        if (token && !isGenericToken(token, GENERIC_SUFFIX_TOKENS) && !/^[个位]/.test(token)) {
          literal = token;
        }
        matched = true;
      }
    }
    if (!matched) {
      const en = text.match(
        /(?:remove|strip|delete|drop|trim)\s+(?:the\s+)?(?:trailing|suffix|ending|end)(?:\s+([^\s,;]+))?/i,
      );
      if (en) {
        matched = true;
        if (en[1]) {
          const token = cleanEnglishLiteral(en[1]);
          if (token && !isGenericToken(token, GENERIC_SUFFIX_TOKENS)) {
            literal = token;
          }
        }
      }
    }
    if (matched) {
      const pattern = literal !== null ? `${escapeRegex(literal)}$` : "[-_ ][0-9]+$";
      add(
        11,
        "strip_suffix",
        { type: "strip_suffix", pattern },
        literal !== null ? `去掉结尾的“${literal}”` : "去掉结尾的编号/版本（默认匹配分隔符加数字）",
        literal !== null
          ? `Remove the trailing "${literal}"`
          : "Remove the trailing number/version suffix (separator plus digits)",
      );
      stripSuffixMatched = true;
    }
  }

  // -------------------------------------------------------------------------
  // 4. parent_name
  // -------------------------------------------------------------------------
  {
    const cn = /(?:按|用|以|按照|根据|使用)\s*(?:所在|当前|上级|父)?\s*(?:文件夹|目录)(?:的)?(?:名|名称)?\s*(?:重命名|命名|替换|作为文件名|来命名)?/.test(text) &&
      /(?:文件夹|目录)(?:的)?(?:名|名称)|父目录名/.test(text);
    const en = /(?:rename|name)\s+(?:files?\s+)?(?:by|with|after|using|to)\s+(?:the\s+)?(?:parent\s+)?(?:folder|directory)(?:'s)?\s+name/.test(lower) ||
      /(?:use|using)\s+(?:the\s+)?(?:parent\s+)?(?:folder|directory)\s+name/.test(lower) ||
      /parent\s+(?:folder|directory)\s+name/.test(lower);
    if (cn || en) {
      add(
        13,
        "parent_name",
        { type: "parent_name" },
        "用所在文件夹的名称替换文件名（保留扩展名）",
        "Use the parent folder name as the file name (extension preserved)",
      );
    }
  }

  // -------------------------------------------------------------------------
  // 5. split_template: swap/reorder the two parts around a delimiter
  // -------------------------------------------------------------------------
  {
    const swapIntent = /交换|对调|调换|颠倒|反转|互换|swap|reverse|reorder|flip/.test(lower);
    const partsHint = /两部分|前后|两段|two\s+parts?|parts?|segments?/.test(lower);
    const delimiter = resolveDelimiter(text);
    if (swapIntent && (delimiter !== null || partsHint)) {
      const effective = delimiter ?? "-";
      const template = `{1}${effective}{0}`;
      add(
        17,
        "split_template",
        { type: "split_template", delimiter: effective, text: template, trim_fields: false },
        `按“${effective}”拆成两部分并交换前后顺序（模板 ${template}）`,
        `Split on "${effective}" and swap the two parts (template ${template})`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 6. extension
  // -------------------------------------------------------------------------
  {
    let target: string | null = null;
    const cn = text.match(
      /(?:文件)?(?:扩展名|后缀名)\s*(?:全部|统一)?\s*(?:改成|改为|换成|换为|设为|设置成|设置为|替换为|变成|成|为|是)?\s*["'“「‘]?\.?([A-Za-z0-9]{1,16})["'”」’]?/,
    );
    if (cn) {
      target = cn[1];
    }
    if (!target) {
      const en = text.match(
        /(?:change|set|convert|replace|switch)\s+(?:the\s+)?(?:file\s+)?extension\s+(?:to|as|into|with)\s+["']?\.?([A-Za-z0-9]{1,16})["']?/i,
      );
      if (en) {
        target = en[1];
      }
    }
    if (!target) {
      const cnSwap = text.match(
        /(?:把|将)?\s*["'“「‘]?\.([A-Za-z0-9]{1,8})["'”」’]?\s*(?:改成|改为|换成|替换为|变为)\s*["'“「‘]?\.([A-Za-z0-9]{1,8})["'”」’]?/,
      );
      if (cnSwap) {
        target = cnSwap[2];
      }
    }
    if (!target) {
      const enSwap = text.match(
        /(?:change|convert|replace|switch)\s+["']?\.([A-Za-z0-9]{1,8})["']?\s+(?:extension\s+)?(?:to|with|into)\s+["']?\.?([A-Za-z0-9]{1,16})["']?/i,
      );
      if (enSwap) {
        target = enSwap[2];
      }
    }
    if (target) {
      add(
        50,
        "extension",
        { type: "extension", mode: "set", text: target },
        `把扩展名统一改为 .${target}`,
        `Set the extension to .${target}`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 7. regex_replace (explicit regex instructions only)
  // -------------------------------------------------------------------------
  let regexMatched = false;
  if (regexIntent) {
    let pattern: string | null = null;
    let replacement: string | null = null;
    const quotedPairs = parseQuotedPairs(text);
    if (quotedPairs.length > 0) {
      pattern = quotedPairs[0][0];
      replacement = quotedPairs[0][1];
    }
    if (pattern === null) {
      const enPair = text.match(
        /(?:regex(?:p)?|regular\s+expression)\s+["']([^"']+)["']\s+(?:replace\s+)?(?:with|by|to)\s+["']([^"']*)["']/i,
      );
      if (enPair) {
        pattern = enPair[1];
        replacement = enPair[2];
      }
    }
    if (pattern === null) {
      const enReplace = text.match(
        /replace\s+(?:using\s+)?regex\s+["']([^"']+)["']\s+(?:with|by)\s+["']([^"']*)["']/i,
      );
      if (enReplace) {
        pattern = enReplace[1];
        replacement = enReplace[2];
      }
    }
    if (pattern === null) {
      const removeCn = text.match(
        /(?:用|按|通过)?\s*正则(?:表达式)?\s*(?:删除|去掉|移除|去除)\s*["'“「‘]([^"'”」’]+)["'”」’]/,
      );
      if (removeCn) {
        pattern = removeCn[1];
        replacement = "";
      }
    }
    if (pattern === null) {
      const single = firstQuoted(text);
      if (single) {
        pattern = single;
        replacement = "";
      }
    }
    if (pattern !== null) {
      let valid = true;
      try {
        new RegExp(pattern);
      } catch {
        valid = false;
      }
      if (valid) {
        regexMatched = true;
        add(
          16,
          "regex_replace",
          { type: "regex_replace", pattern, replacement: replacement ?? "" },
          `用正则“${pattern}”替换为“${replacement ?? ""}”`,
          `Regex replace "${pattern}" with "${replacement ?? ""}"`,
        );
      } else {
        notes.push(pick(locale, `正则表达式“${pattern}”语法无效，已跳过。`, `Regex "${pattern}" is invalid and was skipped.`));
      }
    }
  }

  // -------------------------------------------------------------------------
  // 8. template (only when explicit template variables or a quoted full name)
  // -------------------------------------------------------------------------
  {
    const templateQuoted = text.match(
      /(?:模板|template|重命名为|改名为|重命名成|rename\s+(?:to|as))\s*["'“「‘]([^"'”」’]+)["'”」’]/i,
    );
    let candidate: string | null = null;
    if (templateQuoted) {
      candidate = templateQuoted[1];
    }
    if (!candidate) {
      const brace = text.match(/\{[^{}]*\}/);
      if (brace) {
        const quoted = firstQuoted(text);
        if (quoted && quoted.includes("{")) {
          candidate = quoted;
        } else {
          const tail = text.match(
            /(?:重命名为|改名为|重命名成|改成|改为|模板(?:为|是)?|template(?:[:：]|\s+(?:to|as|is))?)\s*([^\s，,。;；]+)/i,
          );
          if (tail) {
            candidate = cleanChineseLiteral(tail[1]);
            if (!candidate.includes("{")) {
              candidate = null;
            }
          }
          if (!candidate) {
            const trailing = text.match(/(?:rename\s+(?:to|as)\s+)(.+)$/i);
            if (trailing) {
              const literal = cleanEnglishLiteral(trailing[1]);
              if (literal.includes("{")) {
                candidate = literal;
              }
            }
          }
        }
      }
    }
    if (!candidate) {
      const named = text.match(
        /(?:文件名|名称)\s*(?:重命名为|改名为|重命名成|改成|改为)\s*["'“「‘]([^"'”」’]+)["'”」’]/,
      );
      if (named) {
        candidate = named[1];
      }
    }
    if (candidate) {
      const hasVariables = candidate.includes("{");
      let templateText: string | null = null;
      if (hasVariables) {
        if (validateTemplateCandidate(candidate)) {
          templateText = candidate;
        } else {
          notes.push(pick(locale, `模板“${candidate}”包含不支持的变量，已跳过。`, `Template "${candidate}" uses unsupported variables and was skipped.`));
        }
      } else if (candidate.includes(".")) {
        templateText = candidate;
      } else {
        templateText = `${candidate}{ext}`;
      }
      if (templateText) {
        add(
          18,
          "template",
          { type: "template", text: templateText },
          `用模板“${templateText}”生成完整文件名`,
          `Build the complete name with template "${templateText}"`,
        );
      }
    }
  }

  // -------------------------------------------------------------------------
  // 9. chinese_convert
  // -------------------------------------------------------------------------
  if (/简体(?:转|改|变|换)?(?:成|为)?繁体|简转繁|转(?:成|为)?繁体|traditional\s+chinese|simplified\s+to\s+traditional/.test(lower)) {
    add(
      19,
      "chinese_convert",
      { type: "chinese_convert", mode: "traditional" },
      "简体中文转为繁体中文",
      "Convert simplified Chinese to traditional",
    );
  } else if (/繁体(?:转|改|变|换)?(?:成|为)?简体|繁转简|转(?:成|为)?简体|简繁体(?:转换|互转)|simplified\s+chinese|traditional\s+to\s+simplified/.test(lower)) {
    add(
      19,
      "chinese_convert",
      { type: "chinese_convert", mode: "simplified" },
      "繁体中文转为简体中文",
      "Convert traditional Chinese to simplified",
    );
  }

  // -------------------------------------------------------------------------
  // 10. pinyin
  // -------------------------------------------------------------------------
  let pinyinMatched = false;
  {
    if (/拼音|pinyin/.test(lower)) {
      const initials = /首字母|initials?|acronym|first\s+letters?/.test(lower);
      add(
        20,
        "pinyin",
        { type: "pinyin", mode: initials ? "initials" : "full" },
        initials ? "把中文转成拼音首字母" : "把中文转成拼音全拼",
        initials ? "Convert Chinese to pinyin initials" : "Convert Chinese to full pinyin",
      );
      pinyinMatched = true;
    }
  }

  // -------------------------------------------------------------------------
  // 11. date
  // -------------------------------------------------------------------------
  {
    const dateIntent =
      /(?:加|添加|加上|增加|插入|补上?|带)\s*(?:文件)?(?:修改)?日期/.test(text) ||
      /(?:文件)?(?:修改)?日期\s*(?:前缀|后缀)/.test(text) ||
      /日期\s*(?:放在|放到|置于|加在|作为)\s*(?:开头|前面|末尾|后面)/.test(text) ||
      /按(?:文件)?(?:修改)?日期\s*(?:重命名|命名|加|前缀|后缀)/.test(text) ||
      /(?:add|prepend|append|put)\s+(?:a\s+|the\s+)?(?:modified\s+|file\s+)?date/.test(lower) ||
      /date\s+(?:prefix|suffix)/.test(lower) ||
      /(?:prepend|append)\s+(?:the\s+)?(?:modified\s+|file\s+)?date/.test(lower);
    if (dateIntent) {
      const position = /(?:末尾|后面|后缀|suffix|at\s+the\s+end|at\s+the\s+back|append)/.test(lower) ? "suffix" : "prefix";
      const formatMatch = text.match(/yyyy(?:[-/]?MM(?:[-/]?dd)?)?(?:[-/ ]?HH(?::?mm(?::?ss)?)?)?/);
      const format = formatMatch ? formatMatch[0] : "yyyyMMdd";
      const separator = /下划线/.test(text) || /underscore/i.test(text) ? "_" : "-";
      add(
        32,
        "date",
        { type: "date", format, position, separator },
        `${position === "suffix" ? "在末尾" : "在开头"}加上文件修改日期（格式 ${format}，分隔符“${separator}”）`,
        `Add the modified date at the ${position === "suffix" ? "end" : "start"} (format ${format}, separator "${separator}")`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 12. numbering
  // -------------------------------------------------------------------------
  {
    const mentionsNumber = /(?:序号|编号|流水号|序列号)/.test(text) || /(?:number|numbers|numbering|sequence|serial|index)/.test(lower);
    const stripPhrase = /(?:去掉|去除|删除|删掉|移除|清除|剥离)[^，。;；]{0,14}(?:序号|编号)/.test(text);
    const addPhrase =
      /(?:自动|批量|依次|顺序)\s*(?:编号|序号)/.test(text) ||
      /(?:加|添加|加上|增加|生成|补上?|带上?|用|按|以|采用)[^，。;；]{0,8}(?:序号|编号|流水号|序列号)/.test(text) ||
      /(?:序号|编号|流水号|序列号)\s*(?:放在|放到|置于|加在|作为|前缀|后缀|开头|末尾)/.test(text) ||
      /(?:按|用|以)\s*(?:序号|编号|数字序号)\s*(?:重命名|命名|排序|排列)/.test(text) ||
      /(?:序号|编号)[^，。;；]{0,6}(?:重命名|命名)/.test(text) ||
      /(?:add|append|prepend|apply|generate|use|with|auto|batch|sequential)\s+(?:a\s+|an\s+|the\s+)?(?:running\s+|sequential\s+|auto\s+)?(?:number|index|sequence|serial(?:\s+number)?)/.test(lower) ||
      /number(?:ing)?\s+(?:the\s+)?(?:files?|names?|items?)/.test(lower) ||
      /(?:numbered|sequential)\s+(?:files?|names?)/.test(lower);
    const shouldNumber = mentionsNumber && addPhrase && !(stripPhrase && !/(?:加|添加|加上|自动|批量|按|用|以)\s*(?:上)?\s*(?:序号|编号)/.test(text) && !/number(?:ing)?\s+(?:the\s+)?(?:files?|names?|items?)/.test(lower));
    if (shouldNumber) {
      let mode = "number";
      if (/uuid/i.test(lower)) {
        mode = "uuid";
      } else if (/随机|random/.test(lower)) {
        mode = "random";
      } else if (/时间戳|时间|timestamp/.test(lower)) {
        mode = "time";
      } else if (/字母|alpha|letter/.test(lower)) {
        mode = "alpha";
      }
      const startMatch =
        text.match(/从\s*(\d+)\s*开始/) ||
        text.match(/起始(?:编号|值)?\s*(?:为|是|从)?\s*(\d+)/) ||
        lower.match(/start(?:ing)?\s+(?:at|from)\s+(\d+)/) ||
        lower.match(/begin(?:ning)?\s+(?:at|with)\s+(\d+)/);
      const start = startMatch ? Number(startMatch[1]) : 1;
      const stepMatch = text.match(/步长\s*(\d+)/) || lower.match(/step\s*(?:of\s*)?(\d+)/);
      const step = stepMatch ? Math.max(1, Number(stepMatch[1])) : 1;
      const noPadding = /不补零|不要补零|不填充|no\s+padding|without\s+padding|not\s+padded/.test(lower);
      const paddingMatch =
        text.match(/补零(?:到|至)?\s*(\d+)\s*位/) ||
        text.match(/(\d+)\s*位(?:数字|编号|序号|补零)/) ||
        text.match(/补零\s*(\d+)/) ||
        text.match(/([一二两三四五六七八九十])\s*位(?:数字|编号|序号|补零)/) ||
        lower.match(/zero[- ]?pad(?:ded)?\s+(?:to\s+)?(\d+)/) ||
        lower.match(/pad(?:ded)?\s+to\s+(\d+)\s*(?:digits?|places?)?/) ||
        lower.match(/(\d+)\s*digits?/);
      let padding = 3;
      if (noPadding) {
        padding = 0;
      } else if (paddingMatch) {
        const parsed = parseCount(paddingMatch[1]);
        if (parsed && parsed >= 0 && parsed <= 12) {
          padding = parsed;
        }
      } else if (mode === "random") {
        padding = 6;
      }
      const only = /仅(?:用|使用)?\s*(?:序号|编号)|只(?:用|使用)?\s*(?:序号|编号)|only\s+(?:the\s+)?(?:number|index|sequence)/.test(lower);
      let position: "prefix" | "suffix" | "only" = "prefix";
      if (only) {
        position = "only";
      } else if (/(?:末尾|后面|后缀|suffix|at\s+the\s+end|append)/.test(lower)) {
        position = "suffix";
      }
      const separatorMatch =
        text.match(/分隔符(?:为|是)?\s*["'“「‘]([^"'”」’])["'”」’]/) ||
        lower.match(/separator\s+["']([^"']+)["']/);
      let separator = "-";
      if (separatorMatch) {
        separator = separatorMatch[1];
      } else if (/下划线/.test(text) || /underscore/i.test(text)) {
        separator = "_";
      } else if (/(?:点|句点)/.test(text) || /dot/i.test(text)) {
        separator = ".";
      }
      const formatMatch = text.match(/yyyy(?:[-/]?MM(?:[-/]?dd)?)?(?:[-/ ]?HH(?::?mm(?::?ss)?)?)?/);
      const format = formatMatch ? formatMatch[0] : "yyyyMMddHHmmss";
      add(
        33,
        "numbering",
        {
          type: "numbering",
          mode,
          position,
          start: Math.max(0, start),
          step,
          padding,
          separator,
          format,
        },
        `添加${mode === "number" ? "数字" : mode === "alpha" ? "字母" : mode === "random" ? "随机" : mode === "uuid" ? " UUID " : "时间"}编号（从 ${start} 开始，步长 ${step}，补零 ${padding} 位，分隔符“${separator}”，位置：${position === "only" ? "仅编号" : position === "suffix" ? "末尾" : "开头"}）`,
        `Add a ${mode} number (start ${start}, step ${step}, padding ${padding}, separator "${separator}", position: ${position})`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 13. find_replace (literal replacement / deletion)
  // -------------------------------------------------------------------------
  if (!regexMatched) {
    let from: string | null = null;
    let to: string | null = null;
    const quotedPairs = parseQuotedPairs(text);
    if (quotedPairs.length > 0) {
      from = quotedPairs[0][0];
      to = quotedPairs[0][1];
    }
    if (from === null) {
      const cn = text.match(
        /(?:把|将)?\s*(?:文件名中?的?|名称中?的?)?\s*([^\s，,。;；]+?)\s*(?:全部|都)?\s*(?:替换|换)(?:成|为)\s*([^\s，,。;；]+)/,
      );
      if (cn) {
        from = resolveToken(cleanChineseLiteral(cn[1]));
        to = resolveToken(cleanChineseLiteral(cn[2]));
      }
    }
    if (from === null) {
      const en = text.match(/replace\s+(?:all\s+)?(?:the\s+)?(.+?)\s+(?:with|by)\s+(.+)$/i);
      if (en) {
        from = resolveToken(cleanEnglishLiteral(en[1]));
        to = resolveToken(cleanEnglishLiteral(en[2]));
      }
    }
    if (from === null) {
      const removeCn = text.match(
        /(?:删除|删掉|去掉|去除|移除|清除)\s*(?:文件名中?的?|名称中?的?)?\s*(?:所有|全部)?\s*(?:空格|空白|["'“「‘]([^"'”」’]+)["'”」’]|([^\s，,。;；]+))/,
      );
      if (removeCn) {
        const token = removeCn[1] !== undefined ? removeCn[1] : removeCn[2];
        const cleaned = token ? cleanChineseLiteral(token) : "空格";
        if (!/^(?:开头|前面|最前|结尾|末尾|最后|首尾|两端|前后)/.test(cleaned)) {
          from = resolveToken(cleaned);
          to = "";
        }
      }
    }
    if (from === null) {
      const removeEn = text.match(
        /(?:remove|delete|strip|drop)\s+(?:all\s+)?(?:the\s+)?["']([^"']+)["']/i,
      );
      if (removeEn) {
        from = resolveToken(removeEn[1]);
        to = "";
      }
    }
    if (from === null) {
      const removeWords = lower.match(
        /(?:remove|delete|strip|drop)\s+(?:all\s+)?(?:the\s+)?(spaces?|whitespace|underscores?|hyphens?|dashes?|dots?|periods?)/,
      );
      if (removeWords) {
        from = resolveToken(removeWords[1]);
        to = "";
      }
    }
    if (from !== null && from !== "") {
      const finalFrom = from;
      const finalTo = to ?? "";
      add(
        15,
        "find_replace",
        { type: "find_replace", search: finalFrom, replace: finalTo, match: "all", case_sensitive: true },
        finalTo === ""
          ? `删除文件名中的“${finalFrom === " " ? "空格" : finalFrom}”`
          : `把文件名中的“${finalFrom === " " ? "空格" : finalFrom}”替换为“${finalTo === " " ? "空格" : finalTo}”`,
        finalTo === ""
          ? `Remove "${finalFrom === " " ? "spaces" : finalFrom}" from names`
          : `Replace "${finalFrom === " " ? "spaces" : finalFrom}" with "${finalTo === " " ? "spaces" : finalTo}"`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 14. add_prefix / add_suffix
  // -------------------------------------------------------------------------
  {
    const genericAddLiterals = new Set([
      "日期",
      "修改日期",
      "date",
      "序号",
      "编号",
      "序号编号",
      "编号序号",
      "number",
      "index",
      "counter",
      "序号前缀",
      "编号前缀",
    ]);
    let prefix: string | null = null;
    let suffix: string | null = null;

    const cnPrefixQuoted = text.match(
      /(?:在)?(?:文件名|名称)?(?:的)?(?:前面|开头|最前|前端)\s*(?:加上|添加|加|增加|插入|补上?|放上?)\s*["'“「‘]([^"'”」’]+)["'”」’]/,
    );
    if (cnPrefixQuoted) {
      prefix = cnPrefixQuoted[1];
    }
    if (prefix === null) {
      const cnPrefix = text.match(
        /(?:在)?(?:文件名|名称)?(?:的)?(?:前面|开头|最前|前端)\s*(?:加上|添加|加|增加|插入|补上?|放上?)\s*([^"'”」’，,。;；]+)/,
      );
      if (cnPrefix) {
        const literal = cleanChineseLiteral(cnPrefix[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_PREFIX_TOKENS)) {
          prefix = literal;
        }
      }
    }
    if (prefix === null) {
      const cnPrefixWord = text.match(
        /(?:加上|添加|加|增加)\s*(?:一个)?\s*前缀\s*[：:为是]?\s*["'“「‘]?([^"'”」’，,。;；]+)/,
      );
      if (cnPrefixWord) {
        const literal = cleanChineseLiteral(cnPrefixWord[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_PREFIX_TOKENS)) {
          prefix = literal;
        }
      }
    }
    if (prefix === null) {
      const cnBefore = text.match(
        /(?:加上|添加|加)\s*["'“「‘]?([^"'”」’，,。;；]+?)\s*(?:作为|做)?\s*前缀/,
      );
      if (cnBefore) {
        const literal = cleanChineseLiteral(cnBefore[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_PREFIX_TOKENS)) {
          prefix = literal;
        }
      }
    }
    if (prefix === null) {
      const enPrefix = text.match(
        /(?:add|prepend|put|insert)\s+(?:the\s+)?prefix\s+["']?([^"',;]+?)["']?(?:\s+(?:to|at|in)\b|$)/i,
      );
      if (enPrefix) {
        const literal = cleanEnglishLiteral(enPrefix[1]);
        if (literal && !genericAddLiterals.has(literal.toLowerCase()) && !isGenericToken(literal, GENERIC_PREFIX_TOKENS)) {
          prefix = literal;
        }
      }
    }
    if (prefix === null) {
      const enFront = text.match(
        /(?:add|prepend|put|insert)\s+["']?([^"',;]+?)["']?\s+(?:at\s+the\s+|to\s+the\s+)?(?:front|beginning|start)/i,
      );
      if (enFront) {
        const literal = cleanEnglishLiteral(enFront[1]);
        if (literal && !genericAddLiterals.has(literal.toLowerCase()) && !isGenericToken(literal, GENERIC_PREFIX_TOKENS)) {
          prefix = literal;
        }
      }
    }

    const cnSuffixQuoted = text.match(
      /(?:在)?(?:文件名|名称)?(?:的)?(?:后面|末尾|结尾|最后|尾部|扩展名前)\s*(?:加上|添加|加|增加|插入|补上?|放上?)\s*["'“「‘]([^"'”」’]+)["'”」’]/,
    );
    if (cnSuffixQuoted) {
      suffix = cnSuffixQuoted[1];
    }
    if (suffix === null) {
      const cnSuffix = text.match(
        /(?:在)?(?:文件名|名称)?(?:的)?(?:后面|末尾|结尾|最后|尾部|扩展名前)\s*(?:加上|添加|加|增加|插入|补上?|放上?)\s*([^"'”」’，,。;；]+)/,
      );
      if (cnSuffix) {
        const literal = cleanChineseLiteral(cnSuffix[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_SUFFIX_TOKENS)) {
          suffix = literal;
        }
      }
    }
    if (suffix === null) {
      const cnSuffixWord = text.match(
        /(?:加上|添加|加|增加)\s*(?:一个)?\s*后缀\s*[：:为是]?\s*["'“「‘]?([^"'”」’，,。;；]+)/,
      );
      if (cnSuffixWord) {
        const literal = cleanChineseLiteral(cnSuffixWord[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_SUFFIX_TOKENS)) {
          suffix = literal;
        }
      }
    }
    if (suffix === null) {
      const cnAfter = text.match(
        /(?:加上|添加|加)\s*["'“「‘]?([^"'”」’，,。;；]+?)\s*(?:作为|做)?\s*后缀/,
      );
      if (cnAfter) {
        const literal = cleanChineseLiteral(cnAfter[1]);
        if (literal && !genericAddLiterals.has(literal) && !isGenericToken(literal, GENERIC_SUFFIX_TOKENS)) {
          suffix = literal;
        }
      }
    }
    if (suffix === null) {
      const enSuffix = text.match(
        /(?:add|append|put|insert)\s+(?:the\s+)?suffix\s+["']?([^"',;]+?)["']?(?:\s+(?:to|at|in)\b|$)/i,
      );
      if (enSuffix) {
        const literal = cleanEnglishLiteral(enSuffix[1]);
        if (literal && !genericAddLiterals.has(literal.toLowerCase()) && !isGenericToken(literal, GENERIC_SUFFIX_TOKENS)) {
          suffix = literal;
        }
      }
    }
    if (suffix === null) {
      const enEnd = text.match(
        /(?:add|append|put|insert)\s+["']?([^"',;]+?)["']?\s+(?:at\s+the\s+|to\s+the\s+)?(?:end|back|tail)/i,
      );
      if (enEnd) {
        const literal = cleanEnglishLiteral(enEnd[1]);
        if (literal && !genericAddLiterals.has(literal.toLowerCase()) && !isGenericToken(literal, GENERIC_SUFFIX_TOKENS)) {
          suffix = literal;
        }
      }
    }

    if (prefix) {
      add(
        30,
        "add_prefix",
        { type: "add_prefix", text: prefix },
        `在文件名开头加上“${prefix}”`,
        `Add the prefix "${prefix}"`,
      );
    }
    if (suffix) {
      add(
        31,
        "add_suffix",
        { type: "add_suffix", text: suffix },
        `在扩展名前（文件名末尾）加上“${suffix}”`,
        `Add the suffix "${suffix}" (before the extension)`,
      );
    }
  }

  // -------------------------------------------------------------------------
  // 15. case
  // -------------------------------------------------------------------------
  {
    let mode: "lower" | "upper" | "title" | "capitalize" | null = null;
    if (/首字母大写|capitalize|sentence\s*case/.test(lower)) {
      mode = "capitalize";
    } else if (/标题式|title\s*case|word\s+capitali[sz]ation|capitalize\s+(?:each|every)\s+word/.test(lower)) {
      mode = "title";
    } else if (/大写|uppercase|upper\s*case|to\s+upper|capital\s+letters?|all\s+caps/.test(lower)) {
      mode = "upper";
    } else if (/小写|lowercase|lower\s*case|to\s+lower/.test(lower)) {
      mode = "lower";
    }
    // "拼音首字母" is a pinyin mode, not a case request; "首字母大写" still is.
    if (mode === "capitalize" && pinyinMatched && !/大写|capitalize|sentence\s*case/.test(lower)) {
      mode = null;
    }
    if (mode) {
      const zhMode = mode === "lower" ? "小写" : mode === "upper" ? "大写" : mode === "title" ? "标题式" : "首字母大写";
      add(
        40,
        "case",
        { type: "case", mode },
        `把文件名主体转为${zhMode}`,
        `Convert the name to ${mode}`,
      );
    }
  }

  pending.sort((left, right) => left.order - right.order);
  const rules = pending.map((entry) => entry.rule);
  const explanations = pending.map((entry) => pick(locale, entry.zh, entry.en));
  const matched = pending.map((entry) => entry.key);
  if (rules.length === 0) {
    return {
      ok: false,
      instruction,
      rules: [],
      explanations: [],
      matched: [],
      notes,
      error: pick(
        locale,
        "没有识别到可执行的改名动作。请用更明确的说法描述要保留、删除或替换的内容。",
        "No executable rename action was recognized. Describe more explicitly what to keep, remove or replace.",
      ),
      suggestions,
      source: "local",
    };
  }
  return {
    ok: true,
    instruction,
    rules,
    explanations,
    matched,
    notes,
    suggestions: [],
    source: "local",
  };
}

// Human-readable summary of a generated rule list, used by tests and tooltips.
export function explainRules(rules: ApiRule[], locale: AssistantLocale = "zh"): string[] {
  const lines: string[] = [];
  for (const rule of rules) {
    if (rule.type === "strip_prefix") {
      lines.push(pick(locale, `去掉开头匹配 ${rule.pattern ?? ""} 的内容`, `Remove the leading match ${rule.pattern ?? ""}`));
    } else if (rule.type === "strip_suffix") {
      lines.push(pick(locale, `去掉结尾匹配 ${rule.pattern ?? ""} 的内容`, `Remove the trailing match ${rule.pattern ?? ""}`));
    } else if (rule.type === "case") {
      lines.push(pick(locale, `大小写：${rule.mode ?? ""}`, `Case: ${rule.mode ?? ""}`));
    } else if (rule.type === "find_replace") {
      lines.push(pick(locale, `查找“${rule.search ?? ""}”替换为“${rule.replace ?? ""}”`, `Replace "${rule.search ?? ""}" with "${rule.replace ?? ""}"`));
    } else if (rule.type === "regex_replace") {
      lines.push(pick(locale, `正则 ${rule.pattern ?? ""} → ${rule.replacement ?? ""}`, `Regex ${rule.pattern ?? ""} → ${rule.replacement ?? ""}`));
    } else if (rule.type === "add_prefix") {
      lines.push(pick(locale, `加前缀“${rule.text ?? ""}”`, `Add prefix "${rule.text ?? ""}"`));
    } else if (rule.type === "add_suffix") {
      lines.push(pick(locale, `加后缀“${rule.text ?? ""}”`, `Add suffix "${rule.text ?? ""}"`));
    } else if (rule.type === "numbering") {
      lines.push(pick(locale, `编号：${rule.mode ?? "number"} 从 ${rule.start ?? 1} 开始，补零 ${rule.padding ?? 0} 位`, `Numbering: ${rule.mode ?? "number"} from ${rule.start ?? 1}, padding ${rule.padding ?? 0}`));
    } else if (rule.type === "date") {
      lines.push(pick(locale, `日期 ${rule.format ?? "yyyyMMdd"}（${rule.position ?? "prefix"}）`, `Date ${rule.format ?? "yyyyMMdd"} (${rule.position ?? "prefix"})`));
    } else if (rule.type === "template") {
      lines.push(pick(locale, `模板 ${rule.text ?? ""}`, `Template ${rule.text ?? ""}`));
    } else if (rule.type === "split_template") {
      lines.push(pick(locale, `按“${rule.delimiter ?? ""}”拆分重组为 ${rule.text ?? ""}`, `Split on "${rule.delimiter ?? ""}" and reorder to ${rule.text ?? ""}`));
    } else if (rule.type === "delete_position") {
      lines.push(pick(locale, `删除${rule.position === "suffix" ? "末尾" : "开头"} ${rule.step ?? 1} 个字符`, `Delete ${rule.step ?? 1} characters at the ${rule.position === "suffix" ? "end" : "start"}`));
    } else if (rule.type === "trim") {
      lines.push(pick(locale, `去掉${rule.mode ?? "both"}空格`, `Trim spaces (${rule.mode ?? "both"})`));
    } else if (rule.type === "parent_name") {
      lines.push(pick(locale, "按父文件夹名重命名", "Rename by parent folder name"));
    } else if (rule.type === "extension") {
      lines.push(pick(locale, `扩展名改为 .${rule.text ?? ""}`, `Set extension to .${rule.text ?? ""}`));
    } else if (rule.type === "pinyin") {
      lines.push(pick(locale, `拼音：${rule.mode ?? "full"}`, `Pinyin: ${rule.mode ?? "full"}`));
    } else if (rule.type === "chinese_convert") {
      lines.push(pick(locale, `简繁转换：${rule.mode ?? "simplified"}`, `Chinese conversion: ${rule.mode ?? "simplified"}`));
    } else {
      lines.push(rule.type);
    }
  }
  return lines;
}
