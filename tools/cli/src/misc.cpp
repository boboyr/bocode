// misc.cpp - shell/utility commands:
//   echo printf seq yes true false sleep date mktemp env printenv
//   id whoami uname test [ expr
#include "common.h"

#include <fcntl.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdio>

extern char** environ;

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
// echo
// ---------------------------------------------------------------------------
int cmd_echo(const Args& a) {
  bool newline = true;
  bool escapes = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (!take_opt(a[i], "neE")) break;
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'n') newline = false;
      if (a[i][k] == 'e') escapes = true;
      if (a[i][k] == 'E') escapes = false;
    }
  }
  std::string body;
  bool first = true;
  for (; i < a.size(); i++) {
    if (!first) body += ' ';
    first = false;
    body += a[i];
  }
  if (escapes) body = unescape(body, true);
  wr(body);
  if (newline) wr("\n");
  return 0;
}

// ---------------------------------------------------------------------------
// printf
// ---------------------------------------------------------------------------
int cmd_printf(const Args& a) {
  if (a.empty()) {
    err("usage: printf FORMAT [ARG...]");
    return 2;
  }
  std::string fmt = a[0];
  std::vector<std::string> rest(a.begin() + 1, a.end());
  size_t argi = 0;
  bool used_any = false;
  std::string out;
  for (;;) {
    bool consumed = false;
    for (size_t i = 0; i < fmt.size(); i++) {
      char c = fmt[i];
      if (c == '\\' && i + 1 < fmt.size()) {
        // escape handling: reuse unescape on the 2-char sequence
        size_t start = i;
        i++;
        if (fmt[i] == 'x') {
          while (i + 1 < fmt.size() && std::isxdigit((unsigned char)fmt[i + 1]) &&
                 i - start < 3)
            i++;
        } else if (fmt[i] >= '0' && fmt[i] <= '7') {
          int k = 0;
          while (i + 1 < fmt.size() && fmt[i + 1] >= '0' && fmt[i + 1] <= '7' &&
                 k < 2) {
            i++;
            k++;
          }
        }
        out += unescape(fmt.substr(start, i - start + 1), true);
        continue;
      }
      if (c != '%') {
        out += c;
        continue;
      }
      if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
        out += '%';
        i++;
        continue;
      }
      size_t j = i + 1;
      std::string spec = "%";
      while (j < fmt.size() && std::strchr("-+ #0", fmt[j])) spec += fmt[j++];
      while (j < fmt.size() && std::isdigit((unsigned char)fmt[j]))
        spec += fmt[j++];
      if (j < fmt.size() && fmt[j] == '.') {
        spec += fmt[j++];
        while (j < fmt.size() && std::isdigit((unsigned char)fmt[j]))
          spec += fmt[j++];
      }
      if (j >= fmt.size()) {
        out += spec;
        break;
      }
      char conv = fmt[j];
      const std::string* arg =
          argi < rest.size() ? &rest[argi] : nullptr;
      if (arg) {
        argi++;
        consumed = true;
        used_any = true;
      }
      std::string ts = spec;
      ts += conv;
      char buf[512];
      switch (conv) {
        case 's': {
          const char* s = arg ? arg->c_str() : "";
          std::snprintf(buf, sizeof buf, ts.c_str(), s);
          out += buf;
          break;
        }
        case 'c': {
          int v = arg ? (int)(unsigned char)(*arg)[0] : 0;
          std::snprintf(buf, sizeof buf, ts.c_str(), v);
          out += buf;
          break;
        }
        case 'd':
        case 'i': {
          std::string ls = spec + "lld";
          long long v = 0;
          if (arg) v = std::strtoll(arg->c_str(), nullptr, 0);
          std::snprintf(buf, sizeof buf, ls.c_str(), v);
          out += buf;
          break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
          std::string ls = spec + "ll" + std::string(1, conv);
          unsigned long long v = 0;
          if (arg) v = std::strtoull(arg->c_str(), nullptr, 0);
          std::snprintf(buf, sizeof buf, ls.c_str(), v);
          out += buf;
          break;
        }
        case 'f':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
          double v = 0;
          if (arg) v = std::strtod(arg->c_str(), nullptr);
          std::snprintf(buf, sizeof buf, ts.c_str(), v);
          out += buf;
          break;
        }
        default:
          out += spec;
          out += conv;
          break;
      }
      i = j;
    }
    if (!consumed || argi >= rest.size()) break;
    if (fmt.find('%') == std::string::npos) break;
    if (!used_any) break;
  }
  wr(out);
  return 0;
}

