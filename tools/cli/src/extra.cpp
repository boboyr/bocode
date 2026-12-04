// extra.cpp - commands that exist in the Termux bootstrap but had no
// equivalent here yet: timeout, file, strings, tree, od, nl, rev, paste,
// comm, dos2unix/unix2dos, shuf, truncate, mkfifo, unlink, link, nproc,
// tty, sync, column, more/less.
//
// Everything is plain C++17 + POSIX: no Termux prefix, no /data/data paths,
// no third-party library.
#include "common.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <sys/stat.h>
#include <sys/wait.h>

namespace zc {
namespace {

std::vector<std::string> files_of(const Args& a, size_t from) {
  std::vector<std::string> out;
  for (size_t i = from; i < a.size(); i++) out.push_back(a[i]);
  if (out.empty()) out.push_back("-");
  return out;
}

uint32_t rng_u32() {
  static uint64_t state = 0;
  if (!state) {
    uint64_t seed = 0;
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      ssize_t n = ::read(fd, &seed, sizeof seed);
      (void)n;
      ::close(fd);
    }
    if (!seed) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      seed = static_cast<uint64_t>(ts.tv_nsec) * 1000003ull +
             static_cast<uint64_t>(::getpid());
    }
    state = seed ? seed : 0x9E3779B97F4A7C15ull;
  }
  state ^= state >> 12;
  state ^= state << 25;
  state ^= state >> 27;
  return static_cast<uint32_t>((state * 0x2545F4914F6CDD1Dull) >> 32);
}

size_t rng_below(size_t n) { return n ? rng_u32() % n : 0; }

// ---------------------------------------------------------------------------
// timeout
// ---------------------------------------------------------------------------
int sig_number(const std::string& s) {
  if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0]))) {
    return std::atoi(s.c_str());
  }
  std::string u = upper(s);
  if (u.size() > 3 && !u.compare(0, 3, "SIG")) u = u.substr(3);
  struct { const char* n; int v; } tab[] = {
      {"HUP", SIGHUP},   {"INT", SIGINT},    {"QUIT", SIGQUIT},
      {"ILL", SIGILL},   {"TRAP", SIGTRAP},  {"ABRT", SIGABRT},
      {"FPE", SIGFPE},   {"KILL", SIGKILL},  {"SEGV", SIGSEGV},
      {"PIPE", SIGPIPE}, {"ALRM", SIGALRM},  {"TERM", SIGTERM},
      {"USR1", SIGUSR1}, {"USR2", SIGUSR2},  {"CHLD", SIGCHLD},
      {"CONT", SIGCONT}, {"STOP", SIGSTOP},  {"TSTP", SIGTSTP},
  };
  for (const auto& e : tab)
    if (u == e.n) return e.v;
  return 0;
}

int wait_status(int st) {
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
  return 0;
}

