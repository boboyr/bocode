// common.cpp - shared utilities (string, path, IO, process).
#include "common.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cerrno>

namespace zc {

std::string g_prog = "zcli";

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------
namespace {
std::vector<Command>& reg() {
  static std::vector<Command> r;
  return r;
}
}  // namespace

void add_command(const char* name, CmdFn fn, const char* help) {
  reg().push_back(Command{name, fn, help});
}
const std::vector<Command>& commands() { return reg(); }

const Command* find_command(const std::string& name) {
  // 后注册的同名命令覆盖先注册的：这样某个模块想用更完整的实现替换旧
  // 实现时，不必改动被替换模块的注册行（跨翻译单元初始化顺序不依赖）。
  for (auto it = reg().rbegin(); it != reg().rend(); ++it)
    if (it->name == name) return &*it;
  return nullptr;
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------
void err(const std::string& msg) {
  std::fprintf(stderr, "%s: %s\n", g_prog.c_str(), msg.c_str());
}
void err2(const std::string& a, const std::string& b) {
  std::fprintf(stderr, "%s: %s: %s\n", g_prog.c_str(), a.c_str(), b.c_str());
}
void err3(const std::string& a, const std::string& b, const std::string& c) {
  std::fprintf(stderr, "%s: %s: %s: %s\n", g_prog.c_str(), a.c_str(),
               b.c_str(), c.c_str());
}

// ---------------------------------------------------------------------------
// IO
// ---------------------------------------------------------------------------
void wr(const std::string& s) {
  if (!s.empty()) std::fwrite(s.data(), 1, s.size(), stdout);
}
void wrln(const std::string& s) {
  wr(s);
  std::fputc('\n', stdout);
}
void wrf(const char* fmt, ...) {
  char buf[4096];
  va_list ap;
  va_start(ap, fmt);
  int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (static_cast<size_t>(n) < sizeof buf) {
    std::fwrite(buf, 1, static_cast<size_t>(n), stdout);
  } else {
    std::string big(static_cast<size_t>(n) + 1, '\0');
    va_start(ap, fmt);
    std::vsnprintf(&big[0], big.size(), fmt, ap);
    va_end(ap);
    std::fwrite(big.data(), 1, static_cast<size_t>(n), stdout);
  }
}
void flush_out() { std::fflush(stdout); }

bool read_all(const std::string& path, std::string& data) {
  data.clear();
  FILE* f;
  bool close_it = true;
  if (path.empty() || path == "-") {
    f = stdin;
    close_it = false;
  } else {
    f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
  }
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) {
    data.append(buf, n);
    if (data.size() > ((size_t)1 << 31)) break;  // 2 GiB safety
  }
  bool good = !std::ferror(f);
  if (close_it) std::fclose(f);
  return good;
}

std::vector<std::string> read_lines(const std::string& path, bool& ok) {
  std::string data;
  ok = read_all(path, data);
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= data.size()) {
    size_t pos = data.find('\n', start);
    if (pos == std::string::npos) {
      if (start < data.size()) out.push_back(data.substr(start));
      break;
    }
    out.push_back(data.substr(start, pos - start));
    start = pos + 1;
  }
  return out;
}

bool write_all(const std::string& path, const std::string& data) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
  if (std::fclose(f) != 0) ok = false;
  return ok;
}

int copy_fp(FILE* in, FILE* out) {
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, in)) > 0) {
    if (std::fwrite(buf, 1, n, out) != n) return -1;
  }
  if (std::ferror(in)) return -1;
  return 0;
}

int copy_stream_to_stdout(const std::string& path) {
  FILE* f = stdin;
  bool close_it = false;
  if (!(path.empty() || path == "-")) {
    f = std::fopen(path.c_str(), "rb");
    if (!f) {
      err2(path, std::strerror(errno));
      return 1;
    }
    close_it = true;
  }
  int rc = copy_fp(f, stdout) == 0 ? 0 : 1;
  if (rc) err2(path.empty() ? "-" : path, std::strerror(errno));
  if (close_it) std::fclose(f);
  return rc;
}

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------
bool starts_with(const std::string& s, const std::string& p) {
  return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}