// ---------------------------------------------------------------------------
// seq
// ---------------------------------------------------------------------------
int cmd_seq(const Args& a) {
  std::string sep = "\n";
  std::vector<std::string> nums;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-s" || a[i] == "--separator") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 's'");
        return 2;
      }
      sep = a[++i];
      continue;
    }
    if (starts_with(a[i], "-s") && a[i].size() > 2) {
      sep = a[i].substr(2);
      continue;
    }
    if (a[i] == "-w") continue;
    if (a[i] == "--") continue;
    nums.push_back(a[i]);
  }
  if (nums.empty() || nums.size() > 3) {
    err("usage: seq [FIRST [INCR]] LAST");
    return 2;
  }
  bool all_int = true;
  for (const auto& s : nums)
    if (s.find('.') != std::string::npos || s.find('e') != std::string::npos ||
        s.find('E') != std::string::npos)
      all_int = false;
  if (all_int) {
    long long first = 1, incr = 1, last = 1;
    if (nums.size() == 1) {
      if (!parse_ll(nums[0], last)) {
        err2(nums[0], "invalid number");
        return 2;
      }
    } else if (nums.size() == 2) {
      if (!parse_ll(nums[0], first) || !parse_ll(nums[1], last)) {
        err("invalid number");
        return 2;
      }
    } else {
      if (!parse_ll(nums[0], first) || !parse_ll(nums[1], incr) ||
          !parse_ll(nums[2], last)) {
        err("invalid number");
        return 2;
      }
    }
    if (incr == 0) {
      err("increment must not be zero");
      return 2;
    }
    std::string out;
    if (incr > 0) {
      for (long long v = first; v <= last; v += incr) {
        out += num(v);
        out += sep;
      }
    } else {
      for (long long v = first; v >= last; v += incr) {
        out += num(v);
        out += sep;
      }
    }
    if (!out.empty() && sep == "\n") out.pop_back();
    wr(out);
    if (!out.empty()) wr("\n");
    return 0;
  }
  double first = 1, incr = 1, last = 1;
  int prec = 0;
  auto prec_of = [](const std::string& s) {
    size_t dot = s.find('.');
    if (dot == std::string::npos) return 0;
    int n = 0;
    for (size_t i = dot + 1; i < s.size() && std::isdigit((unsigned char)s[i]); i++)
      n++;
    return n;
  };
  for (const auto& s : nums) prec = std::max(prec, prec_of(s));
  if (nums.size() == 1) {
    last = std::strtod(nums[0].c_str(), nullptr);
  } else if (nums.size() == 2) {
    first = std::strtod(nums[0].c_str(), nullptr);
    last = std::strtod(nums[1].c_str(), nullptr);
  } else {
    first = std::strtod(nums[0].c_str(), nullptr);
    incr = std::strtod(nums[1].c_str(), nullptr);
    last = std::strtod(nums[2].c_str(), nullptr);
  }
  if (incr == 0) {
    err("increment must not be zero");
    return 2;
  }
  std::string out;
  char buf[128];
  long long guard = 0;
  for (double v = first; (incr > 0 ? v <= last + 1e-12 : v >= last - 1e-12);
       v += incr) {
    std::snprintf(buf, sizeof buf, "%.*f", prec, v);
    out += buf;
    out += sep;
    if (++guard > 200000000LL) break;
  }
  if (!out.empty() && sep == "\n") out.pop_back();
  wr(out);
  if (!out.empty()) wr("\n");
  return 0;
}

