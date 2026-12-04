// texttools.cpp - text processing commands:
//   head tail wc sort uniq cut tr tee split grep sed
#include "common.h"

#include <fnmatch.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <map>
#include <regex>

namespace zc {
namespace {

bool take_opt(const std::string& s, const char* known) {
  if (s.size() < 2 || s[0] != '-') return false;
  if (s == "-" || s == "--") return false;
  for (size_t k = 1; k < s.size(); k++)
    if (!std::strchr(known, s[k])) return false;
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// head
// ---------------------------------------------------------------------------
int cmd_head(const Args& a) {
  long long n = 10;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (a[i] == "-n") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'n'");
        return 2;
      }
      if (!parse_ll(a[i + 1], n)) {
        err2(a[i + 1], "invalid number");
        return 2;
      }
      i++;
      continue;
    }
    if (starts_with(a[i], "-n") && a[i].size() > 2) {
      if (!parse_ll(a[i].substr(2), n)) {
        err2(a[i].substr(2), "invalid number");
        return 2;
      }
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-' && std::isdigit((unsigned char)a[i][1])) {
      if (!parse_ll(a[i].substr(1), n)) {
        err2(a[i].substr(1), "invalid number");
        return 2;
      }
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    break;
  }
  Args files(a.begin() + i, a.end());
  if (files.empty()) files.push_back("-");
  bool multi = files.size() > 1;
  int rc = 0;
  for (size_t f = 0; f < files.size(); f++) {
    bool ok = true;
    std::vector<std::string> lines = read_lines(files[f], ok);
    if (!ok) {
      err2(files[f] == "-" ? "stdin" : files[f], std::strerror(errno));
      rc = 1;
      continue;
    }
    if (multi) {
      if (f > 0) wrln();
      wrln("==> " + (files[f] == "-" ? std::string("standard input") : files[f]) +
           " <==");
    }
    size_t limit = n < 0 ? 0 : (size_t)n;
    for (size_t k = 0; k < lines.size() && k < limit; k++) wrln(lines[k]);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// tail
// ---------------------------------------------------------------------------
int cmd_tail(const Args& a) {
  long long n = 10;
  bool from_start = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (a[i] == "-n") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'n'");
        return 2;
      }
      std::string v = a[++i];
      if (!v.empty() && v[0] == '+') {
        from_start = true;
        v = v.substr(1);
      }
      if (!parse_ll(v, n)) {
        err2(v, "invalid number");
        return 2;
      }
      continue;
    }
    if (starts_with(a[i], "-n") && a[i].size() > 2) {
      std::string v = a[i].substr(2);
      if (!v.empty() && v[0] == '+') {
        from_start = true;
        v = v.substr(1);
      }
      if (!parse_ll(v, n)) {
        err2(v, "invalid number");
        return 2;
      }
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-' && std::isdigit((unsigned char)a[i][1])) {
      if (!parse_ll(a[i].substr(1), n)) {
        err2(a[i].substr(1), "invalid number");
        return 2;
      }
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    break;
  }
  Args files(a.begin() + i, a.end());
  if (files.empty()) files.push_back("-");
  bool multi = files.size() > 1;
  int rc = 0;
  for (size_t f = 0; f < files.size(); f++) {
    bool ok = true;
    std::vector<std::string> lines = read_lines(files[f], ok);
    if (!ok) {
      err2(files[f] == "-" ? "stdin" : files[f], std::strerror(errno));
      rc = 1;
      continue;
    }
    if (multi) {
      if (f > 0) wrln();
      wrln("==> " + (files[f] == "-" ? std::string("standard input") : files[f]) +
           " <==");
    }
    size_t start = 0;
    if (from_start) {
      start = (n > 1) ? (size_t)(n - 1) : 0;
    } else {
      size_t count = n < 0 ? 0 : (size_t)n;
      start = lines.size() > count ? lines.size() - count : 0;
    }
    for (size_t k = start; k < lines.size(); k++) wrln(lines[k]);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// wc
// ---------------------------------------------------------------------------
namespace {

struct WcCounts {
  long long lines = 0, words = 0, bytes = 0, chars = 0;
};

void wc_count(const std::string& data, WcCounts& c) {
  c.bytes = (long long)data.size();
  bool in_word = false;
  for (size_t i = 0; i < data.size(); i++) {
    unsigned char ch = (unsigned char)data[i];
    if (ch == '\n') c.lines++;
    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' ||
        ch == '\f') {
      in_word = false;
    } else if (!in_word) {
      in_word = true;
      c.words++;
    }
    if ((ch & 0xC0) != 0x80) c.chars++;
  }
}

}  // namespace

int cmd_wc(const Args& a) {
  bool l = false, w = false, c = false, m = false, any = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (!take_opt(a[i], "lwcm")) {
      if (a[i].size() > 1 && a[i][0] == '-') {
        err("invalid option -- '" + a[i].substr(1, 1) + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      any = true;
      if (a[i][k] == 'l') l = true;
      if (a[i][k] == 'w') w = true;
      if (a[i][k] == 'c') c = true;
      if (a[i][k] == 'm') m = true;
    }
  }
  if (!any) l = w = c = true;
  Args files(a.begin() + i, a.end());
  bool from_stdin = files.empty();
  if (from_stdin) files.push_back("-");

  // Read every input first so the number column width can be computed like
  // GNU wc does (width of the largest value, minimum 7 for stdin-only input).
  std::vector<WcCounts> counts;
  std::vector<std::string> names;
  WcCounts total;
  int rc = 0;
  for (const auto& f : files) {
    std::string data;
    if (!read_all(f, data)) {
      err2(f == "-" ? "stdin" : f, std::strerror(errno));
      rc = 1;
      continue;
    }
    WcCounts c2;
    wc_count(data, c2);
    counts.push_back(c2);
    names.push_back(f);
    total.lines += c2.lines;
    total.words += c2.words;
    total.bytes += c2.bytes;
    total.chars += c2.chars;
  }
  if (counts.empty()) return rc;

  long long maxval = 1;
  auto bump = [&](long long v) {
    if (v > maxval) maxval = v;
  };
  for (const auto& c2 : counts) {
    if (l) bump(c2.lines);
    if (w) bump(c2.words);
    if (m) bump(c2.chars);
    if (c) bump(c2.bytes);
  }
  if (counts.size() > 1) {
    if (l) bump(total.lines);
    if (w) bump(total.words);
    if (m) bump(total.chars);
    if (c) bump(total.bytes);
  }
  int nfields = (l ? 1 : 0) + (w ? 1 : 0) + (m ? 1 : 0) + (c ? 1 : 0);
  int width = 1;
  for (long long v = maxval; v >= 10; v /= 10) width++;
  if (from_stdin && nfields > 1)
    width = 7;  // GNU pads multi-column stdin tables to seven columns
  else if (counts.size() > 1 && width < 2)
    width = 2;  // GNU pads multi-file tables to at least two columns

  auto emit = [&](const WcCounts& c2, const std::string& name) {
    std::string line;
    char buf[64];
    auto add = [&](long long v) {
      std::snprintf(buf, sizeof buf, "%*lld", width, v);
      if (!line.empty()) line += ' ';
      line += buf;
    };
    if (l) add(c2.lines);
    if (w) add(c2.words);
    if (m) add(c2.chars);
    if (c) add(c2.bytes);
    if (!name.empty()) line += " " + name;
    wrln(line);
  };
  for (size_t k = 0; k < counts.size(); k++)
    emit(counts[k], from_stdin ? "" : names[k]);
  if (counts.size() > 1) emit(total, "total");
  return rc;
}

// ---------------------------------------------------------------------------
// sort
// ---------------------------------------------------------------------------
namespace {

struct SortOpts {
  bool numeric = false;
  bool reverse = false;
  bool unique = false;
  bool ignore_case = false;
  int key = 0;  // 1-based field, 0 = whole line
};

std::string sort_key(const std::string& s, int key) {
  if (key <= 0) return s;
  size_t i = 0, n = s.size();
  int field = 1;
  while (i < n) {
    while (i < n && (unsigned char)s[i] <= ' ') i++;
    if (i >= n) break;
    if (field == key) {
      size_t st = i;
      while (i < n && (unsigned char)s[i] > ' ') i++;
      return s.substr(st, i - st);
    }
    while (i < n && (unsigned char)s[i] > ' ') i++;
    field++;
  }
  return s;
}

}  // namespace

int cmd_sort(const Args& a) {
  SortOpts o;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (a[i] == "-k" || a[i] == "-t") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'k'");
        return 2;
      }
      if (a[i] == "-k") {
        long long k = 1;
        if (!parse_ll(a[i + 1], k) || k < 1) {
          err2(a[i + 1], "invalid field specification");
          return 2;
        }
        o.key = (int)k;
      }
      i++;
      continue;
    }
    if (starts_with(a[i], "-k") && a[i].size() > 2) {
      long long k = 1;
      std::string spec = a[i].substr(2);
      size_t comma = spec.find(',');
      if (comma != std::string::npos) spec = spec.substr(0, comma);
      if (!parse_ll(spec, k) || k < 1) {
        err2(spec, "invalid field specification");
        return 2;
      }
      o.key = (int)k;
      continue;
    }
    if (!take_opt(a[i], "nruf")) {
      if (a[i].size() > 1 && a[i][0] == '-') {
        err("invalid option -- '" + a[i].substr(1, 1) + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'n') o.numeric = true;
      if (a[i][k] == 'r') o.reverse = true;
      if (a[i][k] == 'u') o.unique = true;
      if (a[i][k] == 'f') o.ignore_case = true;
    }
  }
  Args files(a.begin() + i, a.end());
  std::vector<std::string> lines;
  if (files.empty()) {
    bool ok = true;
    lines = read_lines("-", ok);
  } else {
    for (const auto& f : files) {
      bool ok = true;
      std::vector<std::string> part = read_lines(f, ok);
      if (!ok) {
        err2(f == "-" ? "stdin" : f, std::strerror(errno));
        return 2;
      }
      lines.insert(lines.end(), part.begin(), part.end());
    }
  }
  auto cmp = [&](const std::string& x, const std::string& y) {
    std::string kx = sort_key(x, o.key), ky = sort_key(y, o.key);
    if (o.numeric) {
      double dx = 0, dy = 0;
      bool okx = parse_double(trim(kx), dx);
      bool oky = parse_double(trim(ky), dy);
      if (!okx) dx = 0;
      if (!oky) dy = 0;
      if (dx < dy) return true;
      if (dx > dy) return false;
      return x < y;
    }
    if (o.ignore_case) {
      std::string lx = lower(kx), ly = lower(ky);
      if (lx < ly) return true;
      if (lx > ly) return false;
      return x < y;
    }
    if (kx < ky) return true;
    if (kx > ky) return false;
    return x < y;
  };
  std::stable_sort(lines.begin(), lines.end(), cmp);
  if (o.unique) {
    std::vector<std::string> u;
    for (size_t k = 0; k < lines.size(); k++) {
      if (k == 0) {
        u.push_back(lines[k]);
        continue;
      }
      // Keep the first of each equal-key run.
      std::string pk = sort_key(lines[k - 1], o.key);
      std::string ck = sort_key(lines[k], o.key);
      bool same;
      if (o.numeric) {
        double d1 = 0, d2 = 0;
        bool a1 = parse_double(trim(pk), d1), a2 = parse_double(trim(ck), d2);
        same = (a1 == a2) && (a1 ? d1 == d2 : pk == ck);
      } else if (o.ignore_case) {
        same = lower(pk) == lower(ck);
      } else {
        same = pk == ck;
      }
      if (!same) u.push_back(lines[k]);
    }
    lines.swap(u);
  }
  if (o.reverse) std::reverse(lines.begin(), lines.end());
  for (const auto& l : lines) wrln(l);
  return 0;
}

// ---------------------------------------------------------------------------
// uniq
// ---------------------------------------------------------------------------
int cmd_uniq(const Args& a) {
  bool count = false, only_dup = false, only_uniq = false, icase = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (!take_opt(a[i], "cdui")) {
      if (a[i].size() > 1 && a[i][0] == '-') {
        err("invalid option -- '" + a[i].substr(1, 1) + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'c') count = true;
      if (a[i][k] == 'd') only_dup = true;
      if (a[i][k] == 'u') only_uniq = true;
      if (a[i][k] == 'i') icase = true;
    }
  }
  Args files(a.begin() + i, a.end());
  if (files.size() > 2) {
    err("extra operand '" + files[2] + "'");
    return 2;
  }
  std::string in = files.empty() ? "-" : files[0];
  std::string out_file = files.size() > 1 ? files[1] : "";
  bool ok = true;
  std::vector<std::string> lines = read_lines(in, ok);
  if (!ok) {
    err2(in == "-" ? "stdin" : in, std::strerror(errno));
    return 1;
  }
  std::string out;
  size_t k = 0;
  while (k < lines.size()) {
    size_t j = k + 1;
    while (j < lines.size() &&
           (icase ? lower(lines[j]) == lower(lines[k]) : lines[j] == lines[k]))
      j++;
    long long cnt = (long long)(j - k);
    bool show = true;
    if (only_dup && !only_uniq && cnt < 2) show = false;
    if (only_uniq && !only_dup && cnt != 1) show = false;
    if (only_dup && only_uniq) show = true;
    if (show) {
      if (count) {
        char b[32];
        std::snprintf(b, sizeof b, "%7lld ", cnt);
        out += b;
      }
      out += lines[k];
      out += '\n';
    }
    k = j;
  }
  if (out_file.empty()) {
    wr(out);
  } else if (!write_all(out_file, out)) {
    err2(out_file, std::strerror(errno));
    return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// cut
// ---------------------------------------------------------------------------
namespace {

std::vector<std::pair<long long, long long>> parse_ranges(const std::string& s,
                                                          bool* ok) {
  std::vector<std::pair<long long, long long>> r;
  *ok = true;
  for (const auto& part : split(s, ',')) {
    if (part.empty()) continue;
    size_t dash = part.find('-');
    if (dash == std::string::npos) {
      long long v;
      if (!parse_ll(part, v) || v <= 0) {
        *ok = false;
        return r;
      }
      r.push_back({v, v});
    } else {
      std::string lo = part.substr(0, dash), hi = part.substr(dash + 1);
      long long a = 1, b = 1LL << 40;
      if (!lo.empty() && (!parse_ll(lo, a) || a <= 0)) {
        *ok = false;
        return r;
      }
      if (!hi.empty() && (!parse_ll(hi, b) || b <= 0)) {
        *ok = false;
        return r;
      }
      r.push_back({a, b});
    }
  }
  return r;
}

bool in_ranges(long long v, const std::vector<std::pair<long long, long long>>& r) {
  for (const auto& p : r)
    if (v >= p.first && v <= p.second) return true;
  return false;
}

}  // namespace

int cmd_cut(const Args& a) {
  std::string delim = "\t";
  std::string flist, clist;
  Args files;
  bool have_f = false, have_c = false, suppress = false;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "-d") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'd'");
        return 2;
      }
      delim = a[++i];
      continue;
    }
    if (starts_with(s, "-d") && s.size() > 2) {
      delim = s.substr(2);
      continue;
    }
    if (s == "-f") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'f'");
        return 2;
      }
      flist = a[++i];
      have_f = true;
      continue;
    }
    if (starts_with(s, "-f") && s.size() > 2) {
      flist = s.substr(2);
      have_f = true;
      continue;
    }
    if (s == "-c") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'c'");
        return 2;
      }
      clist = a[++i];
      have_c = true;
      continue;
    }
    if (starts_with(s, "-c") && s.size() > 2) {
      clist = s.substr(2);
      have_c = true;
      continue;
    }
    if (s == "-s") {
      suppress = true;
      continue;
    }
    if (s == "-n") continue;
    if (s.size() > 1 && s[0] == '-') {
      err("invalid option -- '" + s.substr(1, 1) + "'");
      return 2;
    }
    files.push_back(s);
  }
  if (have_f == have_c) {
    err("exactly one of -f or -c is required");
    return 2;
  }
  if (delim.size() > 1) {
    err("only a single character delimiter is supported");
    return 2;
  }
  bool ok = true;
  auto ranges = parse_ranges(have_f ? flist : clist, &ok);
  if (!ok || ranges.empty()) {
    err("invalid range list");
    return 2;
  }
  char d = delim.empty() ? '\t' : delim[0];
  if (files.empty()) files.push_back("-");
  std::string out;
  int rc = 0;
  std::vector<std::string> lines;
  for (const auto& f : files) {
    bool okr = true;
    std::vector<std::string> part = read_lines(f, okr);
    if (!okr) {
      err2(f == "-" ? "stdin" : f, std::strerror(errno));
      rc = 1;
      continue;
    }
    lines.insert(lines.end(), part.begin(), part.end());
  }
  for (const auto& line : lines) {
    if (have_c) {
      for (long long idx = 0; idx < (long long)line.size(); idx++) {
        if (in_ranges(idx + 1, ranges)) out += line[(size_t)idx];
      }
      out += '\n';
      continue;
    }
    if (line.find(d) == std::string::npos) {
      if (!suppress) out += line + "\n";
      continue;
    }
    std::vector<std::string> fields = split(line, d);
    std::string res;
    bool first = true;
    for (long long idx = 0; idx < (long long)fields.size(); idx++) {
      if (in_ranges(idx + 1, ranges)) {
        if (!first) res += d;
        res += fields[(size_t)idx];
        first = false;
      }
    }
    out += res + "\n";
  }
  wr(out);
  return rc;
}

