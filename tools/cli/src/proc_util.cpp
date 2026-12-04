// proc_util.cpp - process inspection, hashing and misc utilities.
//
// Commands added by this translation unit:
//   ps, kill, pgrep, pkill, free, uptime, which, base64,
//   sha256sum, sha1sum, md5sum, hexdump, xxd
//
// Design notes:
//   * Everything is read straight out of /proc (no libproc, no <procfs.h>),
//     which is the only portable way on Android and on plain Linux.
//   * Hashing is implemented locally (MD5/SHA-1/SHA-256) so the static binary
//     never links OpenSSL; digests are fed 64 KiB at a time so a multi-GB
//     file is never held in memory.  All word loads/stores are done
//     byte-by-byte, so the result is identical on little- and big-endian
//     hosts (aarch64 is little-endian).
//   * Options are parsed by hand (no getopt) to match the rest of zcli and to
//     keep the output format predictable.
#include "common.h"

#include <dirent.h>
#include <fcntl.h>
#include <regex.h>
#include <signal.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace {

// ===========================================================================
// Small local helpers
// ===========================================================================

bool is_all_digits(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

long long ll_or(const std::string& s, long long def) {
  long long v = 0;
  if (!zc::leading_ll(s, v)) return def;
  return v;
}

std::string pad_left(const std::string& s, size_t w) {
  if (s.size() >= w) return s;
  return std::string(w - s.size(), ' ') + s;
}

std::string pad_right(const std::string& s, size_t w) {
  if (s.size() >= w) return s;
  return s + std::string(w - s.size(), ' ');
}

// A tiny column layout engine shared by ps and free.
struct ColSpec {
  std::string name;
  size_t width;
  bool right;
};

void print_table(const std::vector<ColSpec>& cols,
                 const std::vector<std::vector<std::string>>& rows,
                 bool header) {
  auto emit = [&](const std::vector<std::string>& row) {
    std::string line;
    for (size_t i = 0; i < cols.size(); i++) {
      std::string v = i < row.size() ? row[i] : std::string();
      bool last = (i + 1 == cols.size());
      if (last && cols[i].width == 0) {
        line += v;
        break;
      }
      size_t w = cols[i].width ? cols[i].width : 16;
      if (v.size() > w) v = v.substr(0, w);
      line += cols[i].right ? pad_left(v, w) : pad_right(v, w);
      line += ' ';
    }
    zc::wrln(line);
  };
  if (header) {
    std::vector<std::string> h;
    for (const auto& c : cols) h.push_back(c.name);
    emit(h);
  }
  for (const auto& r : rows) emit(r);
}

// ===========================================================================
// /proc scanning shared by ps / pgrep / pkill
// ===========================================================================

struct Proc {
  int pid = 0;
  int ppid = 0;
  int tty_nr = 0;
  char state = '?';
  long long rss_pages = 0;
  unsigned long long vsz = 0;
  unsigned long long utime = 0;
  unsigned long long stime = 0;
  uid_t uid = 0;
  std::string comm;
  std::string cmdline;
};

const std::string& user_name(uid_t uid) {
  static std::map<uid_t, std::string> cache;
  auto it = cache.find(uid);
  if (it != cache.end()) return it->second;
  std::string n = zc::passwd_name(uid);
  if (n.empty()) {
    // Android has no useful /etc/passwd; fall back to the well-known ids and
    // then to the numeric id (never to a private app path).
    if (uid == 0) n = "root";
    else if (uid == 1000) n = "system";
    else if (uid == 2000) n = "shell";
    else n = zc::num((long long)uid);
  }
  return cache.emplace(uid, n).first->second;
}

std::string tty_name(int tty_nr) {
  if (tty_nr <= 0) return "-";
  int major = (tty_nr >> 8) & 0xfff;
  int minor = (tty_nr & 0xff) | ((tty_nr >> 12) & 0xfff00);
  if (major >= 136 && major <= 143)
    return "pts/" + zc::num(minor + (major - 136) * 256);
  if (major == 4) return "tty" + zc::num(minor);
  return zc::num(major) + ":" + zc::num(minor);
}

std::string trunc_comm(const std::string& c) {
  return c.size() > 15 ? c.substr(0, 15) : c;
}

// Reads /proc/<pid>/stat (always) and, when want_cmdline, /proc/<pid>/cmdline.
bool load_proc(int pid, Proc& p, bool want_cmdline) {
  p.pid = pid;
  const std::string dir = "/proc/" + zc::num(pid);
  std::string s;
  if (!zc::read_all(dir + "/stat", s) || s.empty()) return false;
  size_t lp = s.find('(');
  size_t rp = s.rfind(')');
  if (lp == std::string::npos || rp == std::string::npos || rp <= lp + 1)
    return false;
  p.comm = s.substr(lp + 1, rp - lp - 1);
  std::vector<std::string> f = zc::split_ws(s.substr(rp + 1));
  // f[0] is field 3 (state): ppid=4, tty_nr=7, utime=14, stime=15,
  // starttime=22, vsize=23, rss=24 of the raw stat line.
  if (f.size() < 22) return false;
  auto field = [&](size_t i) -> long long { return ll_or(f[i], 0); };
  p.state = f[0].empty() ? '?' : f[0][0];
  p.ppid = (int)field(1);
  p.tty_nr = (int)field(4);
  p.utime = (unsigned long long)std::max<long long>(0, field(11));
  p.stime = (unsigned long long)std::max<long long>(0, field(12));
  p.vsz = (unsigned long long)std::max<long long>(0, field(20));
  p.rss_pages = field(21);
  struct stat st;
  p.uid = zc::path_stat(dir, st) ? st.st_uid : (uid_t)0;
  if (want_cmdline) {
    std::string cl;
    if (zc::read_all(dir + "/cmdline", cl)) {
      for (char& c : cl)
        if (c == '\0') c = ' ';
      while (!cl.empty() && cl.back() == ' ') cl.pop_back();
      p.cmdline = cl;
    }
  }
  return true;
}

std::vector<int> list_pids() {
  std::vector<int> pids;
  DIR* d = ::opendir("/proc");
  if (!d) return pids;
  struct dirent* e;
  while ((e = ::readdir(d)) != nullptr) {
    const char* n = e->d_name;
    if (!n || !*n || !is_all_digits(n)) continue;
    long long v = 0;
    if (!zc::parse_ll(n, v) || v <= 0) continue;
    pids.push_back((int)v);
  }
  ::closedir(d);
  std::sort(pids.begin(), pids.end());
  return pids;
}

std::string proc_time(const Proc& p) {
  long hz = ::sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  unsigned long long ticks = p.utime + p.stime;
  unsigned long long secs = ticks / (unsigned long long)hz;
  unsigned long long h = secs / 3600;
  unsigned long long m = (secs / 60) % 60;
  unsigned long long s = secs % 60;
  char b[64];
  if (h > 0)
    std::snprintf(b, sizeof b, "%llu:%02llu:%02llu", h, m, s);
  else
    std::snprintf(b, sizeof b, "%llu:%02llu", m, s);
  return b;
}

std::string command_of(const Proc& p) {
  if (!p.cmdline.empty()) {
    std::string out = p.cmdline;
    // /proc/<pid>/cmdline keeps the original control characters; collapse
    // them so one process never breaks the table across several lines.
    for (char& c : out) {
      unsigned char u = (unsigned char)c;
      if (u < 0x20 || u == 0x7f) c = ' ';
    }
    return out;
  }
  return "[" + trunc_comm(p.comm) + "]";
}

std::string rss_kb(const Proc& p) {
  long ps = ::sysconf(_SC_PAGESIZE);
  if (ps <= 0) ps = 4096;
  return zc::num(p.rss_pages * ps / 1024);
}

// ===========================================================================
// ps
// ===========================================================================

struct ColDef {
  const char* name;
  size_t width;
  bool right;
};

const ColDef kColDefs[] = {
    {"pid", 5, true},     {"ppid", 6, true},   {"rss", 7, true},
    {"vsz", 8, true},     {"stat", 5, false},  {"tty", 8, false},
    {"time", 7, true},    {"comm", 16, false}, {"command", 0, false},
    {"args", 0, false},   {"cmd", 0, false},   {"user", 8, false},
    {"uid", 6, true},
};

const ColDef* find_coldef(const std::string& n) {
  for (const auto& d : kColDefs)
    if (n == d.name) return &d;
  return nullptr;
}

std::string col_value(const std::string& name, const Proc& p) {
  if (name == "pid") return zc::num(p.pid);
  if (name == "ppid") return zc::num(p.ppid);
  if (name == "rss") return rss_kb(p);
  if (name == "vsz") return zc::num((long long)(p.vsz / 1024));
  if (name == "stat") return std::string(1, p.state);
  if (name == "tty") return tty_name(p.tty_nr);
  if (name == "time") return proc_time(p);
  if (name == "comm") return trunc_comm(p.comm);
  if (name == "user") return user_name(p.uid);
  if (name == "uid") return zc::num((long long)p.uid);
  // command / args / cmd
  return command_of(p);
}

int ps_main(const zc::Args& a) {
  bool all = false, full = false, header = true;
  std::vector<std::string> flexpr;
  bool have_format = false;

  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "--") continue;
    if (s == "--help") {
      zc::wrln("usage: ps [-A|-e] [-f] [-h] [-o pid,ppid,rss,comm,...]");
      return 0;
    }
    if (s.size() > 1 && s[0] == '-') {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c == 'A' || c == 'e') {
          all = true;
        } else if (c == 'f') {
          full = true;
          all = true;
        } else if (c == 'h') {
          header = false;
        } else if (c == 'w' || c == 'u' || c == 'x') {
          // accepted and ignored (width/user/BSD style)
        } else if (c == 'o') {
          std::string spec;
          if (k + 1 < s.size()) {
            spec = s.substr(k + 1);
          } else if (i + 1 < a.size()) {
            spec = a[++i];
          } else {
            zc::err("-o: missing column list");
            return 1;
          }
          for (const auto& t : zc::split(spec, ',')) {
            std::string name = zc::lower(zc::trim(t));
            if (name.empty()) continue;
            if (!find_coldef(name)) {
              zc::err2("unknown column", t);
              return 1;
            }
            flexpr.push_back(name);
          }
          have_format = true;
          k = s.size();  // rest of the cluster consumed
        } else {
          zc::err2("unknown option", std::string("-") + c);
          return 1;
        }
      }
    } else {
      // A bare argument: treat as a format list ("ps pid,comm") or a pid.
      std::vector<std::string> toks = zc::split(s, ',');
      bool looks_like_format = toks.size() > 1;
      for (const auto& t : toks)
        if (!looks_like_format && find_coldef(zc::lower(t)) &&
            !is_all_digits(t))
          looks_like_format = true;
      if (looks_like_format) {
        for (const auto& t : toks) {
          std::string name = zc::lower(zc::trim(t));
          if (name.empty()) continue;
          if (!find_coldef(name)) {
            zc::err2("unknown column", t);
            return 1;
          }
          flexpr.push_back(name);
        }
        have_format = true;
      } else {
        zc::err2("unexpected argument", s);
        return 1;
      }
    }
  }

  std::vector<ColSpec> cols;
  if (have_format) {
    for (size_t k = 0; k < flexpr.size(); k++) {
      const ColDef* d = find_coldef(flexpr[k]);
      std::string head = zc::upper(flexpr[k]);
      bool last = (k + 1 == flexpr.size());
      cols.push_back(ColSpec{head, last ? 0 : d->width, d->right});
    }
  } else if (full) {
    cols = {ColSpec{"USER", 8, false},   ColSpec{"PID", 5, true},
            ColSpec{"PPID", 6, true},    ColSpec{"RSS", 7, true},
            ColSpec{"STAT", 5, false},   ColSpec{"TTY", 8, false},
            ColSpec{"TIME", 7, true},    ColSpec{"COMMAND", 0, false}};
  } else {
    cols = {ColSpec{"PID", 5, true}, ColSpec{"USER", 8, false},
            ColSpec{"RSS", 7, true}, ColSpec{"NAME", 0, false}};
  }

  const uid_t me = ::geteuid();
  const int self = (int)::getpid();
  bool need_cmd = full;
  if (have_format) {
    for (const auto& n : flexpr)
      if (n == "command" || n == "args" || n == "cmd") need_cmd = true;
  }

  std::vector<std::vector<std::string>> rows;
  for (int pid : list_pids()) {
    Proc p;
    if (!load_proc(pid, p, need_cmd)) continue;
    if (!all && p.uid != me && pid != self) continue;
    std::vector<std::string> row;
    if (have_format) {
      for (const auto& n : flexpr) row.push_back(col_value(n, p));
    } else if (full) {
      row = {user_name(p.uid),
             zc::num(p.pid),
             zc::num(p.ppid),
             rss_kb(p),
             std::string(1, p.state),
             tty_name(p.tty_nr),
             proc_time(p),
             command_of(p)};
    } else {
      row = {zc::num(p.pid), user_name(p.uid), rss_kb(p), trunc_comm(p.comm)};
    }
    rows.push_back(std::move(row));
  }

  if (rows.empty() && !all) {
    // Nothing matched the euid filter (possible in a minimal container):
    // fall back to listing every process rather than an empty table.
    std::vector<ColSpec> defcols = {ColSpec{"PID", 5, true},
                                   ColSpec{"USER", 8, false},
                                   ColSpec{"RSS", 7, true},
                                   ColSpec{"NAME", 0, false}};
    for (int pid : list_pids()) {
      Proc p;
      if (!load_proc(pid, p, false)) continue;
      rows.push_back({zc::num(p.pid), user_name(p.uid), rss_kb(p),
                      trunc_comm(p.comm)});
    }
    print_table(have_format || full ? cols : defcols, rows, header);
    return 0;
  }
  print_table(cols, rows, header);
  return 0;
}

