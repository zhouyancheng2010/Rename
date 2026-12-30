#include "renamehub/sandbox.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "renamehub/rules.hpp"

namespace rh {
namespace {

// ---------------------------------------------------------------------------
// Hard ceilings and static budgets. SetScriptLimits clamps caller values to
// these ranges so a misconfigured policy can never disable the sandbox.
// ---------------------------------------------------------------------------

constexpr int kHardMaxTimeoutMs = 5000;
constexpr int kHardMaxSteps = 1000000;
constexpr std::size_t kHardMaxSource = 65536;
constexpr std::size_t kHardMaxInput = 65536;
constexpr std::size_t kHardMaxOutput = 4096;
constexpr std::size_t kHardMaxString = 65536;
constexpr std::size_t kHardMaxArray = 1024;
constexpr std::size_t kHardMaxDepth = 128;

// Static (parse/validation) budgets. They bound the AST before any execution
// so a hostile 4 KB source cannot create a deep or huge tree.
constexpr std::size_t kMaxNodes = 1024;
constexpr std::size_t kMaxVariables = 128;
constexpr std::size_t kMaxCallArgs = 8;

struct ParseError {
  std::string message;
};

struct RuntimeError {
  std::string code;
  std::string message;
};

std::string At(int line, int column) {
  return "line " + std::to_string(line) + ", column " +
         std::to_string(column) + ": ";
}

// ---------------------------------------------------------------------------
// UTF-8 helpers. String indices and .length are code-point based so Chinese
// file names are never cut in the middle of a character.
// ---------------------------------------------------------------------------

struct Utf8Char {
  std::uint32_t code = 0;
  std::size_t offset = 0;
  std::size_t length = 0;
};

void AppendUtf8(std::string& out, std::uint32_t code) {
  if (code <= 0x7F) {
    out.push_back(static_cast<char>(code));
  } else if (code <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (code >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xEF));
    out.push_back(static_cast<char>(0xBF));
    out.push_back(static_cast<char>(0xBD));
  }
}

std::vector<Utf8Char> DecodeUtf8(const std::string& text) {
  std::vector<Utf8Char> chars;
  chars.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    std::uint32_t code = lead;
    std::size_t length = 1;
    if ((lead & 0xE0) == 0xC0) {
      code = lead & 0x1F;
      length = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      code = lead & 0x0F;
      length = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      code = lead & 0x07;
      length = 4;
    }
    bool valid = index + length <= text.size();
    if (valid && length > 1) {
      for (std::size_t offset = 1; offset < length; ++offset) {
        const unsigned char continuation =
            static_cast<unsigned char>(text[index + offset]);
        if ((continuation & 0xC0) != 0x80) {
          valid = false;
          break;
        }
        code = (code << 6) | (continuation & 0x3F);
      }
    }
    if (!valid) {
      code = lead;
      length = 1;
    }
    Utf8Char entry;
    entry.code = code;
    entry.offset = index;
    entry.length = length;
    chars.push_back(entry);
    index += length;
  }
  return chars;
}