void nap(long ms) {
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  while (::nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

bool parse_duration(const std::string& s, double& out) {
  std::string v = s;
  double mult = 1;
  if (!v.empty()) {
    char u = v[v.size() - 1];
    if (u == 's') mult = 1;
    else if (u == 'm') mult = 60;
    else if (u == 'h') mult = 3600;
    else if (u == 'd') mult = 86400;
    else if (!std::isdigit(static_cast<unsigned char>(u))) return false;
    if (!std::isdigit(static_cast<unsigned char>(u))) v = v.substr(0, v.size() - 1);
  }
  double n = 0;
  if (!parse_double(v, n) || n < 0) return false;
  out = n * mult;
  return true;
}

int cmd_timeout(const Args& a) {
  std::string sig = "TERM";
  size_t i = 0;
  if (i < a.size() && (a[i] == "-s" || a[i] == "--signal")) {
    if (i + 1 >= a.size()) {
      err("option requires an argument -- 's'");
      return 125;
    }
    sig = a[++i];
    i++;
  }
  if (i >= a.size()) {
    err("missing time operand");
    return 125;
  }
  double secs = 0;
  if (!parse_duration(a[i], secs)) {
    err2("invalid time interval", a[i]);
    return 125;
  }
  i++;
  if (i >= a.size()) {
    err("missing command operand");
    return 125;
  }
  int sn = sig_number(sig);
  if (!sn) {
    err2("invalid signal", sig);
    return 125;
  }
  std::vector<std::string> argv(a.begin() + static_cast<long>(i), a.end());
  pid_t pid = ::fork();
  if (pid < 0) {
    err("fork failed");
    return 125;
  }
  if (pid == 0) {
    std::vector<char*> cs;
    for (auto& s : argv) cs.push_back(const_cast<char*>(s.c_str()));
    cs.push_back(nullptr);
    ::execvp(cs[0], cs.data());
    _exit(127);
  }
  long long budget = static_cast<long long>(secs * 1000);
  if (budget < 0) budget = 0;
  long long spent = 0;
  int st = 0;
  while (spent < budget) {
    pid_t r = ::waitpid(pid, &st, WNOHANG);
    if (r == pid) return wait_status(st);
    if (r < 0 && errno != EINTR) return 125;
    nap(20);
    spent += 20;
  }
  ::kill(pid, sn);
  for (int k = 0; k < 50; k++) {
    if (::waitpid(pid, &st, WNOHANG) == pid) return 124;
    nap(20);
  }
  ::kill(pid, SIGKILL);
  ::waitpid(pid, &st, 0);
  return 124;
}

// ---------------------------------------------------------------------------
// file
// ---------------------------------------------------------------------------
bool has_at(const std::string& d, size_t off, const char* raw, size_t len) {
  if (d.size() < off + len) return false;
  for (size_t i = 0; i < len; i++) {
    if (static_cast<unsigned char>(d[off + i]) !=
        static_cast<unsigned char>(raw[i]))
      return false;
  }
  return true;
}

bool has_text(const std::string& d, size_t off, const char* s) {
  return has_at(d, off, s, std::strlen(s));
}

unsigned char byte_at(const std::string& d, size_t i) {
  return i < d.size() ? static_cast<unsigned char>(d[i]) : 0;
}

bool looks_text(const std::string& d) {
  size_t n = std::min<size_t>(d.size(), 1024);
  size_t weird = 0;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = byte_at(d, i);
    if (c == '\t' || c == '\n' || c == '\r' || c == 0x0c || c == 0x1b) continue;
    if (c >= 0x20 && c < 0x7f) continue;
    if (c >= 0x80) continue;  // possible UTF-8 payload
    weird++;
  }
  return weird * 20 <= n;
}

bool valid_utf8(const std::string& d) {
  size_t n = std::min<size_t>(d.size(), 1024);
  for (size_t i = 0; i < n;) {
    unsigned char c = byte_at(d, i);
    size_t len = c < 0x80 ? 1 : (c >= 0xf0 ? 4 : (c >= 0xe0 ? 3 : (c >= 0xc0 ? 2 : 0)));
    if (!len) return false;
    if (i + len > n) return true;
    for (size_t k = 1; k < len; k++) {
      if ((byte_at(d, i + k) & 0xc0) != 0x80) return false;
    }
    i += len;
  }
  return true;
}

std::string sniff(const std::string& d) {
  if (has_at(d, 0, "\x7f" "ELF", 4)) {
    bool is64 = byte_at(d, 4) == 2;
    bool le = byte_at(d, 5) == 1;
    unsigned type = le ? (byte_at(d, 16) | byte_at(d, 17) << 8)
                       : (byte_at(d, 17) | byte_at(d, 16) << 8);
    unsigned mach = le ? (byte_at(d, 18) | byte_at(d, 19) << 8)
                       : (byte_at(d, 19) | byte_at(d, 18) << 8);
    const char* arch = "unknown machine";
    switch (mach) {
      case 0x3e: arch = "x86-64"; break;
      case 0xb7: arch = "ARM aarch64"; break;
      case 0x28: arch = "ARM"; break;
      case 0x32: arch = "IA 64-bit"; break;
      case 0xf3: arch = "RISC-V"; break;
    }
    const char* kind = type == 3 ? "shared object"
                       : type == 2 ? "executable"
                       : type == 1 ? "relocatable" : "core";
    return std::string("ELF ") + (is64 ? "64-bit " : "32-bit ") +
           (le ? "LSB " : "MSB ") + kind + ", " + arch;
  }
  if (has_at(d, 0, "PK\x03\x04", 4)) return "Zip archive data";
  if (has_at(d, 0, "\x1f\x8b", 2)) return "gzip compressed data";
  if (has_text(d, 0, "BZh")) return "bzip2 compressed data";
  static const char kXz[] = "\xfd" "7zXZ" "\x00";
  if (has_at(d, 0, kXz, 6)) return "XZ compressed data";
  if (has_at(d, 0, "\x28\xb5\x2f\xfd", 4)) return "Zstandard compressed data";
  if (has_at(d, 0, "7z\xbc\xaf\x27\x1c", 6)) return "7-zip archive data";
  if (has_text(d, 0, "Rar!")) return "RAR archive data";
  if (has_text(d, 0, "%PDF")) return "PDF document";
  if (has_at(d, 0, "\x89PNG", 4) && has_at(d, 8, "\r\n\x1a\n", 4)) {
    std::string s = "PNG image data";
    if (d.size() >= 24) {
      unsigned w = (byte_at(d, 16) << 24) | (byte_at(d, 17) << 16) |
                   (byte_at(d, 18) << 8) | byte_at(d, 19);
      unsigned h = (byte_at(d, 20) << 24) | (byte_at(d, 21) << 16) |
                   (byte_at(d, 22) << 8) | byte_at(d, 23);
      s += ", " + num(w) + " x " + num(h);
    }
    return s;
  }
  if (has_at(d, 0, "\xff\xd8\xff", 3)) return "JPEG image data";
  if (has_text(d, 0, "GIF87a") || has_text(d, 0, "GIF89a")) return "GIF image data";
  if (has_text(d, 0, "RIFF") && has_text(d, 8, "WEBP")) return "RIFF (WebP) image data";
  if (has_text(d, 0, "ID3")) return "Audio file with ID3 tags (MPEG ADTS)";
  if (has_text(d, 0, "SQLite format 3")) return "SQLite 3.x database";
  if (has_text(d, 0, "dex\n")) return "Android dex file";
  if (has_at(d, 0, "\000asm", 4)) return "WebAssembly module";
  if (has_text(d, 0, "OggS")) return "Ogg container data";
  static const char kMkv[] = "\x1a" "E" "\xdf\xa3";
  if (has_at(d, 0, kMkv, 4)) return "Matroska/WebM container";
  if (d.size() >= 12 && has_text(d, 4, "ftyp")) return "ISO Media (MP4/MOV)";
  if (has_text(d, 0, "#!")) return "script text executable";
  if (d.empty()) return "empty file";
  if (looks_text(d))
    return valid_utf8(d) ? "UTF-8 Unicode text" : "ASCII text";
  return "data";
}

int cmd_file(const Args& a) {
  bool brief = false;
  size_t i = 0;
  for (; i < a.size() && a[i].size() > 1 && a[i][0] == '-' && a[i] != "-"; i++) {
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'b') brief = true;
      else if (a[i][k] == 'L' || a[i][k] == 'i') ;
      else {
        err2("unsupported option", std::string(1, a[i][k]));
        return 1;
      }
    }
  }
  int rc = 0;
  for (const auto& p : files_of(a, i)) {
    if (p == "-") {
      std::string d;
      if (!read_all("-", d)) {
        rc = 1;
        continue;
      }
      std::string head = d.substr(0, std::min<size_t>(d.size(), 512));
      wrln(brief ? sniff(head) : "-: " + sniff(head));
      continue;
    }
    struct stat st;
    if (!path_lstat(p, st)) {
      err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    std::string kind;
    if (S_ISLNK(st.st_mode)) {
      bool ok = false;
      std::string t = read_link(p, ok);
      kind = "symbolic link" + (ok ? " to " + t : std::string());
    } else if (S_ISDIR(st.st_mode)) {
      kind = "directory";
    } else if (S_ISFIFO(st.st_mode)) {
      kind = "fifo (named pipe)";
    } else if (S_ISSOCK(st.st_mode)) {
      kind = "socket";
    } else if (S_ISCHR(st.st_mode)) {
      kind = "character special file";
    } else if (S_ISBLK(st.st_mode)) {
      kind = "block special file";
    } else {
      std::string d;
      if (!read_all(p, d)) {
        err2(p, "cannot read");
        rc = 1;
        continue;
      }
      kind = sniff(d.substr(0, std::min<size_t>(d.size(), 512)));
    }
    wrln(brief ? kind : p + ": " + kind);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// strings
// ---------------------------------------------------------------------------
int cmd_strings(const Args& a) {
  size_t minlen = 4;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-n" && i + 1 < a.size()) {
      long long v;
      if (!parse_ll(a[++i], v) || v < 1) {
        err("invalid minimum length");
        return 1;
      }
      minlen = static_cast<size_t>(v);
    } else if (a[i].size() > 2 && a[i][0] == '-' && a[i][1] == 'n') {
      long long v;
      if (!parse_ll(a[i].substr(2), v) || v < 1) {
        err("invalid minimum length");
        return 1;
      }
      minlen = static_cast<size_t>(v);
    } else if (a[i] == "-a" || a[i] == "-d" || a[i] == "-t") {
      continue;
    } else {
      break;
    }
  }
  int rc = 0;
  for (const auto& p : files_of(a, i)) {
    std::string d;
    if (!read_all(p, d)) {
      if (p != "-") err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    std::string run;
    for (size_t k = 0; k <= d.size(); k++) {
      unsigned char c = k < d.size() ? byte_at(d, k) : 0;
      bool printable = (c >= 0x20 && c < 0x7f) || c == '\t';
      if (printable) {
        run.push_back(static_cast<char>(c));
      } else {
        if (run.size() >= minlen) wrln(run);
        run.clear();
      }
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// tree
// ---------------------------------------------------------------------------
struct TreeOpts {
  int max_depth = 1 << 20;
  bool all = false;
  bool dirs_only = false;
  long long files = 0;
  long long directories = 0;
};

void tree_walk(const std::string& dir, const std::string& prefix, int depth,
               TreeOpts& o) {
  if (depth > o.max_depth) return;
  std::vector<std::string> names;
  if (list_dir(dir, names) != 0) return;
  std::vector<std::string> keep;
  for (const auto& n : names) {
    if (n == "." || n == "..") continue;
    if (!o.all && !n.empty() && n[0] == '.') continue;
    keep.push_back(n);
  }
  std::sort(keep.begin(), keep.end());
  for (size_t i = 0; i < keep.size(); i++) {
    bool last = (i + 1 == keep.size());
    std::string path = join_path(dir, keep[i]);
    struct stat st;
    if (!path_lstat(path, st)) continue;
    bool isdir = S_ISDIR(st.st_mode);
    if (o.dirs_only && !isdir) continue;
    wrln(prefix + (last ? "\xe2\x94\x94\xe2\x94\x80 " : "\xe2\x94\x9c\xe2\x94\x80 ") +
         keep[i]);
    if (isdir) {
      o.directories++;
      tree_walk(path, prefix + (last ? "    " : "\xe2\x94\x82   "), depth + 1, o);
    } else {
      o.files++;
    }
  }
}

int cmd_tree(const Args& a) {
  TreeOpts o;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-L" && i + 1 < a.size()) {
      long long v;
      if (!parse_ll(a[++i], v) || v < 1) {
        err("invalid level");
        return 1;
      }
      o.max_depth = static_cast<int>(v);
    } else if (a[i] == "-a") {
      o.all = true;
    } else if (a[i] == "-d") {
      o.dirs_only = true;
    } else {
      break;
    }
  }
  int rc = 0;
  bool any = false;
  for (const auto& p : files_of(a, i)) {
    if (p == "-") continue;
    struct stat st;
    if (!path_stat(p, st) || !S_ISDIR(st.st_mode)) {
      err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    any = true;
    wrln(p);
    tree_walk(p, "", 1, o);
  }
  if (any) {
    wrln("");
    wrln(num(o.directories) + " directories, " + num(o.files) + " files");
  }
  return rc;
}

// ---------------------------------------------------------------------------
// od
// ---------------------------------------------------------------------------
int cmd_od(const Args& a) {
  char addr = 'o';       // o | x | d | n
  std::string fmt = "x1";  // x1 | c | o1 | d1
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i].size() > 2 && a[i][0] == '-' && a[i][1] == 'A') {
      char c = a[i][2];
      addr = (c == 'n' || c == 'x' || c == 'd' || c == 'o') ? c : 'o';
    } else if (a[i].size() > 2 && a[i][0] == '-' && a[i][1] == 't') {
      fmt = a[i].substr(2);
    } else if (a[i] == "-c") {
      fmt = "c";
    } else if (a[i] == "-v" || a[i] == "-w") {
      continue;
    } else {
      break;
    }
  }
  std::string data;
  std::string path = i < a.size() ? a[i] : "-";
  if (!read_all(path, data)) {
    err2(path, strerror(errno));
    return 1;
  }
  for (size_t off = 0; off < data.size(); off += 16) {
    if (addr != 'n') {
      char buf[16];
      if (addr == 'x') std::snprintf(buf, sizeof buf, "%07llx", (unsigned long long)off);
      else if (addr == 'd') std::snprintf(buf, sizeof buf, "%07llu", (unsigned long long)off);
      else std::snprintf(buf, sizeof buf, "%07llo", (unsigned long long)off);
      wr(buf);
    }
    size_t end = std::min(off + 16, data.size());
    for (size_t k = off; k < end; k++) {
      unsigned char c = byte_at(data, k);
      char piece[8];
      if (fmt[0] == 'x') std::snprintf(piece, sizeof piece, " %02x", c);
      else if (fmt[0] == 'o') std::snprintf(piece, sizeof piece, " %03o", c);
      else if (fmt[0] == 'd') std::snprintf(piece, sizeof piece, " %3u", c);
      else if (c == '\0') std::strcpy(piece, " \\0");
      else if (c == '\n') std::strcpy(piece, " \\n");
      else if (c == '\t') std::strcpy(piece, " \\t");
      else if (c == '\r') std::strcpy(piece, " \\r");
      else if (c >= 0x20 && c < 0x7f) std::snprintf(piece, sizeof piece, "  %c", c);
      else std::snprintf(piece, sizeof piece, " \\%03o", c);
      wr(piece);
    }
    for (size_t k = end; k < off + 16; k++) wr("    ");
    wrln("");
  }
  return 0;
}