// ---------------------------------------------------------------------------
// yes / true / false / sleep
// ---------------------------------------------------------------------------
int cmd_yes(const Args& a) {
  std::string line;
  if (a.empty()) {
    line = "y\n";
  } else {
    for (size_t i = 0; i < a.size(); i++) {
      if (i) line += ' ';
      line += a[i];
    }
    line += '\n';
  }
  std::string chunk;
  while (chunk.size() < 8192) chunk += line;
  for (;;) {
    if (std::fwrite(chunk.data(), 1, chunk.size(), stdout) != chunk.size())
      return 1;
  }
  return 0;
}

int cmd_true(const Args& a) {
  (void)a;
  return 0;
}
int cmd_false(const Args& a) {
  (void)a;
  return 1;
}

int cmd_sleep(const Args& a) {
  if (a.empty()) {
    err("missing operand");
    return 2;
  }
  double total = 0;
  for (const auto& s : a) {
    double v = 0;
    if (!parse_double(s, v) || v < 0) {
      err2(s, "invalid time interval");
      return 2;
    }
    // allow suffixes s/m/h/d
    if (!s.empty()) {
      char last = s.back();
      double mult = 1;
      if (last == 'm') mult = 60;
      else if (last == 'h') mult = 3600;
      else if (last == 'd') mult = 86400;
      if (mult != 1) {
        char* end = nullptr;
        v = std::strtod(s.c_str(), &end);
        v *= mult;
      }
    }
    total += v;
  }
  struct timespec ts;
  ts.tv_sec = (time_t)total;
  ts.tv_nsec = (long)((total - (double)ts.tv_sec) * 1e9);
  if (ts.tv_nsec < 0) ts.tv_nsec = 0;
  while (::nanosleep(&ts, &ts) != 0) {
    if (errno != EINTR) return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// date
// ---------------------------------------------------------------------------
namespace {

std::string fmt_date(const std::string& fmt, const struct tm& tmv, time_t tt) {
  std::string out;
  for (size_t i = 0; i < fmt.size(); i++) {
    if (fmt[i] != '%') {
      out += fmt[i];
      continue;
    }
    if (i + 1 >= fmt.size()) {
      out += '%';
      break;
    }
    char c = fmt[++i];
    if (c == '%') {
      out += '%';
      continue;
    }
    if (c == 'n') {
      out += '\n';
      continue;
    }
    if (c == 't') {
      out += '\t';
      continue;
    }
    if (c == 's') {
      out += num((long long)tt);
      continue;
    }
    if (c == 'N') {
      struct timespec now;
      ::clock_gettime(CLOCK_REALTIME, &now);
      char b[16];
      std::snprintf(b, sizeof b, "%09ld", (long)now.tv_nsec);
      out += b;
      continue;
    }
    char spec[3] = {'%', c, 0};
    char buf[128];
    size_t n = std::strftime(buf, sizeof buf, spec, &tmv);
    if (n > 0)
      out.append(buf, n);
    else {
      out += '%';
      out += c;
    }
  }
  return out;
}

}  // namespace

int cmd_date(const Args& a) {
  bool utc = false;
  std::string format;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-u" || a[i] == "--utc" || a[i] == "--universal") {
      utc = true;
      continue;
    }
    if (a[i] == "-R" || a[i] == "--rfc-2822") {
      format = "%a, %d %b %Y %H:%M:%S %z";
      continue;
    }
    if (a[i] == "-I" || starts_with(a[i], "--iso-8601")) {
      format = "%Y-%m-%d";
      continue;
    }
    if (a[i] == "-d" || a[i] == "--date") {
      i++;
      continue;
    }
    if (!a[i].empty() && a[i][0] == '+') {
      format = a[i].substr(1);
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
  }
  time_t now = ::time(nullptr);
  struct tm tmv;
  if (utc)
    gmtime_r(&now, &tmv);
  else
    localtime_r(&now, &tmv);
  if (format.empty()) format = "%a %b %e %H:%M:%S %Z %Y";
  wrln(fmt_date(format, tmv, now));
  return 0;
}

// ---------------------------------------------------------------------------
// mktemp
// ---------------------------------------------------------------------------
int cmd_mktemp(const Args& a) {
  bool as_dir = false, dry_run = false, quiet = false;
  std::string tmpl;
  std::string tmpdir;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-d" || a[i] == "--directory") {
      as_dir = true;
      continue;
    }
    if (a[i] == "-u" || a[i] == "--dry-run") {
      dry_run = true;
      continue;
    }
    if (a[i] == "-q" || a[i] == "--quiet") {
      quiet = true;
      continue;
    }
    if (a[i] == "-p" || a[i] == "--tmpdir") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'p'");
        return 2;
      }
      tmpdir = a[++i];
      continue;
    }
    if (starts_with(a[i], "--tmpdir=")) {
      tmpdir = a[i].substr(9);
      continue;
    }
    if (a[i] == "--") continue;
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    if (tmpl.empty())
      tmpl = a[i];
    else {
      err("too many templates");
      return 2;
    }
  }
  if (tmpl.empty()) {
    std::string dir = tmpdir.empty() ? temp_root() : tmpdir;
    tmpl = join_path(dir, "tmp.XXXXXXXXXX");
  } else if (tmpl.find("XXX") == std::string::npos) {
    if (tmpl.back() == '/') tmpl += "tmp.XXXXXX";
    else tmpl += ".XXXXXX";
  }
  size_t xpos = tmpl.rfind("XXX");
  if (xpos == std::string::npos) {
    err2(tmpl, "template must contain at least three Xs");
    return 2;
  }
  size_t xstart = xpos;
  while (xstart > 0 && tmpl[xstart - 1] == 'X') xstart--;
  size_t xcount = tmpl.size() - xstart;
  static unsigned long counter = 0;
  const char* alphabet =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  unsigned long seed = (unsigned long)::getpid() * 2654435761UL +
                       (unsigned long)::time(nullptr) * 40503UL + ++counter;
  for (int attempt = 0; attempt < 200; attempt++) {
    std::string name = tmpl.substr(0, xstart);
    unsigned long s = seed;
    for (size_t k = 0; k < xcount; k++) {
      s = s * 6364136223846793005ULL + 1442695040888963407ULL;
      name += alphabet[(s >> 33) % 62];
    }
    struct stat st;
    if (::lstat(name.c_str(), &st) == 0) {
      seed += 7919;
      continue;
    }
    if (dry_run) {
      wrln(name);
      return 0;
    }
    if (as_dir) {
      if (::mkdir(name.c_str(), 0700) == 0) {
        wrln(name);
        return 0;
      }
    } else {
      int fd = ::open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
      if (fd >= 0) {
        ::close(fd);
        wrln(name);
        return 0;
      }
    }
    if (errno != EEXIST) {
      if (!quiet) err2(name, std::strerror(errno));
      return 1;
    }
    seed += 7919;
  }
  if (!quiet) err("failed to create temporary file");
  return 1;
}