// ===========================================================================
// signals (kill / kill -l)
// ===========================================================================

struct SigEnt {
  int num;
  const char* name;
};

const SigEnt kSigs[] = {
    {1, "HUP"},   {2, "INT"},    {3, "QUIT"},   {4, "ILL"},   {5, "TRAP"},
    {6, "ABRT"},  {7, "BUS"},    {8, "FPE"},    {9, "KILL"},  {10, "USR1"},
    {11, "SEGV"}, {12, "USR2"},  {13, "PIPE"},  {14, "ALRM"}, {15, "TERM"},
    {16, "STKFLT"}, {17, "CHLD"}, {18, "CONT"}, {19, "STOP"}, {20, "TSTP"},
    {21, "TTIN"}, {22, "TTOU"},  {23, "URG"},   {24, "XCPU"}, {25, "XFSZ"},
    {26, "VTALRM"}, {27, "PROF"}, {28, "WINCH"}, {29, "IO"},  {30, "PWR"},
    {31, "SYS"},
};

const char* sig_name(int sig) {
  for (const auto& e : kSigs)
    if (e.num == sig) return e.name;
  return nullptr;
}

bool parse_sig(const std::string& s, int& sig) {
  std::string t = zc::upper(zc::trim(s));
  if (t.empty()) return false;
  if (is_all_digits(t)) {
    long long v = 0;
    if (!zc::parse_ll(t, v) || v < 0 || v > 64) return false;
    sig = (int)v;
    return true;
  }
  if (zc::starts_with(t, "SIG")) t = t.substr(3);
  if (t == "CLD") t = "CHLD";
  if (t == "IOT") t = "ABRT";
  if (t == "POLL") t = "IO";
  for (const auto& e : kSigs) {
    if (t == e.name) {
      sig = e.num;
      return true;
    }
  }
  return false;
}