// ---------------------------------------------------------------------------
// tr
// ---------------------------------------------------------------------------
namespace {

std::vector<int> tr_set(const std::string& s) {
  std::vector<int> v;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char c = s[++i];
      switch (c) {
        case 'n': v.push_back('\n'); break;
        case 't': v.push_back('\t'); break;
        case 'r': v.push_back('\r'); break;
        case '\\': v.push_back('\\'); break;
        case 'a': v.push_back('\a'); break;
        case 'b': v.push_back('\b'); break;
        case 'f': v.push_back('\f'); break;
        case 'v': v.push_back('\v'); break;
        default: v.push_back((unsigned char)c); break;
      }
      continue;
    }
    if (s[i] == '[' && i + 2 < s.size()) {
      size_t close = s.find(']', i);
      if (close != std::string::npos && close > i + 2) {
        std::string cls = s.substr(i + 1, close - i - 1);
        if (cls == "lower") {
          for (int c = 'a'; c <= 'z'; c++) v.push_back(c);
          i = close;
          continue;
        }
        if (cls == "upper") {
          for (int c = 'A'; c <= 'Z'; c++) v.push_back(c);
          i = close;
          continue;
        }
        if (cls == "digit") {
          for (int c = '0'; c <= '9'; c++) v.push_back(c);
          i = close;
          continue;
        }
        if (cls == "space") {
          for (int c : {' ', '\t', '\n', '\r', '\v', '\f'}) v.push_back(c);
          i = close;
          continue;
        }
      }
    }
    if (i + 2 < s.size() && s[i + 1] == '-' && s[i + 2] != ']') {
      int from = (unsigned char)s[i], to = (unsigned char)s[i + 2];
      if (from <= to)
        for (int c = from; c <= to; c++) v.push_back(c);
      i += 2;
      continue;
    }
    v.push_back((unsigned char)s[i]);
  }
  return v;
}

}  // namespace

