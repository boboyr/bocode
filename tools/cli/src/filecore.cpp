// filecore.cpp - file system commands:
//   cat tac ls cp mv rm mkdir rmdir ln touch chmod readlink realpath
//   basename dirname pwd stat du df cmp diff
#include "common.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <functional>
#include <cstdio>
#include <ctime>

namespace zc {
namespace {

// Parse a short option cluster at a[i].  Returns true if it consumed an option.
// `known` lists accepted flag characters; unknown ones produce an error.
bool take_opt(const std::string& s, const char* known, std::string* unknown) {
  if (s.size() < 2 || s[0] != '-') return false;
  if (s == "-") return false;
  if (s == "--") return false;
  for (size_t k = 1; k < s.size(); k++) {
    if (!std::strchr(known, s[k])) {
      if (unknown) *unknown = std::string(1, s[k]);
      return false;
    }
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// cat
// ---------------------------------------------------------------------------
int cmd_cat(const Args& a) {
  bool number = false;
  bool squeeze_blank = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "nbs", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'n') number = true;
      if (a[i][k] == 's') squeeze_blank = true;
      if (a[i][k] == 'b') { number = true; }
    }
  }
  Args files(a.begin() + i, a.end());
  if (files.empty()) files.push_back("-");
  int rc = 0;
  long long lineno = 1;
  for (const auto& f : files) {
    if (!number && !squeeze_blank) {
      rc |= copy_stream_to_stdout(f);
      continue;
    }
    std::string data;
    if (!read_all(f, data)) {
      err2(f.empty() ? "-" : f, std::strerror(errno));
      rc = 1;
      continue;
    }
    std::string out;
    size_t pos = 0;
    bool at_line_start = true;
    bool last_blank = false;
    while (pos < data.size()) {
      size_t nl = data.find('\n', pos);
      size_t end = (nl == std::string::npos) ? data.size() : nl;
      bool blank = (end == pos);
      if (squeeze_blank && blank && last_blank && at_line_start) {
        // skip repeated empty lines
      } else {
        if (number) {
          char nb[32];
          std::snprintf(nb, sizeof nb, "%6lld\t", lineno);
          out += nb;
        }
        out.append(data, pos, end - pos);
        out += '\n';
        last_blank = blank;
      }
      lineno++;
      pos = (nl == std::string::npos) ? data.size() : nl + 1;
      at_line_start = true;
    }
    wr(out);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// tac
// ---------------------------------------------------------------------------
int cmd_tac(const Args& a) {
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (!(a[i].size() > 1 && a[i][0] == '-')) break;
    err("invalid option -- '" + a[i].substr(1, 1) + "'");
    return 2;
  }
  Args files(a.begin() + i, a.end());
  if (files.empty()) files.push_back("-");
  int rc = 0;
  for (const auto& f : files) {
    bool ok = true;
    std::vector<std::string> lines = read_lines(f, ok);
    if (!ok) {
      err2(f.empty() ? "-" : f, std::strerror(errno));
      rc = 1;
      continue;
    }
    for (size_t k = lines.size(); k > 0; k--) {
      wr(lines[k - 1]);
      wr("\n");
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// ls
// ---------------------------------------------------------------------------
namespace {

struct LsOpts {
  bool all = false;
  bool lng = false;
  bool human = false;
  bool rec = false;
  bool dir_only = false;
  bool classify = false;
  bool reverse = false;
};

struct LsEntry {
  std::string name;
  std::string path;
  struct stat st;
  bool have = false;
  std::string link;
};

std::string uid_name(uid_t u) {
  std::string s = passwd_name(u);
  return s.empty() ? num((long long)u) : s;
}
std::string gid_name(gid_t g) {
  std::string s = group_name(g);
  return s.empty() ? num((long long)g) : s;
}

// ls -F style type indicator.
char type_indicator(const struct stat& st) {
  if (S_ISDIR(st.st_mode)) return '/';
  if (S_ISLNK(st.st_mode)) return '@';
  if (S_ISFIFO(st.st_mode)) return '|';
  if (S_ISSOCK(st.st_mode)) return '=';
  if (S_ISREG(st.st_mode) && (st.st_mode & 0111)) return '*';
  return 0;
}

bool cmp_entry_name(const LsEntry& x, const LsEntry& y) {
  return x.name < y.name;
}

void fill_entries(const std::string& path, const LsOpts& o,
                  std::vector<LsEntry>& v) {
  std::vector<std::string> names;
  if (list_dir(path, names) != 0) return;
  if (o.all) {
    for (const char* n : {".", ".."}) {
      LsEntry e;
      e.name = n;
      e.path = join_path(path, n);
      e.have = path_lstat(e.path, e.st);
      v.push_back(e);
    }
  }
  for (const auto& n : names) {
    LsEntry e;
    e.name = n;
    e.path = join_path(path, n);
    e.have = path_lstat(e.path, e.st);
    if (e.have && S_ISLNK(e.st.st_mode)) {
      bool ok = false;
      e.link = read_link(e.path, ok);
    }
    v.push_back(e);
  }
  std::sort(v.begin(), v.end(), cmp_entry_name);
  if (o.reverse) std::reverse(v.begin(), v.end());
}

void print_ls_long(const std::vector<LsEntry>& v, const LsOpts& o) {
  std::vector<std::string> nlink(v.size()), owner(v.size()), group(v.size()),
      size(v.size()), when(v.size()), disp(v.size());
  size_t w_nlink = 0, w_owner = 0, w_group = 0, w_size = 0;
  for (size_t i = 0; i < v.size(); i++) {
    const struct stat& st = v[i].st;
    nlink[i] = num((long long)st.st_nlink);
    owner[i] = uid_name(st.st_uid);
    group[i] = gid_name(st.st_gid);
    if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
      char b[64];
      std::snprintf(b, sizeof b, "%u, %u", (unsigned)major(st.st_rdev),
                    (unsigned)minor(st.st_rdev));
      size[i] = b;
    } else {
      size[i] = o.human ? human_size((long long)st.st_size)
                        : num((long long)st.st_size);
    }
    when[i] = ls_time(st.st_mtime);
    disp[i] = v[i].name;
    if (o.classify && v[i].have) {
      char ind = type_indicator(st);
      if (ind) disp[i] += ind;
    }
    w_nlink = std::max(w_nlink, nlink[i].size());
    w_owner = std::max(w_owner, owner[i].size());
    w_group = std::max(w_group, group[i].size());
    w_size = std::max(w_size, size[i].size());
  }
  for (size_t i = 0; i < v.size(); i++) {
    std::string line = mode_string(v[i].st.st_mode);
    char buf[128];
    std::snprintf(buf, sizeof buf, " %*s %-*s %-*s %*s %s ", (int)w_nlink,
                  nlink[i].c_str(), (int)w_owner, owner[i].c_str(),
                  (int)w_group, group[i].c_str(), (int)w_size,
                  size[i].c_str(), when[i].c_str());
    line += buf;
    line += disp[i];
    if (!v[i].link.empty()) line += " -> " + v[i].link;
    wrln(line);
  }
}

// Prints the contents of one directory.  Returns the exit status.
int ls_print_dir(const std::string& path, const LsOpts& o) {
  std::vector<LsEntry> v;
  fill_entries(path, o, v);
  if (o.lng) {
    long long total = 0;
    for (const auto& e : v)
      if (e.have) total += (long long)e.st.st_blocks;
    wrf("total %lld\n", (long long)(total / 2));
    print_ls_long(v, o);
  } else {
    for (const auto& e : v) {
      std::string n = e.name;
      if (o.classify && e.have) {
        char ind = type_indicator(e.st);
        if (ind) n += ind;
      }
      wrln(n);
    }
  }
  if (!o.rec) return 0;
  int rc = 0;
  for (const auto& e : v) {
    if (e.name == "." || e.name == "..") continue;
    if (!e.have || !S_ISDIR(e.st.st_mode) || S_ISLNK(e.st.st_mode)) continue;
    wrln();
    wrln(e.path + ":");
    rc |= ls_print_dir(e.path, o);
  }
  return rc;
}

}  // namespace

int cmd_ls(const Args& a) {
  LsOpts o;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (a[i].size() < 2 || a[i][0] != '-' || a[i] == "-") break;
    for (size_t k = 1; k < a[i].size(); k++) {
      switch (a[i][k]) {
        case 'l': o.lng = true; break;
        case 'a': o.all = true; break;
        case 'h': o.human = true; break;
        case 'R': o.rec = true; break;
        case 'r': o.reverse = true; break;
        case 'd': o.dir_only = true; break;
        case 'F': o.classify = true; break;
        case '1': break;  // always one entry per line
        default:
          err("invalid option -- '" + std::string(1, a[i][k]) + "'");
          return 2;
      }
    }
  }
  Args targets(a.begin() + i, a.end());
  if (targets.empty()) targets.push_back(".");
  bool multi = targets.size() > 1 || o.rec;

  int rc = 0;
  for (size_t t = 0; t < targets.size(); t++) {
    const std::string& tgt = targets[t];
    struct stat st;
    if (::lstat(tgt.c_str(), &st) != 0) {
      err2(tgt, std::strerror(errno));
      rc = 2;
      continue;
    }
    struct stat st_follow;
    bool follow_ok = ::stat(tgt.c_str(), &st_follow) == 0;
    bool is_dir = follow_ok && S_ISDIR(st_follow.st_mode);

    if (o.dir_only || !is_dir) {
      LsEntry e;
      e.name = tgt;
      e.path = tgt;
      e.st = st;
      e.have = true;
      if (S_ISLNK(st.st_mode)) {
        bool ok = false;
        e.link = read_link(tgt, ok);
      }
      std::vector<LsEntry> v{e};
      if (o.lng)
        print_ls_long(v, o);
      else {
        std::string n = tgt;
        if (o.classify) {
          char ind = type_indicator(st);
          if (ind) n += ind;
        }
        wrln(n);
      }
      continue;
    }
    if (multi) {
      if (t > 0) wrln();
      wrln(tgt + ":");
    }
    std::vector<std::string> names;
    if (list_dir(tgt, names) != 0) {
      err2(tgt, std::strerror(errno));
      rc = 2;
      continue;
    }
    rc |= ls_print_dir(tgt, o);
  }
  return rc;
}

// ---------------------------------------------------------------------------
// cp / mv / rm / mkdir / rmdir / ln / touch / chmod
// ---------------------------------------------------------------------------
int cmd_cp(const Args& a) {
  bool rec = false, force = false, preserve = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "rRfpav", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'r' || a[i][k] == 'R') rec = true;
      if (a[i][k] == 'f') force = true;
      if (a[i][k] == 'p') preserve = true;
      if (a[i][k] == 'a') {
        // GNU cp -a == -dR --preserve=all: recurse and preserve metadata.
        rec = true;
        preserve = true;
      }
      if (a[i][k] == 'v') { /* verbose accepted, no-op */ }
    }
  }
  Args ops(a.begin() + i, a.end());
  if (ops.size() < 2) {
    err("missing file operand");
    return 2;
  }
  std::string dst = ops.back();
  ops.pop_back();
  struct stat dstst;
  bool dst_is_dir = ::stat(dst.c_str(), &dstst) == 0 && S_ISDIR(dstst.st_mode);
  if (ops.size() > 1 && !dst_is_dir) {
    err2(dst, "target is not a directory");
    return 2;
  }
  int rc = 0;
  for (const auto& src : ops) {
    struct stat st;
    if (::lstat(src.c_str(), &st) != 0) {
      err2(src, std::strerror(errno));
      rc = 1;
      continue;
    }
    if (S_ISDIR(st.st_mode) && !rec) {
      err2(src, "omitting directory");
      rc = 1;
      continue;
    }
    std::string final_dst =
        dst_is_dir ? join_path(dst, base_name(src)) : dst;
    rc |= cp_tree(src, final_dst, force, preserve);
  }
  return rc;
}