void list_signals() {
  for (const auto& e : kSigs) zc::wrf("%2d) SIG%s\n", e.num, e.name);
}

int kill_main(const zc::Args& a) {
  int sig = SIGTERM;
  std::vector<std::string> pidargs;
  bool endopts = false;

  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s.size() > 1 && s[0] == '-') {
      if (s == "-l" || s == "-L" || s == "--list") {
        // `kill -l N` prints the name of signal N; `kill -l` lists them all.
        if (i + 1 < a.size()) {
          long long v = 0;
          if (zc::parse_ll(a[i + 1], v)) {
            const char* n = sig_name((int)v);
            if (!n) {
              zc::err2("invalid signal number", a[i + 1]);
              return 1;
            }
            zc::wrln(std::string("SIG") + n);
            return 0;
          }
        }
        list_signals();
        return 0;
      }
      if (s == "-s" || s == "--signal") {
        if (i + 1 >= a.size()) {
          zc::err("-s: missing signal");
          return 1;
        }
        if (!parse_sig(a[i + 1], sig)) {
          zc::err2("invalid signal", a[i + 1]);
          return 1;
        }
        i++;
        continue;
      }
      std::string t = s.substr(1);
      if (!parse_sig(t, sig)) {
        long long v = 0;
        if (zc::parse_ll(s, v)) {
          zc::err2(s, "negative pids (process groups) are not supported");
          return 1;
        }
        zc::err2("invalid signal", s);
        return 1;
      }
      continue;
    }
    pidargs.push_back(s);
  }

  if (pidargs.empty()) {
    zc::err("usage: kill [-SIGNAL] pid... | kill -l");
    return 1;
  }

  int rc = 0;
  for (const auto& ps : pidargs) {
    long long v = 0;
    if (!zc::parse_ll(ps, v)) {
      zc::err2("invalid pid", ps);
      rc = 1;
      continue;
    }
    if (v <= 0) {
      zc::err2(ps, "refusing to signal pid 0 or a negative pid");
      rc = 1;
      continue;
    }
    if (::kill((pid_t)v, sig) != 0) {
      zc::err2(ps, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

// ===========================================================================
// pattern matching shared by pgrep / pkill
// ===========================================================================

struct Matcher {
  regex_t re{};
  bool use_re = false;
  bool exact = false;
  std::string pat;

  bool init(const std::string& p, bool exact_) {
    pat = p;
    exact = exact_;
    std::string rx = exact ? ("^(" + p + ")$") : p;
    if (::regcomp(&re, rx.c_str(), REG_EXTENDED | REG_NOSUB) == 0) {
      use_re = true;
      return true;
    }
    // Not a valid ERE: fall back to literal substring / equality matching.
    use_re = false;
    return true;
  }
  bool match(const std::string& s) const {
    if (use_re) return ::regexec(&re, s.c_str(), 0, nullptr, 0) == 0;
    if (exact) return s == pat;
    return s.find(pat) != std::string::npos;
  }
  ~Matcher() {
    if (use_re) ::regfree(&re);
  }
};

int pgrep_main(const zc::Args& a) {
  bool full = false, list = false, exact = false;
  std::vector<std::string> pos;
  bool endopts = false;
  for (const auto& s : a) {
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s.size() > 1 && s[0] == '-') {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c == 'f') full = true;
        else if (c == 'l') list = true;
        else if (c == 'x') exact = true;
        else if (c == 'a') {
          full = true;
          list = true;
        } else {
          zc::err2("unknown option", std::string("-") + c);
          return 2;
        }
      }
    } else {
      pos.push_back(s);
    }
  }
  if (pos.empty()) {
    zc::err("usage: pgrep [-f] [-l] [-x] pattern");
    return 2;
  }
  if (pos.size() > 1) {
    zc::err("only one pattern is supported");
    return 2;
  }
  if (pos[0].empty()) {
    zc::err("empty pattern");
    return 2;
  }
  Matcher m;
  m.init(pos[0], exact);

  bool found = false;
  const pid_t self = ::getpid();
  for (int pid : list_pids()) {
    // Like the real pgrep: never report the pgrep process itself, even when
    // the pattern matches its own command line through -f.
    if (pid == (int)self) continue;
    Proc p;
    if (!load_proc(pid, p, full)) continue;
    std::string text = full ? command_of(p) : p.comm;
    if (!m.match(text)) continue;
    found = true;
    if (list)
      zc::wrln(zc::num(p.pid) + " " + trunc_comm(p.comm));
    else
      zc::wrln(zc::num(p.pid));
  }
  return found ? 0 : 1;
}