int cmd_tr(const Args& a) {
  bool del = false, squeeze = false, comp = false;
  Args sets;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i] == "-d") {
      del = true;
      continue;
    }
    if (a[i] == "-s") {
      squeeze = true;
      continue;
    }
    if (a[i] == "-c" || a[i] == "-C") {
      comp = true;
      continue;
    }
    if (take_opt(a[i], "dscC")) {
      if (a[i].find('d') != std::string::npos) del = true;
      if (a[i].find('s') != std::string::npos) squeeze = true;
      if (a[i].find('c') != std::string::npos) comp = true;
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-' && a[i] != "-") {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    sets.push_back(a[i]);
  }
  if (sets.empty() || (sets.size() < 2 && !del && !squeeze)) {
    err("usage: tr [-d] [-s] SET1 [SET2]");
    return 2;
  }
  std::vector<int> s1 = tr_set(sets[0]);
  std::vector<int> s2;
  if (sets.size() > 1) s2 = tr_set(sets[1]);
  bool in1[256] = {false};
  for (int c : s1) in1[c & 0xff] = true;
  bool in2[256] = {false};
  for (int c : s2) in2[c & 0xff] = true;

  std::string data;
  if (!read_all("-", data)) {
    err("read error");
    return 1;
  }
  std::string out;
  out.reserve(data.size());
  int last = -1;
  for (unsigned char ch : data) {
    if (del) {
      if (comp ? !in1[ch] : in1[ch]) continue;
    } else {
      if (comp ? !in1[ch] : in1[ch]) {
        // map to corresponding s2 char
        long long idx = -1;
        for (size_t k = 0; k < s1.size(); k++)
          if ((s1[k] & 0xff) == ch) {
            idx = (long long)k;
            break;
          }
        if (!s2.empty()) {
          size_t use = (size_t)(idx < (long long)s2.size()
                                    ? idx
                                    : (long long)(s2.size() - 1));
          if (idx < 0) use = 0;
          ch = (unsigned char)s2[use];
        }
      }
    }
    if (squeeze) {
      const bool* sq = (sets.size() > 1) ? in2 : in1;
      if (sq[ch] && (int)ch == last) continue;
    }
    out += (char)ch;
    last = ch;
  }
  wr(out);
  return 0;
}

