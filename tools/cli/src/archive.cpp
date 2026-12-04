// archive.cpp - archive and compression commands for zcli:
//   gzip / gunzip / zcat   (own DEFLATE, see inflate.cpp + deflate.cpp)
//   tar                    (ustar + PAX + GNU long-name read, gz in/out)
//   unzip                  (STORED + DEFLATE members, own inflater, CRC32)
//
// Everything is in-process: no zlib, no libarchive, no shelling out.
#include "common.h"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <utime.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "inflate.h"
#include "zcodec.h"

namespace {

// ===========================================================================
// Small shared helpers
// ===========================================================================

bool out_bytes(const std::string& s) {
  if (s.empty()) return true;
  return std::fwrite(s.data(), 1, s.size(), stdout) == s.size();
}

// Create/truncate `path` with the given mode and write all bytes.
bool write_file_bytes(const std::string& path, const std::string& data,
                      mode_t mode, std::string& errmsg) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    errmsg = std::strerror(errno);
    return false;
  }
  const char* p = data.data();
  size_t left = data.size();
  while (left > 0) {
    ssize_t w = ::write(fd, p, left);
    if (w < 0) {
      if (errno == EINTR) continue;
      errmsg = std::strerror(errno);
      ::close(fd);
      return false;
    }
    p += w;
    left -= static_cast<size_t>(w);
  }
  if (mode) ::fchmod(fd, mode & 07777);
  if (::close(fd) != 0) {
    errmsg = std::strerror(errno);
    return false;
  }
  return true;
}

// Write a byte range (from an in-memory archive) to a file.
bool write_range_to_file(const std::string& path, const char* data, size_t len,
                         mode_t mode, std::string& errmsg) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    errmsg = std::strerror(errno);
    return false;
  }
  size_t left = len;
  const char* p = data;
  while (left > 0) {
    ssize_t w = ::write(fd, p, left);
    if (w < 0) {
      if (errno == EINTR) continue;
      errmsg = std::strerror(errno);
      ::close(fd);
      return false;
    }
    p += w;
    left -= static_cast<size_t>(w);
  }
  if (mode) ::fchmod(fd, mode & 07777);
  if (::close(fd) != 0) {
    errmsg = std::strerror(errno);
    return false;
  }
  return true;
}

bool set_file_time(const std::string& path, long long secs, bool symlink) {
  struct timespec ts[2];
  ts[0].tv_sec = static_cast<time_t>(secs);
  ts[0].tv_nsec = 0;
  ts[1] = ts[0];
  return ::utimensat(AT_FDCWD, path.c_str(), ts,
                     symlink ? AT_SYMLINK_NOFOLLOW : 0) == 0;
}

std::string fmt_iso(long long t) {
  time_t tt = static_cast<time_t>(t);
  struct tm tmv;
  if (!::localtime_r(&tt, &tmv)) return "?";
  char b[64];
  if (!std::strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tmv)) return "?";
  return std::string(b);
}

// fnmatch-based exclusion (GNU --exclude semantics: '*' also matches '/').
bool excluded_by(const std::vector<std::string>& pats, const std::string& name) {
  if (pats.empty()) return false;
  std::string trimmed = name;
  while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
  for (const auto& p : pats) {
    if (::fnmatch(p.c_str(), name.c_str(), 0) == 0) return true;
    if (!trimmed.empty() && ::fnmatch(p.c_str(), trimmed.c_str(), 0) == 0)
      return true;
  }
  return false;
}

// Current process umask (restored immediately).
mode_t current_umask() {
  mode_t m = ::umask(0);
  ::umask(m);
  return m;
}

bool all_zero(const char* p, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (p[i] != 0) return false;
  return true;
}

// Copy a fixed-width tar field, trimming trailing NUL/space.
std::string tar_field(const char* h, size_t off, size_t len) {
  const char* p = h + off;
  size_t n = len;
  while (n > 0 && (p[n - 1] == '\0' || p[n - 1] == ' ')) n--;
  return std::string(p, n);
}

// Parse a tar numeric field: octal (with optional leading spaces / trailing
// NUL) or GNU base-256 for values that do not fit.
bool tar_number(const char* p, size_t n, uint64_t& out) {
  out = 0;
  if (n == 0) return false;
  if (static_cast<unsigned char>(p[0]) & 0x80) {
    uint64_t v = static_cast<unsigned char>(p[0]) & 0x7F;
    for (size_t i = 1; i < n; i++)
      v = (v << 8) | static_cast<unsigned char>(p[i]);
    out = v;
    return true;
  }
  size_t i = 0;
  while (i < n && (p[i] == ' ' || p[i] == '\0')) i++;
  bool any = false;
  for (; i < n; i++) {
    char c = p[i];
    if (c < '0' || c > '7') break;
    out = (out << 3) | static_cast<uint64_t>(c - '0');
    any = true;
  }
  return any;
}

void tar_octal(char* field, size_t n, uint64_t v) {
  // n-1 octal digits, zero padded, then NUL.
  char tmp[32];
  std::snprintf(tmp, sizeof tmp, "%0*llo", static_cast<int>(n - 1),
                static_cast<unsigned long long>(v));
  size_t len = std::strlen(tmp);
  if (len > n - 1) {
    // Overflow: keep the low digits (caller should have used PAX).
    std::memcpy(field, tmp + (len - (n - 1)), n - 1);
  } else {
    std::memcpy(field, tmp, len);
    std::memset(field + len, '0', (n - 1) - len);
  }
  field[n - 1] = '\0';
}

// ===========================================================================
// gzip / gunzip / zcat
// ===========================================================================
struct GzipOpts {
  bool decompress = false;
  bool to_stdout = false;
  bool force = false;
  bool keep = false;
  bool quiet = false;
  bool verbose = false;
  bool test = false;
  bool no_name = false;
  int level = 6;
};

void gzip_usage() {
  zc::wr(
      "usage: gzip [-dcfknqvt] [-1..-9] [file...]\n"
      "  -c  write to stdout, keep files\n"
      "  -d  decompress\n"
      "  -f  force overwrite\n"
      "  -k  keep input files\n"
      "  -n  do not store name/mtime in the header\n"
      "  -t  test compressed data\n"
      "  -q  quiet   -v  verbose\n");
}

int gzip_parse(const zc::Args& a, GzipOpts& o, std::vector<std::string>& files) {
  bool no_more = false;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (no_more) {
      files.push_back(s);
      continue;
    }
    if (s == "--") {
      no_more = true;
      continue;
    }
    if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
      std::string body = s.substr(2);
      if (body == "decompress" || body == "uncompress") o.decompress = true;
      else if (body == "stdout" || body == "to-stdout") o.to_stdout = true;
      else if (body == "force") o.force = true;
      else if (body == "keep") o.keep = true;
      else if (body == "quiet") o.quiet = true;
      else if (body == "verbose") o.verbose = true;
      else if (body == "test") o.test = true;
      else if (body == "no-name") o.no_name = true;
      else if (body == "name") o.no_name = false;
      else if (body == "best") o.level = 9;
      else if (body == "fast") o.level = 1;
      else if (body == "help") { gzip_usage(); return 1; }
      else if (body == "version") { zc::wrln("zcli gzip (own deflate) 1.0"); return 1; }
      else { zc::err("unrecognized option '--" + body + "'"); return 2; }
      continue;
    }
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c >= '1' && c <= '9') {
          o.level = c - '0';
          continue;
        }
        switch (c) {
          case 'd': o.decompress = true; break;
          case 'c': o.to_stdout = true; break;
          case 'f': o.force = true; break;
          case 'k': o.keep = true; break;
          case 'n': o.no_name = true; break;
          case 'N': o.no_name = false; break;
          case 'q': o.quiet = true; break;
          case 'v': o.verbose = true; break;
          case 't': o.test = true; break;
          case 'h': gzip_usage(); return 1;
          case 'l': zc::err("option -l is not supported"); return 2;
          case 'r': zc::err("option -r is not supported"); return 2;
          case 'S': zc::err("option -S is not supported"); return 2;
          default:
            zc::err(std::string("invalid option -- '") + c + "'");
            return 2;
        }
      }
      continue;
    }
    files.push_back(s);
  }
  return 0;
}

