// search.cpp - traversal helpers: find, xargs
#include "common.h"

#include <fnmatch.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>

namespace zc {
namespace {

bool glob_match(const std::string& pattern, const std::string& name,
                bool icase) {
  if (icase) {
    std::string p = lower(pattern), n = lower(name);
    return ::fnmatch(p.c_str(), n.c_str(), 0) == 0;
  }
  return ::fnmatch(pattern.c_str(), name.c_str(), 0) == 0;
}

std::string type_char(mode_t m) {
  if (S_ISREG(m)) return "f";
  if (S_ISDIR(m)) return "d";
  if (S_ISLNK(m)) return "l";
  if (S_ISBLK(m)) return "b";
  if (S_ISCHR(m)) return "c";
  if (S_ISFIFO(m)) return "p";
  if (S_ISSOCK(m)) return "s";
  return "?";
}

struct FindPred {
  enum Kind { NAME, INAME, TYPE, MAXDEPTH, MINDEPTH, PRINT, DELETE, EXEC } kind;
  std::string arg;
  long long num = 0;
  std::vector<std::string> argv;  // for EXEC (without the trailing ';')
};

struct FindState {
  std::vector<FindPred> preds;
  bool has_action = false;
  bool do_delete = false;
  long long maxdepth = LLONG_MAX;
  long long mindepth = 0;
  int rc = 0;
};

bool find_eval(FindState& st, const std::string& path, const std::string& name,
               const struct stat& sb, long long depth) {
  bool keep = true;
  for (auto& p : st.preds) {
    switch (p.kind) {
      case FindPred::NAME:
        if (!glob_match(p.arg, name, false)) keep = false;
        break;
      case FindPred::INAME:
        if (!glob_match(p.arg, name, true)) keep = false;
        break;
      case FindPred::TYPE: {
        std::string t = type_char(sb.st_mode);
        // -type may take a list like "f,d" in some finds; support single char
        if (p.arg.empty() || t[0] != p.arg[0]) keep = false;
        break;
      }
      case FindPred::MAXDEPTH:
      case FindPred::MINDEPTH:
        break;  // handled by the walker
      case FindPred::PRINT:
        if (keep && depth >= st.mindepth) wrln(path);
        break;
      case FindPred::DELETE:
        if (keep && depth >= st.mindepth) {
          if (path == "/" || path == "." || path == "..") {
            err2(path, "refusing to delete");
            st.rc = 1;
          } else if (S_ISDIR(sb.st_mode)) {
            if (::rmdir(path.c_str()) != 0) {
              err2(path, std::strerror(errno));
              st.rc = 1;
            }
          } else if (::unlink(path.c_str()) != 0) {
            err2(path, std::strerror(errno));
            st.rc = 1;
          }
        }
        break;
      case FindPred::EXEC: {
        if (!keep || depth < st.mindepth) break;
        std::vector<std::string> cmd;
        for (const auto& a : p.argv) {
          if (a == "{}") {
            cmd.push_back(path);
          } else {
            std::string s = a;
            size_t pos;
            while ((pos = s.find("{}")) != std::string::npos)
              s.replace(pos, 2, path);
            cmd.push_back(s);
          }
        }
        int r = run_process(cmd);
        if (r != 0) st.rc = 1;
        break;
      }
    }
  }
  return keep;
}

void find_walk(FindState& st, const std::string& path, long long depth) {
  struct stat sb;
  if (::lstat(path.c_str(), &sb) != 0) {
    err2(path, std::strerror(errno));
    st.rc = 1;
    return;
  }
  std::string name = base_name(path);
  if (st.do_delete) {
    // children first
    if (S_ISDIR(sb.st_mode) && depth < st.maxdepth) {
      std::vector<std::string> names;
      if (list_dir(path, names) == 0) {
        std::sort(names.begin(), names.end());
        for (const auto& n : names)
          find_walk(st, join_path(path, n), depth + 1);
      }
    }
    find_eval(st, path, name, sb, depth);
    return;
  }
  find_eval(st, path, name, sb, depth);
  if (S_ISDIR(sb.st_mode) && depth < st.maxdepth) {
    std::vector<std::string> names;
    if (list_dir(path, names) != 0) {
      err2(path, std::strerror(errno));
      st.rc = 1;
      return;
    }
    std::sort(names.begin(), names.end());
    for (const auto& n : names) find_walk(st, join_path(path, n), depth + 1);
  }
}

}  // namespace

int cmd_find(const Args& a) {
  FindState st;
  Args roots;
  size_t i = 0;
  while (i < a.size() && !(a[i].size() > 1 && a[i][0] == '-' && a[i] != "-" &&
                           !std::isdigit((unsigned char)a[i][1]))) {
    roots.push_back(a[i]);
    i++;
  }
  if (roots.empty()) roots.push_back(".");
  for (; i < a.size(); i++) {
    const std::string& t = a[i];
    if (t == "-name" || t == "-iname") {
      if (i + 1 >= a.size()) {
        err2(t, "requires an argument");
        return 2;
      }
      FindPred p;
      p.kind = (t == "-name") ? FindPred::NAME : FindPred::INAME;
      p.arg = a[++i];
      st.preds.push_back(p);
      continue;
    }
    if (t == "-type") {
      if (i + 1 >= a.size()) {
        err2(t, "requires an argument");
        return 2;
      }
      FindPred p;
      p.kind = FindPred::TYPE;
      p.arg = a[++i];
      st.preds.push_back(p);
      continue;
    }
    if (t == "-maxdepth" || t == "-mindepth") {
      if (i + 1 >= a.size()) {
        err2(t, "requires an argument");
        return 2;
      }
      long long v = 0;
      if (!parse_ll(a[++i], v) || v < 0) {
        err2(t, "invalid depth");
        return 2;
      }
      if (t == "-maxdepth")
        st.maxdepth = v;
      else
        st.mindepth = v;
      continue;
    }
    if (t == "-print") {
      FindPred p;
      p.kind = FindPred::PRINT;
      st.preds.push_back(p);
      st.has_action = true;
      continue;
    }
    if (t == "-delete") {
      FindPred p;
      p.kind = FindPred::DELETE;
      st.preds.push_back(p);
      st.has_action = true;
      st.do_delete = true;
      continue;
    }
    if (t == "-exec") {
      FindPred p;
      p.kind = FindPred::EXEC;
      bool terminated = false;
      while (i + 1 < a.size()) {
        i++;
        if (a[i] == ";" || a[i] == "\\;") {
          terminated = true;
          break;
        }
        p.argv.push_back(a[i]);
      }
      if (!terminated || p.argv.empty()) {
        err("-exec: missing terminating ';'");
        return 2;
      }
      st.preds.push_back(p);
      st.has_action = true;
      continue;
    }
    if (t == "-a" || t == "-and" || t == "-o" || t == "-or") {
      // Only conjunction is supported; -o is rejected for honesty.
      if (t == "-o" || t == "-or") {
        err("the -o/-or operator is not supported");
        return 2;
      }
      continue;
    }
    if (t == "(" || t == ")" || t == "!") {
      err("the grouping/negation operator '" + t + "' is not supported");
      return 2;
    }
    if (t == "-true" || t == "-false") continue;
    err("unknown predicate '" + t + "'");
    return 2;
  }
  if (!st.has_action) {
    FindPred p;
    p.kind = FindPred::PRINT;
    st.preds.push_back(p);
  }
  for (const auto& r : roots) find_walk(st, r, 0);
  return st.rc;
}

// ---------------------------------------------------------------------------
// xargs
// ---------------------------------------------------------------------------
int cmd_xargs(const Args& a) {
  long long batch = 0;
  std::string replace_str;
  bool use_replace = false;
  bool nul = false;
  bool no_run_if_empty = false;
  int delim = -1;  // -d CHAR
  bool trace = false;
  size_t i = 0;
  std::vector<std::string> cmd;
  for (; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "-n" || s == "--max-args") {
      if (i + 1 >= a.size() || !parse_ll(a[++i], batch) || batch <= 0) {
        err("invalid max-args");
        return 2;
      }
      continue;
    }
    if (starts_with(s, "-n") && s.size() > 2) {
      if (!parse_ll(s.substr(2), batch) || batch <= 0) {
        err("invalid max-args");
        return 2;
      }
      continue;
    }
    if (s == "-I" || s == "--replace") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'I'");
        return 2;
      }
      replace_str = a[++i];
      use_replace = true;
      continue;
    }
    if (starts_with(s, "-I") && s.size() > 2) {
      replace_str = s.substr(2);
      use_replace = true;
      continue;
    }
    if (s == "-0" || s == "--null") {
      nul = true;
      continue;
    }
    if (s == "-r" || s == "--no-run-if-empty") {
      no_run_if_empty = true;
      continue;
    }
    if (s == "-t" || s == "--verbose") {
      trace = true;
      continue;
    }
    if (s == "-d" || s == "--delimiter" ||
        (starts_with(s, "-d") && s.size() > 2)) {
      std::string d;
      if (s.size() > 2 && s[0] == '-')
        d = unescape(s.substr(2), false);
      else {
        if (i + 1 >= a.size()) {
          err("option requires an argument -- 'd'");
          return 2;
        }
        d = unescape(a[++i], false);
      }
      if (d.size() != 1) {
        err("delimiter must be a single character");
        return 2;
      }
      delim = (unsigned char)d[0];
      continue;
    }
    if (s == "--") {
      i++;
      break;
    }
    if (s.size() > 1 && s[0] == '-') {
      err("invalid option -- '" + s.substr(1, 1) + "'");
      return 2;
    }
    break;
  }
  for (; i < a.size(); i++) cmd.push_back(a[i]);
  if (cmd.empty()) cmd.push_back("echo");

  std::string data;
  if (!read_all("-", data)) {
    err("read error");
    return 1;
  }
  std::vector<std::string> items;
  if (nul || delim >= 0) {
    char sep = nul ? '\0' : (char)delim;
    size_t start = 0;
    for (size_t k = 0; k <= data.size(); k++) {
      if (k == data.size() || data[k] == sep) {
        if (k > start) items.push_back(data.substr(start, k - start));
        start = k + 1;
      }
    }
  } else {
    size_t k = 0;
    while (k < data.size()) {
      while (k < data.size() && (unsigned char)data[k] <= ' ')
        k++;
      if (k >= data.size()) break;
      size_t start = k;
      while (k < data.size() && (unsigned char)data[k] > ' ') k++;
      items.push_back(data.substr(start, k - start));
    }
  }
  if (items.empty() && no_run_if_empty) return 0;

  int rc = 0;
  if (use_replace) {
    for (const auto& item : items) {
      std::vector<std::string> run;
      for (const auto& c : cmd) {
        std::string s = c;
        size_t pos;
        while ((pos = s.find(replace_str)) != std::string::npos)
          s.replace(pos, replace_str.size(), item);
        run.push_back(s);
      }
      if (trace) wrln(join(run, " "));
      int r = run_process(run);
      if (r != 0) rc = 123;
    }
    if (items.empty()) {
      if (trace) wrln(join(cmd, " "));
      int r = run_process(cmd);
      if (r != 0) rc = 123;
    }
    return rc;
  }

  size_t step = (batch > 0) ? (size_t)batch : items.size();
  if (step == 0) step = 1;
  if (items.empty()) {
    if (trace) wrln(join(cmd, " "));
    int r = run_process(cmd);
    return r != 0 ? 123 : 0;
  }
  for (size_t off = 0; off < items.size(); off += step) {
    std::vector<std::string> run = cmd;
    for (size_t k = off; k < items.size() && k < off + step; k++)
      run.push_back(items[k]);
    if (trace) wrln(join(run, " "));
    int r = run_process(run);
    if (r != 0) rc = 123;
  }
  return rc;
}

ZC_CMD("find", cmd_find,
       "search for files (-name -iname -type -maxdepth -mindepth -print -delete -exec)");
ZC_CMD("xargs", cmd_xargs, "build and run commands from stdin (-n -I -0 -r)");

}  // namespace zc