int cmd_mv(const Args& a) {
  bool force = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "fv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('f') != std::string::npos) force = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.size() < 2) {
    err("missing file operand");
    return 2;
  }
  std::string dst = ops.back();
  ops.pop_back();
  struct stat dstst;
  bool dst_is_dir = ::stat(dst.c_str(), &dstst) == 0 && S_ISDIR(dstst.st_mode);
  if (ops.size() > 1 && !dst_is_dir) {
    err2(dst, "target is not a directory");
    return 2;
  }
  int rc = 0;
  for (const auto& src : ops) {
    std::string final_dst = dst_is_dir ? join_path(dst, base_name(src)) : dst;
    // Moving a directory onto itself is a no-op error.
    if (final_dst == src) continue;
    rc |= mv_path(src, final_dst, force);
  }
  return rc;
}

int cmd_rm(const Args& a) {
  bool rec = false, force = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "rRfv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    for (size_t k = 1; k < a[i].size(); k++) {
      if (a[i][k] == 'r' || a[i][k] == 'R') rec = true;
      if (a[i][k] == 'f') force = true;
    }
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) {
    if (force) return 0;
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    if (p == "/" || p == "." || p == "..") {
      err2(p, "refusing to remove");
      rc = 1;
      continue;
    }
    struct stat st;
    if (::lstat(p.c_str(), &st) != 0) {
      if (force) continue;
      err2(p, std::strerror(errno));
      rc = 1;
      continue;
    }
    if (S_ISDIR(st.st_mode) && !rec) {
      err2(p, "is a directory (use -r)");
      rc = 1;
      continue;
    }
    rc |= rm_tree(p, force);
  }
  return rc;
}