// ---------------------------------------------------------------------------
// tee
// ---------------------------------------------------------------------------
int cmd_tee(const Args& a) {
  bool append = false;
  Args files;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i] == "-a" || a[i] == "--append") {
      append = true;
      continue;
    }
    if (a[i] == "-i") continue;
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    files.push_back(a[i]);
  }
  std::vector<FILE*> outs;
  int rc = 0;
  for (const auto& f : files) {
    FILE* fp = std::fopen(f.c_str(), append ? "ab" : "wb");
    if (!fp) {
      err2(f, std::strerror(errno));
      rc = 1;
      continue;
    }
    outs.push_back(fp);
  }
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, stdin)) > 0) {
    std::fwrite(buf, 1, n, stdout);
    for (auto fp : outs) std::fwrite(buf, 1, n, fp);
  }
  for (auto fp : outs) std::fclose(fp);
  return rc;
}

// ---------------------------------------------------------------------------
// split
// ---------------------------------------------------------------------------
int cmd_split(const Args& a) {
  long long lines_per = 1000;
  long long bytes_per = 0;
  std::string prefix = "x";
  Args pos;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-l") {
      if (i + 1 >= a.size() || !parse_ll(a[i + 1], lines_per)) {
        err("invalid line count");
        return 2;
      }
      i++;
      continue;
    }
    if (a[i] == "-b") {
      if (i + 1 >= a.size() || !parse_ll(a[i + 1], bytes_per)) {
        err("invalid byte count");
        return 2;
      }
      i++;
      continue;
    }
    if (a[i] == "--") continue;
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("unrecognized option '" + a[i] + "'");
      return 2;
    }
    pos.push_back(a[i]);
  }
  if (!pos.empty()) prefix = pos[0];
  if (pos.size() > 1) {
    err("unexpected operand '" + pos[1] + "'");
    return 2;
  }
  std::string data;
  if (!read_all("-", data)) {
    err("read error");
    return 1;
  }
  auto suffix = [](long long idx) {
    std::string s;
    s += (char)('a' + (idx / 26) % 26);
    s += (char)('a' + idx % 26);
    if (idx >= 676) s = num(idx);
    return s;
  };
  long long idx = 0;
  if (bytes_per > 0) {
    for (size_t off = 0; off < data.size(); off += (size_t)bytes_per) {
      std::string chunk = data.substr(off, (size_t)bytes_per);
      std::string name = prefix + suffix(idx++);
      if (!write_all(name, chunk)) {
        err2(name, std::strerror(errno));
        return 1;
      }
    }
    if (data.empty()) return 0;
    return 0;
  }
  size_t start = 0;
  long long line = 0;
  long long start_line = 0;
  std::string cur;
  std::string name;
  FILE* out = nullptr;
  for (size_t i = 0; i <= data.size(); i++) {
    if (i == data.size() || data[i] == '\n') {
      if (i < data.size()) line++;
      if (i < data.size()) cur.append(data, start, i - start + 1);
      else if (start < data.size()) cur.append(data, start, i - start);
      start = i + 1;
      if (line - start_line >= lines_per || i == data.size()) {
        if (!cur.empty()) {
          if (!out) {
            name = prefix + suffix(idx++);
            out = std::fopen(name.c_str(), "wb");
            if (!out) {
              err2(name, std::strerror(errno));
              return 1;
            }
          }
          std::fwrite(cur.data(), 1, cur.size(), out);
        }
        if (out) {
          std::fclose(out);
          out = nullptr;
        }
        cur.clear();
        start_line = line;
      }
    }
  }
  if (out) std::fclose(out);
  return 0;
}