bool IsAsciiSpace(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' ||
         value == '\f' || value == '\v';
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

enum class TokenKind {
  End,
  Identifier,
  Number,
  String,
  TemplateNoSub,
  TemplateHead,
  TemplateMiddle,
  TemplateTail,
  Punctuator,
  Keyword,
};

struct Token {
  TokenKind kind = TokenKind::End;
  std::string text;
  double number = 0.0;
  int line = 1;
  int column = 1;
};

bool IsIdentStart(unsigned char value) {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
         value == '_' || value == '$';
}

bool IsIdentPart(unsigned char value) {
  return IsIdentStart(value) || (value >= '0' && value <= '9');
}

bool IsDigit(unsigned char value) { return value >= '0' && value <= '9'; }

int HexValue(unsigned char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

const std::unordered_set<std::string>& Keywords() {
  static const std::unordered_set<std::string> kKeywords = {
      "let",      "const",   "var",     "if",      "else",    "while",
      "for",      "break",   "continue", "return", "true",    "false",
      "null",     "function", "class",  "new",     "this",    "try",
      "catch",    "finally", "throw",   "delete",  "typeof",  "void",
      "in",       "of",      "do",      "switch",  "case",    "default",
      "import",   "export",  "async",   "await",   "yield"};
  return kKeywords;
}

// Identifiers that must never be reachable from a script. They are rejected
// by the lexer so even mentioning them in dead code fails validation.
const std::unordered_set<std::string>& ForbiddenIdentifiers() {
  static const std::unordered_set<std::string> kForbidden = {
      "eval",          "Function",     "require",       "process",
      "fetch",         "globalThis",   "window",        "document",
      "console",       "setTimeout",   "setInterval",   "setImmediate",
      "XMLHttpRequest", "WebSocket",   "Deno",          "Bun",
      "Reflect",       "Proxy",        "module",        "exports",
      "__dirname",     "__filename",   "constructor",   "__proto__",
      "prototype",     "child_process", "fs",           "os",
      "http",          "https",        "net",           "worker_threads",
      "vm",            "Buffer",       "global",        "self",
      "importScripts", "postMessage",  "parentWindow",  "frames"};
  return kForbidden;
}

class Lexer {
 public:
  explicit Lexer(const std::string& source) : source_(source) {}

  Token Next() {
    SkipTrivia();
    Token token;
    token.line = line_;
    token.column = column_;
    if (pos_ >= source_.size()) {
      token.kind = TokenKind::End;
      return token;
    }
    const unsigned char current = static_cast<unsigned char>(Peek());
    if (IsIdentStart(current)) {
      std::string word;
      while (pos_ < source_.size() &&
             IsIdentPart(static_cast<unsigned char>(Peek()))) {
        word += Advance();
      }
      if (Keywords().count(word) != 0) {
        token.kind = TokenKind::Keyword;
        token.text = std::move(word);
        return token;
      }
      if (ForbiddenIdentifiers().count(word) != 0) {
        throw ParseError{At(token.line, token.column) + "forbidden identifier '" +
                         word +
                         "': the script sandbox only exposes whitelisted "
                         "functions and has no file, network or process access"};
      }
      token.kind = TokenKind::Identifier;
      token.text = std::move(word);
      return token;
    }
    if (IsDigit(current)) {
      token.kind = TokenKind::Number;
      token.number = ScanNumber(token.line, token.column);
      return token;
    }
    if (current == '\'' || current == '"') {
      token.kind = TokenKind::String;
      token.text = ScanString(static_cast<char>(current), token.line,
                              token.column);
      return token;
    }
    if (current == '`') {
      Advance();
      return ScanTemplateChunk(true);
    }
    if (current == '}' && !template_braces_.empty()) {
      if (template_braces_.back() > 0) {
        --template_braces_.back();
        Advance();
        token.kind = TokenKind::Punctuator;
        token.text = "}";
        return token;
      }
      template_braces_.pop_back();
      Advance();
      return ScanTemplateChunk(false);
    }
    token.kind = TokenKind::Punctuator;
    token.text = ScanPunctuator(token.line, token.column);
    return token;
  }

 private:
  char Peek(std::size_t offset = 0) const {
    return pos_ + offset < source_.size() ? source_[pos_ + offset] : '\0';
  }

  char Advance() {
    const char value = source_[pos_];
    ++pos_;
    if (value == '\n') {
      ++line_;
      column_ = 1;
    } else {
      ++column_;
    }
    return value;
  }

  void SkipTrivia() {
    for (;;) {
      while (pos_ < source_.size() &&
             IsAsciiSpace(Peek())) {
        Advance();
      }
      if (Peek() == '/' && Peek(1) == '/') {
        while (pos_ < source_.size() && Peek() != '\n') {
          Advance();
        }
        continue;
      }
      if (Peek() == '/' && Peek(1) == '*') {
        const int start_line = line_;
        const int start_column = column_;
        Advance();
        Advance();
        bool closed = false;
        while (pos_ < source_.size()) {
          if (Peek() == '*' && Peek(1) == '/') {
            Advance();
            Advance();
            closed = true;
            break;
          }
          Advance();
        }
        if (!closed) {
          throw ParseError{At(start_line, start_column) +
                           "unterminated block comment"};
        }
        continue;
      }
      break;
    }
  }

  double ScanNumber(int line, int column) {
    const std::size_t start = pos_;
    while (IsDigit(static_cast<unsigned char>(Peek()))) {
      Advance();
    }
    if (Peek() == '.' &&
        IsDigit(static_cast<unsigned char>(Peek(1)))) {
      Advance();
      while (IsDigit(static_cast<unsigned char>(Peek()))) {
        Advance();
      }
    }
    if (IsIdentStart(static_cast<unsigned char>(Peek()))) {
      throw ParseError{At(line, column) + "invalid number literal"};
    }
    const std::string text = source_.substr(start, pos_ - start);
    double value = 0.0;
    try {
      value = std::stod(text);
    } catch (...) {
      throw ParseError{At(line, column) + "invalid number literal '" + text +
                       "'"};
    }
    if (!std::isfinite(value) || std::fabs(value) > 1e15) {
      throw ParseError{At(line, column) + "number literal is out of range"};
    }
    return value;
  }

  std::string ScanEscape(int line, int column) {
    if (pos_ >= source_.size()) {
      throw ParseError{At(line, column) + "unterminated escape sequence"};
    }
    const char escaped = Advance();
    switch (escaped) {
      case 'n':
        return "\n";
      case 'r':
        return "\r";
      case 't':
        return "\t";
      case 'b':
        return "\b";
      case 'f':
        return "\f";
      case 'v':
        return "\v";
      case '\\':
        return "\\";
      case '\'':
        return "'";
      case '"':
        return "\"";
      case '`':
        return "`";
      case '$':
        return "$";
      case '/':
        return "/";
      case '0':
        throw ParseError{At(line, column) +
                         "NUL escapes are not allowed in file names"};
      case 'u': {
        std::uint32_t code = 0;
        for (int count = 0; count < 4; ++count) {
          if (pos_ >= source_.size()) {
            throw ParseError{At(line, column) +
                             "incomplete unicode escape sequence"};
          }
          const int digit = HexValue(static_cast<unsigned char>(Advance()));
          if (digit < 0) {
            throw ParseError{At(line, column) +
                             "invalid unicode escape sequence"};
          }
          code = (code << 4) | static_cast<std::uint32_t>(digit);
        }
        if (code >= 0xD800 && code <= 0xDBFF) {
          if (Peek() != '\\' || Peek(1) != 'u') {
            throw ParseError{At(line, column) +
                             "unpaired high surrogate in unicode escape"};
          }
          Advance();
          Advance();
          std::uint32_t low = 0;
          for (int count = 0; count < 4; ++count) {
            if (pos_ >= source_.size()) {
              throw ParseError{At(line, column) +
                               "incomplete unicode escape sequence"};
            }
            const int digit = HexValue(static_cast<unsigned char>(Advance()));
            if (digit < 0) {
              throw ParseError{At(line, column) +
                               "invalid unicode escape sequence"};
            }
            low = (low << 4) | static_cast<std::uint32_t>(digit);
          }
          if (low < 0xDC00 || low > 0xDFFF) {
            throw ParseError{At(line, column) +
                             "invalid low surrogate in unicode escape"};
          }
          code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        } else if (code >= 0xDC00 && code <= 0xDFFF) {
          throw ParseError{At(line, column) +
                           "unpaired low surrogate in unicode escape"};
        }
        std::string out;
        AppendUtf8(out, code);
        return out;
      }
      case 'x': {
        int value = 0;
        for (int count = 0; count < 2; ++count) {
          if (pos_ >= source_.size()) {
            throw ParseError{At(line, column) +
                             "incomplete hex escape sequence"};
          }
          const int digit = HexValue(static_cast<unsigned char>(Advance()));
          if (digit < 0) {
            throw ParseError{At(line, column) + "invalid hex escape sequence"};
          }
          value = (value << 4) | digit;
        }
        if (value == 0) {
          throw ParseError{At(line, column) +
                           "NUL escapes are not allowed in file names"};
        }
        std::string out;
        AppendUtf8(out, static_cast<std::uint32_t>(value));
        return out;
      }
      default:
        throw ParseError{At(line, column) + "invalid escape sequence '\\" +
                         std::string(1, escaped) + "'"};
    }
  }

  std::string ScanString(char quote, int line, int column) {
    Advance();
    std::string out;
    for (;;) {
      if (pos_ >= source_.size()) {
        throw ParseError{At(line, column) + "unterminated string literal"};
      }
      const char current = Peek();
      if (current == quote) {
        Advance();
        return out;
      }
      if (current == '\n' || current == '\r') {
        throw ParseError{At(line, column) + "unterminated string literal"};
      }
      if (current == '\\') {
        const int escape_line = line_;
        const int escape_column = column_;
        Advance();
        out += ScanEscape(escape_line, escape_column);
        continue;
      }
      out += Advance();
    }
  }

  Token ScanTemplateChunk(bool first) {
    Token token;
    token.line = line_;
    token.column = column_;
    std::string text;
    for (;;) {
      if (pos_ >= source_.size()) {
        throw ParseError{At(token.line, token.column) +
                         "unterminated template literal"};
      }
      const char current = Peek();
      if (current == '`') {
        Advance();
        token.kind = first ? TokenKind::TemplateNoSub : TokenKind::TemplateTail;
        token.text = std::move(text);
        return token;
      }
      if (current == '$' && Peek(1) == '{') {
        Advance();
        Advance();
        template_braces_.push_back(0);
        token.kind =
            first ? TokenKind::TemplateHead : TokenKind::TemplateMiddle;
        token.text = std::move(text);
        return token;
      }
      if (current == '\\') {
        const int escape_line = line_;
        const int escape_column = column_;
        Advance();
        text += ScanEscape(escape_line, escape_column);
        continue;
      }
      text += Advance();
    }
  }

  std::string ScanPunctuator(int line, int column) {
    const char first = Peek();
    const char second = Peek(1);
    const char third = Peek(2);
    const std::string three = std::string(1, first) + second + third;
    if (three == "===" || three == "!==") {
      Advance();
      Advance();
      Advance();
      return three;
    }
    const std::string two = std::string(1, first) + second;
    if (two == "=>") {
      throw ParseError{At(line, column) +
                       "arrow functions are not supported in the script sandbox"};
    }
    if (two == "==" || two == "!=" || two == "<=" || two == ">=" ||
        two == "&&" || two == "||" || two == "++" || two == "--" ||
        two == "+=" || two == "-=" || two == "*=" || two == "/=" ||
        two == "%=") {
      Advance();
      Advance();
      return two;
    }
    if (first == '&' || first == '|' || first == '^' || first == '~') {
      throw ParseError{At(line, column) +
                       "bitwise operators are not supported in the script sandbox"};
    }
    if (first == '+' || first == '-' || first == '*' || first == '/' ||
        first == '%' || first == '=' || first == '!' || first == '<' ||
        first == '>' || first == '(' || first == ')' || first == '{' ||
        first == '}' || first == '[' || first == ']' || first == ',' ||
        first == ';' || first == ':' || first == '.' || first == '?') {
      Advance();
      if (first == '{' && !template_braces_.empty()) {
        ++template_braces_.back();
      }
      return std::string(1, first);
    }
    throw ParseError{At(line, column) + "unexpected character '" +
                     std::string(1, first) + "'"};
  }

  const std::string& source_;
  std::size_t pos_ = 0;
  int line_ = 1;
  int column_ = 1;
  std::vector<int> template_braces_;
};

// ---------------------------------------------------------------------------
// AST
// ---------------------------------------------------------------------------

struct Expr {
  enum class Kind {
    Number,
    String,
    Bool,
    Null,
    Template,
    Identifier,
    Array,
    Unary,
    Binary,
    Logical,
    Conditional,
    Assign,
    Update,
    Call,
    Member,
    Index,
  };
  Kind kind = Kind::Null;
  double number = 0.0;
  bool boolean = false;
  std::string text;
  std::vector<std::unique_ptr<Expr>> kids;
  std::vector<std::string> parts;
  int line = 0;
  int column = 0;
};

struct Stmt {
  enum class Kind {
    Let,
    If,
    While,
    For,
    Return,
    Break,
    Continue,
    Block,
    Expr,
    Empty,
  };
  Kind kind = Kind::Empty;
  std::string name;
  bool is_const = false;
  std::unique_ptr<Expr> expr;
  std::unique_ptr<Expr> update;
  std::unique_ptr<Stmt> init;
  std::unique_ptr<Stmt> body;
  std::unique_ptr<Stmt> else_branch;
  std::vector<std::unique_ptr<Stmt>> statements;
  int line = 0;
  int column = 0;
};

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

class Parser {
 public:
  Parser(Lexer& lexer, const ScriptLimits& limits)
      : lexer_(lexer), limits_(limits) {
    Advance();
  }

  std::vector<std::unique_ptr<Stmt>> ParseProgram() {
    std::vector<std::unique_ptr<Stmt>> program;
    while (current_.kind != TokenKind::End) {
      program.push_back(ParseStatement());
    }
    return program;
  }

 private:
  struct DepthGuard {
    int& depth;
    int limit;
    DepthGuard(int& value, int max_depth) : depth(value), limit(max_depth) {
      if (++depth > limit) {
        throw ParseError{"script is nested too deeply (max " +
                         std::to_string(max_depth) + " levels)"};
      }
    }
    ~DepthGuard() { --depth; }
  };

  void Advance() { current_ = lexer_.Next(); }

  bool IsPunct(const char* text) const {
    return current_.kind == TokenKind::Punctuator && current_.text == text;
  }

  bool IsKeyword(const char* text) const {
    return current_.kind == TokenKind::Keyword && current_.text == text;
  }

  bool MatchPunct(const char* text) {
    if (IsPunct(text)) {
      Advance();
      return true;
    }
    return false;
  }

  bool MatchKeyword(const char* text) {
    if (IsKeyword(text)) {
      Advance();
      return true;
    }
    return false;
  }

  [[noreturn]] void Fail(const std::string& message) const {
    throw ParseError{At(current_.line, current_.column) + message};
  }

  [[noreturn]] void FailAt(int line, int column,
                           const std::string& message) const {
    throw ParseError{At(line, column) + message};
  }

  void ExpectPunct(const char* text) {
    if (!MatchPunct(text)) {
      Fail(std::string("expected '") + text + "'");
    }
  }

  std::string ExpectIdentifier(const char* what) {
    if (current_.kind != TokenKind::Identifier) {
      Fail(std::string("expected ") + what);
    }
    std::string name = current_.text;
    Advance();
    return name;
  }

  std::unique_ptr<Expr> MakeExpr(Expr::Kind kind, int line, int column) {
    if (++nodes_ > kMaxNodes) {
      throw ParseError{At(line, column) +
                       "script is too complex (too many syntax nodes)"};
    }
    auto node = std::make_unique<Expr>();
    node->kind = kind;
    node->line = line;
    node->column = column;
    return node;
  }

  std::unique_ptr<Stmt> MakeStmt(Stmt::Kind kind, int line, int column) {
    if (++nodes_ > kMaxNodes) {
      throw ParseError{At(line, column) +
                       "script is too complex (too many syntax nodes)"};
    }
    auto node = std::make_unique<Stmt>();
    node->kind = kind;
    node->line = line;
    node->column = column;
    return node;
  }

  std::unique_ptr<Stmt> ParseStatement() {
    DepthGuard guard(depth_, static_cast<int>(limits_.max_depth) * 2);
    const int line = current_.line;
    const int column = current_.column;
    if (IsPunct("{")) {
      return ParseBlock();
    }
    if (IsPunct(";")) {
      Advance();
      return MakeStmt(Stmt::Kind::Empty, line, column);
    }
    if (IsKeyword("let") || IsKeyword("const") || IsKeyword("var")) {
      return ParseDeclaration(true);
    }
    if (IsKeyword("if")) {
      return ParseIf();
    }
    if (IsKeyword("while")) {
      return ParseWhile();
    }
    if (IsKeyword("for")) {
      return ParseFor();
    }
    if (IsKeyword("return")) {
      return ParseReturn();
    }
    if (IsKeyword("break")) {
      Advance();
      MatchPunct(";");
      return MakeStmt(Stmt::Kind::Break, line, column);
    }
    if (IsKeyword("continue")) {
      Advance();
      MatchPunct(";");
      return MakeStmt(Stmt::Kind::Continue, line, column);
    }
    if (current_.kind == TokenKind::Keyword) {
      Fail("unsupported syntax: '" + current_.text +
           "' is not available in the script sandbox");
    }
    auto stmt = MakeStmt(Stmt::Kind::Expr, line, column);
    stmt->expr = ParseExpression();
    MatchPunct(";");
    return stmt;
  }

  std::unique_ptr<Stmt> ParseBlock() {
    const int line = current_.line;
    const int column = current_.column;
    ExpectPunct("{");
    auto stmt = MakeStmt(Stmt::Kind::Block, line, column);
    while (!IsPunct("}")) {
      if (current_.kind == TokenKind::End) {
        Fail("unterminated block: expected '}'");
      }
      stmt->statements.push_back(ParseStatement());
    }
    ExpectPunct("}");
    return stmt;
  }

  std::unique_ptr<Stmt> ParseDeclaration(bool consume_semicolon) {
    const int line = current_.line;
    const int column = current_.column;
    const std::string keyword = current_.text;
    Advance();
    const bool is_const = keyword == "const";
    std::string name = ExpectIdentifier("a variable name");
    if (is_const && !IsPunct("=")) {
      Fail("const declaration requires an initializer");
    }
    auto stmt = MakeStmt(Stmt::Kind::Let, line, column);
    stmt->name = std::move(name);
    stmt->is_const = is_const;
    if (MatchPunct("=")) {
      stmt->expr = ParseExpression();
    }
    if (IsPunct(",")) {
      Fail("multiple declarations in one statement are not supported");
    }
    if (consume_semicolon) {
      MatchPunct(";");
    }
    return stmt;
  }

  std::unique_ptr<Stmt> ParseIf() {
    const int line = current_.line;
    const int column = current_.column;
    Advance();
    ExpectPunct("(");
    auto stmt = MakeStmt(Stmt::Kind::If, line, column);
    stmt->expr = ParseExpression();
    ExpectPunct(")");
    stmt->body = ParseStatement();
    if (MatchKeyword("else")) {
      stmt->else_branch = ParseStatement();
    }
    return stmt;
  }

  std::unique_ptr<Stmt> ParseWhile() {
    const int line = current_.line;
    const int column = current_.column;
    Advance();
    ExpectPunct("(");
    auto stmt = MakeStmt(Stmt::Kind::While, line, column);
    stmt->expr = ParseExpression();
    ExpectPunct(")");
    stmt->body = ParseStatement();
    return stmt;
  }

  std::unique_ptr<Stmt> ParseFor() {
    const int line = current_.line;
    const int column = current_.column;
    Advance();
    ExpectPunct("(");
    auto stmt = MakeStmt(Stmt::Kind::For, line, column);
    if (IsPunct(";")) {
      Advance();
    } else if (IsKeyword("let") || IsKeyword("const") || IsKeyword("var")) {
      stmt->init = ParseDeclaration(false);
      ExpectPunct(";");
    } else {
      auto init = MakeStmt(Stmt::Kind::Expr, current_.line, current_.column);
      init->expr = ParseExpression();
      stmt->init = std::move(init);
      ExpectPunct(";");
    }
    if (!IsPunct(";")) {
      stmt->expr = ParseExpression();
    }
    ExpectPunct(";");
    if (!IsPunct(")")) {
      stmt->update = ParseExpression();
    }
    ExpectPunct(")");
    stmt->body = ParseStatement();
    return stmt;
  }

  std::unique_ptr<Stmt> ParseReturn() {
    const int line = current_.line;
    const int column = current_.column;
    Advance();
    auto stmt = MakeStmt(Stmt::Kind::Return, line, column);
    if (!IsPunct(";") && !IsPunct("}") && current_.kind != TokenKind::End) {
      stmt->expr = ParseExpression();
    }
    MatchPunct(";");
    return stmt;
  }

  std::unique_ptr<Expr> ParseExpression() { return ParseAssignment(); }

  std::unique_ptr<Expr> ParseAssignment() {
    DepthGuard guard(depth_, static_cast<int>(limits_.max_depth) * 2);
    std::unique_ptr<Expr> left = ParseConditional();
    if (current_.kind == TokenKind::Punctuator &&
        (current_.text == "=" || current_.text == "+=" ||
         current_.text == "-=" || current_.text == "*=" ||
         current_.text == "/=" || current_.text == "%=")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      if (left->kind != Expr::Kind::Identifier) {
        FailAt(line, column, "only variables can be assigned");
      }
      auto node = MakeExpr(Expr::Kind::Assign, line, column);
      node->text = op;
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseAssignment());
      return node;
    }
    return left;
  }

  std::unique_ptr<Expr> ParseConditional() {
    std::unique_ptr<Expr> condition = ParseLogicalOr();
    if (MatchPunct("?")) {
      const int line = condition->line;
      const int column = condition->column;
      auto node = MakeExpr(Expr::Kind::Conditional, line, column);
      node->kids.push_back(std::move(condition));
      node->kids.push_back(ParseAssignment());
      ExpectPunct(":");
      node->kids.push_back(ParseAssignment());
      return node;
    }
    return condition;
  }

  std::unique_ptr<Expr> ParseLogicalOr() {
    std::unique_ptr<Expr> left = ParseLogicalAnd();
    while (IsPunct("||")) {
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Logical, line, column);
      node->text = "||";
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseLogicalAnd());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseLogicalAnd() {
    std::unique_ptr<Expr> left = ParseEquality();
    while (IsPunct("&&")) {
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Logical, line, column);
      node->text = "&&";
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseEquality());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseEquality() {
    std::unique_ptr<Expr> left = ParseRelational();
    while (current_.kind == TokenKind::Punctuator &&
           (current_.text == "==" || current_.text == "!=" ||
            current_.text == "===" || current_.text == "!==")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Binary, line, column);
      node->text = op;
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseRelational());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseRelational() {
    std::unique_ptr<Expr> left = ParseAdditive();
    while (current_.kind == TokenKind::Punctuator &&
           (current_.text == "<" || current_.text == "<=" ||
            current_.text == ">" || current_.text == ">=")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Binary, line, column);
      node->text = op;
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseAdditive());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseAdditive() {
    std::unique_ptr<Expr> left = ParseMultiplicative();
    while (IsPunct("+") || IsPunct("-")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Binary, line, column);
      node->text = op;
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseMultiplicative());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseMultiplicative() {
    std::unique_ptr<Expr> left = ParseUnary();
    while (IsPunct("*") || IsPunct("/") || IsPunct("%")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Binary, line, column);
      node->text = op;
      node->kids.push_back(std::move(left));
      node->kids.push_back(ParseUnary());
      left = std::move(node);
    }
    return left;
  }

  std::unique_ptr<Expr> ParseUnary() {
    DepthGuard guard(depth_, static_cast<int>(limits_.max_depth) * 2);
    if (IsPunct("!") || IsPunct("-") || IsPunct("+")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      auto node = MakeExpr(Expr::Kind::Unary, line, column);
      node->text = op;
      node->kids.push_back(ParseUnary());
      return node;
    }
    if (IsPunct("++") || IsPunct("--")) {
      const std::string op = current_.text;
      const int line = current_.line;
      const int column = current_.column;
      Advance();
      if (current_.kind != TokenKind::Identifier) {
        Fail("'" + op + "' can only be applied to a variable");
      }
      auto target = MakeExpr(Expr::Kind::Identifier, current_.line,
                             current_.column);
      target->text = current_.text;
      Advance();
      auto node = MakeExpr(Expr::Kind::Update, line, column);
      node->text = op;
      node->boolean = true;
      node->kids.push_back(std::move(target));
      return node;
    }
    return ParsePostfix();
  }

  std::unique_ptr<Expr> ParsePostfix() {
    std::unique_ptr<Expr> expr = ParsePrimary();
    for (;;) {
      if (IsPunct("(")) {
        if (expr->kind != Expr::Kind::Identifier) {
          Fail("only whitelisted functions can be called; method calls such as "
               "obj.fn() are not available");
        }
        const int line = current_.line;
        const int column = current_.column;
        Advance();
        auto call = MakeExpr(Expr::Kind::Call, line, column);
        call->text = expr->text;
        if (!IsPunct(")")) {
          for (;;) {
            if (call->kids.size() >= kMaxCallArgs) {
              Fail("too many arguments in function call");
            }
            call->kids.push_back(ParseAssignment());
            if (!MatchPunct(",")) {
              break;
            }
          }
        }
        ExpectPunct(")");
        expr = std::move(call);
      } else if (IsPunct(".")) {
        const int line = current_.line;
        const int column = current_.column;
        Advance();
        if (current_.kind != TokenKind::Identifier &&
            current_.kind != TokenKind::Keyword) {
          Fail("expected a property name after '.'");
        }
        const std::string property = current_.text;
        Advance();
        auto member = MakeExpr(Expr::Kind::Member, line, column);
        member->text = property;
        member->kids.push_back(std::move(expr));
        expr = std::move(member);
      } else if (IsPunct("[")) {
        const int line = current_.line;
        const int column = current_.column;
        Advance();
        auto node = MakeExpr(Expr::Kind::Index, line, column);
        node->kids.push_back(std::move(expr));
        node->kids.push_back(ParseExpression());
        ExpectPunct("]");
        expr = std::move(node);
      } else if (IsPunct("++") || IsPunct("--")) {
        if (expr->kind != Expr::Kind::Identifier) {
          Fail("'" + current_.text +
               "' can only be applied to a variable");
        }
        const std::string op = current_.text;
        const int line = current_.line;
        const int column = current_.column;
        Advance();
        auto node = MakeExpr(Expr::Kind::Update, line, column);
        node->text = op;
        node->boolean = false;
        node->kids.push_back(std::move(expr));
        expr = std::move(node);
      } else {
        break;
      }
    }
    return expr;
  }

  std::unique_ptr<Expr> ParsePrimary() {
    const int line = current_.line;
    const int column = current_.column;
    if (current_.kind == TokenKind::Number) {
      auto node = MakeExpr(Expr::Kind::Number, line, column);
      node->number = current_.number;
      Advance();
      return node;
    }
    if (current_.kind == TokenKind::String) {
      auto node = MakeExpr(Expr::Kind::String, line, column);
      node->text = current_.text;
      Advance();
      return node;
    }
    if (current_.kind == TokenKind::Keyword && current_.text == "true") {
      Advance();
      auto node = MakeExpr(Expr::Kind::Bool, line, column);
      node->boolean = true;
      return node;
    }
    if (current_.kind == TokenKind::Keyword && current_.text == "false") {
      Advance();
      auto node = MakeExpr(Expr::Kind::Bool, line, column);
      node->boolean = false;
      return node;
    }
    if (current_.kind == TokenKind::Keyword && current_.text == "null") {
      Advance();
      return MakeExpr(Expr::Kind::Null, line, column);
    }
    if (current_.kind == TokenKind::TemplateNoSub) {
      auto node = MakeExpr(Expr::Kind::Template, line, column);
      node->parts.push_back(current_.text);
      Advance();
      return node;
    }
    if (current_.kind == TokenKind::TemplateHead) {
      auto node = MakeExpr(Expr::Kind::Template, line, column);
      node->parts.push_back(current_.text);
      Advance();
      for (;;) {
        node->kids.push_back(ParseExpression());
        if (current_.kind == TokenKind::TemplateMiddle) {
          node->parts.push_back(current_.text);
          Advance();
          continue;
        }
        if (current_.kind == TokenKind::TemplateTail) {
          node->parts.push_back(current_.text);
          Advance();
          break;
        }
        Fail("unterminated template literal");
      }
      return node;
    }
    if (current_.kind == TokenKind::Identifier) {
      auto node = MakeExpr(Expr::Kind::Identifier, line, column);
      node->text = current_.text;
      Advance();
      return node;
    }
    if (IsPunct("(")) {
      Advance();
      auto inner = ParseExpression();
      ExpectPunct(")");
      return inner;
    }
    if (IsPunct("[")) {
      Advance();
      auto node = MakeExpr(Expr::Kind::Array, line, column);
      if (!IsPunct("]")) {
        for (;;) {
          if (node->kids.size() >= kMaxCallArgs * 32) {
            Fail("array literal is too long");
          }
          node->kids.push_back(ParseAssignment());
          if (!MatchPunct(",")) {
            break;
          }
          if (IsPunct("]")) {
            break;
          }
        }
      }
      ExpectPunct("]");
      return node;
    }
    if (IsPunct("{")) {
      Fail("object literals are not supported in the script sandbox");
    }
    if (current_.kind == TokenKind::Keyword) {
      Fail("unsupported syntax: '" + current_.text +
           "' is not available in the script sandbox");
    }
    if (current_.kind == TokenKind::End) {
      Fail("unexpected end of script; expected an expression");
    }
    Fail("unexpected token '" + current_.text + "'; expected an expression");
  }

  Token current_;
  Lexer& lexer_;
  const ScriptLimits& limits_;
  std::size_t nodes_ = 0;
  int depth_ = 0;
};