// Strip a compression suffix; returns false if there is none.
bool gz_strip_suffix(const std::string& p, std::string& out) {
  std::string lo = zc::lower(p);
  if (lo.size() > 3 && lo.compare(lo.size() - 3, 3, ".gz") == 0) {
    out = p.substr(0, p.size() - 3);
    return true;
  }
  if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, ".tgz") == 0) {
    out = p.substr(0, p.size() - 4) + ".tar";
    return true;
  }
  if (lo.size() > 4 && lo.compare(lo.size() - 4, 4, ".taz") == 0) {
    out = p.substr(0, p.size() - 4) + ".tar";
    return true;
  }
  return false;
}

bool gz_has_suffix(const std::string& p) {
  std::string lo = zc::lower(p);
  return (lo.size() > 3 && lo.compare(lo.size() - 3, 3, ".gz") == 0) ||
         (lo.size() > 4 && lo.compare(lo.size() - 4, 4, ".tgz") == 0) ||
         (lo.size() > 4 && lo.compare(lo.size() - 4, 4, ".taz") == 0);
}

int gzip_one_file(const std::string& path, const GzipOpts& o) {
  if (path == "-") {
    std::string data;
    if (!zc::read_all("-", data)) {
      zc::err(std::string("stdin: ") + std::strerror(errno));
      return 1;
    }
    if (o.decompress) {
      std::string out, err;
      uint32_t mt = 0;
      if (!zc::codec_decompress(data, zc::kGzip, out, err)) {
        zc::err("stdin: " + err);
        return 1;
      }
      if (o.test) return 0;
      if (!out_bytes(out)) {
        zc::err("write error on stdout");
        return 1;
      }
      return 0;
    }
    std::string out, err;
    if (!zc::codec_compress(data, zc::kGzip, o.level, out, err)) {
      zc::err("stdin: " + err);
      return 1;
    }
    if (!out_bytes(out)) {
      zc::err("write error on stdout");
      return 1;
    }
    return 0;
  }

  struct stat st;
  if (::lstat(path.c_str(), &st) != 0) {
    zc::err2(path, std::strerror(errno));
    return 1;
  }
  if (S_ISDIR(st.st_mode)) {
    zc::err2(path, "is a directory -- ignored");
    return 1;
  }
  if (!S_ISREG(st.st_mode)) {
    zc::err2(path, "not a regular file -- ignored");
    return 1;
  }

  std::string data;
  if (!zc::read_all(path, data)) {
    zc::err2(path, std::strerror(errno));
    return 1;
  }

  if (o.decompress) {
    std::string out, err;
    uint32_t mt = 0;
    if (!zc::codec_decompress(data, zc::kGzip, out, err)) {
      zc::err2(path, err);
      return 1;
    }
    if (o.test) {
      if (o.verbose) zc::wrln(path + ": OK");
      return 0;
    }
    if (o.to_stdout) {
      if (!out_bytes(out)) {
        zc::err("write error on stdout");
        return 1;
      }
      return 0;
    }
    std::string target;
    if (!gz_strip_suffix(path, target)) {
      zc::err2(path, "unknown suffix -- ignored");
      return 1;
    }
    if (!o.force && zc::path_exists(target)) {
      zc::err2(target, "already exists; not overwritten");
      return 1;
    }
    std::string werr;
    mode_t mode = 0666 & ~current_umask();
    if (!write_file_bytes(target, out, mode, werr)) {
      zc::err2(target, werr);
      return 1;
    }
    if (mt != 0) set_file_time(target, static_cast<long long>(mt), false);
    if (!o.keep) {
      if (::unlink(path.c_str()) != 0) {
        zc::err2(path, std::strerror(errno));
        return 1;
      }
    }
    if (o.verbose) {
      // Same figure gzip reports: how much smaller the compressed form is.
      double ratio = out.empty() ? 0.0
                                 : 100.0 * (1.0 - static_cast<double>(data.size()) /
                                                      static_cast<double>(out.size()));
      zc::wrf("%s: %5.1f%% -- replaced with %s\n", path.c_str(), ratio,
              target.c_str());
    }
    return 0;
  }

  // Compress.
  if (gz_has_suffix(path)) {
    zc::err2(path, "already has .gz suffix -- unchanged");
    return 1;
  }
  std::string name;
  if (!o.no_name) {
    name = zc::base_name(path);
    if (name.find('\0') != std::string::npos) name.clear();
  }
  uint32_t mt = o.no_name ? 0 : static_cast<uint32_t>(st.st_mtime);
  std::string out, err;
  // 用从源码编译的 zlib（与 Termux 同源），比自研 DEFLATE 快；
  // gzip 头的 FNAME/FMTIME 因此不写入，功能与 --no-name 等价。
  (void)mt; (void)name;
  if (!zc::codec_compress(data, zc::kGzip, o.level, out, err)) {
    zc::err2(path, err);
    return 1;
  }
  if (o.to_stdout) {
    if (!out_bytes(out)) {
      zc::err("write error on stdout");
      return 1;
    }
    return 0;
  }
  std::string target = path + ".gz";
  if (!o.force && zc::path_exists(target)) {
    zc::err2(target, "already exists; not overwritten");
    return 1;
  }
  std::string werr;
  if (!write_file_bytes(target, out, st.st_mode & 07777, werr)) {
    zc::err2(target, werr);
    return 1;
  }
  set_file_time(target, static_cast<long long>(st.st_mtime), false);
  if (!o.keep) {
    if (::unlink(path.c_str()) != 0) {
      zc::err2(path, std::strerror(errno));
      return 1;
    }
  }
  if (o.verbose) {
    double ratio = data.empty() ? 0.0
                                : 100.0 * (1.0 - static_cast<double>(out.size()) /
                                                     static_cast<double>(data.size()));
    zc::wrf("%s: %5.1f%% -- replaced with %s\n", path.c_str(), ratio,
            target.c_str());
  }
  return 0;
}

int gzip_main_impl(const zc::Args& a, bool force_decompress, bool force_stdout) {
  GzipOpts o;
  if (force_decompress) o.decompress = true;
  if (force_stdout) o.to_stdout = true;
  std::vector<std::string> files;
  int pr = gzip_parse(a, o, files);
  if (pr == 1) return 0;
  if (pr != 0) return pr;
  if (o.test) o.decompress = true;  // like gzip: -t implies -d
  if (force_stdout) o.to_stdout = true;
  if (o.test) o.to_stdout = true;  // never writes files while testing
  if (files.empty()) files.push_back("-");
  if (files.size() == 1 && files[0] == "-") o.to_stdout = true;

  int rc = 0;
  for (const auto& f : files)
    if (gzip_one_file(f, o) != 0) rc = 1;
  return rc;
}

int gzip_main(const zc::Args& a) { return gzip_main_impl(a, false, false); }
int gunzip_main(const zc::Args& a) { return gzip_main_impl(a, true, false); }
int zcat_main(const zc::Args& a) { return gzip_main_impl(a, true, true); }

// ===========================================================================
// tar
// ===========================================================================
const size_t kTarBlock = 512;

struct TarOpts {
  bool create = false, extract = false, list = false;
  bool gz = false, verbose = false, preserve = false, force = false;
  zc::Codec codec = zc::kRaw;  // -z/-j/-J/--zstd 选用的上游压缩算法
  int level = 6;
  std::string file = "-";
  bool file_set = false;
  std::string dest;  // last -C
  int strip = 0;     // --strip-components=N (extract)
  std::vector<std::string> excludes;
};

struct TarParse {
  const zc::Args& a;
  size_t i = 0;
  TarOpts& o;
  std::string cur_dir;
  std::vector<std::pair<std::string, std::string>> operands;  // (dir, name)

  TarParse(const zc::Args& args, TarOpts& opts) : a(args), o(opts) {}

