// zcli - a small, self-contained, statically linked coreutils-like multitool.
//
// common.h: shared declarations for the command implementations.
//
// Design notes:
//   * Only C++17 + POSIX.  No <iostream> (keeps the static binary small and
//     avoids locale/stream sync overhead); output goes through zc::wr().
//   * No hardcoded Android/Termux private paths anywhere.  The only absolute
//     fallbacks used are /data/local/tmp and /tmp (see zc::temp_root()).
//   * Every command is a `int fn(const Args&)` where Args are the arguments
//     *after* the command name.  Commands self-register in a table that
//     main.cpp dispatches on.
#ifndef ZCLI_COMMON_H
#define ZCLI_COMMON_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>

namespace zc {

using Args = std::vector<std::string>;
using CmdFn = int (*)(const Args&);

struct Command {
  std::string name;
  CmdFn fn;
  std::string help;
};

// ---------------------------------------------------------------------------
// Command registry
// ---------------------------------------------------------------------------
void add_command(const char* name, CmdFn fn, const char* help);
const std::vector<Command>& commands();
const Command* find_command(const std::string& name);

struct Registrar {
  Registrar(const char* name, CmdFn fn, const char* help) {
    add_command(name, fn, help);
  }
};

#define ZC_PASTE2(a, b) a##b
#define ZC_PASTE(a, b) ZC_PASTE2(a, b)
#define ZC_CMD_IMPL(cmd_name, fn, help, line) \
  static zc::Registrar ZC_PASTE(zc_reg_, line)(cmd_name, fn, help)
#define ZC_CMD(cmd_name, fn, help) \
  ZC_CMD_IMPL(cmd_name, fn, help, __LINE__)

// Program name used in diagnostics ("ls:", "zcli:", ...).
extern std::string g_prog;
void err(const std::string& msg);
void err2(const std::string& a, const std::string& b);
void err3(const std::string& a, const std::string& b, const std::string& c);

// ---------------------------------------------------------------------------
// Buffered output / input helpers
// ---------------------------------------------------------------------------
void wr(const std::string& s);
void wrln(const std::string& s = std::string());
void wrf(const char* fmt, ...);
void flush_out();

// Read a whole stream.  path == "" or "-" means stdin.  Binary safe.
bool read_all(const std::string& path, std::string& data);
// Read whole stream and split into lines (a trailing newline does not create
// an extra empty element).  ok is set to false on open/read failure.
std::vector<std::string> read_lines(const std::string& path, bool& ok);
bool write_all(const std::string& path, const std::string& data);
// Copies stdin->stdout when path is "-"/"" else file->stdout.
int copy_stream_to_stdout(const std::string& path);
int copy_fp(FILE* in, FILE* out);

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------
bool starts_with(const std::string& s, const std::string& p);
bool ends_with(const std::string& s, const std::string& p);
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char d);
std::vector<std::string> split_str(const std::string& s, const std::string& sep);
std::vector<std::string> split_ws(const std::string& s);
std::string join(const std::vector<std::string>& v, const std::string& sep);
std::string lower(const std::string& s);
std::string upper(const std::string& s);
std::string num(long long n);
bool parse_ll(const std::string& s, long long& v);
bool parse_double(const std::string& s, double& v);
std::string human_size(long long n);
// Interpret C-style escapes in s (\n, \t, \\, \xHH, \NNN).  If oct is false,
// \NNN octal escapes are left alone.
std::string unescape(const std::string& s, bool oct = true);
// Parse a leading integer from s, returns false if none.
bool leading_ll(const std::string& s, long long& v);

// ---------------------------------------------------------------------------
// Path helpers (POSIX only)
// ---------------------------------------------------------------------------
std::string base_name(const std::string& p);
std::string dir_name(const std::string& p);
std::string join_path(const std::string& a, const std::string& b);
std::string absolutize(const std::string& p);
std::string normalize(std::string p);

bool path_stat(const std::string& p, struct stat& st);   // follows symlinks
bool path_lstat(const std::string& p, struct stat& st);   // does not
bool path_exists(const std::string& p);
bool path_isdir(const std::string& p);
bool path_isfile(const std::string& p);
bool path_islink(const std::string& p);
std::string read_link(const std::string& p, bool& ok);

// HOME, else "" (never a hardcoded Android private path).
std::string home_root();
// TMPDIR, else /data/local/tmp if it is a directory, else /tmp if it is a
// directory, else ".".
std::string temp_root();

bool mkdir_p(const std::string& p, mode_t mode = 0777);
int rm_tree(const std::string& p, bool force);
int cp_tree(const std::string& src, const std::string& dst, bool force,
            bool preserve);
int mv_path(const std::string& src, const std::string& dst, bool force);
int list_dir(const std::string& p, std::vector<std::string>& names);

std::string mode_string(mode_t m);
std::string ls_time(time_t t);

// Name lookups done by parsing /etc/passwd and /etc/group directly, so a
// statically linked binary never dlopens NSS modules at runtime.
std::string passwd_name(uid_t uid);
std::string group_name(gid_t gid);

// ---------------------------------------------------------------------------
// Process helpers (used by xargs / find -exec)
// ---------------------------------------------------------------------------
// Runs argv (argv[0] resolved with execvp).  Returns the child's exit status,
// or 126/127 style values on failure to spawn.
int run_process(const std::vector<std::string>& argv);
std::string env_get(const char* name);

// cnf.cpp: 命令名 → 软件包名（未安装命令的提示表）。返回 nullptr 表示表里没有
// 或该名字其实是 zcli 内置 applet。
const char* cnf_package_for(const std::string& cmd);

// ---------------------------------------------------------------------------
// Network (net_tls.cpp)
// ---------------------------------------------------------------------------
// GETs an http/https URL into `body`, following redirects and decoding chunked
// bodies.  TLS goes through the mbedTLS linked into this binary and verifies
// against Android's /system/etc/security/cacerts - no CA bundle, no helper
// process.  Returns false with `err` set on any failure.
//
// Optional progress callback: invoked as body bytes arrive with (received,
// total, idle_secs, ctx). `total` is the server Content-Length when present,
// otherwise `total_hint` (callers that already know the size, e.g. apt's index
// `Size`, pass it so the percentage is meaningful). `idle_secs` > 0 means no
// bytes have arrived for that long (heartbeat while a stalled line is retried);
// `prog` may be null.
using NetProgress = void (*)(size_t received, size_t total, int idle_secs, void* ctx);
bool web_get(const std::string& url, std::string& body, std::string& err,
             const std::string& ua = "zcli/1.0", NetProgress prog = nullptr,
             void* ctx = nullptr, size_t total_hint = 0);
// 流式下载到文件：body 边收边写盘，不在内存囤整份，无大小上限（大包专用）。
// `already` > 0 时用 HTTP Range 从已有字节续传（服务器不支持则自动重下）。
bool web_download(const std::string& url, const std::string& dst,
                  std::string& err, const std::string& ua = "zcli/1.0",
                  NetProgress prog = nullptr, void* ctx = nullptr,
                  size_t total_hint = 0, size_t already = 0);

}  // namespace zc

#endif  // ZCLI_COMMON_H