// ---------------------------------------------------------------------------
// Whitelisted functions and their arities
// ---------------------------------------------------------------------------

struct FunctionSpec {
  int min_args = 0;
  int max_args = 0;
};

const std::unordered_map<std::string, FunctionSpec>& FunctionSpecs() {
  static const std::unordered_map<std::string, FunctionSpec> kSpecs = {
      {"name", {0, 0}},        {"ext", {0, 0}},
      {"full", {0, 0}},        {"parent", {0, 0}},
      {"index", {0, 0}},       {"isDir", {0, 0}},
      {"lower", {1, 1}},       {"upper", {1, 1}},
      {"title", {1, 1}},       {"capitalize", {1, 1}},
      {"trim", {1, 1}},        {"trimStart", {1, 1}},
      {"trimEnd", {1, 1}},     {"replace", {3, 3}},
      {"replaceFirst", {3, 3}}, {"regex", {3, 3}},
      {"split", {2, 2}},       {"join", {2, 2}},
      {"slice", {2, 3}},       {"pad", {2, 3}},
      {"padStart", {2, 3}},    {"padEnd", {2, 3}},
      {"repeat", {2, 2}},      {"contains", {2, 2}},
      {"startsWith", {2, 2}},  {"endsWith", {2, 2}},
      {"date", {0, 1}},        {"pinyin", {1, 2}},
  };
  return kSpecs;
}