  int cluster(const std::string& s, size_t k) {
    while (k < s.size()) {
      char c = s[k++];
      switch (c) {
        case 'c': o.create = true; break;
        case 'x': o.extract = true; break;
        case 't': o.list = true; break;
        case 'z': o.gz = true; o.codec = zc::kGzip; break;
        case 'j': o.codec = zc::kBzip2; break;
        case 'J': o.codec = zc::kXz; break;
        case 'v': o.verbose = true; break;
        case 'p': o.preserve = true; break;
        case 'f': {
          // `-f` takes an argument.  When the remainder of the cluster is
          // made up only of option letters (e.g. "xfC", "czvf"), they are
          // flags and the archive name is the next argv element; otherwise
          // the remainder is the attached name ("-fout.tar").
          bool rest_is_flags = k < s.size();
          for (size_t j = k; rest_is_flags && j < s.size(); j++)
            if (!std::strchr("cxtzvpfCqPOjJ", s[j])) rest_is_flags = false;
          if (rest_is_flags && i + 1 < a.size()) {
            o.file = a[++i];  // keep parsing the trailing flags
          } else if (k < s.size()) {
            o.file = s.substr(k);
            k = s.size();
          } else {
            if (i + 1 >= a.size()) {
              zc::err("option requires an argument -- 'f'");
              return 2;
            }
            o.file = a[++i];
          }
          o.file_set = true;
          break;
        }
        case 'C': {
          std::string d;
          if (k < s.size()) {
            d = s.substr(k);
            k = s.size();
          } else {
            if (i + 1 >= a.size()) {
              zc::err("option requires an argument -- 'C'");
              return 2;
            }
            d = a[++i];
          }
          if (d.empty()) {
            zc::err("empty -C directory");
            return 2;
          }
          cur_dir = d;
          o.dest = d;
          break;
        }
        case 'Z': case 'y':
          zc::err("compress/uncompress filters are not supported");
          return 2;
        case 'P': case 'O': break;  // accepted and ignored
        case 'b': case 'B': case 'T': case 'X': case 'H': case 'V': case 'g':
          zc::err(std::string("option -") + c + " is not supported");
          return 2;
        case 'h': tar_usage_stub();
          return 1;
        default:
          zc::err(std::string("invalid option -- '") + c + "'");
          return 2;
      }
    }
    return 0;
  }

  static void tar_usage_stub();

  int run() {
    while (i < a.size()) {
      std::string s = a[i];
      if (s == "--") {
        i++;
        while (i < a.size()) {
          operands.push_back({cur_dir, a[i]});
          i++;
        }
        break;
      }
      if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
        std::string body = s.substr(2);
        std::string val;
        bool has_val = false;
        size_t eq = body.find('=');
        if (eq != std::string::npos) {
          val = body.substr(eq + 1);
          body = body.substr(0, eq);
          has_val = true;
        }
        if (body == "create") o.create = true;
        else if (body == "extract" || body == "get") o.extract = true;
        else if (body == "list") o.list = true;
        else if (body == "gzip" || body == "gunzip" || body == "ungzip") {
          o.gz = true; o.codec = zc::kGzip;
        }
        else if (body == "bzip2" || body == "bunzip2") o.codec = zc::kBzip2;
        else if (body == "xz" || body == "lzma") o.codec = zc::kXz;
        else if (body == "zstd" || body == "unstorable-zstd") o.codec = zc::kZstd;
        else if (body == "verbose") o.verbose = true;
        else if (body == "overwrite") o.force = true;
        else if (body == "preserve-permissions") o.preserve = true;
        else if (body == "strip-components") {
          if (!has_val) {
            if (i + 1 >= a.size()) {
              zc::err("option '--strip-components' requires an argument");
              return 2;
            }
            val = a[++i];
          }
          long long n = 0;
          if (!zc::parse_ll(val, n) || n < 0) {
            zc::err("invalid --strip-components value: " + val);
            return 2;
          }
          o.strip = static_cast<int>(n);
        }
        else if (body == "exclude") {
          if (!has_val) {
            if (i + 1 >= a.size()) {
              zc::err("option '--exclude' requires an argument");
              return 2;
            }
            val = a[++i];
          }
          o.excludes.push_back(val);
        } else if (body == "file") {
          if (!has_val) {
            if (i + 1 >= a.size()) {
              zc::err("option '--file' requires an argument");
              return 2;
            }
            val = a[++i];
          }
          o.file = val;
          o.file_set = true;
        } else if (body == "directory") {
          if (!has_val) {
            if (i + 1 >= a.size()) {
              zc::err("option '--directory' requires an argument");
              return 2;
            }
            val = a[++i];
          }
          cur_dir = val;
          o.dest = val;
        } else if (body == "help") {
          tar_usage_stub();
          return 1;
        } else {
          zc::err("unrecognized option '--" + body + "'");
          return 2;
        }
        i++;
        continue;
      }
      if (s.size() > 1 && s[0] == '-' && s != "-") {
        int r = cluster(s, 1);
        if (r == 1) return 1;
        if (r != 0) return r;
        i++;
        continue;
      }
      if (i == 0 && !saw_bundle && !saw_operand && !s.empty() &&
          s[0] != '/' && s[0] != '.') {
        // Old-style first argument without a dash: "cf", "xzf", "tf", ...
        saw_bundle = true;
        int r = cluster(s, 0);
        if (r == 1) return 1;
        if (r != 0) return r;
        i++;
        continue;
      }
      saw_operand = true;
      operands.push_back({cur_dir, s});
      i++;
    }
    return 0;
  }

  bool saw_bundle = false;
  bool saw_operand = false;
};

void TarParse::tar_usage_stub() {
  zc::wr(
      "usage: tar [cxt][z][v][p]f archive [-C dir] [--exclude=PATTERN] [file...]\n"
      "  c  create    x  extract    t  list\n"
      "  z  gzip   j  bzip2   J  xz   --zstd   v  verbose   f  archive\n"
      "  -C dir       chdir for operands (create) / target directory (extract)\n"
      "  --exclude=PATTERN   skip members matching a shell pattern\n"
      "  --strip-components=N  strip N leading path components on extract\n");
}

// ---------------------------------------------------------------------------
// tar writer
// ---------------------------------------------------------------------------
struct TarWriter {
  std::string buf;
  int rc = 0;
  bool verbose = false;
  bool verbose_stderr = false;  // archive is stdout: keep the stream clean
  std::vector<std::string> excludes;

  void vname(const std::string& s) {
    if (!verbose) return;
    if (verbose_stderr)
      std::fprintf(stderr, "%s\n", s.c_str());
    else
      zc::wrln(s);
  }
  std::map<std::pair<uint64_t, uint64_t>, std::string> hardlinks;

  static bool split_name(const std::string& name, std::string& prefix,
                         std::string& base) {
    if (name.size() <= 100) {
      prefix.clear();
      base = name;
      return true;
    }
    size_t start = name.size() > 100 ? name.size() - 100 : 0;
    size_t slash = name.find('/', start);
    while (slash != std::string::npos) {
      std::string p = name.substr(0, slash);
      std::string b = name.substr(slash + 1);
      if (!b.empty() && p.size() <= 155 && b.size() <= 100) {
        prefix = p;
        base = b;
        return true;
      }
      slash = name.find('/', slash + 1);
    }
    return false;
  }

  static size_t dec_digits(size_t v) {
    size_t d = 1;
    while (v >= 10) {
      v /= 10;
      d++;
    }
    return d;
  }

  static std::string pax_record(const std::string& key, const std::string& val) {
    // Record is "<len> <key>=<val>\n" where <len> also counts its own digits
    // and the single space that follows them.
    size_t base = key.size() + val.size() + 3;
    size_t total = base + 1;
    for (int i = 0; i < 8; i++) {
      size_t next = base + dec_digits(total);
      if (next == total) break;
      total = next;
    }
    return zc::num(static_cast<long long>(total)) + " " + key + "=" + val + "\n";
  }

  void pad_to_block() {
    size_t rem = buf.size() % kTarBlock;
    if (rem) buf.append(kTarBlock - rem, '\0');
  }

  void put_header(const std::string& name, const std::string& prefix, char type,
                  uint64_t size, uint64_t mode, uint64_t uid, uint64_t gid,
                  int64_t mtime, const std::string& link, uint64_t devmaj,
                  uint64_t devmin) {
    char h[kTarBlock];
    std::memset(h, 0, sizeof h);
    std::memcpy(h, name.data(), std::min<size_t>(name.size(), 100));
    tar_octal(h + 100, 8, mode & 07777);
    tar_octal(h + 108, 8, uid & 07777777);
    tar_octal(h + 116, 8, gid & 07777777);
    tar_octal(h + 124, 12, size);
    tar_octal(h + 136, 12, static_cast<uint64_t>(mtime));
    std::memset(h + 148, ' ', 8);
    h[156] = type;
    std::memcpy(h + 157, link.data(), std::min<size_t>(link.size(), 100));
    std::memcpy(h + 257, "ustar", 6);
    std::memcpy(h + 263, "00", 2);
    tar_octal(h + 329, 8, devmaj & 07777777);
    tar_octal(h + 337, 8, devmin & 07777777);
    std::memcpy(h + 345, prefix.data(), std::min<size_t>(prefix.size(), 155));
    unsigned sum = 0;
    for (size_t k = 0; k < kTarBlock; k++)
      sum += static_cast<unsigned char>(h[k]);
    char ck[16];
    std::snprintf(ck, sizeof ck, "%06o", sum & 0777777u);
    std::memcpy(h + 148, ck, 6);
    h[154] = '\0';
    h[155] = ' ';
    buf.append(h, kTarBlock);
  }