// ---------------------------------------------------------------------------
// grep
// ---------------------------------------------------------------------------
namespace {

struct GrepOpts {
  bool icase = false, invert = false, lnum = false, count = false;
  bool list_files = false, list_nonmatch = false, word = false;
  bool extended = false, fixed = false, recursive = false, follow = false;
  bool quiet = false, no_messages = false, only_matching = false;
  bool no_filename = false, force_filename = false, show_prefix = false;
  std::string include;
  std::vector<std::string> patterns;
};

struct GrepState {
  GrepOpts o;
  std::regex re;
  bool have_re = false;
  long long matches = 0;
  bool result = false;   // any match seen (for -q / exit code)
  int errors = 0;
};

bool is_word_char(unsigned char c) {
  return std::isalnum(c) || c == '_';
}

bool literal_match(const std::string& line, const std::string& pat, bool icase,
                   bool word) {
  std::string hay = icase ? lower(line) : line;
  std::string needle = icase ? lower(pat) : pat;
  if (needle.empty()) return true;
  size_t pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string::npos) {
    bool ok = true;
    if (word) {
      if (pos > 0 && is_word_char((unsigned char)hay[pos - 1])) ok = false;
      size_t e = pos + needle.size();
      if (e < hay.size() && is_word_char((unsigned char)hay[e])) ok = false;
    }
    if (ok) return true;
    pos++;
  }
  return false;
}

bool grep_line(GrepState& st, const std::string& line) {
  bool m = false;
  if (st.o.fixed) {
    for (const auto& p : st.o.patterns)
      if (literal_match(line, p, st.o.icase, st.o.word)) {
        m = true;
        break;
      }
  } else if (st.have_re) {
    m = std::regex_search(line, st.re);
  }
  return st.o.invert ? !m : m;
}

std::string make_regex_source(const GrepOpts& o) {
  std::string src;
  for (size_t i = 0; i < o.patterns.size(); i++) {
    if (i) src += "|";
    if (o.patterns.size() > 1) src += "(?:";
    src += o.patterns[i];
    if (o.patterns.size() > 1) src += ")";
  }
  if (o.word) src = "\\b(?:" + src + ")\\b";
  return src;
}

// Collects the substrings matched by the current pattern list on one line.
void grep_matches(const GrepState& st, const std::string& line,
                  std::vector<std::string>& out) {
  if (st.o.fixed) {
    for (const auto& pat : st.o.patterns) {
      std::string hay = st.o.icase ? lower(line) : line;
      std::string needle = st.o.icase ? lower(pat) : pat;
      if (needle.empty()) continue;
      size_t pos = 0;
      while ((pos = hay.find(needle, pos)) != std::string::npos) {
        out.push_back(line.substr(pos, needle.size()));
        pos += needle.size();
      }
    }
    return;
  }
  if (!st.have_re) return;
  auto begin = std::sregex_iterator(line.begin(), line.end(), st.re);
  auto end = std::sregex_iterator();
  for (auto it = begin; it != end; ++it) out.push_back(it->str());
}

void grep_file(GrepState& st, const std::string& path,
               const std::string& shown) {
  bool ok = true;
  std::vector<std::string> lines = read_lines(path, ok);
  if (!ok) {
    if (!st.o.no_messages) err2(shown, std::strerror(errno));
    st.errors++;
    return;
  }
  long long hits = 0;
  std::string out;
  for (size_t i = 0; i < lines.size(); i++) {
    if (!grep_line(st, lines[i])) continue;
    hits++;
    if (st.o.quiet) {
      st.result = true;
      return;
    }
    if (st.o.count || st.o.list_files || st.o.list_nonmatch) continue;
    std::string pre;
    if (st.o.show_prefix) pre += shown + ":";
    if (st.o.lnum) pre += num((long long)(i + 1)) + ":";
    if (st.o.only_matching && !st.o.invert) {
      std::vector<std::string> parts;
      grep_matches(st, lines[i], parts);
      for (const auto& p : parts) out += pre + p + "\n";
    } else {
      out += pre + lines[i] + "\n";
    }
  }
  wr(out);
  if (st.o.count) {
    std::string pre = st.o.show_prefix ? shown + ":" : "";
    wrln(pre + num(hits));
  }
  if (hits > 0) {
    st.result = true;
    if (st.o.list_files) wrln(shown);
  } else if (st.o.list_nonmatch) {
    wrln(shown);
  }
}