int pkill_main(const zc::Args& a) {
  bool full = false, exact = false;
  int sig = SIGTERM;
  std::vector<std::string> pos;
  bool endopts = false;

  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s.size() > 1 && s[0] == '-') {
      if (s == "-s" || s == "--signal") {
        if (i + 1 >= a.size() || !parse_sig(a[i + 1], sig)) {
          zc::err("invalid or missing signal");
          return 2;
        }
        i++;
        continue;
      }
      bool consumed = false;
      std::string rest = s.substr(1);
      int tmp_sig = 0;
      if (!rest.empty() && rest[0] != 'f' && rest[0] != 'x' && rest[0] != 'l' &&
          parse_sig(rest, tmp_sig)) {
        sig = tmp_sig;
        continue;
      }
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c == 'f') full = true;
        else if (c == 'x') exact = true;
        else if (c == 'l') {
          // accepted, meaningless for pkill (no listing)
        } else {
          zc::err2("unknown option", std::string("-") + c);
          return 2;
        }
      }
      (void)consumed;
    } else {
      pos.push_back(s);
    }
  }

  if (pos.empty()) {
    zc::err("usage: pkill [-f] [-x] [-SIGNAL] pattern");
    return 2;
  }
  if (pos.size() > 1) {
    zc::err("only one pattern is supported");
    return 2;
  }
  if (pos[0].empty()) {
    zc::err("empty pattern");
    return 2;
  }

  Matcher m;
  m.init(pos[0], exact);

  const pid_t self = ::getpid();
  const uid_t me = ::geteuid();
  bool matched = false;
  int rc = 0;

  for (int pid : list_pids()) {
    // Safety: never PID 1, never ourselves.
    if (pid <= 1 || pid == (int)self) continue;
    Proc p;
    if (!load_proc(pid, p, full)) continue;
    // Unprivileged callers may only signal their own processes.
    if (me != 0 && p.uid != me) continue;
    std::string text = full ? command_of(p) : p.comm;
    if (!m.match(text)) continue;
    matched = true;
    if (::kill((pid_t)pid, sig) != 0) {
      zc::err2(zc::num(pid), std::strerror(errno));
      rc = 1;
    }
  }
  if (!matched) return 1;
  return rc;
}

// ===========================================================================
// free
// ===========================================================================

struct MemInfo {
  long long total = 0;
  long long mem_free = 0;
  long long avail = -1;
  long long buffers = 0;
  long long cached = 0;
  long long sreclaim = 0;
  long long shmem = 0;
  long long swap_total = 0;
  long long swap_free = 0;
};

bool parse_meminfo(MemInfo& m) {
  std::string data;
  if (!zc::read_all("/proc/meminfo", data)) return false;
  bool saw_total = false;
  for (const auto& line : zc::split(data, '\n')) {
    size_t c = line.find(':');
    if (c == std::string::npos) continue;
    std::string key = zc::trim(line.substr(0, c));
    std::vector<std::string> v = zc::split_ws(line.substr(c + 1));
    if (v.empty()) continue;
    long long n = ll_or(v[0], 0);
    if (key == "MemTotal") {
      m.total = n;
      saw_total = true;
    } else if (key == "MemFree") {
      m.mem_free = n;
    } else if (key == "MemAvailable") {
      m.avail = n;
    } else if (key == "Buffers") {
      m.buffers = n;
    } else if (key == "Cached") {
      m.cached = n;
    } else if (key == "SReclaimable") {
      m.sreclaim = n;
    } else if (key == "Shmem") {
      m.shmem = n;
    } else if (key == "SwapTotal") {
      m.swap_total = n;
    } else if (key == "SwapFree") {
      m.swap_free = n;
    }
  }
  return saw_total;
}

int free_main(const zc::Args& a) {
  bool human = false;
  bool bytes = false;
  long long unit = 1;  // /proc/meminfo values are in kB
  for (const auto& s : a) {
    if (s == "-h" || s == "--human") human = true;
    else if (s == "-b" || s == "--bytes") bytes = true;
    else if (s == "-k" || s == "--kilo") unit = 1;
    else if (s == "-m" || s == "--mega") unit = 1024;
    else if (s == "-g" || s == "--giga") unit = 1024 * 1024;
    else if (s == "-w" || s == "-l" || s == "-t" || s == "-V" || s == "-v") {
      // accepted and ignored
    } else if (s.size() > 1 && s[0] == '-') {
      zc::err2("unknown option", s);
      return 1;
    }
  }
  MemInfo m;
  if (!parse_meminfo(m)) {
    zc::err2("/proc/meminfo", std::strerror(errno));
    return 1;
  }

  long long cached_display = m.cached + m.sreclaim - m.shmem;
  if (cached_display < 0) cached_display = 0;
  long long buffcache = m.buffers + cached_display;
  if (buffcache < 0) buffcache = 0;
  long long used = (m.avail >= 0) ? m.total - m.avail
                                  : m.total - m.mem_free - m.buffers -
                                        cached_display;
  if (used < 0) used = 0;
  long long swap_used = m.swap_total - m.swap_free;
  long long avail = (m.avail >= 0) ? m.avail : m.mem_free;

  auto cell = [&](long long kb) -> std::string {
    if (human) return zc::human_size(kb * 1024);
    if (bytes) return zc::num(kb * 1024);
    return zc::num(kb / unit);
  };

  const char* heads[7] = {"",     "total",    "used",       "free",
                          "shared", "buff/cache", "available"};
  zc::wrf("%-7s", heads[0]);
  for (int i = 1; i < 7; i++) zc::wrf("%12s", heads[i]);
  zc::wr("\n");

  auto row = [&](const char* label, long long v1, long long v2, long long v3,
                 long long v4, long long v5, long long v6) {
    zc::wrf("%-7s%12s%12s%12s%12s%12s%12s\n", label, cell(v1).c_str(),
            cell(v2).c_str(), cell(v3).c_str(), cell(v4).c_str(),
            cell(v5).c_str(), cell(v6).c_str());
  };
  row("Mem:", m.total, used, m.mem_free, m.shmem, buffcache, avail);
  row("Swap:", m.swap_total, swap_used, m.swap_free, 0, 0, 0);
  return 0;
}

