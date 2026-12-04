// script_cmds.cpp - 把原本 33 个 shell 包装脚本改成 C++ 内建命令。
//
// 目的：交付形态里不再有任何脚本文件；每条命令都是同一个静态 ELF 的入口。
// 实现全部复用 zcli 已有的内建命令（grep/diff/cmp/more/unzip/...）与
// zcodec 的上游解码器，不调用任何 Termux 脚本、不依赖私有 .so。
#include "common.h"
#include "zcodec.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace {
using zc::Args;

std::string usr() {
  std::string u = zc::env_get("USR");
  if (!u.empty()) return u;
  const char* h = std::getenv("HOME");
  return h ? std::string(h) + "/usr" : "/usr";
}

bool opt(const std::string& s) { return s.size() > 1 && s[0] == '-' && s != "-"; }

// 包装命令自己回答 --version，不要把它透传给内建 grep/diff/more。
bool version_only(const Args& a) {
  if (a.size() == 1 && (a[0] == "--version" || a[0] == "-V")) {
    zc::wrln(zc::g_prog + " (Boterm zall) 1.0");
    return true;
  }
  return false;
}

bool compressed_magic(const std::string& path, zc::Codec& c) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  char head[8] = {0};
  size_t n = std::fread(head, 1, sizeof(head), f);
  std::fclose(f);
  std::string probe(head, n);
  c = zc::codec_detect(probe);
  return c != zc::kRaw;
}

bool decompress_file(const std::string& path, std::string& out,
                     std::string& err) {
  std::string raw;
  if (!zc::read_all(path, raw)) {
    err = path + ": " + std::strerror(errno);
    return false;
  }
  return zc::codec_decompress(raw, zc::codec_detect(raw), out, err);
}

// 把参数里的压缩文件就地换成解压后的临时文件，供内建命令读取。
bool expand(const Args& in, Args& out, std::vector<std::string>& tmps,
            std::string& err) {
  static int seq = 0;
  for (const auto& s : in) {
    zc::Codec c = zc::kRaw;
    if (!opt(s) && s != "-" && zc::path_isfile(s) && compressed_magic(s, c)) {
      std::string data;
      if (!decompress_file(s, data, err)) return false;
      char nm[128];
      std::snprintf(nm, sizeof(nm), "zall-%d-%d.tmp", (int)getpid(), seq++);
      std::string t = zc::join_path(zc::temp_root(), nm);
      if (!zc::write_all(t, data)) {
        err = std::string("cannot write ") + t;
        return false;
      }
      tmps.push_back(t);
      out.push_back(t);
    } else {
      out.push_back(s);
    }
  }
  return true;
}

void clean(const std::vector<std::string>& tmps) {
  for (const auto& t : tmps) ::unlink(t.c_str());
}

int call_builtin(const char* name, const Args& a) {
  const zc::Command* c = zc::find_command(name);
  if (!c) {
    zc::err(std::string("internal: missing builtin ") + name);
    return 127;
  }
  return c->fn(a);
}

// ---------------------------------------------------------------- grep 家族
int cmd_zgrep(const Args& a) {
  if (version_only(a)) return 0;
  const std::string n = zc::g_prog;
  Args args;
  if (n == "zegrep" || n == "xzegrep" || n == "bzegrep") args.push_back("-E");
  if (n == "zfgrep" || n == "xzfgrep" || n == "bzfgrep") args.push_back("-F");
  Args ex;
  std::vector<std::string> tmps;
  std::string err;
  if (!expand(a, ex, tmps, err)) {
    zc::err(err);
    clean(tmps);
    return 2;
  }
  for (const auto& s : ex) args.push_back(s);
  int rc = call_builtin("grep", args);
  clean(tmps);
  return rc;
}

// ------------------------------------------------------------ diff / cmp 家族
int cmd_zdiff(const Args& a) {
  if (version_only(a)) return 0;
  const std::string n = zc::g_prog;
  const char* target = (n.find("cmp") != std::string::npos) ? "cmp" : "diff";
  Args ex;
  std::vector<std::string> tmps;
  std::string err;
  if (!expand(a, ex, tmps, err)) {
    zc::err(err);
    clean(tmps);
    return 2;
  }
  int rc = call_builtin(target, ex);
  clean(tmps);
  return rc;
}

// ---------------------------------------------------------------- 分页器家族
int cmd_zmore(const Args& a) {
  if (version_only(a)) return 0;
  const std::string n = zc::g_prog;
  Args ex;
  std::vector<std::string> tmps;
  std::string err;
  if (!expand(a, ex, tmps, err)) {
    zc::err(err);
    clean(tmps);
    return 2;
  }
  int rc = call_builtin(n.find("less") != std::string::npos ? "less" : "more", ex);
  clean(tmps);
  return rc;
}