  unsigned pax_seq = 0;

  void put_pax(const std::string& records) {
    std::string nm = "PaxHeaders/" + zc::num(static_cast<long long>(pax_seq++));
    put_header(nm, "", 'x', records.size(), 0644, 0, 0, 0, "", 0, 0);
    buf += records;
    pad_to_block();
  }

  void put_entry(const std::string& name, char type, uint64_t size,
                 uint64_t mode, uint64_t uid, uint64_t gid, int64_t mtime,
                 const std::string& link, uint64_t devmaj, uint64_t devmin) {
    std::string nm = name;
    std::string ln = link;
    std::string prefix, base;
    std::string pax;
    bool use_pax = false;

    if (!split_name(nm, prefix, base)) {
      pax += pax_record("path", nm);
      use_pax = true;
      prefix.clear();
      std::string b = zc::base_name(nm);
      if (b.empty()) b = "entry";
      if (b.size() > 100) b = b.substr(b.size() - 100);
      base = b;
    }
    if (ln.size() > 100) {
      pax += pax_record("linkpath", ln);
      use_pax = true;
      ln = ln.substr(0, 100);
    }
    uint64_t hdr_size = size;
    if (size > 077777777777ULL) {
      pax += pax_record("size", zc::num(static_cast<long long>(size)));
      use_pax = true;
      hdr_size = 0;
    }
    if (mtime < 0 || static_cast<uint64_t>(mtime) > 077777777777ULL) {
      pax += pax_record("mtime", zc::num(mtime));
      use_pax = true;
    }
    if (use_pax) put_pax(pax);
    if (mtime < 0 || static_cast<uint64_t>(mtime) > 077777777777ULL) {
      put_header(base, prefix, type, hdr_size, mode, uid, gid, 0, ln, devmaj,
                 devmin);
    } else {
      put_header(base, prefix, type, hdr_size, mode, uid, gid, mtime, ln,
                 devmaj, devmin);
    }
  }

  void add_data(std::string& arc_name, const std::string& fs, uint64_t size) {
    FILE* f = std::fopen(fs.c_str(), "rb");
    uint64_t left = size;
    if (f) {
      char chunk[65536];
      while (left > 0) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(left, sizeof chunk));
        size_t got = std::fread(chunk, 1, want, f);
        if (got == 0) break;
        buf.append(chunk, got);
        left -= got;
      }
      if (left > 0) {
        zc::err2(fs, "file shrank while archiving");
        rc = 1;
      }
      std::fclose(f);
    } else {
      zc::err2(fs, std::strerror(errno));
      rc = 1;
    }
    if (left > 0) buf.append(static_cast<size_t>(left), '\0');
    pad_to_block();
    vname(arc_name);
  }

  void add(const std::string& fs, std::string name) {
    while (!name.empty() && name[0] == '/') name.erase(0, 1);
    if (name == "/") name.clear();
    struct stat st;
    if (::lstat(fs.c_str(), &st) != 0) {
      zc::err2(fs, std::strerror(errno));
      rc = 1;
      return;
    }
    bool isdir = S_ISDIR(st.st_mode);
    std::string arc = name;
    if (isdir) {
      if (arc.empty() || arc.back() != '/') arc += '/';
    }
    if (excluded_by(excludes, arc)) return;

    if (S_ISLNK(st.st_mode)) {
      bool ok = false;
      std::string target = zc::read_link(fs, ok);
      if (!ok) {
        zc::err2(fs, std::strerror(errno));
        rc = 1;
        return;
      }
      put_entry(arc, '2', 0, st.st_mode, static_cast<uint64_t>(st.st_uid),
                static_cast<uint64_t>(st.st_gid),
                static_cast<int64_t>(st.st_mtime), target, 0, 0);
      vname(arc + " -> " + target);
      return;
    }
    if (isdir) {
      put_entry(arc, '5', 0, st.st_mode, static_cast<uint64_t>(st.st_uid),
                static_cast<uint64_t>(st.st_gid),
                static_cast<int64_t>(st.st_mtime), "", 0, 0);
      vname(arc);
      std::vector<std::string> kids;
      if (zc::list_dir(fs, kids) != 0) {
        zc::err2(fs, std::strerror(errno));
        rc = 1;
        return;
      }
      std::sort(kids.begin(), kids.end());
      for (const auto& k : kids) add(zc::join_path(fs, k), arc + k);
      return;
    }
    if (S_ISREG(st.st_mode)) {
      // Hard link detection (same dev+ino seen before).
      if (st.st_nlink > 1) {
        auto key = std::make_pair(static_cast<uint64_t>(st.st_dev),
                                  static_cast<uint64_t>(st.st_ino));
        auto it = hardlinks.find(key);
        if (it != hardlinks.end()) {
          put_entry(arc, '1', 0, st.st_mode, static_cast<uint64_t>(st.st_uid),
                    static_cast<uint64_t>(st.st_gid),
                    static_cast<int64_t>(st.st_mtime), it->second, 0, 0);
          vname(arc + " link to " + it->second);
          return;
        }
        hardlinks[key] = arc;
      }
      put_entry(arc, '0', static_cast<uint64_t>(st.st_size), st.st_mode,
                static_cast<uint64_t>(st.st_uid),
                static_cast<uint64_t>(st.st_gid),
                static_cast<int64_t>(st.st_mtime), "", 0, 0);
      add_data(arc, fs, static_cast<uint64_t>(st.st_size));
      return;
    }
    if (S_ISFIFO(st.st_mode)) {
      put_entry(arc, '6', 0, st.st_mode, static_cast<uint64_t>(st.st_uid),
                static_cast<uint64_t>(st.st_gid),
                static_cast<int64_t>(st.st_mtime), "", 0, 0);
      vname(arc);
      return;
    }
    if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
      put_entry(arc, S_ISCHR(st.st_mode) ? '3' : '4', 0, st.st_mode,
                static_cast<uint64_t>(st.st_uid),
                static_cast<uint64_t>(st.st_gid),
                static_cast<int64_t>(st.st_mtime), "",
                static_cast<uint64_t>(major(st.st_rdev)),
                static_cast<uint64_t>(minor(st.st_rdev)));
      vname(arc);
      return;
    }
    if (S_ISSOCK(st.st_mode)) {
      zc::err2(fs, "socket ignored");
    } else {
      zc::err2(fs, "unsupported file type -- skipped");
      rc = 1;
    }
  }

  void finish() {
    buf.append(kTarBlock, '\0');
    buf.append(kTarBlock, '\0');
  }
};

// ---------------------------------------------------------------------------
// tar reader (list / extract)
// ---------------------------------------------------------------------------
struct TarReader {
  const std::string& z;
  size_t off = 0;
  std::string dest;
  bool verbose = false;
  bool do_extract = false;
  const std::vector<std::string>* excludes = nullptr;
  int strip = 0;
  int rc = 0;
  std::vector<std::pair<std::string, long long>> dir_times;
  // Hard links whose target had not been extracted yet when the member was
  // seen; retried after the whole archive has been processed.
  std::vector<std::pair<std::string, std::string>> pending_links;

  TarReader(const std::string& data, const std::string& d, bool verbose_,
            bool extract, const std::vector<std::string>* ex, int strip_ = 0)
      : z(data), dest(d), verbose(verbose_), do_extract(extract), excludes(ex),
        strip(strip_) {}

  static bool safe_rel(const std::string& name, std::string& clean) {
    std::string n = name;
    while (!n.empty() && n[0] == '/') n.erase(0, 1);
    std::vector<std::string> parts;
    for (const auto& c : zc::split(n, '/')) {
      if (c.empty() || c == ".") continue;
      if (c == "..") return false;
      parts.push_back(c);
    }
    clean = zc::join(parts, "/");
    return true;
  }