// ===========================================================================
// uptime
// ===========================================================================

int uptime_main(const zc::Args& a) {
  for (const auto& s : a) {
    if (s == "-h" || s == "--help") {
      zc::wrln("usage: uptime");
      return 0;
    }
    zc::err2("unexpected argument", s);
    return 1;
  }

  // Uptime: /proc/uptime when readable, else the sysinfo(2) fallback (some
  // containers and some Android sandboxes hide /proc/uptime).
  double secs = 0.0;
  bool have_up = false;
  std::string up;
  if (zc::read_all("/proc/uptime", up)) {
    std::vector<std::string> f = zc::split_ws(up);
    if (!f.empty() && zc::parse_double(f[0], secs)) have_up = true;
  }
  double loads[3] = {0.0, 0.0, 0.0};
  bool have_load = false;
  std::string la;
  if (zc::read_all("/proc/loadavg", la)) {
    std::vector<std::string> l = zc::split_ws(la);
    if (l.size() >= 3 && zc::parse_double(l[0], loads[0]) &&
        zc::parse_double(l[1], loads[1]) && zc::parse_double(l[2], loads[2]))
      have_load = true;
  }
  struct sysinfo si;
  bool have_si = ::sysinfo(&si) == 0;
  if (!have_up && have_si) {
    secs = (double)si.uptime;
    have_up = true;
  }
  if (!have_up) {
    zc::err("/proc/uptime: unreadable and sysinfo() failed");
    return 1;
  }
  if (!have_load && have_si) {
    loads[0] = si.loads[0] / 65536.0;
    loads[1] = si.loads[1] / 65536.0;
    loads[2] = si.loads[2] / 65536.0;
    have_load = true;
  }

  long long total = (long long)secs;
  if (total < 0) total = 0;
  long long days = total / 86400;
  long long rem = total % 86400;
  long long hh = rem / 3600;
  long long mm = (rem % 3600) / 60;
  long long ss = rem % 60;

  char clock_buf[32] = "00:00:00";
  std::time_t now = std::time(nullptr);
  struct tm tmv;
  if (::localtime_r(&now, &tmv))
    std::strftime(clock_buf, sizeof clock_buf, "%H:%M:%S", &tmv);

  char load_buf[96];
  std::snprintf(load_buf, sizeof load_buf, "%.2f, %.2f, %.2f", loads[0],
                loads[1], loads[2]);

  char buf[256];
  if (days > 0)
    std::snprintf(buf, sizeof buf,
                  "%s up %lld day%s, %lld:%02lld, load average: %s", clock_buf,
                  days, days == 1 ? "" : "s", hh, mm, load_buf);
  else
    std::snprintf(buf, sizeof buf, "%s up %lld:%02lld:%02lld, load average: %s",
                  clock_buf, hh, mm, ss, load_buf);
  zc::wrln(buf);
  return 0;
}

// ===========================================================================
// which
// ===========================================================================

bool is_exec_file(const std::string& p) {
  struct stat st;
  if (!zc::path_stat(p, st)) return false;
  if (!S_ISREG(st.st_mode)) return false;
  return ::access(p.c_str(), X_OK) == 0;
}

std::vector<std::string> search_dirs() {
  std::string path = zc::env_get("PATH");
  if (path.empty()) path = "/system/bin:/system/xbin:/vendor/bin";
  std::vector<std::string> out;
  for (const auto& c : zc::split(path, ':')) {
    if (c.empty()) continue;
    out.push_back(c);
  }
  return out;
}

int which_main(const zc::Args& a) {
  bool all = false;
  std::vector<std::string> names;
  bool endopts = false;
  for (const auto& s : a) {
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s == "-a") {
      all = true;
      continue;
    }
    if (!endopts && s == "--help") {
      zc::wrln("usage: which [-a] name...");
      return 0;
    }
    if (!endopts && s.size() > 1 && s[0] == '-' && s != "-") {
      zc::err2("unknown option", s);
      return 2;
    }
    names.push_back(s);
  }
  if (names.empty()) {
    zc::err("usage: which [-a] name...");
    return 2;
  }

  const std::vector<std::string> dirs = search_dirs();
  int rc = 0;
  for (const auto& n : names) {
    bool found = false;
    if (n.find('/') != std::string::npos) {
      if (is_exec_file(n)) {
        zc::wrln(n);
        found = true;
      }
    } else {
      for (const auto& d : dirs) {
        std::string cand = zc::join_path(d, n);
        if (!is_exec_file(cand)) continue;
        zc::wrln(cand);
        found = true;
        if (!all) break;
      }
    }
    if (!found) rc = 1;
  }
  return rc;
}

// ===========================================================================
// base64
// ===========================================================================

