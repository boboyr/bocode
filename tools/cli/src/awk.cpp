// awk.cpp - a small, self-contained POSIX-awk subset for zcli.
//
// Supported: -F, -v, -f, BEGIN/END, pattern/action rules, fields, print,
// printf, arithmetic/logic/comparison operators, regex matching, associative
// arrays with for-in, if/while/do/for, next/exit, and the usual string and
// math builtins.
//
// Deliberately omitted: user-defined functions, getline, output redirection,
// range patterns (expr1, expr2), multi-dimensional SUBSEP magic beyond
// a[i,j] keys, and the %c/%* corner cases of printf.
//
// Only C++17 + POSIX; output goes through zc::wr().
#include "common.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <vector>

extern char** environ;

namespace {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------
struct AwkError {
  std::string msg;
  explicit AwkError(std::string m) : msg(std::move(m)) {}
};

[[noreturn]] void fail(const std::string& m) { throw AwkError(m); }

// ---------------------------------------------------------------------------
// Values
//
// awk values are dual-natured: a number, a string, or a string that also
// looks like a number ("strnum", which is how input fields behave).  Keeping
// that distinction lets `$1 == 5` and `$1 == "x"` both do the right thing.
// ---------------------------------------------------------------------------
struct Value {
  enum Tag { UNINIT, NUM, STR, STRNUM };
  Tag tag = UNINIT;
  double n = 0;
  std::string s;
};

Value vnum(double d) {
  Value v;
  v.tag = Value::NUM;
  v.n = d;
  return v;
}
Value vstr(std::string x) {
  Value v;
  v.tag = Value::STR;
  v.s = std::move(x);
  return v;
}
Value vstrnum(std::string x) {
  Value v;
  v.tag = Value::STRNUM;
  v.s = std::move(x);
  return v;
}

bool looks_numeric(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' ||
                   s[b] == '\r' || s[b] == '\f' || s[b] == '\v'))
    b++;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' ||
                   s[e - 1] == '\r' || s[e - 1] == '\f' || s[e - 1] == '\v'))
    e--;
  if (b >= e) return false;
  char c = s[b];
  if (!(std::isdigit((unsigned char)c) || c == '.' || c == '+' || c == '-'))
    return false;
  std::string t = s.substr(b, e - b);
  char* end = nullptr;
  std::strtod(t.c_str(), &end);
  return end && *end == '\0' && end != t.c_str();
}

double to_num(const Value& v) {
  switch (v.tag) {
    case Value::NUM:
      return v.n;
    case Value::UNINIT:
      return 0.0;
    default: {
      const char* p = v.s.c_str();
      char* end = nullptr;
      double d = std::strtod(p, &end);
      return end == p ? 0.0 : d;
    }
  }
}

bool truthy(const Value& v) {
  switch (v.tag) {
    case Value::UNINIT:
      return false;
    case Value::NUM:
      return v.n != 0.0;
    case Value::STRNUM:
      return to_num(v) != 0.0;
    default:
      return !v.s.empty();
  }
}

// Format a number the way awk prints it: integral values come out without a
// decimal point, everything else uses OFMT/CONVFMT.
bool valid_num_fmt(const std::string& f) {
  if (f.size() < 2 || f.size() > 32 || f[0] != '%') return false;
  char c = f.back();
  if (!(c == 'f' || c == 'e' || c == 'E' || c == 'g' || c == 'G'))
    return false;
  for (size_t i = 1; i + 1 < f.size(); i++) {
    if (!std::strchr("-+ #0.0123456789", f[i])) return false;
  }
  return true;
}

std::string conv_num(double d, const std::string& fmt) {
  if (std::isnan(d)) return "nan";
  if (std::isinf(d)) return d < 0 ? "-inf" : "inf";
  if (d == 0.0) return "0";  // also normalizes -0
  // Exact integers up to 2^53 are printed without exponent notation.
  if (d == std::trunc(d) && d >= -9007199254740992.0 &&
      d <= 9007199254740992.0) {
    char b[64];
    std::snprintf(b, sizeof b, "%.0f", d);
    return std::string(b);
  }
  std::string f = valid_num_fmt(fmt) ? fmt : "%.6g";
  char b[512];
  int n = std::snprintf(b, sizeof b, f.c_str(), d);
  if (n < 0) return std::string();
  if ((size_t)n < sizeof b) return std::string(b, (size_t)n);
  std::string big((size_t)n + 1, '\0');
  std::snprintf(&big[0], big.size(), f.c_str(), d);
  big.resize((size_t)n);
  return big;
}

// ---------------------------------------------------------------------------
// Regular expressions (POSIX ERE)
// ---------------------------------------------------------------------------
std::regex& re_for(const std::string& pat) {
  static std::map<std::string, std::regex> cache;
  auto it = cache.find(pat);
  if (it != cache.end()) return it->second;
  try {
    std::regex r(pat, std::regex::extended);
    auto res = cache.emplace(pat, std::move(r));
    return res.first->second;
  } catch (const std::regex_error& e) {
    fail("invalid regular expression '" + pat + "': " + e.what());
  }
}

bool re_search(const std::string& pat, const std::string& s) {
  return std::regex_search(s, re_for(pat));
}

// ---------------------------------------------------------------------------
// AST
// ---------------------------------------------------------------------------
struct Node;
using NP = std::unique_ptr<Node>;

enum NKind {
  N_NUM,
  N_STR,
  N_REGEX,
  N_VAR,
  N_FIELD,
  N_INDEX,
  N_ASSIGN,
  N_BIN,
  N_UNARY,
  N_INC,
  N_TERN,
  N_CALL,
  N_MATCH,
  N_IN
};

enum BinOp {
  B_ADD,
  B_SUB,
  B_MUL,
  B_DIV,
  B_MOD,
  B_POW,
  B_CONCAT,
  B_EQ,
  B_NE,
  B_LT,
  B_LE,
  B_GT,
  B_GE,
  B_AND,
  B_OR
};

enum UnOp { U_NOT, U_NEG, U_POS };

struct Node {
  NKind k = N_NUM;
  int line = 0;
  double num = 0;
  int op = 0;
  int flags = 0;
  std::string str;
  NP a, b, c;
  std::vector<NP> args;
};

struct Stmt;
using SP = std::unique_ptr<Stmt>;

enum SKind {
  S_BLOCK,
  S_EXPR,
  S_PRINT,
  S_PRINTF,
  S_IF,
  S_WHILE,
  S_DO,
  S_FOR,
  S_FORIN,
  S_NEXT,
  S_BREAK,
  S_CONTINUE,
  S_EXIT,
  S_DELETE
};

struct Stmt {
  SKind k = S_BLOCK;
  int line = 0;
  NP expr, expr2, expr3;
  std::vector<NP> args;
  std::vector<SP> body;
  SP s1, s2;
  std::string name, name2;
};

struct Rule {
  int kind = 0;  // 0 = main, 1 = BEGIN, 2 = END
  NP pat;
  SP act;
  int line = 0;
};

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------
enum {
  T_EOF,
  T_NL,
  T_NUM,
  T_STR,
  T_RE,
  T_NAME,
  T_KW,
  T_OP
};

struct Token {
  int t = T_EOF;
  std::string s;
  double num = 0;
  int line = 1;
};

bool is_keyword(const std::string& s) {
  static const char* kws[] = {
      "BEGIN", "END",  "function", "print", "printf", "if",     "else",
      "while", "for",  "do",       "in",    "next",   "exit",   "delete",
      "break", "continue", "return", "getline"};
  for (const char* k : kws)
    if (s == k) return true;
  return false;
}

bool starts_operand(const Token& t) {
  switch (t.t) {
    case T_NUM:
    case T_STR:
    case T_RE:
    case T_NAME:
      return true;
    case T_OP:
      return t.s == "(" || t.s == "$" || t.s == "!" || t.s == "-" ||
             t.s == "+" || t.s == "++" || t.s == "--";
    default:
      return false;
  }
}