// ---------------------------------------------------------------------------
// env / printenv
// ---------------------------------------------------------------------------
int cmd_env(const Args& a) {
  bool ignore = false;
  std::vector<std::string> unset;
  std::vector<std::pair<std::string, std::string>> sets;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-i" || a[i] == "--ignore-environment") {
      ignore = true;
      continue;
    }
    if (a[i] == "-u" || a[i] == "--unset") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 'u'");
        return 2;
      }
      unset.push_back(a[++i]);
      continue;
    }
    if (starts_with(a[i], "--unset=")) {
      unset.push_back(a[i].substr(8));
      continue;
    }
    if (a[i] == "-0" || a[i] == "--null") continue;
    if (a[i] == "--") {
      i++;
      break;
    }
    size_t eq = a[i].find('=');
    if (eq != std::string::npos && eq > 0) {
      sets.push_back({a[i].substr(0, eq), a[i].substr(eq + 1)});
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    break;
  }
  // Build the environment.
  std::vector<std::string> envs;
  if (!ignore) {
    for (char** e = environ; e && *e; e++) {
      std::string s = *e;
      std::string key = s.substr(0, s.find('='));
      bool drop = false;
      for (const auto& u : unset)
        if (u == key) drop = true;
      for (const auto& p : sets)
        if (p.first == key) drop = true;
      if (!drop) envs.push_back(s);
    }
  }
  for (const auto& p : sets) envs.push_back(p.first + "=" + p.second);
  if (i >= a.size()) {
    for (const auto& e : envs) wrln(e);
    return 0;
  }
  std::vector<std::string> cmd(a.begin() + i, a.end());
  std::vector<char*> av, ev;
  for (const auto& s : cmd) av.push_back(const_cast<char*>(s.c_str()));
  av.push_back(nullptr);
  for (const auto& s : envs) ev.push_back(const_cast<char*>(s.c_str()));
  ev.push_back(nullptr);
  std::fflush(stdout);
  ::execvpe(av[0], av.data(), ev.data());
  err2(av[0], std::strerror(errno));
  return errno == ENOENT ? 127 : 126;
}