const char kBh[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64_value(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

bool b64_is_space(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}

std::string b64_encode(const std::string& in, int wrap) {
  std::string out;
  out.reserve(in.size() * 4 / 3 + 8);
  size_t col = 0;
  auto put = [&](char c) {
    out += c;
    if (wrap > 0 && ++col == (size_t)wrap) {
      out += '\n';
      col = 0;
    }
  };
  size_t i = 0;
  const unsigned char* p = (const unsigned char*)in.data();
  for (; i + 3 <= in.size(); i += 3) {
    unsigned v = ((unsigned)p[i] << 16) | ((unsigned)p[i + 1] << 8) | p[i + 2];
    put(kBh[(v >> 18) & 63]);
    put(kBh[(v >> 12) & 63]);
    put(kBh[(v >> 6) & 63]);
    put(kBh[v & 63]);
  }
  size_t rem = in.size() - i;
  if (rem == 1) {
    unsigned v = (unsigned)p[i] << 16;
    put(kBh[(v >> 18) & 63]);
    put(kBh[(v >> 12) & 63]);
    put('=');
    put('=');
  } else if (rem == 2) {
    unsigned v = ((unsigned)p[i] << 16) | ((unsigned)p[i + 1] << 8);
    put(kBh[(v >> 18) & 63]);
    put(kBh[(v >> 12) & 63]);
    put(kBh[(v >> 6) & 63]);
    put('=');
  }
  if (wrap > 0 && col != 0) out += '\n';
  return out;
}

bool b64_decode(const std::string& raw, std::string& out) {
  std::string in;
  in.reserve(raw.size());
  for (unsigned char c : raw) {
    if (b64_is_space(c)) continue;
    in += (char)c;
  }
  out.clear();
  if (in.empty()) return true;
  size_t n = in.size();
  if (n % 4 == 1) return false;

  size_t i = 0;
  out.reserve(n * 3 / 4 + 3);
  while (i + 4 <= n) {
    bool pad2 = in[i + 2] == '=';
    bool pad3 = in[i + 3] == '=';
    if (pad2 && !pad3) return false;                  // "=X" ordering
    if ((pad2 || pad3) && i + 4 != n) return false;    // padding must be last
    int a = b64_value((unsigned char)in[i]);
    int b = b64_value((unsigned char)in[i + 1]);
    if (a < 0 || b < 0) return false;
    int c = pad2 ? 0 : b64_value((unsigned char)in[i + 2]);
    int d = pad3 ? 0 : b64_value((unsigned char)in[i + 3]);
    if (c < 0 || d < 0) return false;
    out += (char)((a << 2) | (b >> 4));
    if (!pad2) out += (char)(((b & 0x0f) << 4) | (c >> 2));
    if (!pad2 && !pad3) out += (char)(((c & 0x03) << 6) | d);
    i += 4;
  }
  size_t rem = n - i;
  if (rem == 1) return false;
  if (rem >= 2) {
    int a = b64_value((unsigned char)in[i]);
    int b = b64_value((unsigned char)in[i + 1]);
    if (a < 0 || b < 0) return false;
    out += (char)((a << 2) | (b >> 4));
    if (rem == 3) {
      int c = b64_value((unsigned char)in[i + 2]);
      if (c < 0) return false;
      out += (char)(((b & 0x0f) << 4) | (c >> 2));
    }
  }
  return true;
}

int base64_main(const zc::Args& a) {
  bool decode = false;
  int wrap = 76;
  std::string file;
  bool endopts = false;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s.size() > 1 && s[0] == '-') {
      if (s == "-d" || s == "--decode") {
        decode = true;
      } else if (s == "-e" || s == "--encode") {
        decode = false;
      } else if (s == "-w" || s == "--wrap") {
        if (i + 1 >= a.size()) {
          zc::err("-w: missing column count");
          return 1;
        }
        long long v = 0;
        if (!zc::parse_ll(a[++i], v) || v < 0) {
          zc::err2("invalid wrap size", a[i]);
          return 1;
        }
        wrap = (int)v;
      } else if (zc::starts_with(s, "-w")) {
        long long v = 0;
        if (!zc::parse_ll(s.substr(2), v) || v < 0) {
          zc::err2("invalid wrap size", s.substr(2));
          return 1;
        }
        wrap = (int)v;
      } else if (zc::starts_with(s, "--wrap=")) {
        long long v = 0;
        if (!zc::parse_ll(s.substr(7), v) || v < 0) {
          zc::err2("invalid wrap size", s.substr(7));
          return 1;
        }
        wrap = (int)v;
      } else if (s == "-i" || s == "--ignore-garbage") {
        // accepted; decoding already ignores whitespace
      } else {
        zc::err2("unknown option", s);
        return 1;
      }
    } else if (!file.empty()) {
      zc::err("too many file arguments");
      return 1;
    } else {
      file = s;
    }
  }

  std::string data;
  if (!zc::read_all(file, data)) {
    zc::err2(file.empty() ? "-" : file, std::strerror(errno));
    return 1;
  }
  if (decode) {
    std::string out;
    if (!b64_decode(data, out)) {
      zc::err2(file.empty() ? "-" : file, "invalid base64 input");
      return 1;
    }
    zc::wr(out);
  } else {
    zc::wr(b64_encode(data, wrap));
  }
  return 0;
}

// ===========================================================================
// MD5 / SHA-1 / SHA-256
// ===========================================================================

struct Hasher {
  virtual ~Hasher() {}
  virtual void update(const void* p, size_t n) = 0;
  virtual std::string hex_final() = 0;
};

uint32_t rol32(uint32_t v, int n) {
  return (v << n) | (v >> (32 - n));
}
uint32_t ror32(uint32_t v, int n) {
  return (v >> n) | (v << (32 - n));
}

// ---- MD5 ------------------------------------------------------------------

struct Md5Hasher : Hasher {
  uint32_t h[4];
  uint8_t buf[64];
  size_t blen;
  uint64_t total;

  Md5Hasher() : blen(0), total(0) {
    h[0] = 0x67452301u;
    h[1] = 0xefcdab89u;
    h[2] = 0x98badcfeu;
    h[3] = 0x10325476u;
  }

  static void block(uint32_t h[4], const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu,
        0x4787c62au, 0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu,
        0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu,
        0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u,
        0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
        0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u,
        0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u,
        0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u, 0x432aff97u,
        0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du,
        0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20,
                              5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
                              6, 10, 15, 21};

    uint32_t m[16];
    for (int i = 0; i < 16; i++)
      m[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
             ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; i++) {
      uint32_t f;
      int g;
      if (i < 16) {
        f = (b & c) | (~b & d);
        g = i;
      } else if (i < 32) {
        f = (d & b) | (~d & c);
        g = (5 * i + 1) & 15;
      } else if (i < 48) {
        f = b ^ c ^ d;
        g = (3 * i + 5) & 15;
      } else {
        f = c ^ (b | ~d);
        g = (7 * i) & 15;
      }
      uint32_t tmp = d;
      d = c;
      c = b;
      b = b + rol32(a + f + K[i] + m[g], S[i]);
      a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
  }

  void update(const void* p, size_t n) override {
    const uint8_t* q = (const uint8_t*)p;
    total += n;
    if (blen) {
      size_t need = 64 - blen;
      if (n < need) {
        std::memcpy(buf + blen, q, n);
        blen += n;
        return;
      }
      std::memcpy(buf + blen, q, need);
      block(h, buf);
      q += need;
      n -= need;
      blen = 0;
    }
    while (n >= 64) {
      block(h, q);
      q += 64;
      n -= 64;
    }
    if (n) {
      std::memcpy(buf, q, n);
      blen = n;
    }
  }