// Escapes inside a /regex/ literal: only the ones awk actually interprets,
// while leaving the rest (\. \[ ...) for the regex engine.
std::string regex_unescape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      out += s[i];
      continue;
    }
    char c = s[i + 1];
    switch (c) {
      case 'n':
        out += '\n';
        i++;
        break;
      case 't':
        out += '\t';
        i++;
        break;
      case 'r':
        out += '\r';
        i++;
        break;
      case 'f':
        out += '\f';
        i++;
        break;
      case 'v':
        out += '\v';
        i++;
        break;
      case 'a':
        out += '\a';
        i++;
        break;
      case '/':
        out += '/';
        i++;
        break;
      default:
        out += '\\';
        out += c;
        i++;
        break;
    }
  }
  return out;
}

std::vector<Token> lex_program(const std::string& src) {
  std::vector<Token> out;
  size_t i = 0;
  int line = 1;
  bool prev_operand = false;

  auto push = [&](int t, std::string s, double n) {
    Token tk;
    tk.t = t;
    tk.s = std::move(s);
    tk.num = n;
    tk.line = line;
    out.push_back(tk);
    bool operand = (t == T_NUM || t == T_STR || t == T_RE || t == T_NAME);
    if (t == T_OP && (out.back().s == ")" || out.back().s == "]" ||
                      out.back().s == "++" || out.back().s == "--"))
      operand = true;
    prev_operand = operand;
  };

  while (i < src.size()) {
    unsigned char uc = (unsigned char)src[i];
    if (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\f' ||
        src[i] == '\v') {
      i++;
      continue;
    }
    if (src[i] == '\\' && i + 1 < src.size() && src[i + 1] == '\n') {
      i += 2;
      line++;
      continue;
    }
    if (src[i] == '\n') {
      push(T_NL, "\n", 0);
      i++;
      line++;
      prev_operand = false;
      continue;
    }
    if (src[i] == '#') {
      while (i < src.size() && src[i] != '\n') i++;
      continue;
    }
    if (std::isdigit(uc) ||
        (src[i] == '.' && i + 1 < src.size() &&
         std::isdigit((unsigned char)src[i + 1]))) {
      size_t st = i;
      while (i < src.size() && std::isdigit((unsigned char)src[i])) i++;
      if (i < src.size() && src[i] == '.') {
        i++;
        while (i < src.size() && std::isdigit((unsigned char)src[i])) i++;
      }
      if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
        size_t save = i;
        i++;
        if (i < src.size() && (src[i] == '+' || src[i] == '-')) i++;
        if (i < src.size() && std::isdigit((unsigned char)src[i])) {
          while (i < src.size() && std::isdigit((unsigned char)src[i])) i++;
        } else {
          i = save;
        }
      }
      std::string num = src.substr(st, i - st);
      push(T_NUM, num, std::strtod(num.c_str(), nullptr));
      continue;
    }
    if (src[i] == '"') {
      i++;
      std::string raw;
      while (i < src.size() && src[i] != '"') {
        if (src[i] == '\\' && i + 1 < src.size()) {
          raw += src[i];
          raw += src[i + 1];
          i += 2;
          continue;
        }
        if (src[i] == '\n') fail("newline in string literal at line " +
                                 std::to_string(line));
        raw += src[i];
        i++;
      }
      if (i >= src.size()) fail("unterminated string literal");
      i++;  // closing quote
      push(T_STR, zc::unescape(raw, true), 0);
      continue;
    }
    if (src[i] == '/' && !prev_operand) {
      i++;
      std::string raw;
      bool in_bracket = false;
      bool closed = false;
      int bracket_state = 0;  // 1: just '['; 2: '[^'; 3: inside
      while (i < src.size()) {
        char c = src[i];
        if (c == '\\' && i + 1 < src.size()) {
          raw += c;
          raw += src[i + 1];
          i += 2;
          continue;
        }
        if (c == '\n') fail("newline in regular expression at line " +
                            std::to_string(line));
        if (!in_bracket && c == '[') {
          in_bracket = true;
          bracket_state = 1;
          raw += c;
          i++;
          continue;
        }
        if (in_bracket) {
          if (c == ']') {
            if (bracket_state == 1 || bracket_state == 2) {
              // first ']' in a bracket expression is a literal
              raw += c;
              i++;
              bracket_state = 3;
              continue;
            }
            in_bracket = false;
            raw += c;
            i++;
            continue;
          }
          if (bracket_state == 1 && c == '^') {
            bracket_state = 2;
            raw += c;
            i++;
            continue;
          }
          bracket_state = 3;
          raw += c;
          i++;
          continue;
        }
        if (c == '/') {
          i++;
          closed = true;
          break;
        }
        raw += c;
        i++;
      }
      if (!closed)
        fail("unterminated regular expression at line " +
             std::to_string(line));
      push(T_RE, regex_unescape(raw), 0);
      continue;
    }
    if (std::isalpha(uc) || src[i] == '_') {
      size_t st = i;
      while (i < src.size() &&
             (std::isalnum((unsigned char)src[i]) || src[i] == '_'))
        i++;
      std::string word = src.substr(st, i - st);
      push(is_keyword(word) ? T_KW : T_NAME, word, 0);
      continue;
    }

    // Operators, longest match first.
    static const char* ops2[] = {"&&", "||", "!~", "==", "!=", "<=", ">=",
                                 "+=", "-=", "*=", "/=", "%=", "^=", "++",
                                 "--", ">>"};
    bool matched = false;
    if (i + 1 < src.size()) {
      std::string two = src.substr(i, 2);
      for (const char* o : ops2) {
        if (two == o) {
          push(T_OP, o, 0);
          i += 2;
          matched = true;
          break;
        }
      }
    }
    if (matched) continue;
    static const char singles[] = "+-*/%^!~<>=?:;,.(){}[]$|";
    if (std::strchr(singles, src[i])) {
      push(T_OP, std::string(1, src[i]), 0);
      i++;
      continue;
    }
    fail(std::string("unexpected character '") + src[i] + "' at line " +
         std::to_string(line));
  }
  push(T_EOF, "", 0);
  return out;
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------
struct Parser {
  std::vector<Token> toks;
  size_t p = 0;
  bool no_redir = false;  // inside a print/printf argument list

  explicit Parser(std::vector<Token> t) : toks(std::move(t)) {}

  const Token& cur() const { return toks[p]; }
  const Token& peek(size_t k = 1) const {
    size_t q = p + k;
    return q < toks.size() ? toks[q] : toks.back();
  }
  bool eof() const { return cur().t == T_EOF; }
  bool op(const char* s) const { return cur().t == T_OP && cur().s == s; }
  bool kw(const char* s) const { return cur().t == T_KW && cur().s == s; }
  void advance() {
    if (p + 1 < toks.size()) p++;
  }
  [[noreturn]] void perr(const std::string& m) const {
    throw AwkError("syntax error at line " + std::to_string(cur().line) + ": " +
                   m);
  }
  void need_op(const char* s) {
    if (!op(s))
      perr(std::string("expected '") + s + "' but found '" + describe() + "'");
    advance();
  }
  std::string describe() const {
    if (cur().t == T_EOF) return "end of program";
    if (cur().t == T_NL) return "newline";
    return cur().s;
  }
  void skip_nl() {
    while (cur().t == T_NL) advance();
  }
  void skip_seps() {
    while (cur().t == T_NL || op(";")) advance();
  }
  bool stmt_end() const {
    return eof() || cur().t == T_NL || op(";") || op("}");
  }
  bool lvalue(const NP& n) const {
    return n && (n->k == N_VAR || n->k == N_INDEX || n->k == N_FIELD);
  }
  // True when the '(' at the cursor contains a top-level comma, i.e. it is a
  // parenthesised argument list (printf("%d", x)) rather than a grouped
  // expression (print (a) (b)).
  bool paren_comma_ahead() const {
    int depth = 0;
    for (size_t q = p; q < toks.size(); q++) {
      const Token& t = toks[q];
      if (t.t == T_EOF) return false;
      if (t.t != T_OP) continue;
      if (t.s == "(") {
        depth++;
      } else if (t.s == ")") {
        depth--;
        if (depth == 0) return false;
      } else if (t.s == "," && depth == 1) {
        return true;
      }
    }
    return false;
  }