int cmd_printenv(const Args& a) {
  if (a.empty()) {
    for (char** e = environ; e && *e; e++) wrln(*e);
    return 0;
  }
  int rc = 0;
  for (const auto& name : a) {
    const char* v = std::getenv(name.c_str());
    if (v)
      wrln(v);
    else
      rc = 1;
  }
  return rc;
}

// ---------------------------------------------------------------------------
// id / whoami / uname
// ---------------------------------------------------------------------------
int cmd_id(const Args& a) {
  bool u = false, g = false, G = false, n = false;
  for (size_t i = 0; i < a.size(); i++) {
    if (!take_opt(a[i], "ugnG")) continue;
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'u') u = true;
      if (a[i][k] == 'g') g = true;
      if (a[i][k] == 'G') G = true;
      if (a[i][k] == 'n') n = true;
    }
  }
  uid_t uid = ::geteuid();
  gid_t gid = ::getegid();
  std::string uname_s = passwd_name(uid);
  std::string gname_s = group_name(gid);
  if (u) {
    if (n) wrln(uname_s.empty() ? num((long long)uid) : uname_s);
    else wrln(num((long long)uid));
    return 0;
  }
  if (g) {
    if (n) wrln(gname_s.empty() ? num((long long)gid) : gname_s);
    else wrln(num((long long)gid));
    return 0;
  }
  if (G) {
    gid_t groups[256];
    int ng = ::getgroups(256, groups);
    std::string out;
    if (ng > 0) {
      for (int i = 0; i < ng; i++) {
        if (i) out += " ";
        if (n) {
          std::string gn = group_name(groups[i]);
          out += gn.empty() ? num((long long)groups[i]) : gn;
        } else {
          out += num((long long)groups[i]);
        }
      }
    } else {
      out = n ? (gname_s.empty() ? num((long long)gid) : gname_s)
              : num((long long)gid);
    }
    wrln(out);
    return 0;
  }
  std::string line = "uid=" + num((long long)uid);
  if (!uname_s.empty()) line += "(" + uname_s + ")";
  line += " gid=" + num((long long)gid);
  if (!gname_s.empty()) line += "(" + gname_s + ")";
  gid_t groups[256];
  int ng = ::getgroups(256, groups);
  if (ng > 0) {
    line += " groups=";
    for (int i = 0; i < ng; i++) {
      if (i) line += ",";
      std::string gn = group_name(groups[i]);
      line += num((long long)groups[i]);
      if (!gn.empty()) line += "(" + gn + ")";
    }
  }
  wrln(line);
  return 0;
}