  std::string hex_final() override {
    uint64_t bits = total * 8;
    uint8_t pad[72];
    size_t plen = 0;
    pad[plen++] = 0x80;
    while ((blen + plen) % 64 != 56) pad[plen++] = 0;
    for (int i = 0; i < 8; i++)
      pad[plen++] = (uint8_t)((bits >> (8 * i)) & 0xff);
    update(pad, plen);
    static const char* hx = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++) {
        uint8_t b = (uint8_t)((h[i] >> (8 * j)) & 0xff);
        out += hx[b >> 4];
        out += hx[b & 15];
      }
    return out;
  }
};

// ---- SHA-1 ----------------------------------------------------------------

struct Sha1Hasher : Hasher {
  uint32_t h[5];
  uint8_t buf[64];
  size_t blen;
  uint64_t total;

  Sha1Hasher() : blen(0), total(0) {
    h[0] = 0x67452301u;
    h[1] = 0xefcdab89u;
    h[2] = 0x98badcfeu;
    h[3] = 0x10325476u;
    h[4] = 0xc3d2e1f0u;
  }

  static void block(uint32_t h[5], const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
      w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
             ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 80; i++)
      w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5a827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ed9eba1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8f1bbcdcu;
      } else {
        f = b ^ c ^ d;
        k = 0xca62c1d6u;
      }
      uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol32(b, 30);
      b = a;
      a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }

  void update(const void* p, size_t n) override {
    const uint8_t* q = (const uint8_t*)p;
    total += n;
    if (blen) {
      size_t need = 64 - blen;
      if (n < need) {
        std::memcpy(buf + blen, q, n);
        blen += n;
        return;
      }
      std::memcpy(buf + blen, q, need);
      block(h, buf);
      q += need;
      n -= need;
      blen = 0;
    }
    while (n >= 64) {
      block(h, q);
      q += 64;
      n -= 64;
    }
    if (n) {
      std::memcpy(buf, q, n);
      blen = n;
    }
  }

  std::string hex_final() override {
    uint64_t bits = total * 8;
    uint8_t pad[72];
    size_t plen = 0;
    pad[plen++] = 0x80;
    while ((blen + plen) % 64 != 56) pad[plen++] = 0;
    for (int i = 7; i >= 0; i--)
      pad[plen++] = (uint8_t)((bits >> (8 * i)) & 0xff);
    update(pad, plen);
    static const char* hx = "0123456789abcdef";
    std::string out;
    out.reserve(40);
    for (int i = 0; i < 5; i++)
      for (int j = 3; j >= 0; j--) {
        uint8_t b = (uint8_t)((h[i] >> (8 * j)) & 0xff);
        out += hx[b >> 4];
        out += hx[b & 15];
      }
    return out;
  }
};

// ---- SHA-256 --------------------------------------------------------------

struct Sha256Hasher : Hasher {
  uint32_t h[8];
  uint8_t buf[64];
  size_t blen;
  uint64_t total;

  Sha256Hasher() : blen(0), total(0) {
    static const uint32_t IV[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                   0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                   0x1f83d9abu, 0x5be0cd19u};
    for (int i = 0; i < 8; i++) h[i] = IV[i];
  }

  static void block(uint32_t h[8], const uint8_t* p) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
        0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
        0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
        0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
        0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
        0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
        0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
        0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
             ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^
                    (w[i - 15] >> 3);
      uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^
                    (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
      uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = hh + S1 + ch + K[i] + w[i];
      uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  void update(const void* p, size_t n) override {
    const uint8_t* q = (const uint8_t*)p;
    total += n;
    if (blen) {
      size_t need = 64 - blen;
      if (n < need) {
        std::memcpy(buf + blen, q, n);
        blen += n;
        return;
      }
      std::memcpy(buf + blen, q, need);
      block(h, buf);
      q += need;
      n -= need;
      blen = 0;
    }
    while (n >= 64) {
      block(h, q);
      q += 64;
      n -= 64;
    }
    if (n) {
      std::memcpy(buf, q, n);
      blen = n;
    }
  }

  std::string hex_final() override {
    uint64_t bits = total * 8;
    uint8_t pad[72];
    size_t plen = 0;
    pad[plen++] = 0x80;
    while ((blen + plen) % 64 != 56) pad[plen++] = 0;
    for (int i = 7; i >= 0; i--)
      pad[plen++] = (uint8_t)((bits >> (8 * i)) & 0xff);
    update(pad, plen);
    static const char* hx = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; i++)
      for (int j = 3; j >= 0; j--) {
        uint8_t b = (uint8_t)((h[i] >> (8 * j)) & 0xff);
        out += hx[b >> 4];
        out += hx[b & 15];
      }
    return out;
  }
};

enum HashKind { HK_MD5, HK_SHA1, HK_SHA256 };

std::string hash_stream(FILE* f, HashKind kind, bool& ok) {
  Md5Hasher m5;
  Sha1Hasher s1;
  Sha256Hasher s2;
  Hasher* h = kind == HK_MD5 ? (Hasher*)&m5
                             : kind == HK_SHA1 ? (Hasher*)&s1 : (Hasher*)&s2;
  static std::vector<char> buf;
  if (buf.empty()) buf.resize(64 * 1024);
  ok = true;
  for (;;) {
    size_t n = std::fread(buf.data(), 1, buf.size(), f);
    if (n == 0) break;
    h->update(buf.data(), n);
  }
  if (std::ferror(f)) ok = false;
  return h->hex_final();
}

int hashsum_main(const zc::Args& a, HashKind kind) {
  std::vector<std::string> files;
  bool endopts = false;
  for (const auto& s : a) {
    if (!endopts && s == "--") {
      endopts = true;
      continue;
    }
    if (!endopts && s.size() > 1 && s[0] == '-') {
      if (s == "-c" || s == "--check") {
        zc::err("-c (check mode) is not supported");
        return 2;
      }
      zc::err2("unknown option", s);
      return 2;
    }
    files.push_back(s);
  }
  if (files.empty()) files.push_back("-");

  int rc = 0;
  for (const auto& path : files) {
    FILE* f = stdin;
    bool close_it = false;
    if (!(path.empty() || path == "-")) {
      f = std::fopen(path.c_str(), "rb");
      if (!f) {
        zc::err2(path, std::strerror(errno));
        rc = 1;
        continue;
      }
      close_it = true;
    }
    bool ok = false;
    std::string hex = hash_stream(f, kind, ok);
    if (close_it) std::fclose(f);
    if (!ok) {
      zc::err2(path == "-" ? "-" : path, std::strerror(errno));
      rc = 1;
      continue;
    }
    zc::wrln(hex + "  " + (path.empty() ? "-" : path));
  }
  return rc;
}