// ---------------------------------------------------------------------------
// Static validator. Runs after parsing and before execution; ParseRuleSet
// also calls it so malformed or forbidden scripts are rejected at rule parse
// time, long before any file is touched.
// ---------------------------------------------------------------------------

class Validator {
 public:
  explicit Validator(const ScriptLimits& limits) : limits_(limits) {
    scopes_.emplace_back();
  }

  void ValidateProgram(const std::vector<std::unique_ptr<Stmt>>& program) {
    for (const auto& stmt : program) {
      ValidateStmt(*stmt);
    }
  }

 private:
  struct Variable {
    bool is_const = false;
  };

  [[noreturn]] void Fail(int line, int column,
                         const std::string& message) const {
    throw ParseError{At(line, column) + message};
  }

  void Declare(int line, int column, const std::string& name, bool is_const) {
    if (scopes_.back().count(name) != 0) {
      Fail(line, column, "duplicate variable '" + name + "'");
    }
    if (++variable_count_ > kMaxVariables) {
      throw ParseError{At(line, column) +
                       "script is too complex (too many variables)"};
    }
    scopes_.back()[name] = Variable{is_const};
  }

  const Variable* Lookup(const std::string& name) const {
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
      const auto found = scope->find(name);
      if (found != scope->end()) {
        return &found->second;
      }
    }
    return nullptr;
  }

  void ValidateStmt(const Stmt& stmt) {
    switch (stmt.kind) {
      case Stmt::Kind::Empty:
      case Stmt::Kind::Break:
      case Stmt::Kind::Continue:
        if (stmt.kind != Stmt::Kind::Empty && loop_depth_ == 0) {
          Fail(stmt.line, stmt.column,
               stmt.kind == Stmt::Kind::Break
                   ? "break can only be used inside a loop"
                   : "continue can only be used inside a loop");
        }
        return;
      case Stmt::Kind::Let:
        if (stmt.expr) {
          ValidateExpr(*stmt.expr);
        }
        Declare(stmt.line, stmt.column, stmt.name, stmt.is_const);
        return;
      case Stmt::Kind::Expr:
        if (stmt.expr) {
          ValidateExpr(*stmt.expr);
        }
        return;
      case Stmt::Kind::Block:
        scopes_.emplace_back();
        for (const auto& child : stmt.statements) {
          ValidateStmt(*child);
        }
        scopes_.pop_back();
        return;
      case Stmt::Kind::If:
        ValidateExpr(*stmt.expr);
        ValidateStmt(*stmt.body);
        if (stmt.else_branch) {
          ValidateStmt(*stmt.else_branch);
        }
        return;
      case Stmt::Kind::While:
        ValidateExpr(*stmt.expr);
        ++loop_depth_;
        ValidateStmt(*stmt.body);
        --loop_depth_;
        return;
      case Stmt::Kind::For:
        scopes_.emplace_back();
        if (stmt.init) {
          ValidateStmt(*stmt.init);
        }
        if (stmt.expr) {
          ValidateExpr(*stmt.expr);
        }
        if (stmt.update) {
          ValidateExpr(*stmt.update);
        }
        ++loop_depth_;
        ValidateStmt(*stmt.body);
        --loop_depth_;
        scopes_.pop_back();
        return;
      case Stmt::Kind::Return:
        if (stmt.expr) {
          ValidateExpr(*stmt.expr);
        }
        return;
    }
  }

  void ValidateTarget(const Expr& target, const std::string& verb) {
    if (target.kind != Expr::Kind::Identifier) {
      Fail(target.line, target.column,
           "only variables can be " + verb);
    }
    const Variable* variable = Lookup(target.text);
    if (variable == nullptr) {
      Fail(target.line, target.column,
           "assignment to undeclared variable '" + target.text +
               "' (declare it with let)");
    }
    if (variable->is_const) {
      Fail(target.line, target.column,
           "cannot assign to constant '" + target.text + "'");
    }
  }

  void ValidateExpr(const Expr& expr) {
    struct DepthGuard {
      int& depth;
      explicit DepthGuard(int& value) : depth(value) {
        if (++depth > 128) {
          throw ParseError{"script is nested too deeply (max 128 expression levels)"};
        }
      }
      ~DepthGuard() { --depth; }
    } guard(expr_depth_);
    switch (expr.kind) {
      case Expr::Kind::Number:
      case Expr::Kind::String:
      case Expr::Kind::Bool:
      case Expr::Kind::Null:
        return;
      case Expr::Kind::Identifier: {
        if (Lookup(expr.text) != nullptr) {
          return;
        }
        if (FunctionSpecs().count(expr.text) != 0) {
          Fail(expr.line, expr.column,
               "function '" + expr.text + "' must be called with ()");
        }
        Fail(expr.line, expr.column, "unknown identifier '" + expr.text + "'");
      }
      case Expr::Kind::Array:
        if (expr.kids.size() > limits_.max_array_length) {
          throw ParseError{At(expr.line, expr.column) +
                           "array literal exceeds the sandbox limit of " +
                           std::to_string(limits_.max_array_length) +
                           " elements"};
        }
        for (const auto& kid : expr.kids) {
          ValidateExpr(*kid);
        }
        return;
      case Expr::Kind::Template:
        for (const auto& kid : expr.kids) {
          ValidateExpr(*kid);
        }
        return;
      case Expr::Kind::Unary:
        ValidateExpr(*expr.kids[0]);
        return;
      case Expr::Kind::Binary:
      case Expr::Kind::Logical:
        ValidateExpr(*expr.kids[0]);
        ValidateExpr(*expr.kids[1]);
        return;
      case Expr::Kind::Conditional:
        ValidateExpr(*expr.kids[0]);
        ValidateExpr(*expr.kids[1]);
        ValidateExpr(*expr.kids[2]);
        return;
      case Expr::Kind::Assign:
        ValidateTarget(*expr.kids[0], "assigned");
        ValidateExpr(*expr.kids[1]);
        return;
      case Expr::Kind::Update:
        ValidateTarget(*expr.kids[0], "updated");
        return;
      case Expr::Kind::Call: {
        const auto spec = FunctionSpecs().find(expr.text);
        if (spec == FunctionSpecs().end()) {
          Fail(expr.line, expr.column,
               "unknown function '" + expr.text +
                   "'; only whitelisted functions are available");
        }
        const int argument_count = static_cast<int>(expr.kids.size());
        if (argument_count < spec->second.min_args ||
            argument_count > spec->second.max_args) {
          Fail(expr.line, expr.column,
               "wrong number of arguments for " + expr.text + "() (expected " +
                   std::to_string(spec->second.min_args) + " to " +
                   std::to_string(spec->second.max_args) + ", got " +
                   std::to_string(argument_count) + ")");
        }
        for (const auto& kid : expr.kids) {
          ValidateExpr(*kid);
        }
        return;
      }
      case Expr::Kind::Member:
        if (expr.text != "length") {
          Fail(expr.line, expr.column,
               "property access is limited to .length on strings and arrays; '." +
                   expr.text + "' is not available");
        }
        ValidateExpr(*expr.kids[0]);
        return;
      case Expr::Kind::Index:
        ValidateExpr(*expr.kids[0]);
        ValidateExpr(*expr.kids[1]);
        return;
    }
  }

  const ScriptLimits& limits_;
  std::vector<std::unordered_map<std::string, Variable>> scopes_;
  std::size_t variable_count_ = 0;
  int loop_depth_ = 0;
  int expr_depth_ = 0;
};