int cmd_whoami(const Args& a) {
  (void)a;
  uid_t uid = ::geteuid();
  std::string nm = passwd_name(uid);
  if (!nm.empty()) {
    wrln(nm);
    return 0;
  }
  const char* env = std::getenv("LOGNAME");
  if (!env) env = std::getenv("USER");
  if (env && *env) {
    wrln(env);
    return 0;
  }
  wrln(num((long long)uid));
  return 1;
}

int cmd_uname(const Args& a) {
  struct utsname u;
  if (::uname(&u) != 0) {
    err(std::string("uname: ") + std::strerror(errno));
    return 1;
  }
  bool all = false;
  std::string out;
  std::vector<char> order;
  if (a.empty()) order.push_back('s');
  for (size_t i = 0; i < a.size(); i++) {
    if (!take_opt(a[i], "asrmnvo")) {
      if (a[i].size() > 1 && a[i][0] == '-') {
        err("invalid option -- '" + a[i].substr(1, 1) + "'");
        return 2;
      }
      continue;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'a') all = true;
      else order.push_back(a[i][k]);
    }
  }
  if (all) {
    order.clear();
    for (char c : std::string("snrvmo")) order.push_back(c);
  }
  for (char c : order) {
    const char* v = "";
    switch (c) {
      case 's': v = u.sysname; break;
      case 'n': v = u.nodename; break;
      case 'r': v = u.release; break;
      case 'v': v = u.version; break;
      case 'm': v = u.machine; break;
      case 'o': v = "GNU/Linux"; break;
      default: continue;
    }
    if (!out.empty()) out += ' ';
    out += v;
  }
  wrln(out);
  return 0;
}