  NP mk(NKind k, int line) {
    auto n = std::make_unique<Node>();
    n->k = k;
    n->line = line;
    return n;
  }

  // -- program -------------------------------------------------------------
  std::vector<Rule> parse_program() {
    std::vector<Rule> rules;
    skip_seps();
    while (!eof()) {
      size_t before = p;
      Rule r;
      r.line = cur().line;
      if (kw("BEGIN") || kw("END")) {
        r.kind = kw("BEGIN") ? 1 : 2;
        advance();
        skip_nl();
        if (!op("{")) perr("expected '{' after BEGIN/END");
        r.act = parse_block();
      } else {
        if (!op("{")) {
          r.pat = parse_expr();
          skip_nl();
        }
        if (op("{")) r.act = parse_block();
      }
      rules.push_back(std::move(r));
      skip_seps();
      if (p == before) perr("unexpected token '" + describe() + "'");
    }
    return rules;
  }

  SP parse_block() {
    need_op("{");
    auto s = std::make_unique<Stmt>();
    s->k = S_BLOCK;
    skip_seps();
    while (!eof() && !op("}")) {
      size_t before = p;
      s->body.push_back(parse_stmt());
      if (p == before) perr("unexpected token '" + describe() + "'");
      skip_seps();
    }
    need_op("}");
    return s;
  }

  SP parse_stmt() {
    if (op("{")) return parse_block();
    if (op(";")) {
      advance();
      auto s = std::make_unique<Stmt>();
      s->k = S_BLOCK;
      return s;
    }
    if (kw("if")) return parse_if();
    if (kw("while")) return parse_while();
    if (kw("do")) return parse_do();
    if (kw("for")) return parse_for();
    if (kw("print") || kw("printf")) return parse_print(kw("printf"));
    if (kw("next")) {
      auto s = std::make_unique<Stmt>();
      s->k = S_NEXT;
      s->line = cur().line;
      advance();
      return s;
    }
    if (kw("break")) {
      auto s = std::make_unique<Stmt>();
      s->k = S_BREAK;
      s->line = cur().line;
      advance();
      return s;
    }
    if (kw("continue")) {
      auto s = std::make_unique<Stmt>();
      s->k = S_CONTINUE;
      s->line = cur().line;
      advance();
      return s;
    }
    if (kw("exit")) {
      auto s = std::make_unique<Stmt>();
      s->k = S_EXIT;
      s->line = cur().line;
      advance();
      if (!stmt_end()) s->expr = parse_expr();
      return s;
    }
    if (kw("delete")) {
      auto s = std::make_unique<Stmt>();
      s->k = S_DELETE;
      s->line = cur().line;
      advance();
      if (cur().t != T_NAME) perr("expected array name after 'delete'");
      s->name = cur().s;
      advance();
      if (op("[")) {
        advance();
        skip_nl();
        if (!op("]")) {
          s->args.push_back(parse_expr());
          while (op(",")) {
            advance();
            skip_nl();
            s->args.push_back(parse_expr());
          }
        }
        skip_nl();
        need_op("]");
      }
      return s;
    }
    if (kw("function") || kw("return") || kw("getline"))
      perr("'" + cur().s + "' is not supported");

    auto s = std::make_unique<Stmt>();
    s->k = S_EXPR;
    s->line = cur().line;
    s->expr = parse_expr();
    return s;
  }

  SP parse_if() {
    auto s = std::make_unique<Stmt>();
    s->k = S_IF;
    s->line = cur().line;
    advance();
    need_op("(");
    skip_nl();
    s->expr = parse_expr();
    skip_nl();
    need_op(")");
    skip_nl();
    s->s1 = parse_stmt();
    size_t save = p;
    skip_seps();
    if (kw("else")) {
      advance();
      skip_nl();
      s->s2 = parse_stmt();
    } else {
      p = save;
    }
    return s;
  }

  SP parse_while() {
    auto s = std::make_unique<Stmt>();
    s->k = S_WHILE;
    s->line = cur().line;
    advance();
    need_op("(");
    skip_nl();
    s->expr = parse_expr();
    skip_nl();
    need_op(")");
    skip_nl();
    s->s1 = parse_stmt();
    return s;
  }

  SP parse_do() {
    auto s = std::make_unique<Stmt>();
    s->k = S_DO;
    s->line = cur().line;
    advance();
    skip_nl();
    s->s1 = parse_stmt();
    skip_seps();
    if (!kw("while")) perr("expected 'while' after do-body");
    advance();
    need_op("(");
    skip_nl();
    s->expr = parse_expr();
    skip_nl();
    need_op(")");
    return s;
  }

  SP parse_for() {
    auto s = std::make_unique<Stmt>();
    s->line = cur().line;
    advance();
    need_op("(");
    skip_nl();
    if (cur().t == T_NAME && peek().t == T_KW && peek().s == "in") {
      s->k = S_FORIN;
      s->name = cur().s;
      advance();
      advance();
      if (cur().t != T_NAME) perr("expected array name after 'in'");
      s->name2 = cur().s;
      advance();
      skip_nl();
      need_op(")");
      skip_nl();
      s->s1 = parse_stmt();
      return s;
    }
    s->k = S_FOR;
    if (!op(";")) {
      auto init = std::make_unique<Stmt>();
      init->k = S_EXPR;
      init->line = cur().line;
      init->expr = parse_expr();
      s->s1 = std::move(init);
    }
    need_op(";");
    skip_nl();
    if (!op(";")) s->expr = parse_expr();
    need_op(";");
    skip_nl();
    if (!op(")")) s->expr3 = parse_expr();
    need_op(")");
    skip_nl();
    s->s2 = parse_stmt();
    return s;
  }

  SP parse_print(bool is_printf) {
    auto s = std::make_unique<Stmt>();
    s->k = is_printf ? S_PRINTF : S_PRINT;
    s->line = cur().line;
    advance();
    bool saved = no_redir;
    no_redir = true;
    if (!stmt_end()) {
      if (op("(") && paren_comma_ahead()) {
        advance();
        skip_nl();
        s->args.push_back(parse_expr());
        while (op(",")) {
          advance();
          skip_nl();
          s->args.push_back(parse_expr());
        }
        skip_nl();
        need_op(")");
      } else {
        s->args.push_back(parse_expr());
        while (op(",")) {
          advance();
          skip_nl();
          s->args.push_back(parse_expr());
        }
      }
    }
    no_redir = saved;
    if (op(">") || op(">>"))
      perr("output redirection is not supported");
    if (is_printf && s->args.empty()) perr("printf: missing format string");
    return s;
  }

  // -- expressions ---------------------------------------------------------
  NP parse_expr() {
    NP l = parse_ternary();
    if (cur().t == T_OP) {
      const std::string& o = cur().s;
      if (o == "=" || o == "+=" || o == "-=" || o == "*=" || o == "/=" ||
          o == "%=" || o == "^=") {
        if (!lvalue(l)) perr("assignment to a non-lvalue");
        int ln = cur().line;
        std::string aop = o;
        advance();
        NP r = parse_expr();
        NP n = mk(N_ASSIGN, ln);
        n->str = aop;
        n->a = std::move(l);
        n->b = std::move(r);
        return n;
      }
    }
    return l;
  }

  NP parse_ternary() {
    NP c = parse_or();
    if (op("?")) {
      int ln = cur().line;
      advance();
      skip_nl();
      NP t = parse_expr();
      skip_nl();
      need_op(":");
      skip_nl();
      NP f = parse_expr();
      NP n = mk(N_TERN, ln);
      n->a = std::move(c);
      n->b = std::move(t);
      n->c = std::move(f);
      return n;
    }
    return c;
  }