// ---------------------------------------------------------------------------
// Runtime values and interpreter
// ---------------------------------------------------------------------------

struct Value {
  enum class Kind { Null, Bool, Number, String, Array };
  Kind kind = Kind::Null;
  bool boolean = false;
  double number = 0.0;
  std::string string;
  std::vector<Value> array;

  static Value Null() { return Value(); }
  static Value Bool(bool value) {
    Value result;
    result.kind = Kind::Bool;
    result.boolean = value;
    return result;
  }
  static Value Number(double value) {
    Value result;
    result.kind = Kind::Number;
    result.number = value;
    return result;
  }
  static Value String(std::string value) {
    Value result;
    result.kind = Kind::String;
    result.string = std::move(value);
    return result;
  }
  static Value Array(std::vector<Value> value) {
    Value result;
    result.kind = Kind::Array;
    result.array = std::move(value);
    return result;
  }
};

struct ReturnSignal {
  Value value;
};

struct BreakSignal {};
struct ContinueSignal {};

class Interpreter {
 public:
  Interpreter(const ScriptContext& context, const ScriptLimits& limits)
      : context_(context),
        limits_(limits),
        start_(std::chrono::steady_clock::now()) {}

  Value Run(const std::vector<std::unique_ptr<Stmt>>& program) {
    scopes_.emplace_back();
    try {
      for (const auto& stmt : program) {
        ExecStmt(*stmt);
      }
    } catch (const ReturnSignal& signal) {
      return signal.value;
    } catch (const BreakSignal&) {
      Fail("script_error", "break used outside a loop");
    } catch (const ContinueSignal&) {
      Fail("script_error", "continue used outside a loop");
    }
    Fail("script_error", "script must end with a return statement");
  }

 private:
  struct Binding {
    Value value;
    bool is_const = false;
  };

  [[noreturn]] void Fail(const std::string& code,
                         const std::string& message) const {
    throw RuntimeError{code, message};
  }