// ---------------------------------------------------------------------------
// test / [
// ---------------------------------------------------------------------------
namespace {

struct TestCtx {
  Args a;
  size_t i = 0;
  bool bad = false;
  std::string msg;
};

bool test_primary(TestCtx& c);

bool test_string_truth(const std::string& s) { return !s.empty(); }

bool test_unary(const std::string& op, const std::string& arg) {
  struct stat st;
  if (op == "-e" || op == "-a") return ::stat(arg.c_str(), &st) == 0;
  if (op == "-f") return ::stat(arg.c_str(), &st) == 0 && S_ISREG(st.st_mode);
  if (op == "-d") return ::stat(arg.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
  if (op == "-L" || op == "-h")
    return ::lstat(arg.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
  if (op == "-b") return ::stat(arg.c_str(), &st) == 0 && S_ISBLK(st.st_mode);
  if (op == "-c") return ::stat(arg.c_str(), &st) == 0 && S_ISCHR(st.st_mode);
  if (op == "-p") return ::stat(arg.c_str(), &st) == 0 && S_ISFIFO(st.st_mode);
  if (op == "-S") return ::stat(arg.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
  if (op == "-r") return ::access(arg.c_str(), R_OK) == 0;
  if (op == "-w") return ::access(arg.c_str(), W_OK) == 0;
  if (op == "-x") return ::access(arg.c_str(), X_OK) == 0;
  if (op == "-s") return ::stat(arg.c_str(), &st) == 0 && st.st_size > 0;
  if (op == "-z") return arg.empty();
  if (op == "-n") return !arg.empty();
  if (op == "-t") return false;
  if (op == "-g") return ::stat(arg.c_str(), &st) == 0 && (st.st_mode & S_ISGID);
  if (op == "-u") return ::stat(arg.c_str(), &st) == 0 && (st.st_mode & S_ISUID);
  return false;
}

bool test_is_unary(const std::string& op) {
  static const char* ops[] = {"-e", "-a", "-f", "-d", "-L", "-h", "-b", "-c",
                              "-p", "-S", "-r", "-w", "-x", "-s", "-z", "-n",
                              "-t", "-g", "-u"};
  for (const char* o : ops)
    if (op == o) return true;
  return false;
}

bool test_binary(const std::string& l, const std::string& op,
                 const std::string& r, bool& ok) {
  ok = true;
  if (op == "=" || op == "==") return l == r;
  if (op == "!=") return l != r;
  if (op == "<") return l < r;
  if (op == ">") return l > r;
  long long a = 0, b = 0;
  if (!parse_ll(l, a) || !parse_ll(r, b)) {
    ok = false;
    return false;
  }
  if (op == "-eq") return a == b;
  if (op == "-ne") return a != b;
  if (op == "-lt") return a < b;
  if (op == "-gt") return a > b;
  if (op == "-le") return a <= b;
  if (op == "-ge") return a >= b;
  ok = false;
  return false;
}

bool test_is_binary(const std::string& op) {
  static const char* ops[] = {"=", "==", "!=", "-eq", "-ne", "-lt",
                              "-gt", "-le", "-ge", "<", ">"};
  for (const char* o : ops)
    if (op == o) return true;
  return false;
}

bool test_primary(TestCtx& c) {
  if (c.i >= c.a.size()) {
    c.bad = true;
    c.msg = "missing expression";
    return false;
  }
  const std::string& tok = c.a[c.i];
  if (tok == "!") {
    c.i++;
    return !test_primary(c);
  }
  if (tok == "(") {
    c.i++;
    // parse or-expression until ')'
    // (handled by caller chain: test_expr)
    c.bad = true;
    c.msg = "parentheses not supported in this position";
    return false;
  }
  if (test_is_unary(tok)) {
    if (c.i + 1 >= c.a.size()) {
      c.bad = true;
      c.msg = "missing argument to '" + tok + "'";
      return false;
    }
    std::string arg = c.a[c.i + 1];
    c.i += 2;
    return test_unary(tok, arg);
  }
  // binary?
  if (c.i + 2 < c.a.size() && test_is_binary(c.a[c.i + 1])) {
    std::string l = c.a[c.i], op = c.a[c.i + 1], r = c.a[c.i + 2];
    c.i += 3;
    bool ok = true;
    bool res = test_binary(l, op, r, ok);
    if (!ok) {
      c.bad = true;
      c.msg = "integer expression expected";
      return false;
    }
    return res;
  }
  c.i++;
  return test_string_truth(tok);
}

bool test_and(TestCtx& c);

bool test_not(TestCtx& c) {
  if (c.i < c.a.size() && c.a[c.i] == "!") {
    c.i++;
    return !test_not(c);
  }
  return test_primary(c);
}

bool test_and(TestCtx& c) {
  bool v = test_not(c);
  while (!c.bad && c.i < c.a.size() && c.a[c.i] == "-a") {
    c.i++;
    bool r = test_not(c);
    v = v && r;
  }
  return v;
}

bool test_or(TestCtx& c) {
  bool v = test_and(c);
  while (!c.bad && c.i < c.a.size() && c.a[c.i] == "-o") {
    c.i++;
    bool r = test_and(c);
    v = v || r;
  }
  return v;
}

int test_main(const Args& args) {
  TestCtx c;
  c.a = args;
  if (g_prog == "[" && !c.a.empty() && c.a.back() == "]") c.a.pop_back();
  if (c.a.empty()) return 1;  // `test` with no args is false
  bool v = test_or(c);
  if (c.bad) {
    err(c.msg.empty() ? "invalid expression" : c.msg);
    return 2;
  }
  if (c.i < c.a.size()) {
    err("too many arguments");
    return 2;
  }
  return v ? 0 : 1;
}

}  // namespace

int cmd_test(const Args& a) { return test_main(a); }

// ---------------------------------------------------------------------------
// expr
// ---------------------------------------------------------------------------
int cmd_expr(const Args& a) {
  if (a.empty()) {
    err("missing operand");
    return 2;
  }
  if (a[0] == "length" || a[0] == "strlen") {
    if (a.size() < 2) {
      err("missing operand");
      return 2;
    }
    wrln(num((long long)a[1].size()));
    return (long long)a[1].size() != 0 ? 0 : 1;
  }
  if (a[0] == "substr") {
    if (a.size() < 4) {
      err("usage: expr substr STRING POS LEN");
      return 2;
    }
    long long pos = 1, len = 0;
    if (!parse_ll(a[2], pos) || !parse_ll(a[3], len)) return 2;
    const std::string& s = a[1];
    if (pos < 1) pos = 1;
    if (pos > (long long)s.size() || len <= 0) return 1;
    wrln(s.substr((size_t)pos - 1, (size_t)len));
    return 0;
  }
  if (a.size() < 3) {
    wrln(a[0]);
    return a[0].empty() || a[0] == "0" ? 1 : 0;
  }
  const std::string& l = a[0];
  const std::string& op = a[1];
  const std::string& r = a[2];
  if (op == "|") {
    wrln((l.empty() || l == "0") ? r : l);
    return 0;
  }
  if (op == "&") {
    wrln((l.empty() || l == "0") ? l : r);
    return 0;
  }
  bool ok = true;
  if (op == "=" || op == "==" || op == "!=" || op == "<" || op == ">" ||
      op == "<=" || op == ">=") {
    bool res = test_binary(l, op, r, ok);
    wrln(res ? "1" : "0");
    return res ? 0 : 1;
  }
  long long lv = 0, rv = 0;
  bool lnum = parse_ll(l, lv), rnum = parse_ll(r, rv);
  if (!lnum || !rnum) {
    // string comparison fallback
    if (op == "=") {
      wrln(l == r ? "1" : "0");
      return l == r ? 0 : 1;
    }
    err("non-integer argument");
    return 2;
  }
  long long res = 0;
  if (op == "+")
    res = lv + rv;
  else if (op == "-")
    res = lv - rv;
  else if (op == "*")
    res = lv * rv;
  else if (op == "/") {
    if (rv == 0) {
      err("division by zero");
      return 2;
    }
    res = lv / rv;
  } else if (op == "%") {
    if (rv == 0) {
      err("division by zero");
      return 2;
    }
    res = lv % rv;
  } else {
    err("unexpected operator '" + op + "'");
    return 2;
  }
  wrln(num(res));
  return res != 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("echo", cmd_echo, "print arguments (-n, -e escapes)");
ZC_CMD("printf", cmd_printf, "format and print data (%s %d and escapes)");
ZC_CMD("seq", cmd_seq, "print a sequence of numbers (-s SEP)");
ZC_CMD("yes", cmd_yes, "print a string repeatedly");
ZC_CMD("true", cmd_true, "do nothing, successfully");
ZC_CMD("false", cmd_false, "do nothing, unsuccessfully");
ZC_CMD("sleep", cmd_sleep, "delay for a number of seconds (fractional ok)");
ZC_CMD("date", cmd_date, "print date/time (-u, +FORMAT)");
ZC_CMD("mktemp", cmd_mktemp, "make a temporary file or directory (-d -u)");
ZC_CMD("env", cmd_env, "run a command with a modified environment");
ZC_CMD("printenv", cmd_printenv, "print environment variables");
ZC_CMD("id", cmd_id, "print user and group ids (-u -g -G -n)");
ZC_CMD("whoami", cmd_whoami, "print effective user name");
ZC_CMD("uname", cmd_uname, "print system information (-a -s -r -m -n -v)");
ZC_CMD("test", cmd_test, "evaluate a conditional expression");
ZC_CMD("[", cmd_test, "evaluate a conditional expression (alias of test)");
ZC_CMD("expr", cmd_expr, "evaluate an expression (+ - * / % = != length)");

}  // namespace zc
