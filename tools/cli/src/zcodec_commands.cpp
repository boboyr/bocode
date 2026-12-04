// zcodec_commands.cpp - 用「从源码编译的上游压缩库」提供 xz / zstd / bzip2
// 命令行。压缩与解压算法与 Termux 原版同源（xz-utils / zstd / bzip2 上游
// 源码，NDK clang -O2），速度不低于原版；命令外壳自己实现，无 Termux
// 路径硬编码，且与 zcli 其它命令共用同一个二进制。
#include "common.h"
#include "zcodec.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace zc {
namespace {

struct Opts {
  bool dec = false, to_stdout = false, keep = false, force = false;
  bool test = false;
  int level = 6;
  std::vector<std::string> files;
};

int parse(const Args& a, Opts& o, const char* prog) {
  for (const auto& s : a) {
    if (s == "--help" || s == "-h") {
      zc::wr(std::string("usage: ") + prog +
             " [-dcfktv] [-1..-9] [file...]\n"
             "  -d decompress   -c stdout   -k keep   -f force\n"
             "  -t test         -1..-9 compression level\n");
      return 1;
    }
    if (s == "--version") {
      zc::wrln(std::string(prog) + " (Boterm upstream codec) 1.0");
      return 1;
    }
    if (s == "-d" || s == "--decompress" || s == "--uncompress") { o.dec = true; continue; }
    if (s == "-c" || s == "--stdout" || s == "--to-stdout") { o.to_stdout = true; continue; }
    if (s == "-k" || s == "--keep") { o.keep = true; continue; }
    if (s == "-f" || s == "--force") { o.force = true; continue; }
    if (s == "-t" || s == "--test") { o.test = true; o.dec = true; continue; }
    if (s == "-q" || s == "-v" || s == "--quiet" || s == "--verbose") continue;
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      bool ok = true;
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c >= '1' && c <= '9') o.level = c - '0';
        else if (c == 'd') o.dec = true;
        else if (c == 'c') o.to_stdout = true;
        else if (c == 'k') o.keep = true;
        else if (c == 'f') o.force = true;
        else if (c == 't') { o.test = true; o.dec = true; }
        else if (c == 'q' || c == 'v') ;
        else { ok = false; break; }
      }
      if (ok) continue;
    }
    o.files.push_back(s);
  }
  if (o.files.empty()) o.files.push_back("-");
  return 0;
}

bool strip_suffix(const std::string& p, const char* ext, std::string& out) {
  std::vector<std::string> sufs = {ext};
  if (std::string(ext) == ".xz") sufs = {".xz", ".lzma", ".txz"};
  if (std::string(ext) == ".zst") sufs = {".zst", ".tzst"};
  if (std::string(ext) == ".bz2") sufs = {".bz2", ".tbz2", ".tbz"};
  std::string lo = zc::lower(p);
  for (const auto& s : sufs) {
    if (lo.size() > s.size() && lo.compare(lo.size() - s.size(), s.size(), s) == 0) {
      out = p.substr(0, p.size() - s.size());
      if (s == ".txz" || s == ".tzst" || s == ".tbz2" || s == ".tbz") out += ".tar";
      return true;
    }
  }
  return false;
}