bool ends_with(const std::string& s, const std::string& p) {
  return s.size() >= p.size() &&
         s.compare(s.size() - p.size(), p.size(), p) == 0;
}
std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (unsigned char)s[a] <= ' ') a++;
  while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
  return s.substr(a, b - a);
}
std::vector<std::string> split(const std::string& s, char d) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    size_t pos = s.find(d, start);
    if (pos == std::string::npos) {
      out.push_back(s.substr(start));
      break;
    }
    out.push_back(s.substr(start, pos - start));
    start = pos + 1;
  }
  return out;
}
std::vector<std::string> split_str(const std::string& s,
                                   const std::string& sep) {
  std::vector<std::string> out;
  if (sep.empty()) {
    out.push_back(s);
    return out;
  }
  size_t start = 0;
  for (;;) {
    size_t pos = s.find(sep, start);
    if (pos == std::string::npos) {
      out.push_back(s.substr(start));
      break;
    }
    out.push_back(s.substr(start, pos - start));
    start = pos + sep.size();
  }
  return out;
}
std::vector<std::string> split_ws(const std::string& s) {
  std::vector<std::string> out;
  size_t i = 0, n = s.size();
  while (i < n) {
    while (i < n && (unsigned char)s[i] <= ' ') i++;
    if (i >= n) break;
    size_t st = i;
    while (i < n && (unsigned char)s[i] > ' ') i++;
    out.push_back(s.substr(st, i - st));
  }
  return out;
}
std::string join(const std::vector<std::string>& v, const std::string& sep) {
  std::string out;
  for (size_t i = 0; i < v.size(); i++) {
    if (i) out += sep;
    out += v[i];
  }
  return out;
}
std::string lower(const std::string& s) {
  std::string r = s;
  for (auto& c : r)
    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
  return r;
}
std::string upper(const std::string& s) {
  std::string r = s;
  for (auto& c : r)
    if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
  return r;
}
std::string num(long long n) {
  char b[32];
  std::snprintf(b, sizeof b, "%lld", n);
  return b;
}
bool parse_ll(const std::string& s, long long& v) {
  if (s.empty()) return false;
  errno = 0;
  char* end = nullptr;
  long long r = std::strtoll(s.c_str(), &end, 10);
  if (errno != 0 || !end || *end) return false;
  v = r;
  return true;
}
bool leading_ll(const std::string& s, long long& v) {
  if (s.empty()) return false;
  char* end = nullptr;
  long long r = std::strtoll(s.c_str(), &end, 10);
  if (end == s.c_str()) return false;
  v = r;
  return true;
}
bool parse_double(const std::string& s, double& v) {
  if (s.empty()) return false;
  errno = 0;
  char* end = nullptr;
  double r = std::strtod(s.c_str(), &end);
  if (errno != 0 || !end || *end) return false;
  v = r;
  return true;
}
std::string human_size(long long n) {
  const char* suf = "KMGTPE";
  if (n < 1024 && n > -1024) return num(n);
  double v = (double)n;
  int i = -1;
  while ((v >= 1024.0 || v <= -1024.0) && i < 5) {
    v /= 1024.0;
    i++;
  }
  char b[64];
  if (v > -10.0 && v < 10.0)
    std::snprintf(b, sizeof b, "%.1f%c", v, suf[i]);
  else
    std::snprintf(b, sizeof b, "%.0f%c", v, suf[i]);
  return b;
}
std::string unescape(const std::string& s, bool oct) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      out += s[i];
      continue;
    }
    char c = s[++i];
    switch (c) {
      case 'a': out += '\a'; break;
      case 'b': out += '\b'; break;
      case 'e': out += '\x1b'; break;
      case 'f': out += '\f'; break;
      case 'n': out += '\n'; break;
      case 'r': out += '\r'; break;
      case 't': out += '\t'; break;
      case 'v': out += '\v'; break;
      case '\\': out += '\\'; break;
      case '"': out += '"'; break;
      case '\'': out += '\''; break;
      case 'x': {
        int v = 0, k = 0;
        while (k < 2 && i + 1 < s.size() && std::isxdigit((unsigned char)s[i + 1])) {
          char h = s[++i];
          v = v * 16 + (h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
          k++;
        }
        if (k == 0) {
          out += 'x';
        } else {
          out += (char)v;
        }
        break;
      }
      case '0': case '1': case '2': case '3':
      case '4': case '5': case '6': case '7': {
        if (!oct) { out += c; break; }
        int v = c - '0', k = 1;
        while (k < 3 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7') {
          v = v * 8 + (s[++i] - '0');
          k++;
        }
        out += (char)(v & 0xff);
        break;
      }
      default: {
        out += '\\';
        out += c;
        break;
      }
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------
std::string base_name(const std::string& p) {
  if (p.empty()) return ".";
  size_t end = p.size();
  while (end > 1 && p[end - 1] == '/') end--;
  std::string s = p.substr(0, end);
  if (s == "/") return "/";
  size_t pos = s.find_last_of('/');
  if (pos == std::string::npos) return s;
  if (pos + 1 >= s.size()) return s;
  return s.substr(pos + 1);
}

std::string dir_name(const std::string& p) {
  if (p.empty()) return ".";
  size_t end = p.size();
  while (end > 1 && p[end - 1] == '/') end--;
  std::string s = p.substr(0, end);
  size_t pos = s.find_last_of('/');
  if (pos == std::string::npos) return ".";
  if (pos == 0) return "/";
  size_t e2 = pos;
  while (e2 > 1 && s[e2 - 1] == '/') e2--;
  return s.substr(0, e2);
}

std::string join_path(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  if (b[0] == '/') return b;
  if (a.back() == '/') return a + b;
  return a + "/" + b;
}

std::string normalize(std::string p) {
  if (p.empty()) return ".";
  std::vector<std::string> parts;
  bool abs = p[0] == '/';
  for (const auto& c : split(p, '/')) {
    if (c.empty() || c == ".") continue;
    if (c == "..") {
      if (!parts.empty() && parts.back() != "..")
        parts.pop_back();
      else if (!abs)
        parts.push_back("..");
      continue;
    }
    parts.push_back(c);
  }
  std::string out = abs ? "/" : "";
  out += join(parts, "/");
  if (out.empty()) out = ".";
  return out;
}

std::string absolutize(const std::string& p) {
  char buf[4096];
  if (p[0] == '/') return normalize(p);
  if (!getcwd(buf, sizeof buf)) return normalize(p);
  return normalize(std::string(buf) + "/" + p);
}

bool path_stat(const std::string& p, struct stat& st) {
  return ::stat(p.c_str(), &st) == 0;
}
bool path_lstat(const std::string& p, struct stat& st) {
  return ::lstat(p.c_str(), &st) == 0;
}
bool path_exists(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0;
}
bool path_isdir(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool path_isfile(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
bool path_islink(const std::string& p) {
  struct stat st;
  return ::lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}
std::string read_link(const std::string& p, bool& ok) {
  char buf[4096];
  ssize_t n = ::readlink(p.c_str(), buf, sizeof buf - 1);
  if (n < 0) {
    ok = false;
    return "";
  }
  buf[n] = 0;
  ok = true;
  return buf;
}

std::string home_root() {
  const char* h = std::getenv("HOME");
  return h ? h : "";
}

std::string temp_root() {
  const char* t = std::getenv("TMPDIR");
  if (t && *t) return t;
  struct stat st;
  if (::stat("/data/local/tmp", &st) == 0 && S_ISDIR(st.st_mode))
    return "/data/local/tmp";
  if (::stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode)) return "/tmp";
  return ".";
}

bool mkdir_p(const std::string& p, mode_t mode) {
  if (p.empty()) return false;
  struct stat st;
  if (::stat(p.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
  std::string parent = dir_name(p);
  if (parent != p && parent != "." && parent != "/") {
    if (!mkdir_p(parent, mode)) return false;
  }
  if (::mkdir(p.c_str(), mode) == 0) return true;
  if (errno == EEXIST) {
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
  }
  return false;
}

int list_dir(const std::string& p, std::vector<std::string>& names) {
  DIR* d = ::opendir(p.c_str());
  if (!d) return -1;
  struct dirent* e;
  while ((e = ::readdir(d)) != nullptr) {
    const char* n = e->d_name;
    if (!std::strcmp(n, ".") || !std::strcmp(n, "..")) continue;
    names.push_back(n);
  }
  ::closedir(d);
  return 0;
}

int rm_tree(const std::string& p, bool force) {
  struct stat st;
  if (::lstat(p.c_str(), &st) != 0) {
    if (force && errno == ENOENT) return 0;
    err2(p, std::strerror(errno));
    return 1;
  }
  if (!S_ISDIR(st.st_mode)) {
    if (::unlink(p.c_str()) != 0) {
      if (force && errno == ENOENT) return 0;
      err2(p, std::strerror(errno));
      return 1;
    }
    return 0;
  }
  std::vector<std::string> names;
  if (list_dir(p, names) != 0) {
    if (force) return 0;
    err2(p, std::strerror(errno));
    return 1;
  }
  int rc = 0;
  for (const auto& n : names) rc |= rm_tree(join_path(p, n), force);
  if (::rmdir(p.c_str()) != 0) {
    if (!(force && errno == ENOENT)) {
      err2(p, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

static int copy_file_data(const std::string& src, const std::string& dst,
                          mode_t mode, bool force) {
  FILE* in = std::fopen(src.c_str(), "rb");
  if (!in) {
    err2(src, std::strerror(errno));
    return 1;
  }
  struct stat dstst;
  if (!force && ::lstat(dst.c_str(), &dstst) == 0) {
    err2(dst, "already exists (use -f to overwrite)");
    std::fclose(in);
    return 1;
  }
  FILE* out = std::fopen(dst.c_str(), "wb");
  if (!out) {
    err2(dst, std::strerror(errno));
    std::fclose(in);
    return 1;
  }
  int rc = 0;
  char buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, in)) > 0) {
    if (std::fwrite(buf, 1, n, out) != n) {
      err2(dst, std::strerror(errno));
      rc = 1;
      break;
    }
  }
  if (std::ferror(in)) {
    err2(src, std::strerror(errno));
    rc = 1;
  }
  if (std::fclose(out) != 0) {
    err2(dst, std::strerror(errno));
    rc = 1;
  }
  std::fclose(in);
  if (rc == 0) ::chmod(dst.c_str(), mode & 07777);
  return rc;
}

int cp_tree(const std::string& src, const std::string& dst, bool force,
            bool preserve) {
  struct stat st;
  if (::lstat(src.c_str(), &st) != 0) {
    err2(src, std::strerror(errno));
    return 1;
  }
  if (S_ISLNK(st.st_mode)) {
    bool ok = false;
    std::string target = read_link(src, ok);
    if (!ok) {
      err2(src, std::strerror(errno));
      return 1;
    }
    struct stat dstst;
    if (::lstat(dst.c_str(), &dstst) == 0) {
      if (!force) {
        err2(dst, "already exists (use -f to overwrite)");
        return 1;
      }
      if (S_ISDIR(dstst.st_mode)) {
        err2(dst, "cannot overwrite directory with symlink");
        return 1;
      }
      ::unlink(dst.c_str());
    }
    if (::symlink(target.c_str(), dst.c_str()) != 0) {
      err2(dst, std::strerror(errno));
      return 1;
    }
    return 0;
  }
  if (S_ISDIR(st.st_mode)) {
    struct stat dstst;
    bool dst_exists = ::stat(dst.c_str(), &dstst) == 0;
    if (dst_exists && !S_ISDIR(dstst.st_mode)) {
      err2(dst, "not a directory");
      return 1;
    }
    if (!dst_exists && ::mkdir(dst.c_str(), st.st_mode & 07777) != 0) {
      err2(dst, std::strerror(errno));
      return 1;
    }
    std::vector<std::string> names;
    if (list_dir(src, names) != 0) {
      err2(src, std::strerror(errno));
      return 1;
    }
    int rc = 0;
    for (const auto& n : names)
      rc |= cp_tree(join_path(src, n), join_path(dst, n), false, preserve);
    ::chmod(dst.c_str(), st.st_mode & 07777);
    if (preserve) {
      struct timespec ts[2];
      ts[0] = st.st_atim;
      ts[1] = st.st_mtim;
      ::utimensat(AT_FDCWD, dst.c_str(), ts, 0);
    }
    return rc;
  }
  if (!S_ISREG(st.st_mode)) {
    err2(src, "unsupported file type");
    return 1;
  }
  int rc = copy_file_data(src, dst, st.st_mode, force);
  if (rc == 0 && preserve) {
    struct timespec ts[2];
    ts[0] = st.st_atim;
    ts[1] = st.st_mtim;
    ::utimensat(AT_FDCWD, dst.c_str(), ts, 0);
  }
  return rc;
}

int mv_path(const std::string& src, const std::string& dst, bool force) {
  struct stat dstst;
  bool dst_exists = ::lstat(dst.c_str(), &dstst) == 0;
  if (!force && dst_exists) {
    err2(dst, "already exists (use -f to overwrite)");
    return 1;
  }
  if (::rename(src.c_str(), dst.c_str()) == 0) return 0;
  if (errno != EXDEV) {
    err2(src, std::strerror(errno));
    return 1;
  }
  // Cross-device: copy then remove.
  int rc = cp_tree(src, dst, force, true);
  if (rc != 0) return rc;
  return rm_tree(src, false);
}

std::string mode_string(mode_t m) {
  char s[11];
  if (S_ISDIR(m))
    s[0] = 'd';
  else if (S_ISLNK(m))
    s[0] = 'l';
  else if (S_ISCHR(m))
    s[0] = 'c';
  else if (S_ISBLK(m))
    s[0] = 'b';
  else if (S_ISFIFO(m))
    s[0] = 'p';
  else if (S_ISSOCK(m))
    s[0] = 's';
  else
    s[0] = '-';
  const char* rwx = "rwxrwxrwx";
  for (int i = 0; i < 9; i++)
    s[1 + i] = (m & (mode_t)(1 << (8 - i))) ? rwx[i] : '-';
  if (m & S_ISUID) s[3] = (m & 0100) ? 's' : 'S';
  if (m & S_ISGID) s[6] = (m & 0010) ? 's' : 'S';
  if (m & S_ISVTX) s[9] = (m & 0001) ? 't' : 'T';
  s[10] = 0;
  return std::string(s);
}

std::string passwd_name(uid_t uid) {
  FILE* f = std::fopen("/etc/passwd", "r");
  if (!f) return "";
  char line[1024];
  std::string out;
  while (std::fgets(line, sizeof line, f)) {
    std::string s = line;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    auto f2 = split(s, ':');
    if (f2.size() < 3) continue;
    long long v = 0;
    if (!parse_ll(f2[2], v) || (uid_t)v != uid) continue;
    out = f2[0];
    break;
  }
  std::fclose(f);
  return out;
}

std::string group_name(gid_t gid) {
  FILE* f = std::fopen("/etc/group", "r");
  if (!f) return "";
  char line[1024];
  std::string out;
  while (std::fgets(line, sizeof line, f)) {
    std::string s = line;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    auto f2 = split(s, ':');
    if (f2.size() < 3) continue;
    long long v = 0;
    if (!parse_ll(f2[2], v) || (gid_t)v != gid) continue;
    out = f2[0];
    break;
  }
  std::fclose(f);
  return out;
}

std::string ls_time(time_t t) {
  char buf[64];
  time_t now = ::time(nullptr);
  struct tm tmv;
  if (!localtime_r(&t, &tmv)) return "?";
  if (t <= now + 3600 && now - t < 15552000)
    std::strftime(buf, sizeof buf, "%b %e %H:%M", &tmv);
  else
    std::strftime(buf, sizeof buf, "%b %e  %Y", &tmv);
  return buf;
}

// ---------------------------------------------------------------------------
// Processes
// ---------------------------------------------------------------------------
std::string env_get(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

int run_process(const std::vector<std::string>& argv) {
  if (argv.empty()) return 0;
  std::fflush(stdout);
  pid_t pid = ::fork();
  if (pid < 0) {
    err(std::string("fork: ") + std::strerror(errno));
    return 127;
  }
  if (pid == 0) {
    std::vector<char*> av;
    av.reserve(argv.size() + 1);
    for (const auto& a : argv) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    ::execvp(av[0], av.data());
    std::fprintf(stderr, "%s: %s: %s\n", g_prog.c_str(), av[0],
                 std::strerror(errno));
    ::_exit(errno == ENOENT ? 127 : 126);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return 127;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 1;
}

}  // namespace zc