int cmd_mkdir(const Args& a) {
  bool parents = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "pv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('p') != std::string::npos) parents = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    if (parents) {
      if (!mkdir_p(p, 0777)) {
        err2(p, std::strerror(errno));
        rc = 1;
      }
    } else if (::mkdir(p.c_str(), 0777) != 0) {
      err2(p, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_rmdir(const Args& a) {
  bool parents = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "pv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('p') != std::string::npos) parents = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    std::string cur = p;
    while (!cur.empty() && cur != "/" && cur != ".") {
      if (::rmdir(cur.c_str()) != 0) {
        err2(cur, std::strerror(errno));
        rc = 1;
        break;
      }
      if (!parents) break;
      cur = dir_name(cur);
    }
  }
  return rc;
}

int cmd_ln(const Args& a) {
  bool sym = false, force = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "sfnv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('s') != std::string::npos) sym = true;
    if (a[i].find('f') != std::string::npos) force = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.size() != 2) {
    err("usage: ln [-s] [-f] TARGET LINKNAME");
    return 2;
  }
  const std::string& target = ops[0];
  std::string linkname = ops[1];
  struct stat lst;
  if (::lstat(linkname.c_str(), &lst) == 0) {
    struct stat st;
    if (::stat(linkname.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      linkname = join_path(linkname, base_name(target));
    } else if (force) {
      if (::unlink(linkname.c_str()) != 0) {
        err2(linkname, std::strerror(errno));
        return 1;
      }
    } else {
      err2(linkname, "File exists");
      return 1;
    }
  }
  int rc = sym ? ::symlink(target.c_str(), linkname.c_str())
               : ::link(target.c_str(), linkname.c_str());
  if (rc != 0) {
    err2(linkname, std::strerror(errno));
    return 1;
  }
  return 0;
}

int cmd_touch(const Args& a) {
  bool no_create = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "cam", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('c') != std::string::npos) no_create = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) {
    err("missing file operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    struct stat st;
    if (::stat(p.c_str(), &st) != 0) {
      if (no_create) continue;
      int fd = ::open(p.c_str(), O_WRONLY | O_CREAT, 0666);
      if (fd < 0) {
        err2(p, std::strerror(errno));
        rc = 1;
        continue;
      }
      ::close(fd);
      continue;
    }
    struct timespec ts[2];
    ts[0].tv_nsec = UTIME_NOW;
    ts[1].tv_nsec = UTIME_NOW;
    if (::utimensat(AT_FDCWD, p.c_str(), ts, 0) != 0) {
      err2(p, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_chmod(const Args& a) {
  bool recursive = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "Rv", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('R') != std::string::npos) recursive = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.size() < 2) {
    err("usage: chmod [-R] OCTAL MODE FILE...");
    return 2;
  }
  const std::string& modstr = ops[0];
  if (modstr.empty() || modstr.find_first_not_of("01234567") != std::string::npos) {
    err2(modstr, "invalid octal mode");
    return 2;
  }
  mode_t mode = (mode_t)std::strtol(modstr.c_str(), nullptr, 8);
  std::function<int(const std::string&)> apply = [&](const std::string& p) -> int {
    struct stat st;
    if (::lstat(p.c_str(), &st) != 0) {
      err2(p, std::strerror(errno));
      return 1;
    }
    int rc = 0;
    if (!S_ISLNK(st.st_mode)) {
      if (::chmod(p.c_str(), mode) != 0) {
        err2(p, std::strerror(errno));
        rc = 1;
      }
    }
    if (recursive && S_ISDIR(st.st_mode)) {
      std::vector<std::string> names;
      if (list_dir(p, names) == 0)
        for (const auto& n : names) rc |= apply(join_path(p, n));
    }
    return rc;
  };
  int rc = 0;
  for (size_t k = 1; k < ops.size(); k++) rc |= apply(ops[k]);
  return rc;
}

int cmd_readlink(const Args& a) {
  bool canon = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "fn", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('f') != std::string::npos) canon = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    if (canon) {
      char buf[4096];
      if (::realpath(p.c_str(), buf)) {
        wrln(buf);
      } else {
        err2(p, std::strerror(errno));
        rc = 1;
      }
    } else {
      bool ok = false;
      std::string t = read_link(p, ok);
      if (!ok) {
        err2(p, std::strerror(errno));
        rc = 1;
      } else {
        wrln(t);
      }
    }
  }
  return rc;
}