  long long ElapsedMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - start_)
        .count();
  }

  void Tick() {
    ++steps_;
    if (steps_ > limits_.max_steps) {
      Fail("script_too_complex",
           "script exceeded the step budget of " +
               std::to_string(limits_.max_steps) + " steps");
    }
    if ((steps_ & 31) == 0) {
      CheckTime();
    }
  }

  void CheckTime() const {
    if (ElapsedMs() >= limits_.timeout_ms) {
      Fail("script_timeout",
           "script exceeded the " + std::to_string(limits_.timeout_ms) +
               " ms execution budget");
    }
  }

  Binding* Find(const std::string& name) {
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
      const auto found = scope->find(name);
      if (found != scope->end()) {
        return &found->second;
      }
    }
    return nullptr;
  }

  std::string CheckString(std::string value) const {
    if (value.size() > limits_.max_string_length) {
      Fail("script_too_complex",
           "string exceeds the sandbox limit of " +
               std::to_string(limits_.max_string_length) + " bytes");
    }
    return value;
  }

  std::string FormatNumber(double value) const {
    if (!std::isfinite(value)) {
      Fail("script_error", "number is not finite");
    }
    if (value == 0.0) {
      return "0";
    }
    if (std::fabs(value) < 1e15 && value == std::floor(value)) {
      return std::to_string(static_cast<long long>(value));
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.15g", value);
    return std::string(buffer);
  }

  std::string ToString(const Value& value) const {
    switch (value.kind) {
      case Value::Kind::Null:
        return "";
      case Value::Kind::Bool:
        return value.boolean ? "true" : "false";
      case Value::Kind::Number:
        return FormatNumber(value.number);
      case Value::Kind::String:
        return value.string;
      case Value::Kind::Array: {
        std::string out;
        for (std::size_t index = 0; index < value.array.size(); ++index) {
          if (index > 0) {
            out += ",";
          }
          out += ToString(value.array[index]);
          if (out.size() > limits_.max_string_length) {
            Fail("script_too_complex",
                 "array string form exceeds the sandbox string limit");
          }
        }
        return out;
      }
    }
    return "";
  }

  bool Truthy(const Value& value) const {
    switch (value.kind) {
      case Value::Kind::Null:
        return false;
      case Value::Kind::Bool:
        return value.boolean;
      case Value::Kind::Number:
        return value.number != 0.0;
      case Value::Kind::String:
        return !value.string.empty();
      case Value::Kind::Array:
        return true;
    }
    return false;
  }

  bool StrictEquals(const Value& left, const Value& right) const {
    if (left.kind != right.kind) {
      return false;
    }
    switch (left.kind) {
      case Value::Kind::Null:
        return true;
      case Value::Kind::Bool:
        return left.boolean == right.boolean;
      case Value::Kind::Number:
        return left.number == right.number;
      case Value::Kind::String:
        return left.string == right.string;
      case Value::Kind::Array:
        if (left.array.size() != right.array.size()) {
          return false;
        }
        for (std::size_t index = 0; index < left.array.size(); ++index) {
          if (!StrictEquals(left.array[index], right.array[index])) {
            return false;
          }
        }
        return true;
    }
    return false;
  }

  Value ApplyBinary(const std::string& op, const Value& left,
                    const Value& right) const {
    if (op == "==" || op == "===") {
      return Value::Bool(StrictEquals(left, right));
    }
    if (op == "!=" || op == "!==") {
      return Value::Bool(!StrictEquals(left, right));
    }
    if (op == "+") {
      if (left.kind == Value::Kind::String ||
          right.kind == Value::Kind::String) {
        return Value::String(CheckString(ToString(left) + ToString(right)));
      }
      if (left.kind == Value::Kind::Number &&
          right.kind == Value::Kind::Number) {
        return Value::Number(left.number + right.number);
      }
      Fail("script_error",
           "operator '+' requires two numbers or at least one string");
    }
    if (op == "-" || op == "*" || op == "/" || op == "%") {
      if (left.kind != Value::Kind::Number ||
          right.kind != Value::Kind::Number) {
        Fail("script_error", "operator '" + op + "' requires numbers");
      }
      if ((op == "/" || op == "%") && right.number == 0.0) {
        Fail("script_error", "division by zero");
      }
      double result = 0.0;
      if (op == "-") {
        result = left.number - right.number;
      } else if (op == "*") {
        result = left.number * right.number;
      } else if (op == "/") {
        result = left.number / right.number;
      } else {
        result = std::fmod(left.number, right.number);
      }
      if (!std::isfinite(result)) {
        Fail("script_error", "numeric result is not finite");
      }
      return Value::Number(result);
    }
    if (op == "<" || op == "<=" || op == ">" || op == ">=") {
      int order = 0;
      if (left.kind == Value::Kind::Number &&
          right.kind == Value::Kind::Number) {
        order = left.number < right.number ? -1
                : left.number > right.number ? 1
                                             : 0;
      } else if (left.kind == Value::Kind::String &&
                 right.kind == Value::Kind::String) {
        const int compared = left.string.compare(right.string);
        order = compared < 0 ? -1 : compared > 0 ? 1 : 0;
      } else {
        Fail("script_error",
             "operator '" + op + "' requires two numbers or two strings");
      }
      if (op == "<") return Value::Bool(order < 0);
      if (op == "<=") return Value::Bool(order <= 0);
      if (op == ">") return Value::Bool(order > 0);
      return Value::Bool(order >= 0);
    }
    Fail("script_error", "unsupported operator '" + op + "'");
  }

  Value EvalBinary(const Expr& expr) {
    const Value left = Eval(*expr.kids[0]);
    const Value right = Eval(*expr.kids[1]);
    return ApplyBinary(expr.text, left, right);
  }

  std::string StringArg(const std::vector<Value>& args, std::size_t index,
                        const std::string& function) const {
    if (args[index].kind != Value::Kind::String) {
      Fail("script_error", function + "() argument " +
                               std::to_string(index + 1) + " must be a string");
    }
    return args[index].string;
  }

  double NumberArg(const std::vector<Value>& args, std::size_t index,
                   const std::string& function) const {
    if (args[index].kind != Value::Kind::Number) {
      Fail("script_error", function + "() argument " +
                               std::to_string(index + 1) + " must be a number");
    }
    return args[index].number;
  }

  long long IntegerArg(const std::vector<Value>& args, std::size_t index,
                       const std::string& function, long long minimum,
                       long long maximum) const {
    const double raw = NumberArg(args, index, function);
    if (!std::isfinite(raw)) {
      Fail("script_error", function + "() argument " +
                               std::to_string(index + 1) +
                               " must be a finite number");
    }
    const long long value = static_cast<long long>(std::trunc(raw));
    if (value < minimum || value > maximum) {
      Fail("script_error", function + "() argument " +
                               std::to_string(index + 1) + " must be between " +
                               std::to_string(minimum) + " and " +
                               std::to_string(maximum));
    }
    return value;
  }

  Value MakeStringValue(std::string value) const {
    return Value::String(CheckString(std::move(value)));
  }

  static long long NormalizeSliceIndex(double raw, long long length) {
    if (!std::isfinite(raw)) {
      return 0;
    }
    long long index = static_cast<long long>(std::trunc(raw));
    if (index < 0) {
      index += length;
    }
    if (index < 0) {
      index = 0;
    }
    if (index > length) {
      index = length;
    }
    return index;
  }

  Value CallFunction(const std::string& name,
                     const std::vector<Value>& args) {
    Tick();
    const auto spec = FunctionSpecs().find(name);
    if (spec == FunctionSpecs().end()) {
      Fail("script_error", "unknown function '" + name + "'");
    }
    const int argument_count = static_cast<int>(args.size());
    if (argument_count < spec->second.min_args ||
        argument_count > spec->second.max_args) {
      Fail("script_error", "wrong number of arguments for " + name + "()");
    }
    if (name == "name") return MakeStringValue(context_.name);
    if (name == "ext") return MakeStringValue(context_.ext);
    if (name == "full") return MakeStringValue(context_.full);
    if (name == "parent") return MakeStringValue(context_.parent);
    if (name == "index") {
      return Value::Number(static_cast<double>(context_.index));
    }
    if (name == "isDir") return Value::Bool(context_.is_directory);
    if (name == "lower" || name == "upper" || name == "title" ||
        name == "capitalize") {
      return MakeStringValue(ScriptCase(StringArg(args, 0, name), name));
    }
    if (name == "trim" || name == "trimStart" || name == "trimEnd") {
      const std::string text = StringArg(args, 0, name);
      std::size_t begin = 0;
      std::size_t end = text.size();
      if (name != "trimEnd") {
        while (begin < end && IsAsciiSpace(text[begin])) {
          ++begin;
        }
      }
      if (name != "trimStart") {
        while (end > begin && IsAsciiSpace(text[end - 1])) {
          --end;
        }
      }
      return MakeStringValue(text.substr(begin, end - begin));
    }
    if (name == "replace" || name == "replaceFirst") {
      const std::string text = StringArg(args, 0, name);
      const std::string from = StringArg(args, 1, name);
      const std::string to = StringArg(args, 2, name);
      if (from.empty()) {
        Fail("script_error", name + "() search text must not be empty");
      }
      std::string out;
      std::size_t position = 0;
      for (;;) {
        const std::size_t found = text.find(from, position);
        if (found == std::string::npos) {
          out.append(text, position, std::string::npos);
          break;
        }
        out.append(text, position, found - position);
        out += to;
        if (out.size() > limits_.max_string_length) {
          Fail("script_too_complex",
               name + "() result exceeds the sandbox string limit");
        }
        position = found + from.size();
        if (name == "replaceFirst") {
          out.append(text, position, std::string::npos);
          break;
        }
      }
      return MakeStringValue(std::move(out));
    }
    if (name == "regex") {
      const std::string text = StringArg(args, 0, name);
      const std::string pattern = StringArg(args, 1, name);
      const std::string replacement = StringArg(args, 2, name);
      int remaining =
          limits_.timeout_ms - static_cast<int>(ElapsedMs());
      if (remaining < 1) {
        Fail("script_timeout",
             "script exceeded the " + std::to_string(limits_.timeout_ms) +
                 " ms execution budget");
      }
      std::string output;
      std::string code;
      std::string message;
      if (!ScriptRegexReplace(text, pattern, replacement, remaining, output,
                              code, message)) {
        if (code == "regex_timeout") {
          Fail("script_timeout",
               "regex() exceeded the " + std::to_string(limits_.timeout_ms) +
                   " ms execution budget");
        }
        if (code == "regex_too_complex" || code == "regex_input_too_long") {
          Fail("script_too_complex", "regex(): " + message);
        }
        Fail("script_error", "regex(): " + message);
      }
      return MakeStringValue(std::move(output));
    }
    if (name == "split") {
      const std::string text = StringArg(args, 0, name);
      const std::string separator = StringArg(args, 1, name);
      std::vector<Value> parts;
      if (separator.empty()) {
        const std::vector<Utf8Char> chars = DecodeUtf8(text);
        if (chars.size() > limits_.max_array_length) {
          Fail("script_too_complex",
               "split() result exceeds the sandbox array limit of " +
                   std::to_string(limits_.max_array_length) + " elements");
        }
        for (const Utf8Char& entry : chars) {
          parts.push_back(
              Value::String(text.substr(entry.offset, entry.length)));
        }
      } else if (text.empty()) {
        parts.push_back(Value::String(""));
      } else {
        std::size_t position = 0;
        for (;;) {
          if (parts.size() >= limits_.max_array_length) {
            Fail("script_too_complex",
                 "split() result exceeds the sandbox array limit of " +
                     std::to_string(limits_.max_array_length) + " elements");
          }
          const std::size_t found = text.find(separator, position);
          if (found == std::string::npos) {
            parts.push_back(Value::String(text.substr(position)));
            break;
          }
          parts.push_back(
              Value::String(text.substr(position, found - position)));
          position = found + separator.size();
        }
      }
      return Value::Array(std::move(parts));
    }
    if (name == "join") {
      if (args[0].kind != Value::Kind::Array) {
        Fail("script_error", "join() argument 1 must be an array");
      }
      const std::string separator = StringArg(args, 1, name);
      std::string out;
      for (std::size_t index = 0; index < args[0].array.size(); ++index) {
        if (index > 0) {
          out += separator;
          if (out.size() > limits_.max_string_length) {
            Fail("script_too_complex",
                 "join() result exceeds the sandbox string limit");
          }
        }
        const Value& item = args[0].array[index];
        if (item.kind == Value::Kind::Array) {
          Fail("script_error", "join() does not support nested arrays");
        }
        out += ToString(item);
        if (out.size() > limits_.max_string_length) {
          Fail("script_too_complex",
               "join() result exceeds the sandbox string limit");
        }
      }
      return MakeStringValue(std::move(out));
    }
    if (name == "slice") {
      const Value& target = args[0];
      if (target.kind == Value::Kind::String) {
        const std::vector<Utf8Char> chars = DecodeUtf8(target.string);
        const long long length = static_cast<long long>(chars.size());
        const long long begin = NormalizeSliceIndex(
            NumberArg(args, 1, name), length);
        const long long end =
            args.size() > 2
                ? NormalizeSliceIndex(NumberArg(args, 2, name), length)
                : length;
        if (end <= begin) {
          return Value::String("");
        }
        const std::size_t begin_byte = chars[static_cast<std::size_t>(begin)].offset;
        const std::size_t end_byte =
            static_cast<std::size_t>(end) >= chars.size()
                ? target.string.size()
                : chars[static_cast<std::size_t>(end)].offset;
        return MakeStringValue(target.string.substr(begin_byte,
                                                    end_byte - begin_byte));
      }
      if (target.kind == Value::Kind::Array) {
        const long long length = static_cast<long long>(target.array.size());
        const long long begin = NormalizeSliceIndex(
            NumberArg(args, 1, name), length);
        const long long end =
            args.size() > 2
                ? NormalizeSliceIndex(NumberArg(args, 2, name), length)
                : length;
        std::vector<Value> out;
        if (end > begin) {
          out.reserve(static_cast<std::size_t>(end - begin));
          for (long long index = begin; index < end; ++index) {
            out.push_back(target.array[static_cast<std::size_t>(index)]);
          }
        }
        return Value::Array(std::move(out));
      }
      Fail("script_error", "slice() argument 1 must be a string or an array");
    }
    if (name == "pad" || name == "padStart" || name == "padEnd") {
      const Value& value = args[0];
      if (value.kind != Value::Kind::String &&
          value.kind != Value::Kind::Number) {
        Fail("script_error",
             name + "() argument 1 must be a string or a number");
      }
      const std::string text = ToString(value);
      const long long width = IntegerArg(args, 1, name, 0, 64);
      std::string fill = "0";
      if (args.size() > 2) {
        fill = StringArg(args, 2, name);
        if (fill.empty()) {
          Fail("script_error", name + "() fill text must not be empty");
        }
      }
      const std::vector<Utf8Char> text_chars = DecodeUtf8(text);
      if (static_cast<long long>(text_chars.size()) >= width) {
        return MakeStringValue(text);
      }
      const std::vector<Utf8Char> fill_chars = DecodeUtf8(fill);
      const long long need = width - static_cast<long long>(text_chars.size());
      std::string padding;
      while (static_cast<long long>(DecodeUtf8(padding).size()) < need) {
        padding += fill;
      }
      const std::vector<Utf8Char> padding_chars = DecodeUtf8(padding);
      if (static_cast<long long>(padding_chars.size()) > need) {
        padding = padding.substr(
            0, padding_chars[static_cast<std::size_t>(need)].offset);
      }
      if (name == "padEnd") {
        return MakeStringValue(text + padding);
      }
      return MakeStringValue(padding + text);
    }
    if (name == "repeat") {
      const std::string text = StringArg(args, 0, name);
      const long long count = IntegerArg(args, 1, name, 0, 64);
      if (!text.empty() &&
          text.size() * static_cast<std::size_t>(count) >
              limits_.max_string_length) {
        Fail("script_too_complex",
             "repeat() result exceeds the sandbox string limit");
      }
      std::string out;
      out.reserve(text.size() * static_cast<std::size_t>(count));
      for (long long index = 0; index < count; ++index) {
        out += text;
      }
      return MakeStringValue(std::move(out));
    }
    if (name == "contains" || name == "startsWith" || name == "endsWith") {
      const std::string text = StringArg(args, 0, name);
      const std::string needle = StringArg(args, 1, name);
      if (name == "contains") {
        return Value::Bool(text.find(needle) != std::string::npos);
      }
      if (name == "startsWith") {
        return Value::Bool(text.rfind(needle, 0) == 0);
      }
      return Value::Bool(needle.size() <= text.size() &&
                         text.compare(text.size() - needle.size(),
                                      needle.size(), needle) == 0);
    }
    if (name == "date") {
      const std::string format =
          args.empty() ? std::string("yyyyMMdd") : StringArg(args, 0, name);
      std::string output;
      std::string message;
      if (!ScriptFormatDate(context_.source, format, output, message)) {
        Fail("script_error", "date() failed: " + message);
      }
      return MakeStringValue(std::move(output));
    }
    if (name == "pinyin") {
      const std::string text = StringArg(args, 0, name);
      const std::string mode =
          args.size() > 1 ? StringArg(args, 1, name) : std::string("full");
      if (mode != "full" && mode != "initials") {
        Fail("script_error",
             "pinyin() mode must be \"full\" or \"initials\"");
      }
      return MakeStringValue(ScriptPinyin(text, mode));
    }
    Fail("script_error", "unknown function '" + name + "'");
  }

  Value Eval(const Expr& expr) {
    struct DepthGuard {
      int& depth;
      explicit DepthGuard(int& value) : depth(value) {
        if (++depth > 256) {
          throw RuntimeError{
              "script_too_complex",
              "script expression nesting exceeded the sandbox limit"};
        }
      }
      ~DepthGuard() { --depth; }
    } guard(eval_depth_);
    switch (expr.kind) {
      case Expr::Kind::Number:
        return Value::Number(expr.number);
      case Expr::Kind::String:
        return Value::String(expr.text);
      case Expr::Kind::Bool:
        return Value::Bool(expr.boolean);
      case Expr::Kind::Null:
        return Value::Null();
      case Expr::Kind::Template: {
        std::string out;
        for (std::size_t index = 0; index < expr.parts.size(); ++index) {
          out += expr.parts[index];
          if (out.size() > limits_.max_string_length) {
            Fail("script_too_complex",
                 "template literal exceeds the sandbox string limit");
          }
          if (index < expr.kids.size()) {
            out += ToString(Eval(*expr.kids[index]));
            if (out.size() > limits_.max_string_length) {
              Fail("script_too_complex",
                   "template literal exceeds the sandbox string limit");
            }
          }
        }
        return Value::String(std::move(out));
      }
      case Expr::Kind::Identifier: {
        const Binding* binding = Find(expr.text);
        if (binding == nullptr) {
          Fail("script_error", "unknown identifier '" + expr.text + "'");
        }
        return binding->value;
      }
      case Expr::Kind::Array: {
        std::vector<Value> elements;
        for (const auto& kid : expr.kids) {
          if (elements.size() >= limits_.max_array_length) {
            Fail("script_too_complex",
                 "array exceeds the sandbox limit of " +
                     std::to_string(limits_.max_array_length) + " elements");
          }
          elements.push_back(Eval(*kid));
        }
        return Value::Array(std::move(elements));
      }
      case Expr::Kind::Unary: {
        const Value operand = Eval(*expr.kids[0]);
        if (expr.text == "!") {
          return Value::Bool(!Truthy(operand));
        }
        if (expr.text == "-" || expr.text == "+") {
          if (operand.kind != Value::Kind::Number) {
            Fail("script_error",
                 "unary '" + expr.text + "' requires a number");
          }
          return Value::Number(expr.text == "-" ? -operand.number
                                                : operand.number);
        }
        Fail("script_error", "unsupported unary operator '" + expr.text + "'");
      }
      case Expr::Kind::Binary:
        return EvalBinary(expr);
      case Expr::Kind::Logical: {
        const Value left = Eval(*expr.kids[0]);
        if (expr.text == "&&") {
          if (!Truthy(left)) {
            return left;
          }
          return Eval(*expr.kids[1]);
        }
        if (Truthy(left)) {
          return left;
        }
        return Eval(*expr.kids[1]);
      }
      case Expr::Kind::Conditional:
        return Truthy(Eval(*expr.kids[0])) ? Eval(*expr.kids[1])
                                           : Eval(*expr.kids[2]);
      case Expr::Kind::Assign: {
        const Expr& target = *expr.kids[0];
        Value value = Eval(*expr.kids[1]);
        Binding* binding = Find(target.text);
        if (binding == nullptr) {
          Fail("script_error",
               "assignment to undeclared variable '" + target.text + "'");
        }
        if (binding->is_const) {
          Fail("script_error",
               "cannot assign to constant '" + target.text + "'");
        }
        if (expr.text != "=") {
          value = ApplyBinary(expr.text.substr(0, expr.text.size() - 1),
                              binding->value, value);
        }
        binding->value = std::move(value);
        return binding->value;
      }
      case Expr::Kind::Update: {
        const Expr& target = *expr.kids[0];
        Binding* binding = Find(target.text);
        if (binding == nullptr) {
          Fail("script_error",
               "update of undeclared variable '" + target.text + "'");
        }
        if (binding->is_const) {
          Fail("script_error",
               "cannot update constant '" + target.text + "'");
        }
        if (binding->value.kind != Value::Kind::Number) {
          Fail("script_error",
               "operator '" + expr.text + "' requires a number");
        }
        const double old_value = binding->value.number;
        const double new_value =
            expr.text == "++" ? old_value + 1.0 : old_value - 1.0;
        binding->value = Value::Number(new_value);
        return Value::Number(expr.boolean ? new_value : old_value);
      }
      case Expr::Kind::Call: {
        std::vector<Value> args;
        args.reserve(expr.kids.size());
        for (const auto& kid : expr.kids) {
          args.push_back(Eval(*kid));
        }
        return CallFunction(expr.text, args);
      }
      case Expr::Kind::Member: {
        const Value object = Eval(*expr.kids[0]);
        if (expr.text != "length") {
          Fail("script_error",
               "property access is limited to .length on strings and arrays");
        }
        if (object.kind == Value::Kind::String) {
          return Value::Number(
              static_cast<double>(DecodeUtf8(object.string).size()));
        }
        if (object.kind == Value::Kind::Array) {
          return Value::Number(static_cast<double>(object.array.size()));
        }
        Fail("script_error",
             "'.length' is only available on strings and arrays");
      }
      case Expr::Kind::Index: {
        const Value object = Eval(*expr.kids[0]);
        const Value index = Eval(*expr.kids[1]);
        if (index.kind != Value::Kind::Number) {
          Fail("script_error", "index must be a number");
        }
        if (!std::isfinite(index.number)) {
          Fail("script_error", "index must be a finite number");
        }
        const long long position =
            static_cast<long long>(std::trunc(index.number));
        if (object.kind == Value::Kind::String) {
          const std::vector<Utf8Char> chars = DecodeUtf8(object.string);
          if (position < 0 ||
              position >= static_cast<long long>(chars.size())) {
            return Value::String("");
          }
          const Utf8Char& entry = chars[static_cast<std::size_t>(position)];
          return Value::String(
              object.string.substr(entry.offset, entry.length));
        }
        if (object.kind == Value::Kind::Array) {
          if (position < 0 ||
              position >= static_cast<long long>(object.array.size())) {
            return Value::Null();
          }
          return object.array[static_cast<std::size_t>(position)];
        }
        Fail("script_error",
             "index access is only available on strings and arrays");
      }
    }
    Fail("script_error", "unsupported expression");
  }

  void ExecStmt(const Stmt& stmt) {
    Tick();
    switch (stmt.kind) {
      case Stmt::Kind::Empty:
        return;
      case Stmt::Kind::Expr:
        if (stmt.expr) {
          (void)Eval(*stmt.expr);
        }
        return;
      case Stmt::Kind::Let: {
        Value value = stmt.expr ? Eval(*stmt.expr) : Value::Null();
        scopes_.back()[stmt.name] = Binding{std::move(value), stmt.is_const};
        return;
      }
      case Stmt::Kind::Block: {
        scopes_.emplace_back();
        try {
          for (const auto& child : stmt.statements) {
            ExecStmt(*child);
          }
        } catch (...) {
          scopes_.pop_back();
          throw;
        }
        scopes_.pop_back();
        return;
      }
      case Stmt::Kind::If:
        if (Truthy(Eval(*stmt.expr))) {
          ExecStmt(*stmt.body);
        } else if (stmt.else_branch) {
          ExecStmt(*stmt.else_branch);
        }
        return;
      case Stmt::Kind::While:
        for (;;) {
          if (!Truthy(Eval(*stmt.expr))) {
            break;
          }
          try {
            ExecStmt(*stmt.body);
          } catch (const BreakSignal&) {
            break;
          } catch (const ContinueSignal&) {
            continue;
          }
        }
        return;
      case Stmt::Kind::For: {
        scopes_.emplace_back();
        try {
          if (stmt.init) {
            ExecStmt(*stmt.init);
          }
          for (;;) {
            if (stmt.expr && !Truthy(Eval(*stmt.expr))) {
              break;
            }
            try {
              ExecStmt(*stmt.body);
            } catch (const BreakSignal&) {
              break;
            } catch (const ContinueSignal&) {
              // Fall through to the update expression, like JavaScript.
            }
            if (stmt.update) {
              (void)Eval(*stmt.update);
            }
            Tick();
          }
        } catch (...) {
          scopes_.pop_back();
          throw;
        }
        scopes_.pop_back();
        return;
      }
      case Stmt::Kind::Return:
        throw ReturnSignal{stmt.expr ? Eval(*stmt.expr) : Value::Null()};
      case Stmt::Kind::Break:
        throw BreakSignal{};
      case Stmt::Kind::Continue:
        throw ContinueSignal{};
    }
  }

  const ScriptContext& context_;
  const ScriptLimits& limits_;
  std::chrono::steady_clock::time_point start_;
  long long steps_ = 0;
  int eval_depth_ = 0;
  std::vector<std::unordered_map<std::string, Binding>> scopes_;
};