// ---------------------------------------------------------------------------
// nl
// ---------------------------------------------------------------------------
int cmd_nl(const Args& a) {
  std::string body = "t";  // a = number every line, t = non-empty only
  int width = 6;
  std::string sep = "\t";
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-b" && i + 1 < a.size()) body = a[++i];
    else if (a[i] == "-w" && i + 1 < a.size()) {
      long long v;
      if (parse_ll(a[++i], v) && v > 0) width = static_cast<int>(v);
    } else if (a[i] == "-s" && i + 1 < a.size()) sep = a[++i];
    else if (a[i] == "-n" && i + 1 < a.size()) i++;
    else break;
  }
  int rc = 0;
  long long n = 1;
  for (const auto& p : files_of(a, i)) {
    bool ok = true;
    auto lines = read_lines(p, ok);
    if (!ok && p != "-") {
      err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    for (const auto& line : lines) {
      bool number = (body == "a") || !line.empty();
      if (number) {
        wrf("%*lld", width, n);
        wr(sep);
      } else {
        for (int k = 0; k < width; k++) wr(" ");
        wr(sep);
      }
      wrln(line);
      n++;
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// rev
// ---------------------------------------------------------------------------
int cmd_rev(const Args& a) {
  int rc = 0;
  for (const auto& p : files_of(a, 0)) {
    std::string d;
    if (!read_all(p, d)) {
      if (p != "-") err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    size_t start = 0;
    while (start <= d.size()) {
      size_t nl = d.find('\n', start);
      size_t stop = nl == std::string::npos ? d.size() : nl;
      std::string line = d.substr(start, stop - start);
      // reverse by code point so UTF-8 text stays readable
      std::vector<std::string> cps;
      for (size_t k = 0; k < line.size();) {
        unsigned char c = byte_at(line, k);
        size_t len = c < 0x80 ? 1 : (c >= 0xf0 ? 4 : (c >= 0xe0 ? 3 : (c >= 0xc0 ? 2 : 1)));
        cps.push_back(line.substr(k, std::min(len, line.size() - k)));
        k += len;
      }
      for (auto it = cps.rbegin(); it != cps.rend(); ++it) wr(*it);
      if (nl == std::string::npos) break;
      wrln("");
      start = nl + 1;
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// paste
// ---------------------------------------------------------------------------
int cmd_paste(const Args& a) {
  std::string delims = "\t";
  bool serial = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-d" && i + 1 < a.size()) delims = unescape(a[++i]);
    else if (a[i].size() > 2 && a[i][0] == '-' && a[i][1] == 'd')
      delims = unescape(a[i].substr(2));
    else if (a[i] == "-s") serial = true;
    else if (a[i] == "-") break;
    else if (a[i][0] == '-') {
      err2("unsupported option", a[i]);
      return 1;
    } else break;
  }
  if (delims.empty()) delims = "\t";
  std::vector<std::vector<std::string>> cols;
  int rc = 0;
  for (const auto& p : files_of(a, i)) {
    bool ok = true;
    auto lines = read_lines(p, ok);
    if (!ok && p != "-") {
      err2(p, strerror(errno));
      rc = 1;
    }
    cols.push_back(std::move(lines));
  }
  if (serial) {
    for (const auto& c : cols) {
      for (size_t k = 0; k < c.size(); k++) {
        wr(c[k]);
        wr(k + 1 == c.size() ? "\n"
                             : std::string(1, delims[k % delims.size()]));
      }
    }
    return rc;
  }
  size_t rows = 0;
  for (const auto& c : cols) rows = std::max(rows, c.size());
  for (size_t r = 0; r < rows; r++) {
    for (size_t c = 0; c < cols.size(); c++) {
      if (c) wr(std::string(1, delims[(c - 1) % delims.size()]));
      if (r < cols[c].size()) wr(cols[c][r]);
    }
    wrln("");
  }
  return rc;
}

// ---------------------------------------------------------------------------
// comm
// ---------------------------------------------------------------------------
int cmd_comm(const Args& a) {
  bool hide[3] = {false, false, false};
  size_t i = 0;
  for (; i < a.size() && a[i].size() > 1 && a[i][0] == '-'; i++) {
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] >= '1' && a[i][k] <= '3') hide[a[i][k] - '1'] = true;
      else {
        err2("unsupported option", std::string(1, a[i][k]));
        return 1;
      }
    }
  }
  auto files = files_of(a, i);
  if (files.size() != 2) {
    err("comm requires exactly two files");
    return 2;
  }
  bool ok1 = true, ok2 = true;
  auto l1 = read_lines(files[0], ok1);
  auto l2 = read_lines(files[1], ok2);
  if (!ok1 || !ok2) {
    err("cannot read input");
    return 1;
  }
  size_t p1 = 0, p2 = 0;
  while (p1 < l1.size() && p2 < l2.size()) {
    if (l1[p1] == l2[p2]) {
      if (!hide[2]) wrln("\t\t" + l1[p1]);
      p1++;
      p2++;
    } else if (l1[p1] < l2[p2]) {
      if (!hide[0]) wrln(l1[p1]);
      p1++;
    } else {
      if (!hide[1]) wrln("\t" + l2[p2]);
      p2++;
    }
  }
  while (p1 < l1.size()) {
    if (!hide[0]) wrln(l1[p1]);
    p1++;
  }
  while (p2 < l2.size()) {
    if (!hide[1]) wrln("\t" + l2[p2]);
    p2++;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// dos2unix / unix2dos
// ---------------------------------------------------------------------------
int convert_newlines(const Args& a, bool to_unix) {
  int rc = 0;
  for (const auto& p : files_of(a, 0)) {
    std::string d;
    if (!read_all(p, d)) {
      err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    std::string out;
    out.reserve(d.size());
    if (to_unix) {
      for (size_t i = 0; i < d.size(); i++) {
        if (d[i] == '\r') {
          if (i + 1 < d.size() && d[i + 1] == '\n') continue;  // CRLF -> LF
          out.push_back('\n');                                 // CR -> LF
          continue;
        }
        out.push_back(d[i]);
      }
    } else {
      for (size_t i = 0; i < d.size(); i++) {
        if (d[i] == '\n') {
          if (out.empty() || out[out.size() - 1] != '\r') out.push_back('\r');
          out.push_back('\n');
          continue;
        }
        out.push_back(d[i]);
      }
    }
    if (p == "-") {
      wr(out);
      flush_out();
      continue;
    }
    if (!write_all(p, out)) {
      err2(p, strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_dos2unix(const Args& a) { return convert_newlines(a, true); }
int cmd_unix2dos(const Args& a) { return convert_newlines(a, false); }

// ---------------------------------------------------------------------------
// shuf
// ---------------------------------------------------------------------------
int cmd_shuf(const Args& a) {
  bool echo = false;
  long long lo = 0, hi = -1;
  long long head = -1;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-e") {
      echo = true;
      i++;
      break;
    } else if (a[i] == "-n" && i + 1 < a.size()) {
      if (!parse_ll(a[++i], head)) {
        err("invalid line count");
        return 1;
      }
    } else if (a[i] == "-i" && i + 1 < a.size()) {
      auto parts = split(a[++i], '-');
      if (parts.size() != 2 || !parse_ll(parts[0], lo) || !parse_ll(parts[1], hi)) {
        err("invalid range");
        return 1;
      }
    } else if (a[i] == "-r") {
      continue;
    } else {
      break;
    }
  }
  std::vector<std::string> items;
  if (echo) {
    for (size_t k = i; k < a.size(); k++) items.push_back(a[k]);
  } else if (hi >= lo) {
    for (long long v = lo; v <= hi; v++) items.push_back(num(v));
  } else {
    for (const auto& p : files_of(a, i)) {
      bool ok = true;
      auto lines = read_lines(p, ok);
      if (!ok && p != "-") {
        err2(p, strerror(errno));
        return 1;
      }
      for (auto& l : lines) items.push_back(std::move(l));
    }
  }
  for (size_t k = items.size(); k > 1; k--)
    std::swap(items[k - 1], items[rng_below(k)]);
  size_t limit = head >= 0
                     ? std::min<size_t>(items.size(), static_cast<size_t>(head))
                     : items.size();
  for (size_t k = 0; k < limit; k++) wrln(items[k]);
  return 0;
}

// ---------------------------------------------------------------------------
// truncate / mkfifo / unlink / link / nproc / tty / sync
// ---------------------------------------------------------------------------
bool parse_size(const std::string& s, long long& out) {
  std::string v = s;
  long long mult = 1;
  if (!v.empty()) {
    char u = v[v.size() - 1];
    if (std::isdigit(static_cast<unsigned char>(u))) {
      mult = 1;
    } else {
      if (u == 'K' || u == 'k') mult = 1024;
      else if (u == 'M') mult = 1024 * 1024;
      else if (u == 'G') mult = 1024 * 1024 * 1024;
      else if (u == 'T') mult = 1024ll * 1024 * 1024 * 1024;
      else if (u == 'B') mult = 1;
      else return false;
      v = v.substr(0, v.size() - 1);
    }
  }
  long long n;
  if (!parse_ll(v, n)) return false;
  out = n * mult;
  if (out < 0) out = 0;
  return true;
}

int cmd_truncate(const Args& a) {
  long long size = -1;
  bool do_create = true;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-s" && i + 1 < a.size()) {
      if (!parse_size(a[++i], size)) {
        err("invalid size");
        return 1;
      }
    } else if (a[i].size() > 2 && a[i][0] == '-' && a[i][1] == 's') {
      if (!parse_size(a[i].substr(2), size)) {
        err("invalid size");
        return 1;
      }
    } else if (a[i] == "-c") {
      do_create = false;
    } else if (a[i] == "-r" && i + 1 < a.size()) {
      struct stat st;
      if (!path_stat(a[++i], st)) {
        err2(a[i], strerror(errno));
        return 1;
      }
      size = st.st_size;
    } else {
      break;
    }
  }
  if (size < 0 || i >= a.size()) {
    err("missing size or file operand");
    return 1;
  }
  int rc = 0;
  for (; i < a.size(); i++) {
    int flags = O_WRONLY;
    if (do_create) flags |= O_CREAT;
    int fd = ::open(a[i].c_str(), flags, 0666);
    if (fd < 0) {
      err2(a[i], strerror(errno));
      rc = 1;
      continue;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
      err2(a[i], strerror(errno));
      rc = 1;
    }
    ::close(fd);
  }
  return rc;
}

int cmd_mkfifo(const Args& a) {
  mode_t mode = 0666;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-m" && i + 1 < a.size()) {
      mode = static_cast<mode_t>(std::strtol(a[++i].c_str(), nullptr, 8));
    } else {
      break;
    }
  }
  if (i >= a.size()) {
    err("missing operand");
    return 1;
  }
  int rc = 0;
  for (; i < a.size(); i++) {
    if (::mkfifo(a[i].c_str(), mode) != 0) {
      err2(a[i], strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_unlink(const Args& a) {
  if (a.empty()) {
    err("missing operand");
    return 1;
  }
  if (::unlink(a[0].c_str()) != 0) {
    err2(a[0], strerror(errno));
    return 1;
  }
  return 0;
}

int cmd_link(const Args& a) {
  if (a.size() < 2) {
    err("missing operand");
    return 1;
  }
  if (::link(a[0].c_str(), a[1].c_str()) != 0) {
    err3(a[0], a[1], strerror(errno));
    return 1;
  }
  return 0;
}

int cmd_nproc(const Args& a) {
  long n = ::sysconf(_SC_NPROCESSORS_ONLN);
  if (n < 1) n = 1;
  bool ignore_affinity = false;
  for (const auto& s : a) {
    if (s == "--ignore=N" || s == "-i") ignore_affinity = true;
  }
  (void)ignore_affinity;
  wrln(num(n));
  return 0;
}

int cmd_tty(const Args& a) {
  bool quiet = false;
  for (const auto& s : a)
    if (s == "-s") quiet = true;
  char* name = ::ttyname(0);
  if (!name) {
    if (!quiet) wrln("not a tty");
    return 1;
  }
  if (!quiet) wrln(name);
  return 0;
}

int cmd_sync(const Args& a) {
  (void)a;
  ::sync();
  return 0;
}

// ---------------------------------------------------------------------------
// column -t
// ---------------------------------------------------------------------------
int cmd_column(const Args& a) {
  bool table = false;
  std::string seps = " \t";
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "-t") table = true;
    else if (a[i] == "-s" && i + 1 < a.size()) seps = unescape(a[++i]);
    else if (a[i] == "-n" || a[i] == "-x") continue;
    else break;
  }
  std::vector<std::vector<std::string>> rows;
  for (const auto& p : files_of(a, i)) {
    bool ok = true;
    for (const auto& line : read_lines(p, ok)) {
      std::vector<std::string> cells;
      std::string cur;
      for (char c : line) {
        if (table && seps.find(c) != std::string::npos) {
          if (!cur.empty()) cells.push_back(cur);
          cur.clear();
        } else {
          cur.push_back(c);
        }
      }
      if (!cur.empty() || cells.empty()) cells.push_back(cur);
      rows.push_back(std::move(cells));
    }
  }
  if (!table) {
    for (const auto& r : rows) wrln(join(r, " "));
    return 0;
  }
  size_t cols = 0;
  for (const auto& r : rows) cols = std::max(cols, r.size());
  std::vector<size_t> width(cols, 0);
  for (const auto& r : rows)
    for (size_t c = 0; c < r.size(); c++) width[c] = std::max(width[c], r[c].size());
  for (const auto& r : rows) {
    for (size_t c = 0; c < r.size(); c++) {
      wr(r[c]);
      if (c + 1 < r.size()) {
        size_t pad = c < width.size() ? width[c] : r[c].size();
        for (size_t k = r[c].size(); k < pad + 2; k++) wr(" ");
      }
    }
    wrln("");
  }
  return 0;
}

// ---------------------------------------------------------------------------
// more / less  (pager; falls back to a plain copy when there is no tty)
// ---------------------------------------------------------------------------
int page_lines(const std::vector<std::string>& lines) {
  struct termios saved;
  bool interactive = ::isatty(1) == 1 && ::isatty(0) == 1;
  if (interactive && ::tcgetattr(0, &saved) != 0) interactive = false;
  if (!interactive) {
    for (const auto& l : lines) wrln(l);
    return 0;
  }
  struct termios raw = saved;
  raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  struct winsize ws;
  size_t page = 22;
  if (::ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 1)
    page = static_cast<size_t>(ws.ws_row) - 1;
  ::tcsetattr(0, TCSANOW, &raw);
  size_t pos = 0;
  while (pos < lines.size()) {
    size_t stop = std::min(pos + page, lines.size());
    for (size_t k = pos; k < stop; k++) wrln(lines[k]);
    flush_out();
    if (stop >= lines.size()) break;
    std::fprintf(stderr, "\r\033[7m --More-- \033[0m");
    fflush(stderr);
    char c = 0;
    ssize_t n = ::read(0, &c, 1);
    std::fprintf(stderr, "\r          \r");
    fflush(stderr);
    if (n <= 0 || c == 'q' || c == 'Q') break;
    pos = (c == '\n' || c == '\r') ? stop - 1 : stop;
  }
  flush_out();
  ::tcsetattr(0, TCSANOW, &saved);
  return 0;
}

int cmd_more(const Args& a) {
  size_t i = 0;
  while (i < a.size() && (a[i] == "-d" || a[i] == "-f" || a[i] == "-p" ||
                          (!a[i].empty() && a[i][0] == '+'))) {
    i++;
  }
  std::vector<std::string> lines;
  for (const auto& p : files_of(a, i)) {
    bool ok = true;
    auto l = read_lines(p, ok);
    if (!ok && p != "-") {
      err2(p, strerror(errno));
      return 1;
    }
    for (auto& x : l) lines.push_back(std::move(x));
  }
  return page_lines(lines);
}

}  // namespace

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("timeout", cmd_timeout, "run a command with a time limit ([-s SIG] N[s|m|h] CMD...)");
ZC_CMD("file", cmd_file, "determine file type (-b brief)");
ZC_CMD("strings", cmd_strings, "print printable sequences (-n LEN)");
ZC_CMD("tree", cmd_tree, "list contents recursively in a tree (-L -a -d)");
ZC_CMD("od", cmd_od, "dump a file (-An -tx1 -tc -to1)");
ZC_CMD("nl", cmd_nl, "number lines (-b a|t -w N -s STR)");
ZC_CMD("rev", cmd_rev, "reverse characters of each line (UTF-8 safe)");
ZC_CMD("paste", cmd_paste, "merge lines of files (-d DELIM -s)");
ZC_CMD("comm", cmd_comm, "compare two sorted files line by line (-1 -2 -3)");
ZC_CMD("dos2unix", cmd_dos2unix, "strip carriage returns (CRLF -> LF)");
ZC_CMD("unix2dos", cmd_unix2dos, "add carriage returns (LF -> CRLF)");
ZC_CMD("shuf", cmd_shuf, "shuffle lines (-e ARGS -i LO-HI -n COUNT)");
ZC_CMD("truncate", cmd_truncate, "shrink or extend a file to a size (-s SIZE)");
ZC_CMD("mkfifo", cmd_mkfifo, "create named pipes (-m MODE)");
ZC_CMD("unlink", cmd_unlink, "remove a single file");
ZC_CMD("link", cmd_link, "create a hard link");
ZC_CMD("nproc", cmd_nproc, "print the number of available processors");
ZC_CMD("tty", cmd_tty, "print the terminal name of stdin (-s quiet)");
ZC_CMD("sync", cmd_sync, "flush filesystem buffers");
ZC_CMD("column", cmd_column, "align columns in a table (-t -s SEP)");
ZC_CMD("more", cmd_more, "page through a file");
ZC_CMD("less", cmd_more, "page through a file (minimal pager)");

}  // namespace zc