int cmd_realpath(const Args& a) {
  Args ops;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i].size() > 1 && a[i][0] == '-') {
      if (a[i] == "-e" || a[i] == "-m" || a[i] == "-P" || a[i] == "-L")
        continue;
    }
    ops.push_back(a[i]);
  }
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    char buf[4096];
    if (::realpath(p.c_str(), buf))
      wrln(buf);
    else {
      err2(p, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_basename(const Args& a) {
  std::string suffix;
  Args ops;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    if (a[i] == "-s" || a[i] == "--suffix") {
      if (i + 1 >= a.size()) {
        err("option requires an argument -- 's'");
        return 2;
      }
      suffix = a[++i];
      continue;
    }
    if (starts_with(a[i], "--suffix=")) {
      suffix = a[i].substr(9);
      continue;
    }
    if (starts_with(a[i], "-s") && a[i].size() > 2) {
      suffix = a[i].substr(2);
      continue;
    }
    if (a[i].size() > 1 && a[i][0] == '-') {
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    break;
  }
  for (; i < a.size(); i++) ops.push_back(a[i]);
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  for (const auto& p : ops) {
    std::string b = base_name(p);
    if (!suffix.empty() && b.size() > suffix.size() && ends_with(b, suffix))
      b = b.substr(0, b.size() - suffix.size());
    if (b.empty()) b = "/";
    wrln(b);
  }
  return rc;
}

int cmd_dirname(const Args& a) {
  Args ops;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i].size() > 1 && a[i][0] == '-') continue;
    ops.push_back(a[i]);
  }
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  for (const auto& p : ops) wrln(dir_name(p));
  return 0;
}