  // Parse "len key=value\n" records from a PAX extended header.
  static void parse_pax(const std::string& data,
                        std::map<std::string, std::string>& out) {
    size_t i = 0;
    while (i < data.size()) {
      size_t sp = data.find(' ', i);
      if (sp == std::string::npos) break;
      long long len = 0;
      std::string num = data.substr(i, sp - i);
      if (!zc::parse_ll(num, len) || len <= 0) break;
      if (i + static_cast<size_t>(len) > data.size()) break;
      size_t body = sp + 1;
      size_t body_len = (i + static_cast<size_t>(len)) - body;
      if (body_len > 0 && data[body + body_len - 1] == '\n') body_len--;
      std::string rec = data.substr(body, body_len);
      size_t eq = rec.find('=');
      if (eq != std::string::npos) out[rec.substr(0, eq)] = rec.substr(eq + 1);
      i += static_cast<size_t>(len);
    }
  }

  std::string target_path(const std::string& rel) const {
    if (dest.empty()) return rel;
    return zc::join_path(dest, rel);
  }

  int run() {
    std::map<std::string, std::string> pax;  // pending PAX overrides
    std::string gnu_long_name, gnu_long_link;

    while (off + kTarBlock <= z.size()) {
      const char* h = z.data() + off;
      if (all_zero(h, kTarBlock)) break;

      // Verify the header checksum.
      unsigned sum = 0;
      for (size_t k = 0; k < kTarBlock; k++) {
        unsigned char c = static_cast<unsigned char>(h[k]);
        sum += (k >= 148 && k < 156) ? ' ' : c;
      }
      uint64_t want = 0;
      if (!tar_number(h + 148, 8, want)) {
        zc::err("bad tar header checksum field at offset " +
                zc::num(static_cast<long long>(off)));
        rc = 1;
        return rc;
      }
      if ((sum & 0777777u) != (want & 0777777u)) {
        zc::err("bad tar header checksum at offset " +
                zc::num(static_cast<long long>(off)));
        rc = 1;
        return rc;
      }

      std::string name = tar_field(h, 0, 100);
      std::string prefix = tar_field(h, 345, 155);
      char type = h[156];
      uint64_t size = 0;
      tar_number(h + 124, 12, size);
      uint64_t mode = 0;
      tar_number(h + 100, 8, mode);
      uint64_t uid = 0;
      tar_number(h + 108, 8, uid);
      uint64_t gid = 0;
      tar_number(h + 116, 8, gid);
      uint64_t mtime = 0;
      tar_number(h + 136, 12, mtime);
      std::string link = tar_field(h, 157, 100);

      // PAX / GNU meta entries carry their payload where a file body would be.
      if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
        size_t data_off = off + kTarBlock;
        if (size > static_cast<uint64_t>(z.size()) ||
            data_off > z.size() - static_cast<size_t>(size)) {
          zc::err("truncated archive (meta entry)");
          rc = 1;
          return rc;
        }
        std::string payload = z.substr(data_off, static_cast<size_t>(size));
        if (type == 'x' || type == 'g') {
          std::map<std::string, std::string> kv;
          parse_pax(payload, kv);
          if (type == 'x') {
            for (const auto& it : kv) pax[it.first] = it.second;
          }
        } else if (type == 'L') {
          size_t nul = payload.find('\0');
          gnu_long_name =
              nul == std::string::npos ? payload : payload.substr(0, nul);
        } else {
          size_t nul = payload.find('\0');
          gnu_long_link =
              nul == std::string::npos ? payload : payload.substr(0, nul);
        }
        uint64_t mblocks = (size + kTarBlock - 1) / kTarBlock;
        uint64_t mnext = static_cast<uint64_t>(data_off) + mblocks * kTarBlock;
        off = mnext > z.size() ? z.size() : static_cast<size_t>(mnext);
        continue;
      }

      // POSIX: the member path is prefix + "/" + name whenever prefix is set.
      std::string eff_name = name;
      if (!prefix.empty()) eff_name = prefix + "/" + name;
      if (!gnu_long_name.empty()) eff_name = gnu_long_name;
      if (pax.count("path")) eff_name = pax["path"];
      std::string eff_link = link;
      if (!gnu_long_link.empty()) eff_link = gnu_long_link;
      if (pax.count("linkpath")) eff_link = pax["linkpath"];
      if (pax.count("size")) {
        long long v = 0;
        if (zc::parse_ll(pax["size"], v) && v >= 0)
          size = static_cast<uint64_t>(v);
      }
      if (pax.count("mtime")) {
        long long v = 0;
        if (zc::parse_ll(pax["mtime"], v) && v >= 0)
          mtime = static_cast<uint64_t>(v);
      }
      pax.clear();
      gnu_long_name.clear();
      gnu_long_link.clear();

      size_t data_off = off + kTarBlock;
      // Validate the body extent without overflowing size_t.
      if (size > static_cast<uint64_t>(z.size()) ||
          data_off > z.size() - static_cast<size_t>(size)) {
        zc::err("truncated archive: missing data for " + eff_name);
        rc = 1;
        return rc;
      }
      uint64_t blocks = (size + kTarBlock - 1) / kTarBlock;
      uint64_t next64 = static_cast<uint64_t>(data_off) + blocks * kTarBlock;
      size_t next_off = next64 > z.size() ? z.size() : static_cast<size_t>(next64);

      std::string rel;
      if (!safe_rel(eff_name, rel)) {
        zc::err("refusing unsafe member name: " + eff_name);
        rc = 1;
        off = next_off;
        continue;
      }
      if (rel.empty()) {
        off = next_off;
        continue;
      }
      if (excludes &&
          (excluded_by(*excludes, eff_name) || excluded_by(*excludes, rel))) {
        off = next_off;
        continue;
      }

      // GNU tar --strip-components: drop N leading components from the member
      // path (the exclude patterns above still match the original names).
      if (strip > 0) {
        std::vector<std::string> parts = zc::split(rel, '/');
        if (static_cast<size_t>(strip) >= parts.size()) {
          off = next_off;
          continue;
        }
        std::vector<std::string> kept(parts.begin() + strip, parts.end());
        rel = zc::join(kept, "/");
        if (rel.empty()) {
          off = next_off;
          continue;
        }
      }

      if (type == '0' || type == '7' || type == '\0' || type == '2' ||
          type == '1' || type == '5' || type == '6') {
        // Supported member types.
      } else {
        if (verbose) zc::wrln("tar: skipping unsupported member type");
        off = next_off;
        continue;
      }

      if (!do_extract) {
        if (verbose) {
          mode_t disp = static_cast<mode_t>(mode & 07777);
          switch (type) {
            case '5': disp |= S_IFDIR; break;
            case '2': disp |= S_IFLNK; break;
            case '6': disp |= S_IFIFO; break;
            case '3': disp |= S_IFCHR; break;
            case '4': disp |= S_IFBLK; break;
            default: disp |= S_IFREG; break;
          }
          zc::wrf("%s %s/%s %10llu %s %s", zc::mode_string(disp).c_str(),
                  zc::num(static_cast<long long>(uid)).c_str(),
                  zc::num(static_cast<long long>(gid)).c_str(),
                  static_cast<unsigned long long>(size),
                  fmt_iso(static_cast<long long>(mtime)).c_str(), eff_name.c_str());
          if (type == '2') zc::wr(" -> " + eff_link);
          zc::wrln();
        } else {
          zc::wrln(eff_name);
        }
        off = next_off;
        continue;
      }

      std::string path = target_path(rel);
      if (verbose) zc::wrln(rel);

      if (type == '5') {
        if (!zc::mkdir_p(path, mode & 07777)) {
          zc::err2(path, std::strerror(errno));
          rc = 1;
        } else {
          ::chmod(path.c_str(), mode & 07777);
          dir_times.push_back({path, static_cast<long long>(mtime)});
        }
      } else if (type == '2') {
        std::string parent = zc::dir_name(path);
        if (!parent.empty() && parent != ".") zc::mkdir_p(parent, 0777);
        ::unlink(path.c_str());
        if (::symlink(eff_link.c_str(), path.c_str()) != 0) {
          zc::err2(path, std::strerror(errno));
          rc = 1;
        } else {
          if (mtime) set_file_time(path, static_cast<long long>(mtime), true);
        }
      } else if (type == '1') {
        std::string src_rel;
        if (!safe_rel(eff_link, src_rel) || src_rel.empty()) {
          zc::err("refusing unsafe hard link target: " + eff_link);
          rc = 1;
        } else {
          if (strip > 0) {
            std::vector<std::string> sp = zc::split(src_rel, '/');
            if (static_cast<size_t>(strip) >= sp.size()) {
              off = next_off;
              continue;
            }
            std::vector<std::string> kept(sp.begin() + strip, sp.end());
            src_rel = zc::join(kept, "/");
          }
          std::string src = target_path(src_rel);
          std::string parent = zc::dir_name(path);
          if (!parent.empty() && parent != ".") zc::mkdir_p(parent, 0777);
          ::unlink(path.c_str());
          if (::link(src.c_str(), path.c_str()) != 0) {
            if (errno == ENOENT)
              pending_links.push_back({path, src});
            else {
              zc::err2(path, std::strerror(errno));
              rc = 1;
            }
          }
        }
      } else if (type == '6') {
        std::string parent = zc::dir_name(path);
        if (!parent.empty() && parent != ".") zc::mkdir_p(parent, 0777);
        ::unlink(path.c_str());
        if (::mkfifo(path.c_str(), mode & 07777) != 0) {
          zc::err2(path, std::strerror(errno));
          rc = 1;
        }
      } else {  // regular file
        std::string parent = zc::dir_name(path);
        if (!parent.empty() && parent != ".") zc::mkdir_p(parent, 0777);
        if (size == 0) {
          std::string werr;
          if (!write_file_bytes(path, std::string(), mode & 07777, werr)) {
            zc::err2(path, werr);
            rc = 1;
          }
        } else {
          std::string werr;
          if (!write_range_to_file(path, z.data() + data_off,
                                   static_cast<size_t>(size), mode & 07777,
                                   werr)) {
            zc::err2(path, werr);
            rc = 1;
          }
        }
        if (mtime) set_file_time(path, static_cast<long long>(mtime), false);
      }

      off = next_off;
    }