int grep_walk(GrepState& st, const std::string& dir,
              const std::string& shown_prefix, int depth) {
  std::vector<std::string> names;
  if (list_dir(dir, names) != 0) {
    if (!st.o.no_messages) err2(dir, std::strerror(errno));
    st.errors++;
    return 1;
  }
  std::sort(names.begin(), names.end());
  int rc = 0;
  for (const auto& n : names) {
    if (st.o.quiet && st.result) return 0;
    if (n == "." || n == "..") continue;
    std::string full = join_path(dir, n);
    struct stat st_l;
    if (::lstat(full.c_str(), &st_l) != 0) continue;
    bool is_link = S_ISLNK(st_l.st_mode);
    bool is_dir = S_ISDIR(st_l.st_mode);
    if (is_link && st.o.follow) {
      struct stat st_f;
      if (::stat(full.c_str(), &st_f) == 0) is_dir = S_ISDIR(st_f.st_mode);
    }
    if (is_dir) {
      if (is_link && !st.o.follow) continue;
      if (depth > 64) continue;
      rc |= grep_walk(st, full, shown_prefix, depth + 1);
      continue;
    }
    if (!S_ISREG(st_l.st_mode) && !is_link) continue;
    if (!st.o.include.empty() &&
        fnmatch(st.o.include.c_str(), n.c_str(), 0) != 0)
      continue;
    grep_file(st, full, full);
    rc = 0;
  }
  return rc;
}

}  // namespace

int cmd_grep(const Args& a) {
  GrepState st;
  Args files;
  bool have_pattern = false;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "--") continue;
    if (s == "-e" || s == "--regexp") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'e'");
        return 2;
      }
      st.o.patterns.push_back(a[++i]);
      have_pattern = true;
      continue;
    }
    if (starts_with(s, "--include=")) {
      st.o.include = s.substr(10);
      continue;
    }
    if (s == "--include") {
      if (i + 1 >= a.size()) {
        err("option '--include' requires an argument");
        return 2;
      }
      st.o.include = a[++i];
      continue;
    }
    if (s == "--color" || s == "--colour" || starts_with(s, "--color=") ||
        starts_with(s, "--colour="))
      continue;
    if (s == "--exclude-dir" || s == "--exclude") {
      i++;
      continue;
    }
    if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
      err("unrecognized option '" + s + "'");
      return 2;
    }
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      for (size_t k = 1; k < s.size(); k++) {
        switch (s[k]) {
          case 'i': st.o.icase = true; break;
          case 'v': st.o.invert = true; break;
          case 'n': st.o.lnum = true; break;
          case 'c': st.o.count = true; break;
          case 'l': st.o.list_files = true; break;
          case 'L': st.o.list_nonmatch = true; break;
          case 'w': st.o.word = true; break;
          case 'E': st.o.extended = true; break;
          case 'F': st.o.fixed = true; break;
          case 'G': break;
          case 'r': st.o.recursive = true; break;
          case 'R': st.o.recursive = true; st.o.follow = true; break;
          case 'q': st.o.quiet = true; break;
          case 's': st.o.no_messages = true; break;
          case 'h': st.o.no_filename = true; break;
          case 'H': st.o.force_filename = true; break;
          case 'o': st.o.only_matching = true; break;
          case 'a': break;
          default:
            err("invalid option -- '" + std::string(1, s[k]) + "'");
            return 2;
        }
      }
      continue;
    }
    if (!have_pattern) {
      st.o.patterns.push_back(s);
      have_pattern = true;
      continue;
    }
    files.push_back(s);
  }
  if (st.o.patterns.empty()) {
    err("usage: grep [OPTIONS] PATTERN [FILE...]");
    return 2;
  }
  if (!st.o.fixed) {
    try {
      st.re = std::regex(make_regex_source(st.o),
                         std::regex::ECMAScript |
                             (st.o.icase ? std::regex::icase
                                         : std::regex::flag_type(0)));
      st.have_re = true;
    } catch (const std::regex_error& e) {
      err("invalid regular expression: " + std::string(e.what()));
      return 2;
    }
  }

  st.o.show_prefix = st.o.force_filename ||
                     (!st.o.no_filename && (files.size() > 1 || st.o.recursive));
  if (files.empty()) {
    // stdin
    bool ok = true;
    std::vector<std::string> lines = read_lines("-", ok);
    if (!ok) {
      err("stdin: " + std::string(std::strerror(errno)));
      return 2;
    }
    long long hits = 0;
    std::string out;
    for (size_t i = 0; i < lines.size(); i++) {
      if (!grep_line(st, lines[i])) continue;
      hits++;
      if (st.o.quiet) return 0;
      if (st.o.count || st.o.list_files || st.o.list_nonmatch) continue;
      std::string pre;
      if (st.o.lnum) pre += num((long long)(i + 1)) + ":";
      if (st.o.only_matching && !st.o.invert) {
        std::vector<std::string> parts;
        grep_matches(st, lines[i], parts);
        for (const auto& p : parts) out += pre + p + "\n";
      } else {
        out += pre + lines[i] + "\n";
      }
    }
    if (st.o.count) wrln(num(hits));
    if (st.o.list_files && hits > 0) wrln("(standard input)");
    if (st.o.list_nonmatch && hits == 0) wrln("(standard input)");
    wr(out);
    if (st.o.quiet) return st.result ? 0 : 1;
    return hits > 0 ? 0 : 1;
  }

  for (const auto& f : files) {
    if (st.o.quiet && st.result) break;
    if (st.o.recursive && path_isdir(f)) {
      grep_walk(st, f, f, 0);
      continue;
    }
    grep_file(st, f, f);
  }
  if (st.o.quiet) return st.result ? 0 : 1;
  if (st.errors) return 2;
  return st.result ? 0 : 1;
}