int cmd_pwd(const Args& a) {
  (void)a;
  char buf[4096];
  if (!::getcwd(buf, sizeof buf)) {
    err("getcwd: " + std::string(std::strerror(errno)));
    return 1;
  }
  wrln(buf);
  return 0;
}

// ---------------------------------------------------------------------------
// stat
// ---------------------------------------------------------------------------
int cmd_stat(const Args& a) {
  Args ops;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i].size() > 1 && a[i][0] == '-') {
      if (a[i] == "-L") continue;
      err("invalid option -- '" + a[i].substr(1, 1) + "'");
      return 2;
    }
    ops.push_back(a[i]);
  }
  if (ops.empty()) {
    err("missing operand");
    return 2;
  }
  int rc = 0;
  bool first = true;
  for (const auto& p : ops) {
    struct stat st;
    if (::lstat(p.c_str(), &st) != 0) {
      err2(p, std::strerror(errno));
      rc = 1;
      continue;
    }
    if (!first) wrln("  File: " + p);  // repeat header like GNU stat
    first = false;
    const char* type = "unknown";
    if (S_ISREG(st.st_mode)) type = "regular file";
    else if (S_ISDIR(st.st_mode)) type = "directory";
    else if (S_ISLNK(st.st_mode)) type = "symbolic link";
    else if (S_ISCHR(st.st_mode)) type = "character special file";
    else if (S_ISBLK(st.st_mode)) type = "block special file";
    else if (S_ISFIFO(st.st_mode)) type = "fifo";
    else if (S_ISSOCK(st.st_mode)) type = "socket";

    char mline[64];
    std::snprintf(mline, sizeof mline, "0%o/%s", (unsigned)(st.st_mode & 07777),
                  mode_string(st.st_mode).c_str());
    wrln("  File: " + p);
    wrf("  Size: %-12lld\tBlocks: %-8lld IO Block: %-6lld %s\n",
        (long long)st.st_size, (long long)st.st_blocks,
        (long long)st.st_blksize, type);
    wrf("Device: %llxh/%lldd\tInode: %-10llu Links: %lld\n",
        (unsigned long long)st.st_dev, (long long)st.st_dev,
        (unsigned long long)st.st_ino, (long long)st.st_nlink);
    wrf("Access: (%s)  Uid: (%5llu/%s)   Gid: (%5llu/%s)\n", mline,
        (unsigned long long)st.st_uid, uid_name(st.st_uid).c_str(),
        (unsigned long long)st.st_gid, gid_name(st.st_gid).c_str());
    char tbuf[64];
    struct tm tmv;
    localtime_r(&st.st_atime, &tmv);
    std::strftime(tbuf, sizeof tbuf, "%Y-%m-%d %H:%M:%S.000000000 %z", &tmv);
    wrln("Access: " + std::string(tbuf));
    localtime_r(&st.st_mtime, &tmv);
    std::strftime(tbuf, sizeof tbuf, "%Y-%m-%d %H:%M:%S.000000000 %z", &tmv);
    wrln("Modify: " + std::string(tbuf));
    localtime_r(&st.st_ctime, &tmv);
    std::strftime(tbuf, sizeof tbuf, "%Y-%m-%d %H:%M:%S.000000000 %z", &tmv);
    wrln("Change: " + std::string(tbuf));
    if (S_ISLNK(st.st_mode)) {
      bool ok = false;
      std::string t = read_link(p, ok);
      if (ok) wrln("  Link: " + t);
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// du / df
// ---------------------------------------------------------------------------
namespace {

long long du_walk_h(const std::string& path, bool all, bool summarize, bool top,
                    bool human, int* rc, bool quiet) {
  struct stat st;
  if (::lstat(path.c_str(), &st) != 0) {
    err2(path, std::strerror(errno));
    *rc = 1;
    return 0;
  }
  long long total = (long long)st.st_size;
  if (S_ISDIR(st.st_mode)) {
    std::vector<std::string> names;
    if (list_dir(path, names) != 0) {
      err2(path, std::strerror(errno));
      *rc = 1;
    } else {
      for (const auto& n : names)
        total += du_walk_h(join_path(path, n), all, summarize, false, human, rc,
                           quiet || summarize);
    }
  }
  bool show = summarize ? top : (all ? true : (S_ISDIR(st.st_mode) || top));
  if (show && !quiet) {
    std::string s = human ? human_size(total)
                          : num((long long)((total + 1023) / 1024));
    wrln(s + "\t" + path);
  }
  return total;
}

}  // namespace

int cmd_du(const Args& a) {
  bool summarize = false, all = false, human = false;
  size_t i = 0;
  for (; i < a.size(); i++) {
    if (a[i] == "--") {
      i++;
      break;
    }
    std::string bad;
    if (!take_opt(a[i], "shakm", &bad)) {
      if (!bad.empty()) {
        err("invalid option -- '" + bad + "'");
        return 2;
      }
      break;
    }
    if (a[i].find('s') != std::string::npos) summarize = true;
    if (a[i].find('a') != std::string::npos) all = true;
    if (a[i].find('h') != std::string::npos) human = true;
  }
  Args ops(a.begin() + i, a.end());
  if (ops.empty()) ops.push_back(".");
  int rc = 0;
  long long grand = 0;
  for (const auto& p : ops) {
    if (ops.size() > 1) {
      // report each argument separately (like GNU du)
      du_walk_h(p, all, summarize, true, human, &rc, false);
      continue;
    }
    grand += du_walk_h(p, all, summarize, true, human, &rc, false);
  }
  (void)grand;
  return rc;
}

int cmd_df(const Args& a) {
  bool human = false, kilo = true;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-h") human = true;
    if (a[i] == "-k") kilo = true;
    if (a[i] == "-a" || a[i] == "-P" || a[i] == "-T") continue;
  }
  (void)kilo;
  std::string data;
  if (!read_all("/proc/mounts", data)) {
    err("/proc/mounts: " + std::string(std::strerror(errno)));
    return 1;
  }
  wrln("Filesystem      Size     Used Available Use% Mounted on");
  std::vector<std::string> seen;
  for (const auto& line : split(data, '\n')) {
    auto f = split_ws(line);
    if (f.size() < 3) continue;
    std::string dev = f[0], mp = f[1];
    // unescape octal sequences (\040 = space) in the mount point
    std::string un;
    for (size_t k = 0; k < mp.size(); k++) {
      if (mp[k] == '\\' && k + 3 < mp.size() && mp[k + 1] >= '0' &&
          mp[k + 1] <= '7') {
        int v = (mp[k + 1] - '0') * 64 + (mp[k + 2] - '0') * 8 + (mp[k + 3] - '0');
        un += (char)v;
        k += 3;
      } else {
        un += mp[k];
      }
    }
    mp = un;
    if (std::find(seen.begin(), seen.end(), dev) != seen.end()) continue;
    struct statvfs vfs;
    if (::statvfs(mp.c_str(), &vfs) != 0) continue;
    unsigned long long bs = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
    unsigned long long total = (unsigned long long)vfs.f_blocks * bs;
    unsigned long long avail = (unsigned long long)vfs.f_bavail * bs;
    unsigned long long freeb = (unsigned long long)vfs.f_bfree * bs;
    unsigned long long used = total > freeb ? total - freeb : 0;
    unsigned long long use_pct = 0;
    if (used + avail > 0)
      use_pct = (used * 100ULL + (used + avail) - 1) / (used + avail);
    seen.push_back(dev);
    if (human) {
      char pct[8];
      std::snprintf(pct, sizeof pct, "%llu%%", use_pct);
      wrf("%-14s %6s %6s %6s %4s %s\n", dev.c_str(),
          human_size((long long)total).c_str(),
          human_size((long long)used).c_str(),
          human_size((long long)avail).c_str(), pct, mp.c_str());
    } else {
      wrf("%-14s %8llu %8llu %8llu %3llu%% %s\n", dev.c_str(),
          total / 1024, used / 1024, avail / 1024, use_pct, mp.c_str());
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// cmp
// ---------------------------------------------------------------------------
int cmd_cmp(const Args& a) {
  bool silent = false;
  Args ops;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "-s" || a[i] == "--silent" || a[i] == "--quiet") {
      silent = true;
      continue;
    }
    if (a[i] == "-l") continue;
    if (a[i] == "-" || a[i][0] != '-') ops.push_back(a[i]);
  }
  if (ops.size() != 2) {
    err("usage: cmp [-s] FILE1 FILE2");
    return 2;
  }
  FILE* f1 = ops[0] == "-" ? stdin : std::fopen(ops[0].c_str(), "rb");
  if (!f1) {
    err2(ops[0], std::strerror(errno));
    return 2;
  }
  FILE* f2 = ops[1] == "-" ? stdin : std::fopen(ops[1].c_str(), "rb");
  if (!f2) {
    err2(ops[1], std::strerror(errno));
    if (f1 != stdin) std::fclose(f1);
    return 2;
  }
  long long byte = 1, line = 1;
  int c1, c2;
  int result = 0;
  for (;;) {
    c1 = std::fgetc(f1);
    c2 = std::fgetc(f2);
    if (c1 == EOF && c2 == EOF) break;
    if (c1 == EOF || c2 == EOF) {
      if (!silent) {
        wrln(ops[0] + " " + ops[1] + " differ: EOF on " +
             (c1 == EOF ? ops[0] : ops[1]) + " after byte " + num(byte - 1) +
             ", line " + num(line));
      }
      result = 1;
      break;
    }
    if (c1 != c2) {
      if (!silent)
        wrf("%s %s differ: byte %lld, line %lld\n", ops[0].c_str(),
            ops[1].c_str(), byte, line);
      result = 1;
      break;
    }
    if (c1 == '\n') line++;
    byte++;
  }
  if (f1 != stdin) std::fclose(f1);
  if (f2 != stdin) std::fclose(f2);
  return result;
}

// ---------------------------------------------------------------------------
// diff (normal format, line based, LCS)
// ---------------------------------------------------------------------------
namespace {

std::string range_str(long long a, long long b) {
  if (a == b) return num(a);
  return num(a) + "," + num(b);
}

void emit_hunk(const std::vector<std::string>& A, const std::vector<std::string>& B,
               long long i1, long long i2, long long j1, long long j2) {
  bool del = i2 > i1, add = j2 > j1;
  if (!del && !add) return;
  if (del && add) {
    wrln(range_str(i1 + 1, i2) + "c" + range_str(j1 + 1, j2));
    for (long long k = i1; k < i2; k++) wrln("< " + A[k]);
    wrln("---");
    for (long long k = j1; k < j2; k++) wrln("> " + B[k]);
  } else if (del) {
    wrln(range_str(i1 + 1, i2) + "d" + num(j1));
    for (long long k = i1; k < i2; k++) wrln("< " + A[k]);
  } else {
    wrln(num(i1) + "a" + range_str(j1 + 1, j2));
    for (long long k = j1; k < j2; k++) wrln("> " + B[k]);
  }
}

}  // namespace

int cmd_diff(const Args& a) {
  Args ops;
  bool brief = false;
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i] == "--") continue;
    if (a[i] == "-q" || a[i] == "--brief") {
      brief = true;
      continue;
    }
    if (a[i] == "-u" || a[i] == "-N" || a[i] == "-a" || a[i] == "-c") continue;
    if (a[i] == "-" || a[i][0] != '-') ops.push_back(a[i]);
  }
  if (ops.size() != 2) {
    err("usage: diff FILE1 FILE2");
    return 2;
  }
  bool ok1 = true, ok2 = true;
  std::vector<std::string> A = read_lines(ops[0], ok1);
  std::vector<std::string> B = read_lines(ops[1], ok2);
  if (!ok1) {
    err2(ops[0], std::strerror(errno));
    return 2;
  }
  if (!ok2) {
    err2(ops[1], std::strerror(errno));
    return 2;
  }
  size_t n = A.size(), m = B.size();
  if (A == B) return 0;
  if (brief) {
    wrln("Files " + ops[0] + " and " + ops[1] + " differ");
    return 1;
  }
  // LCS table (guarded).
  if ((unsigned long long)n * (m + 1) > 8000000ULL) {
    // Too large for the DP table: fall back to a positional comparison.
    emit_hunk(A, B, 0, (long long)n, 0, (long long)m);
    return 1;
  }
  std::vector<std::vector<int>> dp(n + 1, std::vector<int>(m + 1, 0));
  for (size_t i = n; i-- > 0;) {
    for (size_t j = m; j-- > 0;) {
      if (A[i] == B[j])
        dp[i][j] = dp[i + 1][j + 1] + 1;
      else
        dp[i][j] = std::max(dp[i + 1][j], dp[i][j + 1]);
    }
  }
  size_t i = 0, j = 0;
  long long pi = 0, pj = 0;
  while (i < n && j < m) {
    if (A[i] == B[j]) {
      emit_hunk(A, B, pi, (long long)i, pj, (long long)j);
      i++;
      j++;
      pi = (long long)i;
      pj = (long long)j;
    } else if (dp[i + 1][j] >= dp[i][j + 1]) {
      i++;
    } else {
      j++;
    }
  }
  emit_hunk(A, B, pi, (long long)n, pj, (long long)m);
  return 1;
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("cat", cmd_cat, "concatenate files to stdout (-n number lines)");
ZC_CMD("tac", cmd_tac, "concatenate files in reverse line order");
ZC_CMD("ls", cmd_ls, "list directory contents (-l -a -h -R -d)");
ZC_CMD("cp", cmd_cp, "copy files and directories (-r -R -f -p -a)");
ZC_CMD("mv", cmd_mv, "move or rename files (-f)");
ZC_CMD("rm", cmd_rm, "remove files or directories (-r -R -f)");
ZC_CMD("mkdir", cmd_mkdir, "create directories (-p)");
ZC_CMD("rmdir", cmd_rmdir, "remove empty directories (-p)");
ZC_CMD("ln", cmd_ln, "create hard/symbolic links (-s -f)");
ZC_CMD("touch", cmd_touch, "create files or update timestamps");
ZC_CMD("chmod", cmd_chmod, "change mode bits (octal, -R)");
ZC_CMD("readlink", cmd_readlink, "print symlink target (-f canonicalize)");
ZC_CMD("realpath", cmd_realpath, "print canonical absolute path");
ZC_CMD("basename", cmd_basename, "strip directory and optional suffix (-s)");
ZC_CMD("dirname", cmd_dirname, "strip last path component");
ZC_CMD("pwd", cmd_pwd, "print working directory (-P)");
ZC_CMD("stat", cmd_stat, "display file status (size/mode/mtime/type)");
ZC_CMD("du", cmd_du, "estimate file space usage (-s -h -a)");
ZC_CMD("df", cmd_df, "report filesystem usage (from /proc/mounts)");
ZC_CMD("cmp", cmd_cmp, "compare two files byte by byte (-s)");
ZC_CMD("diff", cmd_diff, "compare two files line by line");

}  // namespace zc