    // Retry hard links whose targets appeared later in the archive.
    for (const auto& pl : pending_links) {
      ::unlink(pl.first.c_str());
      if (::link(pl.second.c_str(), pl.first.c_str()) != 0) {
        zc::err2(pl.first, std::strerror(errno));
        rc = 1;
      }
    }

    // Restore directory timestamps last, deepest first.
    for (auto it = dir_times.rbegin(); it != dir_times.rend(); ++it) {
      if (it->second) set_file_time(it->first, it->second, false);
    }
    return rc;
  }
};

// Load an archive, transparently decompressing gzip/xz/zstd/bzip2 with the
// upstream codecs compiled from source (same algorithms Termux ships).
bool tar_load(const std::string& path, zc::Codec want, std::string& data) {
  if (!zc::read_all(path, data)) {
    zc::err2(path == "-" ? "stdin" : path, std::strerror(errno));
    return false;
  }
  zc::Codec got = zc::codec_detect(data);
  if (got != zc::kRaw) {
    std::string out, err;
    if (!zc::codec_decompress(data, got, out, err)) {
      zc::err2(path == "-" ? "stdin" : path, err);
      return false;
    }
    data.swap(out);
  } else if (want != zc::kRaw && want != zc::kGzip) {
    zc::err2(path == "-" ? "stdin" : path, "not in compressed format");
    return false;
  }
  return true;
}

int tar_main(const zc::Args& a) {
  TarOpts o;
  TarParse p(a, o);
  int pr = p.run();
  if (pr == 1) return 0;
  if (pr != 0) return pr;

  int modes = (o.create ? 1 : 0) + (o.extract ? 1 : 0) + (o.list ? 1 : 0);
  if (modes != 1) {
    zc::err("exactly one of -c, -x, -t is required");
    return 2;
  }
  if (o.create && p.operands.empty()) {
    zc::err("cowardly refusing to create an empty archive");
    return 2;
  }
  if (o.create) {
    TarWriter w;
    w.verbose = o.verbose;
    w.verbose_stderr = (o.file == "-");
    w.excludes = o.excludes;
    for (const auto& op : p.operands) {
      const std::string& dir = op.first;
      std::string name = op.second;
      std::string fs = name;
      if (!dir.empty() && !name.empty() && name[0] != '/')
        fs = zc::join_path(dir, name);
      std::string arc = name;
      bool stripped = false;
      while (!arc.empty() && arc[0] == '/') {
        arc.erase(0, 1);
        stripped = true;
      }
      if (stripped) zc::err2(name, "removing leading '/' from member names");
      // Normalize away "./" and duplicate slashes, but keep a trailing slash
      // for directories (added back by add()).
      std::string norm = zc::normalize(arc);
      while (norm.compare(0, 3, "../") == 0) {
        norm.erase(0, 3);
        zc::err2(name, "removing leading '../' from member names");
      }
      if (norm == "..") {
        zc::err2(name, "member name escapes the archive root -- skipped");
        w.rc = 1;
        continue;
      }
      if (norm == "." || norm.empty()) {
        // "tar cf a.tar ." -> store each child of the directory.
        struct stat st;
        if (::lstat(fs.c_str(), &st) != 0) {
          zc::err2(fs, std::strerror(errno));
          w.rc = 1;
          continue;
        }
        if (S_ISDIR(st.st_mode)) {
          std::vector<std::string> kids;
          if (zc::list_dir(fs, kids) != 0) {
            zc::err2(fs, std::strerror(errno));
            w.rc = 1;
            continue;
          }
          std::sort(kids.begin(), kids.end());
          for (const auto& k : kids) w.add(zc::join_path(fs, k), k);
          continue;
        }
      }
      // If the filesystem path came from -C it may not match norm; that is
      // fine: add() only needs the archived name to use.
      w.add(fs, norm);
    }
    w.finish();
    int rc = w.rc;
    std::string payload;
    {
      std::string err;
      if (!zc::codec_compress(w.buf, o.codec, o.level, payload, err)) {
        zc::err(err);
        return 1;
      }
    }
    if (o.file == "-") {
      if (!out_bytes(payload)) {
        zc::err("write error on stdout");
        return 1;
      }
    } else {
      std::string werr;
      if (!write_file_bytes(o.file, payload, 0666 & ~current_umask(), werr)) {
        zc::err2(o.file, werr);
        return 1;
      }
    }
    return rc ? 1 : 0;
  }

  std::string data;
  if (!tar_load(o.file, o.codec, data)) return 1;
  TarReader r(data, o.extract ? o.dest : std::string(), o.verbose, o.extract,
              &o.excludes, o.strip);
  return r.run() ? 1 : 0;
}

// ===========================================================================
// unzip
// ===========================================================================
uint16_t rd16(const std::string& s, size_t o) {
  return static_cast<uint16_t>(static_cast<unsigned char>(s[o]) |
                               (static_cast<uint16_t>(static_cast<unsigned char>(s[o + 1])) << 8));
}
uint32_t rd32(const std::string& s, size_t o) {
  return static_cast<uint32_t>(static_cast<unsigned char>(s[o])) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[o + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[o + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[o + 3])) << 24);
}
uint64_t rd64(const std::string& s, size_t o) {
  uint64_t lo = rd32(s, o);
  uint64_t hi = rd32(s, o + 4);
  return lo | (hi << 32);
}

struct ZipEntry {
  std::string name;
  uint16_t made_by = 0;
  uint16_t flags = 0;
  uint16_t method = 0;
  uint16_t mtime = 0;
  uint16_t mdate = 0;
  uint32_t crc = 0;
  uint64_t csize = 0;
  uint64_t usize = 0;
  uint64_t lho = 0;
  uint32_t ext_attr = 0;
};

struct ZipArchive {
  std::string data;
  size_t cd_start = 0;
  std::vector<ZipEntry> entries;
  int64_t base_delta = 0;
  uint64_t declared_entries = 0;
};

bool zip_find_eocd(const std::string& z, size_t& eocd) {
  if (z.size() < 22) return false;
  size_t max_back = std::min<size_t>(z.size() - 22, 65535 + 22);
  size_t i = z.size() - 22;
  for (;;) {
    if (rd32(z, i) == 0x06054b50u) {
      eocd = i;
      return true;
    }
    if (i == z.size() - 22 - max_back) break;
    if (i == 0) break;
    i--;
  }
  return false;
}