int sha256sum_main(const zc::Args& a) { return hashsum_main(a, HK_SHA256); }
int sha1sum_main(const zc::Args& a) { return hashsum_main(a, HK_SHA1); }
int md5sum_main(const zc::Args& a) { return hashsum_main(a, HK_MD5); }

// ===========================================================================
// hexdump / xxd
// ===========================================================================

void dump_canon_line(const unsigned char* buf, size_t n, unsigned long long off) {
  std::string line;
  char tmp[16];
  std::snprintf(tmp, sizeof tmp, "%08llx  ", off);
  line += tmp;
  for (size_t i = 0; i < 16; i++) {
    if (i == 8) line += ' ';
    if (i < n) {
      std::snprintf(tmp, sizeof tmp, "%02x ", buf[i]);
      line += tmp;
    } else {
      line += "   ";
    }
  }
  line += ' ';
  line += '|';
  for (size_t i = 0; i < n; i++)
    line += (buf[i] >= 0x20 && buf[i] <= 0x7e) ? (char)buf[i] : '.';
  line += '|';
  zc::wrln(line);
}

void dump_words_line(const unsigned char* buf, size_t n,
                     unsigned long long off) {
  std::string line;
  char tmp[16];
  std::snprintf(tmp, sizeof tmp, "%08llx  ", off);
  line += tmp;
  for (size_t i = 0; i < n; i += 2) {
    unsigned v = buf[i];
    if (i + 1 < n) v |= (unsigned)buf[i + 1] << 8;
    std::snprintf(tmp, sizeof tmp, "%04x", v);
    if (i) line += ' ';
    line += tmp;
  }
  zc::wrln(line);
}

void dump_xxd_line(const unsigned char* buf, size_t n, unsigned long long off) {
  std::string line;
  char tmp[16];
  std::snprintf(tmp, sizeof tmp, "%08llx: ", off);
  line += tmp;
  for (size_t i = 0; i < 16; i += 2) {
    if (i) line += ' ';
    if (i < n) {
      unsigned v = buf[i];
      if (i + 1 < n) v |= (unsigned)buf[i + 1] << 8;
      std::snprintf(tmp, sizeof tmp, "%04x", v);
      line += tmp;
    } else {
      line += "    ";
    }
  }
  line += "  ";
  for (size_t i = 0; i < n; i++)
    line += (buf[i] >= 0x20 && buf[i] <= 0x7e) ? (char)buf[i] : '.';
  zc::wrln(line);
}

int hexdump_main(const zc::Args& a) {
  bool canon = false;
  std::vector<std::string> files;
  for (const auto& s : a) {
    if (s == "-C" || s == "--canonical") canon = true;
    else if (s == "-c" || s == "-b" || s == "-x") {
      // -c/-b/-x accepted but always rendered in the plain hex layout.
    } else if (s == "--help") {
      zc::wrln("usage: hexdump [-C] [file]");
      return 0;
    } else if (s.size() > 1 && s[0] == '-') {
      zc::err2("unknown option", s);
      return 1;
    } else {
      files.push_back(s);
    }
  }
  if (files.empty()) files.push_back("-");
  int rc = 0;
  unsigned long long off = 0;
  static unsigned char buf[16];
  for (const auto& path : files) {
    FILE* f = stdin;
    bool close_it = false;
    if (!(path.empty() || path == "-")) {
      f = std::fopen(path.c_str(), "rb");
      if (!f) {
        zc::err2(path, std::strerror(errno));
        rc = 1;
        continue;
      }
      close_it = true;
    }
    size_t n = 0;
    while ((n = std::fread(buf, 1, 16, f)) > 0) {
      if (canon) dump_canon_line(buf, n, off);
      else dump_words_line(buf, n, off);
      off += n;
    }
    if (std::ferror(f)) {
      zc::err2(path == "-" ? "-" : path, std::strerror(errno));
      rc = 1;
    }
    if (close_it) std::fclose(f);
  }
  if (canon) zc::wrf("%08llx\n", off);
  return rc;
}

int xxd_main(const zc::Args& a) {
  std::vector<std::string> files;
  for (const auto& s : a) {
    if (s == "--help") {
      zc::wrln("usage: xxd [file]");
      return 0;
    }
    if (s.size() > 1 && s[0] == '-') {
      zc::err2("unknown option", s);
      return 1;
    }
    files.push_back(s);
  }
  if (files.empty()) files.push_back("-");
  int rc = 0;
  unsigned long long off = 0;
  static unsigned char buf[16];
  for (const auto& path : files) {
    FILE* f = stdin;
    bool close_it = false;
    if (!(path.empty() || path == "-")) {
      f = std::fopen(path.c_str(), "rb");
      if (!f) {
        zc::err2(path, std::strerror(errno));
        rc = 1;
        continue;
      }
      close_it = true;
    }
    size_t n = 0;
    while ((n = std::fread(buf, 1, 16, f)) > 0) {
      dump_xxd_line(buf, n, off);
      off += n;
    }
    if (std::ferror(f)) {
      zc::err2(path == "-" ? "-" : path, std::strerror(errno));
      rc = 1;
    }
    if (close_it) std::fclose(f);
  }
  return rc;
}

}  // namespace

ZC_CMD("ps", ps_main, "list processes from /proc (-A -e -f -h -o LIST)");
ZC_CMD("kill", kill_main, "send a signal to processes (-SIGNAL, -l list)");
ZC_CMD("pgrep", pgrep_main, "find processes by name (-f -l -x)");
ZC_CMD("pkill", pkill_main, "signal processes by name (-f -x, SIGTERM)");
ZC_CMD("free", free_main, "show memory usage from /proc/meminfo (-h -m -g)");
ZC_CMD("uptime", uptime_main, "show uptime and load average");
ZC_CMD("which", which_main, "locate a command in $PATH (-a)");
ZC_CMD("base64", base64_main, "base64 encode/decode (-d -w COLS)");
ZC_CMD("sha256sum", sha256sum_main, "SHA-256 message digest");
ZC_CMD("sha1sum", sha1sum_main, "SHA-1 message digest");
ZC_CMD("md5sum", md5sum_main, "MD5 message digest");
ZC_CMD("hexdump", hexdump_main, "hex dump of a file (-C canonical)");
ZC_CMD("xxd", xxd_main, "hex dump in xxd layout");