  NP parse_or() {
    NP l = parse_and();
    while (op("||")) {
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_and();
      NP n = mk(N_BIN, ln);
      n->op = B_OR;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_and() {
    NP l = parse_in();
    while (op("&&")) {
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_in();
      NP n = mk(N_BIN, ln);
      n->op = B_AND;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_in() {
    NP l = parse_match();
    while (kw("in")) {
      int ln = cur().line;
      advance();
      if (cur().t != T_NAME) perr("expected array name after 'in'");
      NP n = mk(N_IN, ln);
      n->str = cur().s;
      n->a = std::move(l);
      advance();
      l = std::move(n);
    }
    return l;
  }

  NP parse_match() {
    NP l = parse_rel();
    while (op("~") || op("!~")) {
      int ln = cur().line;
      bool neg = op("!~");
      advance();
      skip_nl();
      NP r = parse_rel();
      NP n = mk(N_MATCH, ln);
      n->flags = neg ? 1 : 0;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_rel() {
    NP l = parse_concat();
    for (;;) {
      if (no_redir && (op(">") || op(">>"))) break;
      int bop = -1;
      if (op("==")) bop = B_EQ;
      else if (op("!=")) bop = B_NE;
      else if (op("<")) bop = B_LT;
      else if (op("<=")) bop = B_LE;
      else if (op(">")) bop = B_GT;
      else if (op(">=")) bop = B_GE;
      else break;
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_concat();
      NP n = mk(N_BIN, ln);
      n->op = bop;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_concat() {
    NP l = parse_add();
    while (starts_operand(cur())) {
      int ln = cur().line;
      NP r = parse_add();
      NP n = mk(N_BIN, ln);
      n->op = B_CONCAT;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_add() {
    NP l = parse_mul();
    while (op("+") || op("-")) {
      int bop = op("+") ? B_ADD : B_SUB;
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_mul();
      NP n = mk(N_BIN, ln);
      n->op = bop;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_mul() {
    NP l = parse_unary();
    while (op("*") || op("/") || op("%")) {
      int bop = op("*") ? B_MUL : (op("/") ? B_DIV : B_MOD);
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_unary();
      NP n = mk(N_BIN, ln);
      n->op = bop;
      n->a = std::move(l);
      n->b = std::move(r);
      l = std::move(n);
    }
    return l;
  }

  NP parse_unary() {
    if (op("!")) {
      int ln = cur().line;
      advance();
      NP a = parse_unary();
      NP n = mk(N_UNARY, ln);
      n->op = U_NOT;
      n->a = std::move(a);
      return n;
    }
    if (op("-") || op("+")) {
      int ln = cur().line;
      bool neg = op("-");
      advance();
      NP a = parse_unary();
      NP n = mk(N_UNARY, ln);
      n->op = neg ? U_NEG : U_POS;
      n->a = std::move(a);
      return n;
    }
    if (op("++") || op("--")) {
      int ln = cur().line;
      std::string o = cur().s;
      advance();
      NP a = parse_unary();
      if (!lvalue(a)) perr("'" + o + "' needs an lvalue");
      NP n = mk(N_INC, ln);
      n->str = o;
      n->flags = 1;
      n->a = std::move(a);
      return n;
    }
    return parse_pow();
  }

  NP parse_pow() {
    NP l = parse_postfix();
    if (op("^")) {
      int ln = cur().line;
      advance();
      skip_nl();
      NP r = parse_unary();
      NP n = mk(N_BIN, ln);
      n->op = B_POW;
      n->a = std::move(l);
      n->b = std::move(r);
      return n;
    }
    return l;
  }

  NP parse_postfix() {
    NP l = parse_primary();
    for (;;) {
      if (op("[")) {
        if (l->k != N_VAR) perr("subscript on a non-array");
        NP n = mk(N_INDEX, l->line);
        n->str = l->str;
        advance();
        skip_nl();
        if (!op("]")) {
          n->args.push_back(parse_expr());
          while (op(",")) {
            advance();
            skip_nl();
            n->args.push_back(parse_expr());
          }
        }
        skip_nl();
        need_op("]");
        l = std::move(n);
        continue;
      }
      if (op("++") || op("--")) {
        if (!lvalue(l)) break;
        NP n = mk(N_INC, cur().line);
        n->str = cur().s;
        n->flags = 0;
        n->a = std::move(l);
        advance();
        l = std::move(n);
        continue;
      }
      break;
    }
    return l;
  }

  NP parse_primary() {
    const Token& t = cur();
    if (t.t == T_NUM) {
      NP n = mk(N_NUM, t.line);
      n->num = t.num;
      advance();
      return n;
    }
    if (t.t == T_STR) {
      NP n = mk(N_STR, t.line);
      n->str = t.s;
      advance();
      return n;
    }
    if (t.t == T_RE) {
      NP n = mk(N_REGEX, t.line);
      n->str = t.s;
      advance();
      return n;
    }
    if (t.t == T_OP) {
      if (t.s == "(") {
        advance();
        skip_nl();
        bool saved = no_redir;
        no_redir = false;
        NP e = parse_expr();
        no_redir = saved;
        skip_nl();
        need_op(")");
        return e;
      }
      if (t.s == "$") {
        int ln = t.line;
        advance();
        NP idx = parse_primary();
        NP n = mk(N_FIELD, ln);
        n->a = std::move(idx);
        return n;
      }
      perr("unexpected '" + t.s + "'");
    }
    if (t.t == T_NAME) {
      std::string name = t.s;
      int ln = t.line;
      advance();
      if (op("(")) {
        advance();
        skip_nl();
        NP n = mk(N_CALL, ln);
        n->str = name;
        if (!op(")")) {
          n->args.push_back(parse_expr());
          while (op(",")) {
            advance();
            skip_nl();
            n->args.push_back(parse_expr());
          }
        }
        skip_nl();
        need_op(")");
        if (!is_builtin(name))
          perr("function '" + name + "' is not defined");
        return n;
      }
      if (name == "length") {
        NP n = mk(N_CALL, ln);
        n->str = name;
        return n;
      }
      NP n = mk(N_VAR, ln);
      n->str = name;
      return n;
    }
    if (t.t == T_KW) {
      if (t.s == "getline" || t.s == "function" || t.s == "return")
        perr("'" + t.s + "' is not supported");
      perr("unexpected keyword '" + t.s + "'");
    }
    perr("unexpected token '" + describe() + "'");
  }

  static bool is_builtin(const std::string& n) {
    static const char* b[] = {"length", "substr", "index",  "split",  "gsub",
                              "sub",    "sprintf", "int",   "sqrt",   "sin",
                              "cos",    "exp",     "log",   "toupper", "tolower",
                              "match"};
    for (const char* x : b)
      if (n == x) return true;
    return false;
  }
};

// ---------------------------------------------------------------------------
// String helpers shared by fields and split()
// ---------------------------------------------------------------------------
void split_string(const std::string& s, const std::string& sep, bool force_re,
                  std::vector<std::string>& out) {
  out.clear();
  if (s.empty()) return;
  if (sep == " " && !force_re) {
    size_t i = 0;
    while (i < s.size()) {
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' ||
                              s[i] == '\r' || s[i] == '\f' || s[i] == '\v'))
        i++;
      if (i >= s.size()) break;
      size_t st = i;
      while (i < s.size() && !(s[i] == ' ' || s[i] == '\t' || s[i] == '\n' ||
                               s[i] == '\r' || s[i] == '\f' || s[i] == '\v'))
        i++;
      out.push_back(s.substr(st, i - st));
    }
    return;
  }
  if (sep.empty()) {
    for (char c : s) out.push_back(std::string(1, c));
    return;
  }
  if (sep.size() == 1 && !force_re) {
    size_t st = 0;
    for (size_t i = 0; i <= s.size(); i++) {
      if (i == s.size() || s[i] == sep[0]) {
        out.push_back(s.substr(st, i - st));
        st = i + 1;
      }
    }
    return;
  }
  std::regex& re = re_for(sep);
  size_t pos = 0;
  while (pos <= s.size()) {
    std::smatch m;
    std::string tail = s.substr(pos);
    if (!std::regex_search(tail, m, re)) break;
    size_t ms = pos + (size_t)m.position(0);
    out.push_back(s.substr(pos, ms - pos));
    size_t ml = (size_t)m.length(0);
    if (ml == 0) {
      if (ms < s.size())
        pos = ms + 1;
      else
        pos = s.size() + 1;
    } else {
      pos = ms + ml;
    }
  }
  if (pos <= s.size()) out.push_back(s.substr(pos));
}

std::string expand_repl(const std::string& rep, const std::string& matched) {
  std::string out;
  for (size_t i = 0; i < rep.size(); i++) {
    char c = rep[i];
    if (c == '&') {
      out += matched;
    } else if (c == '\\' && i + 1 < rep.size()) {
      char d = rep[i + 1];
      if (d == '&') {
        out += '&';
        i++;
      } else if (d == '\\') {
        out += '\\';
        i++;
      } else {
        out += '\\';
        out += d;
        i++;
      }
    } else {
      out += c;
    }
  }
  return out;
}

std::string do_subst(const std::string& pat, const std::string& rep,
                     const std::string& src, bool global, int& count) {
  std::regex& re = re_for(pat);
  std::string out;
  size_t pos = 0;
  count = 0;
  while (pos <= src.size()) {
    std::smatch m;
    std::string tail = src.substr(pos);
    if (!std::regex_search(tail, m, re)) break;
    size_t ms = pos + (size_t)m.position(0);
    size_t ml = (size_t)m.length(0);
    out.append(src, pos, ms - pos);
    out += expand_repl(rep, m.str(0));
    count++;
    if (!global) {
      pos = ms + ml;
      out.append(src, pos, std::string::npos);
      return out;
    }
    if (ml == 0) {
      if (ms < src.size()) {
        out += src[ms];
        pos = ms + 1;
      } else {
        pos = src.size() + 1;
      }
    } else {
      pos = ms + ml;
    }
  }
  if (pos <= src.size()) out.append(src, pos, std::string::npos);
  return out;
}

// ---------------------------------------------------------------------------
// Interpreter
// ---------------------------------------------------------------------------
enum Flow { F_OK, F_BREAK, F_CONTINUE, F_NEXT, F_EXIT };

struct Array {
  std::map<std::string, Value> m;
};

struct Lval {
  int kind = 0;  // 0 scalar, 1 array element, 2 field
  std::string name;
  std::string key;
  int idx = 0;
};

struct Interp {
  std::map<std::string, Value> vars;
  std::map<std::string, Array> arrays;
  std::vector<std::string> fld;
  std::vector<std::string> tmp;
  int nf = 0;
  long long nr = 0;
  long long fnr = 0;
  bool exit_called = false;
  int exit_code = 0;

  Interp() {
    fld.push_back(std::string());
    vars["FS"] = vstr(" ");
    vars["OFS"] = vstr(" ");
    vars["ORS"] = vstr("\n");
    vars["OFMT"] = vstr("%.6g");
    vars["CONVFMT"] = vstr("%.6g");
    vars["SUBSEP"] = vstr("\034");
    vars["NR"] = vnum(0);
    vars["FNR"] = vnum(0);
    vars["NF"] = vnum(0);
    vars["FILENAME"] = vstr("");
    vars["RSTART"] = vnum(0);
    vars["RLENGTH"] = vnum(-1);
    if (environ) {
      for (char** e = environ; *e; e++) {
        std::string kv(*e);
        size_t eq = kv.find('=');
        if (eq != std::string::npos)
          arrays["ENVIRON"].m[kv.substr(0, eq)] = vstr(kv.substr(eq + 1));
      }
    }
  }

  Value getv(const std::string& n) const {
    auto it = vars.find(n);
    if (it != vars.end()) return it->second;
    return Value();
  }
  void setv(const std::string& n, const Value& v) { vars[n] = v; }
  std::string svar(const std::string& n) const { return to_s(getv(n)); }

  std::string to_s(const Value& v) const {
    if (v.tag == Value::NUM) return conv_num(v.n, svar("CONVFMT"));
    if (v.tag == Value::UNINIT) return std::string();
    return v.s;
  }
  std::string pr_s(const Value& v) const {
    if (v.tag == Value::NUM) return conv_num(v.n, svar("OFMT"));
    if (v.tag == Value::UNINIT) return std::string();
    return v.s;
  }

  int vcmp(const Value& a, const Value& b) const {
    bool an = a.tag == Value::NUM || a.tag == Value::UNINIT ||
              a.tag == Value::STRNUM;
    bool bn = b.tag == Value::NUM || b.tag == Value::UNINIT ||
              b.tag == Value::STRNUM;
    if (an && bn) {
      double x = to_num(a), y = to_num(b);
      if (x < y) return -1;
      if (x > y) return 1;
      return 0;
    }
    std::string x = to_s(a), y = to_s(b);
    int c = x.compare(y);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
  }

  // -- fields --------------------------------------------------------------
  Value field_val(int i) const {
    if (i < 0) fail("negative field index");
    if (i == 0) {
      if (fld.empty()) return Value();
      return looks_numeric(fld[0]) ? vstrnum(fld[0]) : vstr(fld[0]);
    }
    if (i > nf) return Value();
    const std::string& s = fld[(size_t)i];
    return looks_numeric(s) ? vstrnum(s) : vstr(s);
  }

  void assign_nf(double d) {
    int n = (int)d;
    if (n < 0) n = 0;
    if (n > 1000000) fail("NF value is too large");
    fld.resize((size_t)n + 1);
    nf = n;
    std::string ofs = svar("OFS");
    std::string rec;
    for (int k = 1; k <= nf; k++) {
      if (k > 1) rec += ofs;
      rec += fld[(size_t)k];
    }
    fld[0] = rec;
    vars["NF"] = vnum(nf);
  }

  void set_field(int i, const std::string& s) {
    if (i < 0) fail("negative field index");
    if (i == 0) {
      if (fld.empty()) fld.push_back(std::string());
      fld[0] = s;
      split_string(fld[0], svar("FS"), false, tmp);
      fld.resize(1);
      for (auto& f : tmp) fld.push_back(f);
      nf = (int)tmp.size();
      vars["NF"] = vnum(nf);
      return;
    }
    if ((int)fld.size() <= i) fld.resize((size_t)i + 1);
    fld[(size_t)i] = s;
    if (i > nf) nf = i;
    // Rebuild $0 from the fields using OFS.
    std::string ofs = svar("OFS");
    std::string rec;
    for (int k = 1; k <= nf; k++) {
      if (k > 1) rec += ofs;
      if (k < (int)fld.size()) rec += fld[(size_t)k];
    }
    fld.resize((size_t)nf + 1);
    fld[0] = rec;
    vars["NF"] = vnum(nf);
  }

  void begin_record(const std::string& line) {
    fld.clear();
    fld.push_back(line);
    split_string(line, svar("FS"), false, tmp);
    for (auto& f : tmp) fld.push_back(f);
    nf = (int)tmp.size();
    vars["NF"] = vnum(nf);
    nr++;
    fnr++;
    vars["NR"] = vnum((double)nr);
    vars["FNR"] = vnum((double)fnr);
  }

  std::string make_key(const std::vector<NP>& args) {
    std::string k;
    for (size_t i = 0; i < args.size(); i++) {
      if (i) k += svar("SUBSEP");
      k += to_s(eval(args[i].get()));
    }
    return k;
  }

  // -- lvalues -------------------------------------------------------------
  Lval lval_of(Node* n) {
    Lval r;
    if (n->k == N_VAR) {
      r.kind = 0;
      r.name = n->str;
      return r;
    }
    if (n->k == N_INDEX) {
      r.kind = 1;
      r.name = n->str;
      r.key = make_key(n->args);
      return r;
    }
    if (n->k == N_FIELD) {
      r.kind = 2;
      r.idx = (int)to_num(eval(n->a.get()));
      if (r.idx < 0) fail("negative field index");
      return r;
    }
    fail("invalid assignment target");
  }

  Value get_lval(const Lval& lv) {
    if (lv.kind == 0) return getv(lv.name);
    if (lv.kind == 1) {
      auto it = arrays.find(lv.name);
      if (it == arrays.end()) return Value();
      auto jt = it->second.m.find(lv.key);
      return jt == it->second.m.end() ? Value() : jt->second;
    }
    return field_val(lv.idx);
  }

  void set_lval(const Lval& lv, const Value& v) {
    if (lv.kind == 0) {
      if (lv.name == "NF") {
        assign_nf(to_num(v));
        return;
      }
      setv(lv.name, v);
      return;
    }
    if (lv.kind == 1) {
      arrays[lv.name].m[lv.key] = v;
      return;
    }
    set_field(lv.idx, to_s(v));
  }

  // -- evaluation ----------------------------------------------------------
  Value eval(Node* n) {
    switch (n->k) {
      case N_NUM:
        return vnum(n->num);
      case N_STR:
        return vstr(n->str);
      case N_REGEX: {
        const std::string& s = fld.empty() ? std::string() : fld[0];
        return vnum(re_search(n->str, s) ? 1 : 0);
      }
      case N_VAR:
        return getv(n->str);
      case N_FIELD: {
        int i = (int)to_num(eval(n->a.get()));
        return field_val(i);
      }
      case N_INDEX: {
        std::string key = make_key(n->args);
        auto it = arrays.find(n->str);
        if (it == arrays.end()) return Value();
        auto jt = it->second.m.find(key);
        return jt == it->second.m.end() ? Value() : jt->second;
      }
      case N_ASSIGN: {
        Lval lv = lval_of(n->a.get());
        Value rhs = eval(n->b.get());
        const std::string& o = n->str;
        if (o == "=") {
          set_lval(lv, rhs);
          return rhs;
        }
        Value cur = get_lval(lv);
        double a = to_num(cur), b = to_num(rhs), r = 0;
        if (o == "+=") r = a + b;
        else if (o == "-=") r = a - b;
        else if (o == "*=") r = a * b;
        else if (o == "/=") {
          if (b == 0) fail("division by zero");
          r = a / b;
        } else if (o == "%=") {
          if (b == 0) fail("division by zero");
          r = std::fmod(a, b);
        } else if (o == "^=") {
          r = std::pow(a, b);
        }
        Value nv = vnum(r);
        set_lval(lv, nv);
        return nv;
      }
      case N_INC: {
        Lval lv = lval_of(n->a.get());
        double old = to_num(get_lval(lv));
        double nv = old + (n->str == "++" ? 1.0 : -1.0);
        set_lval(lv, vnum(nv));
        return vnum(n->flags ? nv : old);
      }
      case N_UNARY: {
        if (n->op == U_NOT) return vnum(truthy(eval(n->a.get())) ? 0 : 1);
        double v = to_num(eval(n->a.get()));
        return vnum(n->op == U_NEG ? -v : v);
      }
      case N_BIN:
        return eval_bin(n);
      case N_TERN: {
        if (truthy(eval(n->a.get()))) return eval(n->b.get());
        return eval(n->c.get());
      }
      case N_MATCH: {
        std::string pat = n->b->k == N_REGEX ? n->b->str : to_s(eval(n->b.get()));
        std::string s = to_s(eval(n->a.get()));
        bool m = re_search(pat, s);
        if (n->flags) m = !m;
        return vnum(m ? 1 : 0);
      }
      case N_IN: {
        std::string key = to_s(eval(n->a.get()));
        auto it = arrays.find(n->str);
        if (it == arrays.end()) return vnum(0);
        return vnum(it->second.m.count(key) ? 1 : 0);
      }
      case N_CALL:
        return call(n);
    }
    return Value();
  }

  Value eval_bin(Node* n) {
    switch (n->op) {
      case B_AND:
        if (!truthy(eval(n->a.get()))) return vnum(0);
        return vnum(truthy(eval(n->b.get())) ? 1 : 0);
      case B_OR:
        if (truthy(eval(n->a.get()))) return vnum(1);
        return vnum(truthy(eval(n->b.get())) ? 1 : 0);
      default:
        break;
    }
    if (n->op == B_CONCAT)
      return vstr(to_s(eval(n->a.get())) + to_s(eval(n->b.get())));
    if (n->op >= B_EQ && n->op <= B_GE) {
      int c = vcmp(eval(n->a.get()), eval(n->b.get()));
      bool r = false;
      switch (n->op) {
        case B_EQ:
          r = c == 0;
          break;
        case B_NE:
          r = c != 0;
          break;
        case B_LT:
          r = c < 0;
          break;
        case B_LE:
          r = c <= 0;
          break;
        case B_GT:
          r = c > 0;
          break;
        case B_GE:
          r = c >= 0;
          break;
        default:
          break;
      }
      return vnum(r ? 1 : 0);
    }
    double a = to_num(eval(n->a.get()));
    double b = to_num(eval(n->b.get()));
    switch (n->op) {
      case B_ADD:
        return vnum(a + b);
      case B_SUB:
        return vnum(a - b);
      case B_MUL:
        return vnum(a * b);
      case B_DIV:
        if (b == 0) fail("division by zero");
        return vnum(a / b);
      case B_MOD:
        if (b == 0) fail("division by zero");
        return vnum(std::fmod(a, b));
      case B_POW:
        return vnum(std::pow(a, b));
      default:
        return vnum(0);
    }
  }

  // printf-style formatting, awk subset.
  std::string do_sprintf(const std::string& fmt, const std::vector<Value>& av,
                         size_t& ai) const {
    std::string out;
    size_t i = 0;
    while (i < fmt.size()) {
      char c = fmt[i];
      if (c != '%') {
        out += c;
        i++;
        continue;
      }
      if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
        out += '%';
        i += 2;
        continue;
      }
      size_t j = i + 1;
      std::string flags, width, prec;
      const long kMaxField = 1000000;  // keep a bad format from exhausting RAM
      long wv = 0, pv = 0;
      while (j < fmt.size() && std::strchr("-+ #0", fmt[j])) flags += fmt[j++];
      while (j < fmt.size() && std::isdigit((unsigned char)fmt[j])) {
        wv = wv * 10 + (fmt[j] - '0');
        if (wv > kMaxField) fail("printf: field width is too large");
        width += fmt[j++];
      }
      if (j < fmt.size() && fmt[j] == '.') {
        prec += '.';
        j++;
        while (j < fmt.size() && std::isdigit((unsigned char)fmt[j])) {
          pv = pv * 10 + (fmt[j] - '0');
          if (pv > kMaxField) fail("printf: precision is too large");
          prec += fmt[j++];
        }
      }
      while (j < fmt.size() && std::strchr("hlLqjzt", fmt[j])) j++;
      if (j >= fmt.size()) {
        out += fmt.substr(i);
        break;
      }
      char conv = fmt[j++];
      std::string spec = "%" + flags + width + prec;
      bool known = std::strchr("diouxXeEfgGcs", conv) != nullptr;
      if (!known) {
        out += "%" + flags + width + prec + conv;
        i = j;
        continue;
      }
      Value v = ai < av.size() ? av[ai] : Value();
      if (conv != '%') ai++;
      switch (conv) {
        case 'd':
        case 'i': {
          char buf[64];
          std::snprintf(buf, sizeof buf, (spec + "lld").c_str(),
                        (long long)to_num(v));
          out += buf;
          break;
        }
        case 'o':
        case 'u':
        case 'x':
        case 'X': {
          char buf[64];
          std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(),
                        (unsigned long long)to_num(v));
          out += buf;
          break;
        }
        case 'e':
        case 'E':
        case 'f':
        case 'g':
        case 'G': {
          char buf[512];
          int n = std::snprintf(buf, sizeof buf, (spec + conv).c_str(),
                                to_num(v));
          if (n >= 0 && (size_t)n < sizeof buf) {
            out.append(buf, (size_t)n);
          } else if (n >= 0) {
            std::string big((size_t)n + 1, '\0');
            std::snprintf(&big[0], big.size(), (spec + conv).c_str(),
                          to_num(v));
            big.resize((size_t)n);
            out += big;
          }
          break;
        }
        case 'c': {
          int ch = 0;
          if (v.tag == Value::STR || v.tag == Value::STRNUM)
            ch = v.s.empty() ? 0 : (unsigned char)v.s[0];
          else
            ch = (int)to_num(v);
          char buf[8];
          int n = std::snprintf(buf, sizeof buf, (spec + "c").c_str(), ch);
          if (n > 0) out.append(buf, (size_t)n);
          break;
        }
        case 's': {
          std::string s = to_s(v);
          char buf[512];
          int n = std::snprintf(buf, sizeof buf, (spec + "s").c_str(),
                                s.c_str());
          if (n >= 0 && (size_t)n < sizeof buf) {
            out.append(buf, (size_t)n);
          } else if (n >= 0) {
            std::string big((size_t)n + 1, '\0');
            std::snprintf(&big[0], big.size(), (spec + "s").c_str(),
                          s.c_str());
            big.resize((size_t)n);
            out += big;
          }
          break;
        }
        default:
          break;
      }
      i = j;
    }
    return out;
  }

  Value call(Node* n) {
    const std::string& f = n->str;
    const std::vector<NP>& a = n->args;
    if (f == "length") {
      if (a.empty()) return vnum((double)(fld.empty() ? 0 : fld[0].size()));
      if (a.size() == 1 && a[0]->k == N_VAR) {
        auto it = arrays.find(a[0]->str);
        if (it != arrays.end()) return vnum((double)it->second.m.size());
      }
      return vnum((double)to_s(eval(a[0].get())).size());
    }
    if (f == "substr") {
      if (a.size() < 2) fail("substr: needs 2 or 3 arguments");
      std::string s = to_s(eval(a[0].get()));
      int start = (int)to_num(eval(a[1].get()));
      if (start < 1) start = 1;
      size_t st = (size_t)(start - 1);
      if (st >= s.size()) return vstr(std::string());
      if (a.size() >= 3) {
        int cnt = (int)to_num(eval(a[2].get()));
        if (cnt < 0) cnt = 0;
        return vstr(s.substr(st, (size_t)cnt));
      }
      return vstr(s.substr(st));
    }
    if (f == "index") {
      if (a.size() != 2) fail("index: needs 2 arguments");
      std::string s = to_s(eval(a[0].get()));
      std::string t = to_s(eval(a[1].get()));
      size_t p = s.find(t);
      return vnum(p == std::string::npos ? 0.0 : (double)(p + 1));
    }
    if (f == "split") {
      if (a.size() < 2) fail("split: needs 2 or 3 arguments");
      std::string s = to_s(eval(a[0].get()));
      if (a[1]->k != N_VAR) fail("split: second argument must be an array");
      std::string name = a[1]->str;
      std::string sep;
      bool force_re = false;
      if (a.size() >= 3) {
        if (a[2]->k == N_REGEX) {
          sep = a[2]->str;
          force_re = true;
        } else {
          sep = to_s(eval(a[2].get()));
        }
      } else {
        sep = svar("FS");
      }
      split_string(s, sep, force_re, tmp);
      arrays[name].m.clear();
      for (size_t i = 0; i < tmp.size(); i++)
        arrays[name].m[std::to_string(i + 1)] = vstr(tmp[i]);
      return vnum((double)tmp.size());
    }
    if (f == "gsub" || f == "sub") {
      if (a.size() < 2) fail(f + ": needs 2 or 3 arguments");
      std::string pat = a[0]->k == N_REGEX ? a[0]->str : to_s(eval(a[0].get()));
      std::string rep = to_s(eval(a[1].get()));
      Lval lv;
      if (a.size() >= 3) {
        lv = lval_of(a[2].get());
      } else {
        lv.kind = 2;
        lv.idx = 0;
      }
      std::string src = to_s(get_lval(lv));
      int cnt = 0;
      std::string res = do_subst(pat, rep, src, f == "gsub", cnt);
      set_lval(lv, vstr(res));
      return vnum((double)cnt);
    }
    if (f == "sprintf") {
      if (a.empty()) return vstr(std::string());
      std::string fmt = to_s(eval(a[0].get()));
      std::vector<Value> av;
      for (size_t i = 1; i < a.size(); i++) av.push_back(eval(a[i].get()));
      size_t ai = 0;
      return vstr(do_sprintf(fmt, av, ai));
    }
    if (f == "int") {
      if (a.size() != 1) fail("int: needs 1 argument");
      return vnum(std::trunc(to_num(eval(a[0].get()))));
    }
    if (f == "sqrt" || f == "sin" || f == "cos" || f == "exp" || f == "log") {
      if (a.size() != 1) fail(f + ": needs 1 argument");
      double x = to_num(eval(a[0].get()));
      double r = 0;
      if (f == "sqrt") r = std::sqrt(x);
      else if (f == "sin") r = std::sin(x);
      else if (f == "cos") r = std::cos(x);
      else if (f == "exp") r = std::exp(x);
      else r = std::log(x);
      return vnum(r);
    }
    if (f == "toupper" || f == "tolower") {
      if (a.size() != 1) fail(f + ": needs 1 argument");
      std::string s = to_s(eval(a[0].get()));
      return vstr(f == "toupper" ? zc::upper(s) : zc::lower(s));
    }
    if (f == "match") {
      if (a.size() != 2) fail("match: needs 2 arguments");
      std::string s = to_s(eval(a[0].get()));
      std::string pat = a[1]->k == N_REGEX ? a[1]->str : to_s(eval(a[1].get()));
      std::smatch m;
      if (std::regex_search(s, m, re_for(pat))) {
        long pos = (long)m.position(0);
        setv("RSTART", vnum((double)(pos + 1)));
        setv("RLENGTH", vnum((double)m.length(0)));
        return vnum((double)(pos + 1));
      }
      setv("RSTART", vnum(0));
      setv("RLENGTH", vnum(-1));
      return vnum(0);
    }
    fail("unknown function '" + f + "'");
  }

  // -- statements ----------------------------------------------------------
  void do_print(Stmt* s) {
    std::string ofs = svar("OFS");
    std::string ors = svar("ORS");
    std::string out;
    if (s->args.empty()) {
      out = fld.empty() ? std::string() : fld[0];
    } else {
      for (size_t i = 0; i < s->args.size(); i++) {
        if (i) out += ofs;
        out += pr_s(eval(s->args[i].get()));
      }
    }
    out += ors;
    zc::wr(out);
  }

  void do_printf(Stmt* s) {
    std::string fmt = to_s(eval(s->args[0].get()));
    std::vector<Value> av;
    for (size_t i = 1; i < s->args.size(); i++)
      av.push_back(eval(s->args[i].get()));
    size_t ai = 0;
    zc::wr(do_sprintf(fmt, av, ai));
  }

  Flow exec(Stmt* s) {
    if (!s) return F_OK;
    switch (s->k) {
      case S_BLOCK:
        for (auto& c : s->body) {
          Flow f = exec(c.get());
          if (f != F_OK) return f;
        }
        return F_OK;
      case S_EXPR:
        if (s->expr) eval(s->expr.get());
        return F_OK;
      case S_PRINT:
        do_print(s);
        return F_OK;
      case S_PRINTF:
        do_printf(s);
        return F_OK;
      case S_IF:
        if (truthy(eval(s->expr.get()))) return exec(s->s1.get());
        return exec(s->s2.get());
      case S_WHILE:
        while (truthy(eval(s->expr.get()))) {
          Flow f = exec(s->s1.get());
          if (f == F_BREAK) break;
          if (f == F_CONTINUE) continue;
          if (f != F_OK) return f;
        }
        return F_OK;
      case S_DO:
        do {
          Flow f = exec(s->s1.get());
          if (f == F_BREAK) break;
          if (f == F_CONTINUE) continue;
          if (f != F_OK) return f;
        } while (truthy(eval(s->expr.get())));
        return F_OK;
      case S_FOR: {
        if (s->s1) exec(s->s1.get());
        while (!s->expr || truthy(eval(s->expr.get()))) {
          Flow f = exec(s->s2.get());
          if (f == F_BREAK) break;
          if (f != F_OK && f != F_CONTINUE) return f;
          if (s->expr3) eval(s->expr3.get());
        }
        return F_OK;
      }
      case S_FORIN: {
        std::vector<std::string> keys;
        auto it = arrays.find(s->name2);
        if (it != arrays.end())
          for (auto& kv : it->second.m) keys.push_back(kv.first);
        for (auto& k : keys) {
          setv(s->name, vstr(k));
          Flow f = exec(s->s1.get());
          if (f == F_BREAK) break;
          if (f == F_CONTINUE) continue;
          if (f != F_OK) return f;
        }
        return F_OK;
      }
      case S_NEXT:
        return F_NEXT;
      case S_BREAK:
        return F_BREAK;
      case S_CONTINUE:
        return F_CONTINUE;
      case S_EXIT:
        exit_called = true;
        if (s->expr) exit_code = (int)to_num(eval(s->expr.get()));
        return F_EXIT;
      case S_DELETE: {
        if (s->args.empty()) {
          arrays.erase(s->name);
        } else if (!s->args.empty()) {
          std::string key = make_key(s->args);
          auto it = arrays.find(s->name);
          if (it != arrays.end()) it->second.m.erase(key);
        }
        return F_OK;
      }
    }
    return F_OK;
  }

  // -- records -------------------------------------------------------------
  Flow process_record(const std::vector<Rule>& rules) {
    for (const Rule& r : rules) {
      if (r.kind != 0) continue;
      if (r.pat && !truthy(eval(r.pat.get()))) continue;
      if (r.act) {
        Flow f = exec(r.act.get());
        if (f == F_NEXT) break;
        if (f == F_EXIT) return F_EXIT;
      } else {
        std::string out = fld.empty() ? std::string() : fld[0];
        out += svar("ORS");
        zc::wr(out);
      }
    }
    return F_OK;
  }
};

// ---------------------------------------------------------------------------
// Input handling
// ---------------------------------------------------------------------------
struct LineReader {
  char* buf = nullptr;
  size_t cap = 0;
  ~LineReader() { std::free(buf); }
  bool next(FILE* f, std::string& out) {
    ssize_t n = ::getline(&buf, &cap, f);
    if (n < 0) return false;
    out.assign(buf, (size_t)n);
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return true;
  }
};

void usage(FILE* f) {
  std::fprintf(f,
               "usage: awk [-F fs] [-v var=value] [-f progfile] 'program' "
               "[file ...]\n");
}

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
int run_awk(const zc::Args& args) {
  std::string prog;
  bool have_prog = false;
  bool pos_prog = false;
  bool any_f = false;
  std::string fs;
  bool fs_set = false;
  std::vector<std::pair<std::string, std::string>> preassign;
  std::vector<std::string> files;

  for (size_t i = 0; i < args.size(); i++) {
    const std::string& a = args[i];
    if (!pos_prog && a.size() >= 2 && a[0] == '-') {
      if (a == "--") {
        if (!have_prog && !any_f) {
          if (i + 1 >= args.size()) {
            usage(stderr);
            return 2;
          }
          prog = args[++i];
          have_prog = true;
          pos_prog = true;
        }
        continue;
      }
      if (a == "--version" || a == "-V") {
        zc::wrln("awk (zcli) 1.0");
        return 0;
      }
      if (a == "--help" || a == "-h") {
        usage(stdout);
        return 0;
      }
      if (a[1] == 'F') {
        std::string v;
        if (a.size() > 2) {
          v = a.substr(2);
        } else {
          if (i + 1 >= args.size()) {
            zc::err("option -F requires an argument");
            return 2;
          }
          v = args[++i];
        }
        fs = zc::unescape(v, true);
        fs_set = true;
        continue;
      }
      if (a[1] == 'v') {
        std::string v;
        if (a.size() > 2) {
          v = a.substr(2);
        } else {
          if (i + 1 >= args.size()) {
            zc::err("option -v requires an argument");
            return 2;
          }
          v = args[++i];
        }
        size_t eq = v.find('=');
        if (eq == std::string::npos || eq == 0) {
          zc::err("invalid -v assignment: " + v);
          return 2;
        }
        std::string name = v.substr(0, eq);
        if (!(std::isalpha((unsigned char)name[0]) || name[0] == '_')) {
          zc::err("invalid variable name in -v: " + name);
          return 2;
        }
        for (char c : name) {
          if (!(std::isalnum((unsigned char)c) || c == '_')) {
            zc::err("invalid variable name in -v: " + name);
            return 2;
          }
        }
        preassign.push_back(
            std::make_pair(name, zc::unescape(v.substr(eq + 1), true)));
        continue;
      }
      if (a[1] == 'f') {
        std::string p;
        if (a.size() > 2) {
          p = a.substr(2);
        } else {
          if (i + 1 >= args.size()) {
            zc::err("option -f requires an argument");
            return 2;
          }
          p = args[++i];
        }
        std::string data;
        errno = 0;
        if (!zc::read_all(p, data)) {
          zc::err2(p, std::strerror(errno ? errno : ENOENT));
          return 2;
        }
        prog += data;
        if (!data.empty() && data.back() != '\n') prog += '\n';
        have_prog = true;
        any_f = true;
        continue;
      }
      zc::err("unknown option: " + a);
      usage(stderr);
      return 2;
    }
    if (!have_prog) {
      prog = a;
      have_prog = true;
      pos_prog = true;
    } else {
      files.push_back(a);
    }
  }

  if (!have_prog) {
    usage(stderr);
    return 2;
  }

  Parser parser(lex_program(prog));
  std::vector<Rule> rules = parser.parse_program();

  Interp interp;
  if (fs_set) interp.setv("FS", vstr(fs));
  for (auto& kv : preassign) {
    interp.setv(kv.first,
                looks_numeric(kv.second) ? vstrnum(kv.second) : vstr(kv.second));
  }

  int status = 0;

  // BEGIN
  for (const Rule& r : rules) {
    if (r.kind != 1) continue;
    Flow f = interp.exec(r.act.get());
    if (f == F_EXIT) break;
  }

  bool stop = interp.exit_called;
  if (!stop) {
    LineReader reader;
    std::string line;
    if (files.empty()) {
      interp.setv("FILENAME", vstr(""));
      while (!stop && reader.next(stdin, line)) {
        interp.begin_record(line);
        Flow f = interp.process_record(rules);
        if (f == F_EXIT) {
          stop = true;
          break;
        }
      }
    } else {
      for (const std::string& name : files) {
        if (stop) break;
        FILE* f = nullptr;
        bool close_it = false;
        if (name.empty() || name == "-") {
          f = stdin;
        } else {
          errno = 0;
          f = std::fopen(name.c_str(), "rb");
          if (!f) {
            zc::err2(name, std::strerror(errno ? errno : ENOENT));
            status = 2;
            continue;
          }
          close_it = true;
        }
        interp.fnr = 0;
        interp.setv("FILENAME", vstr(name));
        while (!stop && reader.next(f, line)) {
          interp.begin_record(line);
          Flow fl = interp.process_record(rules);
          if (fl == F_EXIT) {
            stop = true;
            break;
          }
        }
        if (close_it) std::fclose(f);
      }
    }
  }

  // END runs even when exit was called from BEGIN/main.
  for (const Rule& r : rules) {
    if (r.kind != 2) continue;
    Flow f = interp.exec(r.act.get());
    if (f == F_EXIT) break;
  }

  if (interp.exit_called) return interp.exit_code;
  return status;
}

int awk_main(const zc::Args& args) {
  try {
    return run_awk(args);
  } catch (const AwkError& e) {
    zc::err(e.msg);
    return 2;
  }
}

}  // namespace

ZC_CMD("awk", awk_main, "pattern/action text processing (subset)");
ZC_CMD("gawk", awk_main, "pattern/action text processing (subset)");