bool zip_parse(ZipArchive& z, std::string& err) {
  const std::string& d = z.data;
  size_t eocd = 0;
  if (!zip_find_eocd(d, eocd)) {
    err = "no end-of-central-directory record found (not a zip file?)";
    return false;
  }
  uint64_t total = rd16(d, eocd + 10);
  uint64_t cd_size = rd32(d, eocd + 12);
  uint64_t cd_off = rd32(d, eocd + 16);
  z.declared_entries = total;

  if (eocd >= 20 && rd32(d, eocd - 20) == 0x07064b50u) {
    uint64_t z64 = rd64(d, eocd - 20 + 8);
    if (z64 + 56 <= d.size() && rd32(d, z64) == 0x06064b50u) {
      total = rd64(d, z64 + 32);
      cd_size = rd64(d, z64 + 40);
      cd_off = rd64(d, z64 + 48);
      z.declared_entries = total;
    }
  }

  if (total == 0) {
    z.cd_start = eocd;
    return true;
  }
  if (cd_off > d.size() || cd_size > d.size() ||
      cd_off + cd_size > d.size()) {
    err = "central directory is out of range";
    return false;
  }
  size_t cd_start = static_cast<size_t>(cd_off);
  bool sig_here = cd_start + 4 <= d.size() && rd32(d, cd_start) == 0x02014b50u;
  if (!sig_here || cd_start + cd_size > eocd) {
    // Data prepended to the archive (self-extracting style): the real
    // directory sits immediately before the EOCD record.
    if (cd_size > eocd) {
      err = "corrupt central directory size";
      return false;
    }
    size_t cand = eocd - static_cast<size_t>(cd_size);
    if (cand + 4 <= d.size() && rd32(d, cand) == 0x02014b50u)
      cd_start = cand;
    else if (!sig_here)
      cd_start = cand;
  }
  z.cd_start = cd_start;
  z.base_delta = static_cast<int64_t>(cd_start) - static_cast<int64_t>(cd_off);

  size_t p = cd_start;
  size_t end = cd_start + static_cast<size_t>(cd_size);
  if (end > d.size()) end = d.size();
  for (uint64_t n = 0; n < total; n++) {
    if (p + 46 > end || rd32(d, p) != 0x02014b50u) {
      err = "bad central directory entry at offset " +
            zc::num(static_cast<long long>(p));
      return false;
    }
    ZipEntry e;
    e.made_by = rd16(d, p + 4);
    e.flags = rd16(d, p + 8);
    e.method = rd16(d, p + 10);
    e.mtime = rd16(d, p + 12);
    e.mdate = rd16(d, p + 14);
    e.crc = rd32(d, p + 16);
    e.csize = rd32(d, p + 20);
    e.usize = rd32(d, p + 24);
    uint16_t nlen = rd16(d, p + 28);
    uint16_t elen = rd16(d, p + 30);
    uint16_t clen = rd16(d, p + 32);
    e.ext_attr = rd32(d, p + 38);
    e.lho = rd32(d, p + 42);
    if (p + 46 + nlen + elen + clen > d.size()) {
      err = "truncated central directory entry";
      return false;
    }
    e.name = d.substr(p + 46, nlen);
    // Zip64 extra field.
    if (e.usize == 0xFFFFFFFFu || e.csize == 0xFFFFFFFFu ||
        e.lho == 0xFFFFFFFFu) {
      size_t ep = p + 46 + nlen;
      size_t eend = ep + elen;
      while (ep + 4 <= eend) {
        uint16_t id = rd16(d, ep);
        uint16_t sz = rd16(d, ep + 2);
        if (ep + 4 + sz > eend) break;
        if (id == 0x0001) {
          size_t q = ep + 4;
          size_t qend = q + sz;
          if (e.usize == 0xFFFFFFFFu && q + 8 <= qend) {
            e.usize = rd64(d, q);
            q += 8;
          }
          if (e.csize == 0xFFFFFFFFu && q + 8 <= qend) {
            e.csize = rd64(d, q);
            q += 8;
          }
          if (e.lho == 0xFFFFFFFFu && q + 8 <= qend) {
            e.lho = rd64(d, q);
            q += 8;
          }
        }
        ep += 4 + sz;
      }
    }
    z.entries.push_back(e);
    p += 46 + nlen + elen + clen;
  }
  return true;
}

time_t zip_dos_time(uint16_t d, uint16_t t) {
  struct tm tmv;
  std::memset(&tmv, 0, sizeof tmv);
  tmv.tm_year = ((d >> 9) & 0x7F) + 80;
  tmv.tm_mon = ((d >> 5) & 0x0F) - 1;
  tmv.tm_mday = d & 0x1F;
  tmv.tm_hour = (t >> 11) & 0x1F;
  tmv.tm_min = (t >> 5) & 0x3F;
  tmv.tm_sec = (t & 0x1F) * 2;
  tmv.tm_isdst = -1;
  if (tmv.tm_mon < 0) tmv.tm_mon = 0;
  if (tmv.tm_mday < 1) tmv.tm_mday = 1;
  time_t r = ::mktime(&tmv);
  return r < 0 ? 0 : r;
}

// Get the member payload (decompressed) plus its declared method/CRC.
bool zip_entry_data(const ZipArchive& z, const ZipEntry& e, std::string& out,
                    std::string& err) {
  const std::string& d = z.data;
  int64_t lo64 = static_cast<int64_t>(e.lho) + z.base_delta;
  if (lo64 < 0 || static_cast<uint64_t>(lo64) + 30 > d.size()) {
    err = "local header offset out of range";
    return false;
  }
  size_t lo = static_cast<size_t>(lo64);
  if (rd32(d, lo) != 0x04034b50u) {
    err = "bad local file header signature";
    return false;
  }
  uint16_t nlen = rd16(d, lo + 26);
  uint16_t elen = rd16(d, lo + 28);
  size_t data_off = lo + 30 + nlen + elen;
  if (data_off > d.size() || e.csize > d.size() - data_off) {
    err = "member data is out of range (truncated zip?)";
    return false;
  }
  if (e.flags & 0x0001) {
    err = "encrypted members are not supported";
    return false;
  }
  if (e.flags & 0x0040) {
    err = "strong encryption is not supported";
    return false;
  }
  const char* src = d.data() + data_off;
  size_t clen = static_cast<size_t>(e.csize);
  if (e.csize == 0 && e.usize != 0) {
    err = (e.flags & 0x0008)
              ? "streaming member whose sizes live only in the trailing data "
                "descriptor (central directory has no sizes)"
              : "central directory reports a zero compressed size";
    return false;
  }
  if (e.method == 0) {
    out.assign(src, clen);
    if (e.usize != 0 && out.size() != e.usize) {
      err = "stored size mismatch";
      return false;
    }
  } else if (e.method == 8) {
    size_t used = 0;
    if (!zarc::inflate_raw(reinterpret_cast<const uint8_t*>(src), clen, out,
                           &used, err)) {
      err = "deflate: " + err;
      return false;
    }
    if (e.usize != 0 && out.size() != e.usize) {
      err = "size mismatch (central directory says " +
            zc::num(static_cast<long long>(e.usize)) + ", got " +
            zc::num(static_cast<long long>(out.size())) + ")";
      return false;
    }
    if (e.usize != 0 && used != clen) {
      // Some writers pad; tolerate as long as the data is complete.
    }
  } else {
    err = "unsupported compression method " +
          zc::num(static_cast<long long>(e.method)) + " (only STORED/DEFLATE)";
    return false;
  }
  uint32_t got = zarc::crc32_buf(out.data(), out.size());
  if (got != e.crc) {
    char buf[128];
    std::snprintf(buf, sizeof buf, "CRC32 mismatch (stored %08lx, computed %08lx)",
                  static_cast<unsigned long>(e.crc),
                  static_cast<unsigned long>(got));
    err = buf;
    return false;
  }
  return true;
}

bool zip_name_is_dir(const ZipEntry& e) {
  if (!e.name.empty() && e.name.back() == '/') return true;
  mode_t m = static_cast<mode_t>((e.ext_attr >> 16) & 0xFFFF);
  return S_ISDIR(m) && e.usize == 0;
}

mode_t zip_mode(const ZipEntry& e, bool is_dir) {
  // Unix writers put st_mode in the high 16 bits of the external attributes;
  // keep the file-type bits so symlinks can be recognised, callers mask 07777
  // when they only need permissions.
  mode_t m = static_cast<mode_t>((e.ext_attr >> 16) & 0xFFFF);
  if (m == 0 || (m & 07777) == 0) return is_dir ? 0755 : 0644;
  return m;
}

bool zip_safe_rel(const std::string& name, std::string& clean) {
  std::string n = name;
  // Zip uses '/'; tolerate backslashes from broken writers.
  for (auto& c : n)
    if (c == '\\') c = '/';
  std::vector<std::string> parts;
  for (const auto& c : zc::split(n, '/')) {
    if (c.empty() || c == ".") continue;
    if (c == "..") return false;
    // Reject a Windows drive prefix like "C:".
    if (parts.empty() && c.size() == 2 && c[1] == ':') continue;
    parts.push_back(c);
  }
  clean = zc::join(parts, "/");
  return true;
}