int one(const std::string& path, const Opts& o, Codec c, const char* ext) {
  const bool to_stdout = o.to_stdout || path == "-";
  std::string target;
  if (!to_stdout) {
    if (o.dec) {
      if (!strip_suffix(path, ext, target)) {
        zc::err2(path, "unknown suffix");
        return 1;
      }
    } else {
      target = path + ext;
    }
    if (!o.force && zc::path_exists(target)) {
      zc::err2(target, "already exists; not overwritten");
      return 1;
    }
  }

  int in_fd = path == "-" ? STDIN_FILENO : ::open(path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    zc::err2(path, std::strerror(errno));
    return 1;
  }
  int out_fd;
  if (o.test) {
    out_fd = ::open("/dev/null", O_WRONLY);
  } else if (to_stdout) {
    zc::flush_out();           // 先把 zc::wr 的缓冲排空，再直接写 fd 1
    out_fd = STDOUT_FILENO;
  } else {
    out_fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  }
  if (out_fd < 0) {
    if (in_fd != STDIN_FILENO) ::close(in_fd);
    zc::err2(o.test ? "/dev/null" : target, std::strerror(errno));
    return 1;
  }

  std::string err;
  bool ok = zc::codec_stream(in_fd, out_fd, c, o.level, o.dec, err);
  if (!ok) zc::err2(path == "-" ? "stdin" : path, err);

  if (in_fd != STDIN_FILENO) ::close(in_fd);
  if (out_fd != STDOUT_FILENO) ::close(out_fd);
  if (!ok) return 1;
  if (o.test) return 0;
  if (!to_stdout && !o.keep) ::unlink(path.c_str());
  return 0;
}

int codec_main(const Args& a, Codec c, bool dec0, bool stdout0,
               const char* ext, const char* prog) {
  Opts o;
  o.dec = dec0;
  o.to_stdout = stdout0;
  if (parse(a, o, prog)) return 0;
  int rc = 0;
  for (const auto& f : o.files) rc |= one(f, o, c, ext);
  return rc ? 1 : 0;
}

}  // namespace

int cmd_xz(const Args& a)    { return codec_main(a, kXz,    false, false, ".xz",  "xz"); }
int cmd_unxz(const Args& a)  { return codec_main(a, kXz,    true,  false, ".xz",  "unxz"); }
int cmd_xzcat(const Args& a) { return codec_main(a, kXz,    true,  true,  ".xz",  "xzcat"); }
int cmd_zstd(const Args& a)  { return codec_main(a, kZstd,  false, false, ".zst", "zstd"); }
int cmd_unzstd(const Args& a){ return codec_main(a, kZstd,  true,  false, ".zst", "unzstd"); }
int cmd_zstdcat(const Args& a){ return codec_main(a, kZstd, true,  true,  ".zst", "zstdcat"); }

// codec.cpp 里的 bzip2/bunzip2/bzcat 只实现了手写解压；这里用上游 libbz2
// 提供压缩+解压的完整实现，注册行在 codec.cpp 中指向下面三个入口。
int cmd_bzip2_up(const Args& a)   { return codec_main(a, kBzip2, false, false, ".bz2", "bzip2"); }
int cmd_bunzip2_up(const Args& a) { return codec_main(a, kBzip2, true,  false, ".bz2", "bunzip2"); }
int cmd_bzcat_up(const Args& a)   { return codec_main(a, kBzip2, true,  true,  ".bz2", "bzcat"); }

ZC_CMD("xz", cmd_xz, "compress/decompress .xz with upstream liblzma (-d -c -k -1..-9)");
ZC_CMD("unxz", cmd_unxz, "decompress .xz files");
ZC_CMD("xzcat", cmd_xzcat, "decompress .xz to stdout");
ZC_CMD("zstd", cmd_zstd, "compress/decompress .zst with upstream libzstd (-d -c -k -1..-9)");
ZC_CMD("unzstd", cmd_unzstd, "decompress .zst files");
ZC_CMD("zstdcat", cmd_zstdcat, "decompress .zst to stdout");
ZC_CMD("zstdmt", cmd_zstd, "alias of zstd (multi-thread build)");
// 覆盖 codec.cpp 里只支持解压的旧实现（find_command 采用后注册优先）。
ZC_CMD("bzip2", cmd_bzip2_up, "compress/decompress .bz2 with upstream libbz2 (-d -c -k -1..-9)");
ZC_CMD("bunzip2", cmd_bunzip2_up, "decompress .bz2 files");
ZC_CMD("bzcat", cmd_bzcat_up, "write bzip2-compressed files to stdout");

}  // namespace zc