// ------------------------------------------------------------- *-config 探针
// 原本是 8 个 shell 脚本，回答「编译某库要哪些参数」。这里按 Linux 的
// 目录结构回答 $USR/include / $USR/lib，不引用任何 Termux prefix。
struct ConfigInfo { const char* lib; const char* version; };
ConfigInfo config_of(const std::string& n) {
  if (n == "curl-config") return {"curl", "8.21.0"};
  if (n == "pcre2-config") return {"pcre2-8", "10.47"};
  if (n == "gpg-error-config" || n == "gpgrt-config") return {"gpg-error", "1.58"};
  if (n == "libgcrypt-config") return {"gcrypt", "1.11.2"};
  if (n == "libassuan-config") return {"assuan", "3.0.2"};
  if (n == "npth-config") return {"npth", "1.6"};
  if (n == "ncursesw6-config") return {"ncursesw", "6.5"};
  return {nullptr, nullptr};
}

int cmd_config(const Args& a) {
  ConfigInfo ci = config_of(zc::g_prog);
  if (!ci.lib) return 2;
  const std::string u = usr();
  std::string inc = u + "/include", lib = u + "/lib";
  bool all = false, cflags = false, libs = false, ver = false, prefix = false;
  for (const auto& s : a) {
    if (s == "--cflags") cflags = true;
    else if (s == "--libs") libs = true;
    else if (s == "--version") ver = true;
    else if (s == "--prefix") prefix = true;
    else all = true;
  }
  if (!cflags && !libs && !ver && !prefix) all = true;
  if (ver) zc::wrln(std::string(ci.version));
  if (prefix) zc::wrln(u);
  if (all || cflags) zc::wrln("-I" + inc);
  if (all || libs) zc::wrln("-L" + lib + " -l" + ci.lib);
  (void)all;
  return 0;
}

// ------------------------------------------------------------------ 其它命令
std::string q(const std::string& s) {
  std::string o = "'";
  for (char c : s) {
    if (c == '\'') o += "'\\''";
    else o += c;
  }
  return o + "'";
}

int cmd_zipgrep(const Args& a) {
  if (a.size() < 2) {
    zc::err("usage: zipgrep pattern zipfile [member...]");
    return 2;
  }
  char nm[128];
  std::snprintf(nm, sizeof(nm), "zall-zip-%d.txt", (int)getpid());
  std::string tmp = zc::join_path(zc::temp_root(), nm);
  std::string cmd = "unzip -p " + q(a[1]) + " > " + q(tmp) + " 2>/dev/null";
  if (std::system(cmd.c_str()) != 0) {
    zc::err("zipgrep: cannot read archive " + a[1]);
    ::unlink(tmp.c_str());
    return 2;
  }
  Args g;
  g.push_back(a[0]);
  for (size_t i = 2; i < a.size(); i++) g.push_back(a[i]);
  g.push_back(tmp);
  int rc = call_builtin("grep", g);
  ::unlink(tmp.c_str());
  return rc;
}

int cmd_zforce(const Args& a) {
  int rc = 0;
  for (const auto& f : a) {
    if (!zc::path_isfile(f)) {
      zc::err2(f, "not a regular file");
      rc = 1;
      continue;
    }
    FILE* fp = std::fopen(f.c_str(), "rb");
    unsigned char m[2] = {0, 0};
    if (fp) { (void)std::fread(m, 1, 2, fp); std::fclose(fp); }
    if (m[0] != 0x1f || m[1] != 0x8b) {
      zc::err2(f, "not in gzip format");
      rc = 1;
      continue;
    }
    if (zc::ends_with(f, ".gz") || zc::ends_with(f, ".tgz")) continue;
    std::string dst = f + ".gz";
    if (zc::path_exists(dst)) {
      zc::err2(dst, "already exists");
      rc = 1;
    } else if (::rename(f.c_str(), dst.c_str()) != 0) {
      zc::err2(f, std::strerror(errno));
      rc = 1;
    }
  }
  return rc;
}

int cmd_znew(const Args& a) {
  // .Z (compress/LZW) 在 Android 上没有对应工具；给出与原脚本一致的明确失败。
  if (a.empty()) {
    zc::err("usage: znew [options] file.Z...");
    return 2;
  }
  zc::err("znew: .Z (LZW compress) decoding is not available on Android; "
          "repack the archive as .gz or .xz");
  return 1;
}