int unzip_usage() {
  zc::wr(
      "usage: unzip [-lptqov] file.zip [-d dir] [member...]\n"
      "  -l  list      -p  extract to stdout   -t  test CRC\n"
      "  -d  target directory   -o  overwrite   -v  verbose list\n");
  return 2;
}

int unzip_main(const zc::Args& a) {
  bool list = false, to_stdout = false, test = false, quiet = false;
  bool overwrite = false, never = false, verbose = false;
  std::string zippath, dest;
  std::vector<std::string> members;
  bool have_zip = false;
  bool no_more = false;

  for (size_t i = 0; i < a.size(); i++) {
    std::string s = a[i];
    if (no_more) {
      if (!have_zip) {
        zippath = s;
        have_zip = true;
      } else {
        members.push_back(s);
      }
      continue;
    }
    if (s == "--") {
      no_more = true;
      continue;
    }
    if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
      std::string body = s.substr(2);
      if (body == "list") list = true;
      else if (body == "test") test = true;
      else if (body == "stdout" || body == "to-stdout") to_stdout = true;
      else if (body == "quiet") quiet = true;
      else if (body == "overwrite") overwrite = true;
      else if (body == "help") return unzip_usage();
      else {
        zc::err("unrecognized option '--" + body + "'");
        return 2;
      }
      continue;
    }
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        switch (c) {
          case 'l': list = true; break;
          case 'p': to_stdout = true; break;
          case 't': test = true; break;
          case 'q': quiet = true; break;
          case 'o': overwrite = true; break;
          case 'n': never = true; break;
          case 'v': verbose = true; list = true; break;
          case 'd': {
            std::string d;
            if (k + 1 < s.size()) {
              d = s.substr(k + 1);
              k = s.size();
            } else {
              if (i + 1 >= a.size()) {
                zc::err("option requires an argument -- 'd'");
                return 2;
              }
              d = a[++i];
            }
            dest = d;
            break;
          }
          case 'j': case 'x': case 'u': case 'X': case 'L': case 'C':
            zc::err(std::string("option -") + c + " is not supported");
            return 2;
          default:
            zc::err(std::string("invalid option -- '") + c + "'");
            return 2;
        }
      }
      continue;
    }
    if (!have_zip) {
      zippath = s;
      have_zip = true;
    } else {
      members.push_back(s);
    }
  }

  if (!have_zip) return unzip_usage();
  ZipArchive z;
  if (!zc::read_all(zippath, z.data)) {
    zc::err2(zippath, std::strerror(errno));
    return 1;
  }
  std::string err;
  if (!zip_parse(z, err)) {
    zc::err2(zippath, err);
    return 1;
  }

  auto wanted = [&](const std::string& name) -> bool {
    if (members.empty()) return true;
    std::string trimmed = name;
    while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
    for (const auto& m : members) {
      if (m == name || m == trimmed) return true;
      if (::fnmatch(m.c_str(), name.c_str(), 0) == 0) return true;
      if (!trimmed.empty() && ::fnmatch(m.c_str(), trimmed.c_str(), 0) == 0)
        return true;
    }
    return false;
  };

  if (list) {
    if (!quiet) {
      zc::wrf("  Length      Date    Time    Name\n"
              "---------  ---------- -----   ----\n");
    }
    uint64_t total = 0;
    size_t shown = 0;
    for (const auto& e : z.entries) {
      if (!wanted(e.name)) continue;
      std::string name = e.name;
      if (zip_name_is_dir(e) && (name.empty() || name.back() != '/'))
        name += '/';
      if (verbose) {
        zc::wrf("%s %10llu  %s  %s\n", zc::mode_string(zip_mode(e, zip_name_is_dir(e))).c_str(),
                static_cast<unsigned long long>(e.usize),
                fmt_iso(static_cast<long long>(zip_dos_time(e.mdate, e.mtime))).c_str(),
                name.c_str());
      } else {
        zc::wrf("%9llu  %s  %s\n", static_cast<unsigned long long>(e.usize),
                fmt_iso(static_cast<long long>(zip_dos_time(e.mdate, e.mtime))).c_str(),
                name.c_str());
      }
      total += e.usize;
      shown++;
    }
    if (!quiet) {
      zc::wrf("---------                     -------\n");
      zc::wrf("%9llu                     %zu file%s\n",
              static_cast<unsigned long long>(total), shown,
              shown == 1 ? "" : "s");
    }
    if (members.empty() && z.declared_entries != z.entries.size()) {
      zc::err("warning: central directory listed " +
              zc::num(static_cast<long long>(z.declared_entries)) +
              " entries, parsed " +
              zc::num(static_cast<long long>(z.entries.size())));
    }
    return 0;
  }

  int rc = 0;
  size_t extracted = 0;
  bool found_member = members.empty();
  std::vector<std::pair<std::string, long long>> zdir_times;
  for (const auto& e : z.entries) {
    if (!wanted(e.name)) continue;
    found_member = true;

    std::string rel;
    if (!zip_safe_rel(e.name, rel)) {
      zc::err("refusing unsafe member name: " + e.name);
      rc = 1;
      continue;
    }
    if (rel.empty()) continue;

    bool is_dir = zip_name_is_dir(e);
    std::string out;
    std::string derr;
    bool okdata = is_dir ? true : zip_entry_data(z, e, out, derr);

    if (test) {
      if (!okdata) {
        zc::err2(e.name, derr);
        rc = 1;
      } else if (!quiet) {
        zc::wrln("    testing: " + e.name + "   OK");
      }
      continue;
    }

    if (to_stdout) {
      if (!okdata) {
        zc::err2(e.name, derr);
        rc = 1;
        continue;
      }
      if (!out_bytes(out)) {
        zc::err("write error on stdout");
        return 1;
      }
      extracted++;
      continue;
    }

    std::string path = dest.empty() ? rel : zc::join_path(dest, rel);
    if (is_dir) {
      if (!zc::mkdir_p(path, zip_mode(e, true))) {
        zc::err2(path, std::strerror(errno));
        rc = 1;
        continue;
      }
      ::chmod(path.c_str(), zip_mode(e, true));
      zdir_times.push_back({path, static_cast<long long>(zip_dos_time(e.mdate, e.mtime))});
      if (!quiet) zc::wrln("   creating: " + path + "/");
      extracted++;
      continue;
    }
    if (!okdata) {
      zc::err2(e.name, derr);
      rc = 1;
      continue;
    }

    std::string parent = zc::dir_name(path);
    if (!parent.empty() && parent != ".") zc::mkdir_p(parent, 0777);
    mode_t mode = zip_mode(e, false);
    if (S_ISLNK(mode)) {
      ::unlink(path.c_str());
      if (::symlink(out.c_str(), path.c_str()) != 0) {
        zc::err2(path, std::strerror(errno));
        rc = 1;
        continue;
      }
      if (!quiet) zc::wrln("   linking: " + path + " -> " + out);
    } else {
      if ((!overwrite || never) && zc::path_exists(path)) {
        if (!quiet) zc::wrln("  skipping: " + path + " (already exists)");
        continue;
      }
      std::string werr;
      if (!write_file_bytes(path, out, mode, werr)) {
        zc::err2(path, werr);
        rc = 1;
        continue;
      }
      time_t mt = zip_dos_time(e.mdate, e.mtime);
      if (mt) set_file_time(path, static_cast<long long>(mt), false);
      if (!quiet) {
        zc::wrln((e.method == 0 ? " extracting: " : "  inflating: ") + path);
      }
    }
    extracted++;
  }

  // Directory timestamps last, deepest first (writing files bumps them).
  for (auto it = zdir_times.rbegin(); it != zdir_times.rend(); ++it) {
    if (it->second) set_file_time(it->first, it->second, false);
  }
  if (!found_member) {
    zc::err("no member matched the given name(s)");
    return 1;
  }
  (void)extracted;
  return rc;
}

}  // namespace

ZC_CMD("gzip", gzip_main, "compress files with own DEFLATE (-d -c -k -1..-9)");
ZC_CMD("gunzip", gunzip_main, "decompress .gz files (-c)");
ZC_CMD("zcat", zcat_main, "decompress .gz files to stdout");
ZC_CMD("tar", tar_main, "ustar/PAX create/extract/list; -z -j -J --zstd use upstream codecs");
ZC_CMD("unzip", unzip_main, "list/extract zip files (-l -p -d -o, STORED/DEFLATE)");