// ---------------------------------------------------------------------------
// sed
// ---------------------------------------------------------------------------
namespace {

// sed uses POSIX basic regexes by default, where ( ) | + ? { } are literals
// and \\( \\) \\| \\+ \\? \\{ \\} are the operators.  std::regex only speaks
// ECMAScript, so translate the pattern (unless -E was given).
std::string sed_pattern(const std::string& p, bool extended) {
  if (extended) return p;
  std::string out;
  for (size_t i = 0; i < p.size(); i++) {
    char c = p[i];
    if (c == '\\' && i + 1 < p.size()) {
      char n = p[i + 1];
      if (n == '(' || n == ')' || n == '|' || n == '+' || n == '?' ||
          n == '{' || n == '}') {
        out += n;
        i++;
        continue;
      }
      out += c;
      out += n;
      i++;
      continue;
    }
    if (c == '(' || c == ')' || c == '|' || c == '+' || c == '?' || c == '{' ||
        c == '}') {
      out += '\\';
      out += c;
      continue;
    }
    out += c;
  }
  return out;
}

struct SedAddr {
  int type = 0;  // 0 none, 1 line, 2 last, 3 regex
  long long n = 0;
  std::regex re;
  bool has = false;
};

struct SedCmd {
  SedAddr a1, a2;
  bool negate = false;
  char cmd = 0;  // 's','p','d'
  std::regex sre;
  std::string rep;
  bool global = false, print_flag = false;
  bool range_active = false;
};

std::string sed_read_delimited(const std::string& s, size_t& i, char delim) {
  std::string out;
  while (i < s.size()) {
    char c = s[i];
    if (c == '\\' && i + 1 < s.size()) {
      char n = s[i + 1];
      if (n == delim) {
        out += delim;
        i += 2;
        continue;
      }
      out += c;
      out += n;
      i += 2;
      continue;
    }
    if (c == delim) {
      i++;
      return out;
    }
    out += c;
    i++;
  }
  return out;
}

bool sed_parse(const std::string& script, std::vector<SedCmd>& out,
               bool extended, std::string& error) {
  size_t i = 0;
  auto skip_sep = [&]() {
    while (i < script.size() &&
           (script[i] == ';' || script[i] == '\n' || script[i] == ' ' ||
            script[i] == '\t'))
      i++;
  };
  auto parse_addr = [&](SedAddr& ad) -> bool {
    if (i >= script.size()) return false;
    char c = script[i];
    if (std::isdigit((unsigned char)c)) {
      long long v = 0;
      while (i < script.size() && std::isdigit((unsigned char)script[i])) {
        v = v * 10 + (script[i] - '0');
        i++;
      }
      ad.type = 1;
      ad.n = v;
      ad.has = true;
      return true;
    }
    if (c == '$') {
      ad.type = 2;
      ad.has = true;
      i++;
      return true;
    }
    if (c == '/') {
      i++;
      std::string pat = sed_pattern(sed_read_delimited(script, i, '/'), extended);
      try {
        ad.re = std::regex(pat, std::regex::ECMAScript);
      } catch (const std::regex_error& e) {
        error = std::string("invalid regex: ") + e.what();
        return false;
      }
      ad.type = 3;
      ad.has = true;
      return true;
    }
    return false;
  };
  while (true) {
    skip_sep();
    if (i >= script.size()) break;
    SedCmd c;
    if (!parse_addr(c.a1)) {
      if (i < script.size() && script[i] != 's' && script[i] != 'p' &&
          script[i] != 'd') {
        error = "unsupported sed command at '" + script.substr(i, 8) + "'";
        return false;
      }
    }
    if (i < script.size() && script[i] == ',') {
      i++;
      if (!parse_addr(c.a2)) {
        error = "invalid second address";
        return false;
      }
    }
    while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) i++;
    if (i >= script.size()) break;
    c.cmd = script[i++];
    if (c.cmd == '!') {
      c.negate = true;
      if (i >= script.size()) {
        error = "unexpected end of script";
        return false;
      }
      c.cmd = script[i++];
    }
    if (c.cmd == 'p' || c.cmd == 'd') {
      out.push_back(std::move(c));
      continue;
    }
    if (c.cmd != 's') {
      error = std::string("unsupported sed command '") + c.cmd + "'";
      return false;
    }
    if (i >= script.size()) {
      error = "unterminated 's' command";
      return false;
    }
    char delim = script[i++];
    std::string pat = sed_read_delimited(script, i, delim);
    std::string rep = sed_read_delimited(script, i, delim);
    std::string flags;
    while (i < script.size() && script[i] != ';' && script[i] != '\n')
      flags += script[i++];
    bool icase = false;
    for (char f : flags) {
      if (f == 'g') c.global = true;
      else if (f == 'p') c.print_flag = true;
      else if (f == 'i' || f == 'I') icase = true;
      else if (f >= '1' && f <= '9') { /* numeric occurrence: treat as none */ }
      else if (f == ' ') { /* ignore */ }
      else {
        error = std::string("unknown sed flag '") + f + "'";
        return false;
      }
    }
    try {
      c.sre = std::regex(sed_pattern(pat, extended),
                         std::regex::ECMAScript |
                             (icase ? std::regex::icase
                                    : std::regex::flag_type(0)));
    } catch (const std::regex_error& e) {
      error = std::string("invalid regex: ") + e.what();
      return false;
    }
    c.rep = rep;
    out.push_back(std::move(c));
  }
  if (out.empty()) {
    error = "empty sed script";
    return false;
  }
  return true;
}

std::string sed_expand_rep(const std::string& rep, const std::smatch& m) {
  std::string out;
  for (size_t i = 0; i < rep.size(); i++) {
    char c = rep[i];
    if (c == '&') {
      out += m[0].str();
      continue;
    }
    if (c == '\\' && i + 1 < rep.size()) {
      char n = rep[i + 1];
      if (n >= '0' && n <= '9') {
        size_t idx = (size_t)(n - '0');
        if (idx < m.size()) out += m[idx].str();
        i++;
        continue;
      }
      switch (n) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case '\\': out += '\\'; break;
        case '&': out += '&'; break;
        default: out += n; break;
      }
      i++;
      continue;
    }
    out += c;
  }
  return out;
}