int cmd_gzexe(const Args& a) {
  (void)a;
  zc::err("gzexe: self-extracting executable wrapping is not supported "
          "(no interpreter path outside a single binary)");
  return 1;
}

int cmd_red(const Args& a) {
  // 受限行编辑器：Android 无 ed，交给系统 sh 做等价的最小行为。
  if (a.empty()) {
    zc::err("red: this build has no ed; use zcli edit/zedit instead");
    return 1;
  }
  return zc::run_process({"/system/bin/sh", "-c", "cat " + q(a[0])});
}

int cmd_login(const Args& a) {
  (void)a;
  // Android App 没有多用户登录体系；启动一个干净的登录 shell。
  std::string sh = "/system/bin/sh";
  zc::wrln("Boterm: login shell (single-user Android sandbox)");
  return zc::run_process({sh, "-l"});
}

int cmd_dalvikvm(const Args& a) {
  (void)a;
  zc::err("dalvikvm: launching ART from an app sandbox requires app_process "
          "and a dex classpath, which is not portable here");
  return 1;
}

int cmd_termux_shim(const Args& a) {
  (void)a;
  const std::string n = zc::g_prog;
  if (n == "termux-reset") {
    zc::err("termux-reset: refused (would delete the whole $USR tree)");
    return 1;
  }
  if (n == "termux-exec-ld-preload-lib") {
    zc::wrln("");  // 本环境不需要 LD_PRELOAD 劫持 shebang
    return 0;
  }
  zc::err(n + ": Termux-private runtime hook is not applicable; "
               "Boterm executes native binaries directly");
  return 1;
}

}  // namespace

// ---------------- 33 条：每种注册一行（ZC_CMD 依赖 __LINE__ 生成唯一名）----------------
ZC_CMD("bzgrep", cmd_zgrep, "grep inside bzip2 files");
ZC_CMD("xzgrep", cmd_zgrep, "grep inside xz files");
ZC_CMD("zgrep", cmd_zgrep, "grep inside gzip files");
ZC_CMD("zegrep", cmd_zgrep, "grep -E inside gzip files");
ZC_CMD("zfgrep", cmd_zgrep, "grep -F inside gzip files");
ZC_CMD("zstdgrep", cmd_zgrep, "grep inside zstd files");
ZC_CMD("zipgrep", cmd_zipgrep, "grep inside zip archives");
ZC_CMD("bzdiff", cmd_zdiff, "diff/cmp bzip2 files");
ZC_CMD("xzdiff", cmd_zdiff, "diff/cmp xz files");
ZC_CMD("zcmp", cmd_zdiff, "cmp gzip files");
ZC_CMD("zdiff", cmd_zdiff, "diff gzip files");
ZC_CMD("bzmore", cmd_zmore, "page bzip2 files");
ZC_CMD("xzmore", cmd_zmore, "page xz files");
ZC_CMD("xzless", cmd_zmore, "page xz files with less");
ZC_CMD("zmore", cmd_zmore, "page gzip files");
ZC_CMD("zstdless", cmd_zmore, "page zstd files");
ZC_CMD("curl-config", cmd_config, "compiler flags for libcurl ($USR layout)");
ZC_CMD("pcre2-config", cmd_config, "compiler flags for pcre2 ($USR layout)");
ZC_CMD("gpg-error-config", cmd_config, "compiler flags for libgpg-error");
ZC_CMD("gpgrt-config", cmd_config, "compiler flags for gpgrt");
ZC_CMD("libgcrypt-config", cmd_config, "compiler flags for libgcrypt");
ZC_CMD("libassuan-config", cmd_config, "compiler flags for libassuan");
ZC_CMD("npth-config", cmd_config, "compiler flags for npth");
ZC_CMD("ncursesw6-config", cmd_config, "compiler flags for ncursesw");
ZC_CMD("zforce", cmd_zforce, "add .gz suffix to gzip files");
ZC_CMD("znew", cmd_znew, "convert .Z to .gz (unsupported on Android)");
ZC_CMD("gzexe", cmd_gzexe, "self-extracting executable wrapper (unsupported)");
ZC_CMD("red", cmd_red, "restricted ed (falls back to shell)");
ZC_CMD("login", cmd_login, "start a login shell");
ZC_CMD("dalvikvm", cmd_dalvikvm, "ART launcher (not portable)");
ZC_CMD("termux-exec-ld-preload-lib", cmd_termux_shim, "no-op LD_PRELOAD query");
ZC_CMD("termux-exec-system-linker-exec", cmd_termux_shim, "Termux linker hook (n/a)");
ZC_CMD("termux-reset", cmd_termux_shim, "refuse destructive prefix reset");