// ---------------------------------------------------------------------------
// Limit configuration
// ---------------------------------------------------------------------------

ScriptLimits ClampLimits(ScriptLimits limits) {
  limits.timeout_ms = std::clamp(limits.timeout_ms, 1, kHardMaxTimeoutMs);
  limits.max_steps = std::clamp(limits.max_steps, 1, kHardMaxSteps);
  limits.max_source_length =
      std::clamp<std::size_t>(limits.max_source_length, 16, kHardMaxSource);
  limits.max_input_length =
      std::clamp<std::size_t>(limits.max_input_length, 16, kHardMaxInput);
  limits.max_output_length =
      std::clamp<std::size_t>(limits.max_output_length, 1, kHardMaxOutput);
  limits.max_string_length =
      std::clamp<std::size_t>(limits.max_string_length, 16, kHardMaxString);
  limits.max_array_length =
      std::clamp<std::size_t>(limits.max_array_length, 1, kHardMaxArray);
  limits.max_depth =
      std::clamp<std::size_t>(limits.max_depth, 4, kHardMaxDepth);
  return limits;
}

ScriptLimits g_limits = DefaultScriptLimits();
std::mutex g_limits_mutex;

bool CheckInputLength(const std::string& value, const char* label,
                      const ScriptLimits& limits, ScriptOutcome& outcome) {
  if (value.size() > limits.max_input_length) {
    outcome.code = "script_too_complex";
    outcome.message = std::string("script input '") + label +
                      "' exceeds the sandbox limit of " +
                      std::to_string(limits.max_input_length) + " bytes";
    return false;
  }
  return true;
}

}  // namespace