std::string sed_subst(const std::string& line, const SedCmd& c, bool& did) {
  std::string out;
  auto begin = line.cbegin();
  auto end = line.cend();
  std::smatch m;
  did = false;
  while (begin != end && std::regex_search(begin, end, m, c.sre)) {
    out.append(begin, m[0].first);
    out += sed_expand_rep(c.rep, m);
    did = true;
    if (m[0].length() == 0) {
      if (m[0].second == end) {
        begin = m[0].second;
        break;
      }
      out += *m[0].second;
      begin = m[0].second + 1;
    } else {
      begin = m[0].second;
    }
    if (!c.global) break;
  }
  out.append(begin, end);
  return out;
}

bool sed_addr_match(const SedAddr& ad, const std::string& line, long long lineno,
                    long long total) {
  switch (ad.type) {
    case 1: return lineno == ad.n;
    case 2: return lineno == total;
    case 3: return std::regex_search(line, ad.re);
    default: return true;
  }
}

bool sed_cmd_applies(SedCmd& c, const std::string& line, long long lineno,
                     long long total) {
  bool match;
  if (!c.a1.has) {
    match = true;
  } else if (!c.a2.has) {
    match = sed_addr_match(c.a1, line, lineno, total);
  } else {
    if (!c.range_active) {
      if (sed_addr_match(c.a1, line, lineno, total)) {
        c.range_active = true;
        match = true;
        if (sed_addr_match(c.a2, line, lineno, total)) c.range_active = false;
      } else {
        match = false;
      }
    } else {
      match = true;
      if (sed_addr_match(c.a2, line, lineno, total)) c.range_active = false;
    }
  }
  return c.negate ? !match : match;
}

}  // namespace

int cmd_sed(const Args& a) {
  bool quiet = false;
  bool inplace = false;
  bool extended = false;
  std::string suffix;
  std::vector<std::string> scripts;
  Args files;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "--") continue;
    if (s == "-n" || s == "--quiet" || s == "--silent") {
      quiet = true;
      continue;
    }
    if (s == "-e" || s == "--expression") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'e'");
        return 2;
      }
      scripts.push_back(a[++i]);
      continue;
    }
    if (s == "-i" || s == "--in-place") {
      inplace = true;
      continue;
    }
    if (starts_with(s, "-i") && s.size() > 2) {
      inplace = true;
      suffix = s.substr(2);
      continue;
    }
    if (s == "-E" || s == "-r" || s == "--regexp-extended") {
      extended = true;
      continue;
    }
    if (s == "-s" || s == "--separate") continue;
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      err("invalid option -- '" + s.substr(1, 1) + "'");
      return 2;
    }
    if (scripts.empty()) {
      scripts.push_back(s);
      continue;
    }
    files.push_back(s);
  }
  if (scripts.empty()) {
    err("usage: sed [-n] [-e SCRIPT] [-i[SUFFIX]] SCRIPT [FILE...]");
    return 2;
  }
  std::vector<SedCmd> prog;
  std::string perr;
  for (const auto& sc : scripts) {
    if (!sed_parse(sc, prog, extended, perr)) {
      err(perr);
      return 2;
    }
  }
  if (files.empty()) files.push_back("-");
  int rc = 0;
  for (const auto& f : files) {
    bool ok = true;
    std::vector<std::string> lines = read_lines(f, ok);
    if (!ok) {
      err2(f == "-" ? "stdin" : f, std::strerror(errno));
      rc = 1;
      continue;
    }
    for (auto& c : prog) c.range_active = false;
    std::string out;
    long long total = (long long)lines.size();
    for (long long idx = 0; idx < total; idx++) {
      std::string line = lines[(size_t)idx];
      bool deleted = false;
      for (auto& c : prog) {
        if (!sed_cmd_applies(c, line, idx + 1, total)) continue;
        if (c.cmd == 'd') {
          deleted = true;
          break;
        }
        if (c.cmd == 'p') {
          out += line + "\n";
          continue;
        }
        if (c.cmd == 's') {
          bool did = false;
          std::string nl = sed_subst(line, c, did);
          if (did) line = nl;
          if (did && c.print_flag) out += line + "\n";
        }
      }
      if (!deleted && !quiet) out += line + "\n";
    }
    if (inplace && f != "-") {
      if (!suffix.empty()) {
        std::string backup = f + suffix;
        ::unlink(backup.c_str());
        if (::link(f.c_str(), backup.c_str()) != 0) {
          // fall back to a copy
          std::string data;
          if (read_all(f, data)) write_all(backup, data);
        }
      }
      if (!write_all(f, out)) {
        err2(f, std::strerror(errno));
        rc = 1;
      }
    } else {
      wr(out);
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("head", cmd_head, "print the first lines (-n N, default 10)");
ZC_CMD("tail", cmd_tail, "print the last lines (-n N, default 10)");
ZC_CMD("wc", cmd_wc, "count lines, words, bytes, chars (-l -w -c -m)");
ZC_CMD("sort", cmd_sort, "sort lines (-n -r -u -k N)");
ZC_CMD("uniq", cmd_uniq, "filter adjacent duplicate lines (-c -d -u)");
ZC_CMD("cut", cmd_cut, "select fields or characters (-d -f -c -s)");
ZC_CMD("tr", cmd_tr, "translate or delete characters (-d -s)");
ZC_CMD("tee", cmd_tee, "copy stdin to files and stdout (-a)");
ZC_CMD("split", cmd_split, "split a file into pieces (-l N, -b N)");
ZC_CMD("grep", cmd_grep,
       "print matching lines (-i -v -n -c -l -L -w -E -F -r -q --include)");
ZC_CMD("sed", cmd_sed,
       "stream editor (s///, p, d, -n, -e, -i, addresses N,M and /re/)");

}  // namespace zc