const ScriptLimits& DefaultScriptLimits() {
  static const ScriptLimits kDefaults;
  return kDefaults;
}

ScriptLimits CurrentScriptLimits() {
  std::lock_guard<std::mutex> lock(g_limits_mutex);
  return g_limits;
}

void SetScriptLimits(const ScriptLimits& limits) {
  std::lock_guard<std::mutex> lock(g_limits_mutex);
  g_limits = ClampLimits(limits);
}

void ResetScriptLimits() {
  std::lock_guard<std::mutex> lock(g_limits_mutex);
  g_limits = DefaultScriptLimits();
}

bool ValidateScript(const std::string& source, std::string& code,
                    std::string& message) {
  code.clear();
  message.clear();
  const ScriptLimits limits = DefaultScriptLimits();
  if (source.empty()) {
    code = "invalid_script";
    message = "script must not be empty";
    return false;
  }
  if (source.size() > limits.max_source_length) {
    code = "invalid_script";
    message = "script is too long (max " +
              std::to_string(limits.max_source_length) + " bytes)";
    return false;
  }
  try {
    Lexer lexer(source);
    Parser parser(lexer, limits);
    std::vector<std::unique_ptr<Stmt>> program = parser.ParseProgram();
    if (program.empty()) {
      code = "invalid_script";
      message = "script must contain a return statement";
      return false;
    }
    Validator validator(limits);
    validator.ValidateProgram(program);
    return true;
  } catch (const ParseError& error) {
    code = "invalid_script";
    message = error.message;
    return false;
  } catch (const std::bad_alloc&) {
    code = "script_too_complex";
    message = "script is too complex to validate";
    return false;
  } catch (const std::exception& error) {
    code = "invalid_script";
    message = std::string("script validation failed: ") + error.what();
    return false;
  } catch (...) {
    code = "invalid_script";
    message = "script validation failed";
    return false;
  }
}

ScriptOutcome RunScript(const std::string& source, const ScriptContext& context,
                        const ScriptLimits& limits) {
  const ScriptLimits effective = ClampLimits(limits);
  ScriptOutcome outcome;
  try {
    if (source.empty()) {
      outcome.code = "invalid_script";
      outcome.message = "script must not be empty";
      return outcome;
    }
    if (source.size() > effective.max_source_length) {
      outcome.code = "invalid_script";
      outcome.message = "script is too long (max " +
                        std::to_string(effective.max_source_length) +
                        " bytes)";
      return outcome;
    }
    if (!CheckInputLength(context.name, "name", effective, outcome) ||
        !CheckInputLength(context.ext, "ext", effective, outcome) ||
        !CheckInputLength(context.full, "full", effective, outcome) ||
        !CheckInputLength(context.parent, "parent", effective, outcome)) {
      return outcome;
    }
    Lexer lexer(source);
    Parser parser(lexer, effective);
    std::vector<std::unique_ptr<Stmt>> program = parser.ParseProgram();
    if (program.empty()) {
      outcome.code = "invalid_script";
      outcome.message = "script must contain a return statement";
      return outcome;
    }
    Validator validator(effective);
    validator.ValidateProgram(program);
    Interpreter interpreter(context, effective);
    const Value result = interpreter.Run(program);
    if (result.kind != Value::Kind::String) {
      outcome.code = "script_error";
      outcome.message = "script must return a string";
      return outcome;
    }
    if (result.string.empty()) {
      outcome.code = "script_error";
      outcome.message = "script returned an empty name";
      return outcome;
    }
    if (result.string.size() > effective.max_output_length) {
      outcome.code = "script_too_complex";
      outcome.message = "script output exceeds the sandbox limit of " +
                        std::to_string(effective.max_output_length) +
                        " bytes";
      return outcome;
    }
    outcome.ok = true;
    outcome.output = result.string;
  } catch (const ParseError& error) {
    outcome.code = "invalid_script";
    outcome.message = error.message;
  } catch (const RuntimeError& error) {
    outcome.code = error.code.empty() ? "script_error" : error.code;
    outcome.message = error.message;
  } catch (const std::bad_alloc&) {
    outcome.code = "script_too_complex";
    outcome.message = "script exceeded the sandbox memory budget";
  } catch (const std::exception& error) {
    outcome.code = "script_error";
    outcome.message = std::string("script failed: ") + error.what();
  } catch (...) {
    outcome.code = "script_error";
    outcome.message = "script failed";
  }
  return outcome;
}

ScriptOutcome RunScript(const std::string& source,
                        const ScriptContext& context) {
  return RunScript(source, context, CurrentScriptLimits());
}

std::vector<std::string> ScriptFunctionNames() {
  std::vector<std::string> names;
  names.reserve(FunctionSpecs().size());
  for (const auto& entry : FunctionSpecs()) {
    names.push_back(entry.first);
  }
  std::sort(names.begin(), names.end());
  return names;
}

std::string ScriptSubsetSummary() {
  return "RenameHub restricted script subset (NOT full JavaScript):\n"
         "  statements : let/const/var, if/else, while, for(;;), break, "
         "continue, return, blocks\n"
         "  expressions: numbers, strings, booleans, null, template literals "
         "with ${...}, arrays, + - * / %, !, && ||, comparisons, ?:, "
         "= += -=, ++ --, .length, [index]\n"
         "  host calls : name(), ext(), full(), parent(), index(), isDir(), "
         "lower(), upper(), title(), capitalize(), trim(), trimStart(), "
         "trimEnd(), replace(), replaceFirst(), regex(), split(), join(), "
         "slice(), pad(), padStart(), padEnd(), repeat(), contains(), "
         "startsWith(), endsWith(), date(), pinyin()\n"
         "  unsupported: eval, Function, require, process, fetch, new, this, "
         "function/arrow/class declarations, objects, prototype access, "
         "dynamic property access, imports, try/catch, regex literals\n"
         "  limits     : 50 ms wall clock, 10000 steps, 4096-byte source, "
         "1024-byte input/output, 4096-byte strings, 256-element arrays, "
         "32-level nesting\n"
         "  return     : a non-empty string containing the complete new file "
         "name; use ext() to keep the original extension";
}

}  // namespace rh
