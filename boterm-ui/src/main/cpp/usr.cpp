// usr.cpp —— $USR 的整套准备逻辑（原 CliRuntime.java + Toolchains.java 的 C++ 版）。
//
// 这里没有任何 Java 参与：
//   * 目录骨架 / $USR/bin/sh / 旧版 files/bin 清理
//   * assets/toolchains.tar.xz 的解压（XZ 交给自带 zcli 的 liblzma，tar 解析在
//     本文件里手写 ustar/GNU/PAX 读取器）
//   * applet 链接农场（zcli --list → $USR/bin 符号链接）
//   * 版本标记、执行探针、探针失败时按清单回滚移植命令
//   * 拉起 shell 用的整套环境变量（env() 直接给出 KEY=VALUE\n 形式）
//
// 为什么 XZ 用 zcli 而不是自己链 liblzma：zcli 已经把上游 liblzma 静态链进去了
// （zcli xz -d -c），它又必然随 APK 一起装在 nativeLibraryDir 里 —— 复用它是
// 零新依赖、零第三方代码，还能跟着 zcli 的版本一起升级。解压是流式的：
// asset → 子进程 stdin，子进程 stdout → tar 解析器，全程不落临时文件。

#include <jni.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>

#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

constexpr char kTag[] = "BotermUsr";

// 与 Java 版保持一致：改了农场/布局逻辑就 +1，设备上的老安装会重建一次。
constexpr char kCliVersion[] = "11";
constexpr char kToolchainsVersion[] = "10";
constexpr char kCliMarker[] = ".cli-version";
constexpr char kFarmMarker[] = ".farm-version";
constexpr char kToolchainsMarker[] = ".toolchains-version";
constexpr char kZcli[] = "libzcli.so";
constexpr char kAsset[] = "toolchains.tar.xz";

#if defined(__aarch64__)
// 本进程就是 arm64 ⇒ 归档里的 aarch64 产物才有可能跑得动（真正的判定还要
// exec 探针，带翻译层的 x86_64 模拟器上 __aarch64__ 也可能成立）。
constexpr bool kNativeArm64 = true;
#else
constexpr bool kNativeArm64 = false;
#endif

const char* kUsrSubdirs[] = {
    "bin", "sbin", "lib", "etc", "share", "var", "include", "local/bin", "local/lib",
};

/// 进程级状态：文件系统根在初始化时确定，之后所有 API 都从这里派生。
struct State {
  std::string files;     ///< Context.getFilesDir()
  std::string native_lib;  ///< ApplicationInfo.nativeLibraryDir
  std::string usr;
  bool initialized = false;
  std::string report = "CLI: 未初始化";
};

State g;

void Log(const char* level, const std::string& message) {
  __android_log_print(strcmp(level, "e") == 0 ? ANDROID_LOG_ERROR
                                               : (strcmp(level, "w") == 0 ? ANDROID_LOG_WARN
                                                                          : ANDROID_LOG_INFO),
                      kTag, "%s", message.c_str());
}

// ------------------------------------------------------------------ 路径小工具

std::string Join(const std::string& a, const std::string& b) {
  if (a.empty()) {
    return b;
  }
  if (!b.empty() && b[0] == '/') {
    return b;
  }
  if (a.back() == '/') {
    return a + b;
  }
  return a + "/" + b;
}

bool IsDir(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool Exists(const std::string& path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0;
}

/// 符号链接目标；不是链接（或不存在）返回空串。
std::string ReadLink(const std::string& path) {
  char buf[4096];
  const ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1);
  if (n <= 0) {
    return {};
  }
  buf[n] = '\0';
  return std::string(buf, static_cast<std::size_t>(n));
}

void MakeDirs(const std::string& path) {
  if (path.empty()) {
    return;
  }
  std::string acc;
  acc.reserve(path.size());
  for (std::size_t i = 0; i < path.size(); ++i) {
    acc.push_back(path[i]);
    if (path[i] == '/' && acc.size() > 1) {
      ::mkdir(acc.c_str(), 0755);
    }
  }
  ::mkdir(acc.c_str(), 0755);
}

/// 先删链接再写：$USR/bin/<name> 常常已经是指向 libzcli.so 的链接，
/// 直接写会穿透到那个 ELF 里去。
void UnlinkQuietly(const std::string& path) {
  if (!ReadLink(path).empty() || Exists(path)) {
    ::unlink(path.c_str());
  }
}

void SymlinkForce(const std::string& target, const std::string& link) {
  UnlinkQuietly(link);
  ::symlink(target.c_str(), link.c_str());
}

std::string ReadText(const std::string& path, std::size_t limit = 4096) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return {};
  }
  std::string out;
  char buf[512];
  while (out.size() < limit) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

bool WriteText(const std::string& path, const std::string& text) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return false;
  }
  const ssize_t n = ::write(fd, text.data(), text.size());
  ::close(fd);
  return n == static_cast<ssize_t>(text.size());
}

std::string Canonical(const std::string& path) {
  char* resolved = ::realpath(path.c_str(), nullptr);
  if (resolved == nullptr) {
    return {};
  }
  std::string out(resolved);
  ::free(resolved);
  return out;
}

/// zip-slip 防护：**只**校验父目录链留在 $USR 内，叶子节点不解析 —— 叶子
/// 本来就常是待替换的 applet 链接（指向 nativeLibraryDir），解析出去会误判。
bool SafeUnder(const std::string& usr, const std::string& rel) {
  std::size_t start = 0;
  while (start <= rel.size()) {
    const std::size_t slash = rel.find('/', start);
    const std::string seg =
        rel.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    if (seg == "..") {
      return false;
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  const std::size_t slash = rel.rfind('/');
  const std::string dir = slash == std::string::npos ? std::string() : rel.substr(0, slash);
  std::string parent = dir.empty() ? usr : Join(usr, dir);
  if (!IsDir(parent)) {
    MakeDirs(parent);
  }
  const std::string root = Canonical(usr);
  const std::string pc = Canonical(parent);
  if (root.empty() || pc.empty()) {
    return false;
  }
  return pc == root || pc.compare(0, root.size() + 1, root + "/") == 0;
}

// -------------------------------------------------------------- 子进程小工具

/// fork+exec，stdout 合并进 stderr；返回退出码（失败返回 -1）。
int RunCapture(const std::vector<std::string>& argv, const std::vector<std::string>& env,
               std::string* out) {
  int fds[2];
  if (::pipe(fds) != 0) {
    return -1;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(fds[0]);
    ::close(fds[1]);
    return -1;
  }
  if (pid == 0) {
    ::dup2(fds[1], STDOUT_FILENO);
    ::dup2(fds[1], STDERR_FILENO);
    ::close(fds[0]);
    ::close(fds[1]);
    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const auto& a : argv) {
      args.push_back(const_cast<char*>(a.c_str()));
    }
    args.push_back(nullptr);
    if (!env.empty()) {
      std::vector<char*> envp;
      envp.reserve(env.size() + 1);
      for (const auto& e : env) {
        envp.push_back(const_cast<char*>(e.c_str()));
      }
      envp.push_back(nullptr);
      ::execve(argv[0].c_str(), args.data(), envp.data());
    } else {
      ::execv(argv[0].c_str(), args.data());
    }
    ::_exit(127);
  }
  ::close(fds[1]);
  char buf[4096];
  while (true) {
    const ssize_t n = ::read(fds[0], buf, sizeof(buf));
    if (n <= 0) {
      break;
    }
    if (out != nullptr) {
      out->append(buf, static_cast<std::size_t>(n));
    }
  }
  ::close(fds[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ---------------------------------------------------------------- $USR 布局

void EnsureLayout() {
  MakeDirs(g.usr);
  for (const char* sub : kUsrSubdirs) {
    MakeDirs(Join(g.usr, sub));
  }
  // $USR/bin/sh 指向系统 mksh：$SHELL、PATH 全部落在自己的 $USR 里，
  // 脚本里的 `#!/usr/bin/env sh` 也解析到同一个 shell。
  const std::string own_sh = Join(Join(g.usr, "bin"), "sh");
  if (!Exists(own_sh) && ReadLink(own_sh).empty()) {
    ::symlink("/system/bin/sh", own_sh.c_str());
  }
  // 早期版本把农场直接放在 files/bin；留着会让 PATH 命中 reinstall 后的悬空链接。
  const std::string legacy = Join(g.files, "bin");
  if (IsDir(legacy)) {
    if (DIR* dir = ::opendir(legacy.c_str())) {
      while (dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
          continue;
        }
        ::unlink(Join(legacy, name).c_str());
      }
      ::closedir(dir);
    }
    ::rmdir(legacy.c_str());
  }
}

// ------------------------------------------------------------ 链接农场

std::vector<std::string> ListCommands(const std::string& zcli) {
  std::vector<std::string> names;
  std::string out;
  std::vector<std::string> extra_env = {"USR=" + g.usr, "HOME=" + Join(g.files, "home")};
  const std::vector<std::string> argv = {zcli, "--list"};
  if (RunCapture(argv, extra_env, &out) == 0) {
    std::size_t start = 0;
    while (start <= out.size()) {
      const std::size_t nl = out.find('\n', start);
      std::string line = out.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
      while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.pop_back();
      }
      if (!line.empty() && line.find('/') == std::string::npos) {
        names.push_back(line);
      }
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }
  }
  if (names.empty()) {
    // zcli 完全执行不了时才走到这里：用内置命令清单兜底（与 Java 版一致）。
    static const char* kFallback[] = {
        "[", "awk", "base64", "basename", "bunzip2", "bzcat", "bzip2", "cat", "chmod", "cmp",
        "column", "comm", "cp", "cut", "date", "df", "diff", "dirname", "dos2unix", "du", "echo",
        "edit", "env", "expr", "false", "file", "find", "free", "gawk", "grep", "gunzip", "gzip",
        "head", "hexdump", "id", "kill", "less", "link", "ln", "ls", "md5sum", "mkdir", "mkfifo",
        "mktemp", "more", "mv", "nl", "nproc", "od", "paste", "pgrep", "pkill", "printenv",
        "printf", "ps", "pwd", "readlink", "realpath", "rev", "rm", "rmdir", "sed", "seq",
        "sha1sum", "sha256sum", "shuf", "sleep", "sort", "split", "stat", "strings", "sync",
        "tac", "tail", "tar", "tee", "test", "timeout", "touch", "tr", "tree", "true",
        "truncate", "tty", "uname", "uniq", "unix2dos", "unlink", "unzip", "uptime", "wc", "which",
        "whoami", "xargs", "xxd", "yes", "zcat", "zcli", "zedit", "zip", "apt", "apt-get",
        "apt-cache", "apt-config", "apt-mark", "dpkg", "pkg", "zget", "xz", "unxz", "xzcat",
        "zstd", "unzstd", "zstdcat",
    };
    for (const char* name : kFallback) {
      names.push_back(name);
    }
  }
  return names;
}

bool PointsAtZcli(const std::string& target) {
  const std::string suffix = std::string("/") + kZcli;
  return target.size() >= suffix.size() &&
         target.compare(target.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/// 建农场：真实文件（移植产物 / apt 装的包）优先，别人的链接不碰，
/// 只管理指向 libzcli.so 的链接。
int RebuildFarm(const std::string& zcli, const std::vector<std::string>& names) {
  const std::string bin = Join(g.usr, "bin");
  MakeDirs(bin);
  int ready = 0;
  for (const auto& name : names) {
    if (name.empty() || name.find('/') != std::string::npos) {
      continue;
    }
    const std::string link = Join(bin, name);
    const std::string cur = ReadLink(link);
    if (cur == zcli) {
      ++ready;
      continue;
    }
    if (!cur.empty() && !PointsAtZcli(cur)) {
      ++ready;  // 别人的链接（toolchains 别名、包入口）
      continue;
    }
    if (cur.empty() && Exists(link)) {
      ++ready;  // 真实文件
      continue;
    }
    ++ready;
    SymlinkForce(zcli, link);
  }
  // 命令改名/删除后，清掉指向 zcli 又不在新清单里的链接。
  if (DIR* dir = ::opendir(bin.c_str())) {
    std::vector<std::string> stale;
    while (dirent* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") {
        continue;
      }
      const std::string path = Join(bin, name);
      if (ReadLink(path) != zcli) {
        continue;
      }
      bool wanted = false;
      for (const auto& n : names) {
        if (n == name) {
          wanted = true;
          break;
        }
      }
      if (!wanted) {
        stale.push_back(path);
      }
    }
    ::closedir(dir);
    for (const auto& path : stale) {
      ::unlink(path.c_str());
    }
  }
  return ready;
}

/// 农场里的链接是否都还能解析（install -r 会换 /data/app 目录，链接触发悬空）。
bool FarmIsLive() {
  const std::string bin = Join(g.usr, "bin");
  DIR* dir = ::opendir(bin.c_str());
  if (dir == nullptr) {
    return false;
  }
  bool any = false;
  bool live = true;
  while (dirent* entry = ::readdir(dir)) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") {
      continue;
    }
    any = true;
    if (::access(Join(bin, name).c_str(), F_OK) != 0) {  // access 会跟随链接
      live = false;
      break;
    }
  }
  ::closedir(dir);
  return any && live;
}

// ------------------------------------------------------------------ tar 解压

struct Stats {
  int files = 0;
  int links = 0;
  int dirs = 0;
  int skipped = 0;
};

bool ReadFull(FILE* in, void* buf, std::size_t len) {
  auto* p = static_cast<unsigned char*>(buf);
  std::size_t off = 0;
  while (off < len) {
    const std::size_t n = ::fread(p + off, 1, len - off, in);
    if (n == 0) {
      return off > 0;
    }
    off += n;
  }
  return true;
}

void SkipBytes(FILE* in, long long count) {
  char buf[8192];
  long long left = count;
  while (left > 0) {
    const std::size_t chunk = static_cast<std::size_t>(left < static_cast<long long>(sizeof(buf))
                                                           ? left
                                                           : static_cast<long long>(sizeof(buf)));
    if (::fread(buf, 1, chunk, in) == 0) {
      return;
    }
    left -= static_cast<long long>(chunk);
  }
}

std::string Field(const unsigned char* header, int offset, int len) {
  int end = offset;
  while (end < offset + len && header[end] != 0) {
    ++end;
  }
  std::string out(reinterpret_cast<const char*>(header + offset),
                  static_cast<std::size_t>(end - offset));
  while (!out.empty() && (out.back() == ' ' || out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  return out;
}

long long OctalField(const unsigned char* header, int offset, int len) {
  const std::string text = Field(header, offset, len);
  if (text.empty()) {
    return 0;
  }
  return ::strtoll(text.c_str(), nullptr, 8);
}

std::string PaxPath(const std::string& block) {
  std::size_t i = 0;
  while (i < block.size()) {
    const std::size_t sp = block.find(' ', i);
    if (sp == std::string::npos) {
      break;
    }
    const long len = ::strtol(block.substr(i, sp - i).c_str(), nullptr, 10);
    if (len <= 0) {
      break;
    }
    const std::string rec = block.substr(sp + 1, static_cast<std::size_t>(len) - 1);
    const std::size_t eq = rec.find('=');
    if (eq != std::string::npos && rec.substr(0, eq) == "path") {
      std::string value = rec.substr(eq + 1);
      while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
        value.pop_back();
      }
      return value;
    }
    i += static_cast<std::size_t>(len);
  }
  return {};
}

/// 从 tar 流里铺文件到 $USR。语义逐条对齐原来的 Toolchains.java。
Stats ExtractTar(FILE* in) {
  Stats st;
  std::string pending_long;
  std::vector<unsigned char> header(512);
  std::vector<char> body;

  while (true) {
    if (!ReadFull(in, header.data(), header.size())) {
      break;
    }
    bool zero = true;
    for (unsigned char byte : header) {
      if (byte != 0) {
        zero = false;
        break;
      }
    }
    if (zero) {
      break;  // 归档结束标记
    }
    std::string name = Field(header.data(), 0, 100);
    const std::string link_name = Field(header.data(), 157, 100);
    const int mode = static_cast<int>(OctalField(header.data(), 100, 8));
    const long long size = OctalField(header.data(), 124, 12);
    const std::string type(1, static_cast<char>(header[156]));
    const std::string prefix = Field(header.data(), 345, 155);
    if (!prefix.empty() && name.find('/') == std::string::npos) {
      name = prefix + "/" + name;
    }

    body.assign(static_cast<std::size_t>(size < 0 ? 0 : size), '\0');
    if (!body.empty() && !ReadFull(in, body.data(), body.size())) {
      break;
    }
    const long long padded = ((size + 511) / 512) * 512;
    if (padded > size) {
      SkipBytes(in, padded - size);
    }

    if (type == "L" && pending_long.empty()) {
      std::string long_name(body.begin(), body.end());
      while (!long_name.empty() && (long_name.back() == '\0' || long_name.back() == '\n')) {
        long_name.pop_back();
      }
      pending_long = long_name;
      continue;
    }
    if (type == "x" || type == "g") {
      const std::string p = PaxPath(std::string(body.begin(), body.end()));
      if (!p.empty()) {
        pending_long = p;
      }
      continue;
    }
    if (!pending_long.empty()) {
      name = pending_long;
      pending_long.clear();
    }
    if (name.empty()) {
      continue;
    }
    if (name.compare(0, 2, "./") == 0) {
      name.erase(0, 2);
    }
    while (!name.empty() && name.back() == '/') {
      name.pop_back();
    }
    // 归档根就是 usr/，目标本身已是 $USR —— 这层前缀必须吃掉。
    if (name == "usr") {
      continue;
    }
    if (name.compare(0, 4, "usr/") == 0) {
      name.erase(0, 4);
    }
    if (name.empty()) {
      continue;
    }
    if (!SafeUnder(g.usr, name)) {
      ++st.skipped;
      continue;
    }
    if (!kNativeArm64 && (name.compare(0, 4, "bin/") == 0 || name.compare(0, 5, "sbin/") == 0 ||
                          name.compare(0, 4, "lib/") == 0)) {
      ++st.skipped;  // x86_64：装了也跑不了
      continue;
    }

    const std::string dst = Join(g.usr, name);
    if (type == "5") {
      MakeDirs(dst);
      if (IsDir(dst)) {
        ++st.dirs;
        if (mode != 0) {
          ::chmod(dst.c_str(), static_cast<mode_t>(mode & 07777));
        }
      }
      continue;
    }
    if (type == "2") {
      std::string target = link_name;
      if (target.compare(0, 2, "./") == 0) {
        target.erase(0, 2);
      }
      if (target.empty() || target[0] != '/') {
        const std::size_t slash = dst.rfind('/');
        target = Join(slash == std::string::npos ? g.usr : dst.substr(0, slash), target);
      }
      SymlinkForce(target, dst);
      ++st.links;
      continue;
    }
    if (type.empty() || type == "0" || type == "7") {
      const std::size_t slash = dst.rfind('/');
      if (slash != std::string::npos) {
        MakeDirs(dst.substr(0, slash));
      }
      UnlinkQuietly(dst);
      int fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
      if (fd < 0) {
        ++st.skipped;
        continue;
      }
      if (!body.empty()) {
        ::write(fd, body.data(), body.size());
      }
      ::close(fd);
      if (mode != 0) {
        ::chmod(dst.c_str(), static_cast<mode_t>(mode & 07777));
      }
      ++st.files;
      continue;
    }
    ++st.skipped;  // 字符设备 / 稀疏块等，用不到
  }
  return st;
}

/// 流式解压：asset → `zcli xz -d -c` → tar 解析器。写端放进独立线程，
/// 免得子进程写满管道缓冲时双方互等。
bool ExtractAsset(AAssetManager* assets, Stats* stats, std::string* error) {
  AAsset* asset = AAssetManager_open(assets, kAsset, AASSET_MODE_STREAMING);
  if (asset == nullptr) {
    return false;  // 本 build 没带归档：不算错误
  }
  const std::string zcli = Join(g.native_lib, kZcli);
  if (::access(zcli.c_str(), X_OK) != 0) {
    AAsset_close(asset);
    *error = "缺少可执行的 " + zcli;
    return false;
  }

  int in_pipe[2];
  int out_pipe[2];
  if (::pipe(in_pipe) != 0) {
    AAsset_close(asset);
    *error = "pipe 失败";
    return false;
  }
  if (::pipe(out_pipe) != 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    AAsset_close(asset);
    *error = "pipe 失败";
    return false;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]}) {
      ::close(fd);
    }
    AAsset_close(asset);
    *error = "fork 失败";
    return false;
  }
  if (pid == 0) {
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]}) {
      ::close(fd);
    }
    // 解压不需要任何环境变量，但仍要避开 Java 那边带来的奇怪 HOME。
    const char* argv[] = {zcli.c_str(), "xz", "-d", "-c", nullptr};
    ::execv(argv[0], const_cast<char**>(argv));
    ::_exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);

  std::thread writer([asset, fd = in_pipe[1]] {
    char buf[1 << 16];
    while (true) {
      const int n = AAsset_read(asset, buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      int off = 0;
      while (off < n) {
        const ssize_t w = ::write(fd, buf + off, static_cast<std::size_t>(n - off));
        if (w <= 0) {
          off = n;
          break;
        }
        off += static_cast<int>(w);
      }
    }
    ::close(fd);
  });

  FILE* tar = ::fdopen(out_pipe[0], "rb");
  if (tar == nullptr) {
    writer.join();
    ::close(out_pipe[0]);
    ::waitpid(pid, nullptr, 0);
    AAsset_close(asset);
    *error = "fdopen 失败";
    return false;
  }
  *stats = ExtractTar(tar);
  ::fclose(tar);
  writer.join();
  int status = 0;
  ::waitpid(pid, &status, 0);
  AAsset_close(asset);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    *error = "xz 退出码 " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return false;
  }
  return true;
}

// ------------------------------------------------------- 探针 / 回滚 / 清理

bool PortedBinariesRun() {
  const std::string probe = Join(Join(g.usr, "bin"), "xz");
  if (::access(probe.c_str(), X_OK) != 0) {
    return false;
  }
  std::string out;
  return RunCapture({probe, "--version"}, std::vector<std::string>{}, &out) == 0;
}

/// 按归档里的清单，把移植命令回滚掉（翻译层跑不动时让链接农场接管）。
int RollbackBin() {
  const std::string manifest = Join(Join(Join(g.usr, "share"), "boterm"), "toolchains-manifest.txt");
  int fd = ::open(manifest.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return 0;
  }
  std::string text;
  char buf[4096];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
    text.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  int removed = 0;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t nl = text.find('\n', start);
    const std::string line =
        text.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
    if (nl == std::string::npos) {
      break;
    }
    start = nl + 1;
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos) {
      continue;
    }
    const std::string kind = line.substr(0, tab);
    const std::string name = line.substr(tab + 1);
    if ((kind != "file" && kind != "link") || name.empty() || name.find('/') != std::string::npos) {
      continue;
    }
    const std::string path = Join(Join(g.usr, "bin"), name);
    if (Exists(path) || !ReadLink(path).empty()) {
      ::unlink(path.c_str());
      ++removed;
    }
  }
  return removed;
}

/// 早期版本把归档的 usr/ 前缀铺成了 $USR/usr，清掉残留。
void RemoveDoubledUsr() {
  const std::string doubled = Join(g.usr, "usr");
  if (!IsDir(doubled)) {
    return;
  }
  if (!IsDir(Join(doubled, "bin")) && !IsDir(Join(doubled, "etc"))) {
    return;
  }
  if (DIR* dir = ::opendir(doubled.c_str())) {
    while (dirent* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") {
        continue;
      }
      const std::string path = Join(doubled, name);
      if (IsDir(path)) {
        if (DIR* inner = ::opendir(path.c_str())) {
          while (dirent* e2 = ::readdir(inner)) {
            const std::string n2 = e2->d_name;
            if (n2 != "." && n2 != "..") {
              ::unlink(Join(path, n2).c_str());
            }
          }
          ::closedir(inner);
        }
        ::rmdir(path.c_str());
      } else {
        ::unlink(path.c_str());
      }
    }
    ::closedir(dir);
  }
  ::rmdir(doubled.c_str());
}

std::string ToolchainsEnsure(AAssetManager* assets) {
  const std::string marker = Join(g.files, kToolchainsMarker);
  const std::string zcli = Join(g.native_lib, kZcli);
  struct stat st {};
  if (::stat(zcli.c_str(), &st) != 0) {
    return {};
  }
  std::string sig = std::string(kToolchainsVersion) + ":" + std::to_string(st.st_size) + ":" +
                    (kNativeArm64 ? "arm64" : "other");
  const std::string current = ReadText(marker);
  if (current == sig || current == sig + ":probe-fail") {
    return {};
  }

  Stats stats;
  std::string error;
  if (!ExtractAsset(assets, &stats, &error)) {
    if (!error.empty()) {
      Log("e", "toolchains extract failed: " + error);
      return "toolchains: 解压失败 " + error;
    }
    return {};
  }
  // 旧版本曾把链接桩 libc/libm/libdl 放进 $USR/lib；运行时会遮蔽系统库导致段错误。
  // 这三个库只能由系统提供，升级时一律清掉。
  for (const char* name : {"libc.so", "libm.so", "libdl.so"}) {
    ::unlink(Join(Join(g.usr, "lib"), name).c_str());
  }
  RemoveDoubledUsr();

  std::string what;
  if (!kNativeArm64) {
    what = "仅配置（本机不是 arm64，aarch64 产物不解）";
  } else if (PortedBinariesRun()) {
    what = "移植命令 + 配置";
  } else {
    const int rolled = RollbackBin();
    what = "仅配置（aarch64 产物执行探针失败，回滚 " + std::to_string(rolled) + " 个命令）";
    sig += ":probe-fail";
  }
  WriteText(marker, sig);
  const std::string line = "toolchains: " + what + " · " + std::to_string(stats.files) + " 文件 / " +
                           std::to_string(stats.links) + " 链接 / " + std::to_string(stats.dirs) +
                           " 目录" + (stats.skipped > 0 ? " / 跳过 " + std::to_string(stats.skipped) : "");
  Log("i", line);
  return line;
}

std::string Describe() {
  const std::string zcli = Join(g.native_lib, kZcli);
  std::string probe_out;
  const int rc = RunCapture({zcli, "--list"}, {"USR=" + g.usr, "HOME=" + Join(g.files, "home")},
                            &probe_out) == 0 ? 0 : 1;
  std::size_t count = 0;
  std::size_t start = 0;
  while (start < probe_out.size()) {
    const std::size_t nl = probe_out.find('\n', start);
    if (nl == std::string::npos) {
      if (probe_out.size() > start) {
        ++count;
      }
      break;
    }
    if (nl > start) {
      ++count;
    }
    start = nl + 1;
  }
  const std::string status = rc == 0 ? (std::to_string(count) + " 个命令可执行") : "zcli 无法执行";
  return "CLI: " + status + "\n" + "CLI: bin=" + Join(g.usr, "bin");
}

/// 国产 ROM 的 `adb install` 会弹厂商确认框（本机 shell 的 pm install 不会）：
/// 默认把 SDK 里的 adb 换成「install → push + pm install」的壳。用户跑过
/// `adb-silent off` 会留下否决文件，不再自动改。
void MaybeAutoWrapAdb() {
  if (Exists(Join(Join(g.usr, "etc"), "adb-silent.off"))) {
    return;
  }
  const std::string zcli = Join(g.native_lib, kZcli);
  if (::access(zcli.c_str(), X_OK) != 0) {
    return;
  }
  std::string ignored;
  RunCapture({zcli, "adb-silent", "on"},
             {"USR=" + g.usr, "HOME=" + Join(g.files, "home"),
              "TMPDIR=" + Join(g.files, "tmp")},
             &ignored);
}

/// 把 assets/flutter-signing/* 落到 $USR/etc/flutter-signing：vivo 的安装校验
/// 对 AOSP testkey 签名的包放行（调试证书/自签证书每次都弹「安全守护」）。
void EnsureSigningKeys(AAssetManager* assets) {
  if (assets == nullptr) {
    return;
  }
  const std::string dir = Join(Join(g.usr, "etc"), "flutter-signing");
  MakeDirs(dir);
  const std::string key = Join(dir, "testkey.pk8");
  const std::string cert = Join(dir, "testkey.x509.pem");
  struct stat st {};
  if (::stat(key.c_str(), &st) == 0 && st.st_size > 0 &&
      ::stat(cert.c_str(), &st) == 0 && st.st_size > 0) {
    return;
  }
  auto copy = [&](const char* name, const std::string& dest) {
    AAsset* asset = AAssetManager_open(assets, name, AASSET_MODE_BUFFER);
    if (asset == nullptr) {
      return;
    }
    const off64_t length = AAsset_getLength64(asset);
    std::string data;
    data.resize(static_cast<std::size_t>(length > 0 ? length : 0));
    int got = -1;
    if (!data.empty()) {
      got = AAsset_read(asset, data.data(), data.size());
    }
    AAsset_close(asset);
    if (got < 0 || static_cast<std::size_t>(got) != data.size() || data.empty()) {
      return;
    }
    FILE* file = std::fopen(dest.c_str(), "wb");
    if (file == nullptr) {
      return;
    }
    std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);
    ::chmod(dest.c_str(), 0600);
  };
  copy("flutter-signing/testkey.pk8", key);
  copy("flutter-signing/testkey.x509.pem", cert);
}

/// `flutter i apk [--debug|--release]`：构建 + 静默安装（走 adb 壳的 pm install）。
/// 只在 $USR/bin/flutter 还是原启动器时替换；原文件留一份 flutter.port。
void MaybeInstallFlutterShortcut() {
  const std::string real = Join(g.usr, "opt/flutter351/flutter/bin/flutter");
  if (::access(real.c_str(), X_OK) != 0) {
    return;
  }
  const std::string wrapper = Join(Join(g.usr, "bin"), "flutter");
  const std::string current = ReadText(wrapper);
  if (current.find("BOTERM_FLUTTER_I_V3") != std::string::npos) {
    return;
  }
  if (!current.empty() && !Exists(wrapper + ".port")) {
    WriteText(wrapper + ".port", current);
  }
  static const char* kFlutter = R"SH(#!/system/bin/sh
# BOTERM_FLUTTER_I_V3: flutter i apk [--debug|--release] [-d 设备] = 构建 + 静默安装
U=$(cd "$(dirname "$0")/.." && pwd)
F="$U/opt/flutter351/flutter"
export FLUTTER_ROOT="$F"
export PUB_HOSTED_URL="${PUB_HOSTED_URL:-https://pub.flutter-io.cn}"
export FLUTTER_STORAGE_BASE_URL="${FLUTTER_STORAGE_BASE_URL:-https://storage.flutter-io.cn}"
export ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
export ANDROID_SDK_ROOT="$ANDROID_HOME"
export GRADLE_USER_HOME="${GRADLE_USER_HOME:-$HOME/.gradle}"
export ANDROID_USER_HOME="${ANDROID_USER_HOME:-$HOME/.android}"
export ANDROID_SDK_HOME="${ANDROID_SDK_HOME:-$HOME}"
export ANDROID_DATA=/data
export ANDROID_ROOT=/system
TS="$U/lib/security/cacerts"
if [ -f "$TS" ]; then
  GP="$GRADLE_USER_HOME/gradle.properties"
  mkdir -p "$GRADLE_USER_HOME"
  touch "$GP" 2>/dev/null
  if ! grep -q "javax.net.ssl.trustStore=$TS" "$GP" 2>/dev/null; then
    if grep -q '^org.gradle.jvmargs=' "$GP" 2>/dev/null; then
      sed -i "s#^org.gradle.jvmargs=\(.*\)#org.gradle.jvmargs=\1 -Djavax.net.ssl.trustStore=$TS -Djavax.net.ssl.trustStorePassword=changeit#" "$GP"
    else
      echo "org.gradle.jvmargs=-Djavax.net.ssl.trustStore=$TS -Djavax.net.ssl.trustStorePassword=changeit" >> "$GP"
    fi
  fi
fi

if [ "$1" = "i" ]; then
  shift
  MODE=debug
  SERIAL=""
  REINSTALL=0
  while [ $# -gt 0 ]; do
    case "$1" in
      apk) shift ;;
      --release|-r) MODE=release; shift ;;
      --debug) MODE=debug; shift ;;
      --reinstall) REINSTALL=1; shift ;;
      -d) SERIAL="$2"; shift 2 ;;
      *) shift ;;
    esac
  done
  echo "== flutter build apk --$MODE =="
  "$F/bin/flutter" build apk "--$MODE" || exit 1
  ORIG="build/app/outputs/flutter-apk/app-$MODE.apk"
  if [ ! -f "$ORIG" ]; then
    echo "找不到 $ORIG"
    exit 1
  fi
  APK="$ORIG"
  ADB="$ANDROID_HOME/platform-tools/adb"
  if [ -z "$SERIAL" ]; then
    SERIAL=$("$ADB" devices | awk 'NR>1 && $2=="device"{print $1; exit}')
  fi
  if [ -z "$SERIAL" ]; then
    echo "没有在线设备：先 adb connect 127.0.0.1:<无线调试端口>"
    exit 1
  fi
  AAPT=$(ls "$ANDROID_HOME"/build-tools/*/aapt 2>/dev/null | tail -1)
  PKG=""
  if [ -n "$AAPT" ]; then
    PKG=$("$AAPT" dump badging "$APK" 2>/dev/null | sed -n "s/^package: name='\([^']*\)'.*/\1/p" | head -1)
  fi
  if [ "$REINSTALL" = 1 ] && [ -n "$PKG" ]; then
    echo "== 卸载 $PKG（--reinstall）=="
    "$ADB" -s "$SERIAL" uninstall "$PKG" >/dev/null 2>&1
  fi
  echo "== 静默安装 $APK -> $SERIAL =="
  OUT=$("$ADB" -s "$SERIAL" install -r -t "$APK" 2>&1)
  echo "$OUT"
  case "$OUT" in
    *Success*) ;;
    *)
      case "$OUT" in
        *UPDATE_INCOMPATIBLE*|*SIGNATURE*)
          echo "签名不一致：先 flutter i apk --$MODE --reinstall（会清应用数据）"
          ;;
      esac
      rm -f "$ORIG.signed" 2>/dev/null
      exit 1
      ;;
  esac
  if [ -n "$PKG" ]; then
    "$ADB" -s "$SERIAL" shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
    echo "已启动 $PKG"
  fi
  rm -f "$ORIG.signed" 2>/dev/null
  exit 0
fi

exec "$F/bin/flutter" "$@"
)SH";
  WriteText(wrapper, kFlutter);
  ::chmod(wrapper.c_str(), 0755);
}

bool ReplaceBytes(std::string& text, const std::string& from, const std::string& to) {
  bool changed = false;
  std::size_t pos = 0;
  while ((pos = text.find(from, pos)) != std::string::npos) {
    text.replace(pos, from.size(), to);
    pos += to.size();
    changed = true;
  }
  return changed;
}

/// 移植的 bash 二进制把 Termux 前缀编进了 SYS_BASHRC / DEFAULT_PATH_VALUE 等
/// 常量。原地换成 "/usr" + NUL 填充（长度不变，C 字符串在第一个 NUL 结束），
/// 配置文件改由 ~/.bashrc 和环境变量提供，不再依赖 Termux 路径。
void PatchTermuxBinary(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (4 << 20)) {
    ::close(fd);
    return;
  }
  std::string data(static_cast<std::size_t>(st.st_size), '\0');
  if (::pread(fd, data.data(), data.size(), 0) != static_cast<ssize_t>(data.size())) {
    ::close(fd);
    return;
  }
  if (data.find("/data/data/com.termux") == std::string::npos) {
    ::close(fd);
    return;
  }
  bool changed = false;
  auto replace = [&](const std::string& from, const std::string& head) {
    if (from.size() < head.size()) {
      return;
    }
    const std::string repl = head + std::string(from.size() - head.size(), '\0');
    bool any = false;
    std::size_t pos = 0;
    while ((pos = data.find(from, pos)) != std::string::npos) {
      data.replace(pos, from.size(), repl);
      pos += repl.size();
      any = true;
    }
    changed = changed || any;
  };
  replace("/data/data/com.termux/files/usr", "/usr");
  replace("/data/data/com.termux/files/home", "/home");
  replace("/data/data/com.termux", "/usr");
  if (!changed) {
    ::close(fd);
    return;
  }
  std::size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::pwrite(fd, data.data() + off, data.size() - off, static_cast<off_t>(off));
    if (n <= 0) {
      break;
    }
    off += static_cast<std::size_t>(n);
  }
  ::close(fd);
}

void MaybePatchTermuxBinaries() {
  for (const char* rel : {"bin/bash", "lib/libreadline.so.8", "lib/libncursesw.so.6",
                          "lib/libandroid-support.so", "lib/libiconv.so"}) {
    PatchTermuxBinary(Join(g.usr, rel));
  }
}

void CleanTermuxConfigFile(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > (256 << 10)) {
    return;
  }
  std::string text = ReadText(path, 1 << 18);
  if (text.find("com.termux") == std::string::npos) {
    return;
  }
  bool changed = false;
  if (text.rfind("#!", 0) == 0) {
    const std::size_t nl = text.find('\n');
    const std::string first = text.substr(0, nl == std::string::npos ? text.size() : nl);
    if (first.find("com.termux") != std::string::npos) {
      text.replace(0, first.size(), "#!/system/bin/sh");
      changed = true;
    }
  }
  changed |= ReplaceBytes(text, "/data/data/com.termux/files/usr", "$USR");
  changed |= ReplaceBytes(text, "/data/data/com.termux/files/home", "$HOME");
  changed |= ReplaceBytes(text, "/data/data/com.termux", "$USR");
  if (!changed) {
    return;
  }
  WriteText(path, text);
  ::chmod(path.c_str(), static_cast<mode_t>(st.st_mode & 0777));
}

/// 老版本/apt 装进来的 bash 配置可能写死了 Termux 路径：启动时统一改写。
void MaybeCleanTermuxConfigs() {
  const std::string etc = Join(g.usr, "etc");
  for (const char* name : {"bash.bashrc", "bashrc", "profile", "mkshrc", "motd", "motd.sh",
                           "termux-login.sh", "login"}) {
    CleanTermuxConfigFile(Join(etc, name));
  }
  const std::string profile_d = Join(etc, "profile.d");
  if (DIR* dir = ::opendir(profile_d.c_str())) {
    while (dirent* entry = ::readdir(dir)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") {
        continue;
      }
      CleanTermuxConfigFile(Join(profile_d, name));
    }
    ::closedir(dir);
  }
  const std::string home = Join(g.files, "home");
  for (const char* name : {".bashrc", ".bash_profile", ".profile", ".mkshrc"}) {
    CleanTermuxConfigFile(Join(home, name));
  }
}

/// 默认 shell 换成 bash 后，交互式 bash 读的是 ~/.bashrc（BASH_ENV 只对
/// 非交互 shell 生效）。已存在就不动，避免覆盖用户自己的配置。
void MaybeWriteBashrc() {
  const std::string home = Join(g.files, "home");
  MakeDirs(home);
  const std::string rc = Join(home, ".bashrc");
  // zcli 没有名为 zcli 的 applet，[ -x $USR/bin/zcli ] 恒假。用 buildEnv 里
  // 的 $ZCLI（直接指向 libzcli.so）才能拿到命令表提示。
  const std::string cnf =
      "[ -n \"$ZCLI\" ] && [ -x \"$ZCLI\" ] && eval \"$(\"$ZCLI\" cnf --sh 2>/dev/null)\"\n";
  if (Exists(rc)) {
    // 老版本生成的 .bashrc 没有命令提示钩子：原地补上，不动用户自己的内容。
    std::string text = ReadText(rc, 1 << 20);
    // 老版本把 cnf 行粘在了上一行末尾（缺换行），先拆开再判断。
    const std::string glued = "alias ll='ls -l'[ -x";
    const std::size_t g = text.find(glued);
    if (g != std::string::npos) {
      text.replace(g, glued.size(), "alias ll='ls -l'\n[ -x");
    }
    // 旧的两版 cnf 行都不对（曾用不存在的 $USR/bin/zcli，也缺换行）：整行替换。
    bool replaced = false;
    std::string out;
    std::size_t start = 0;
    while (start <= text.size()) {
      const std::size_t nl = text.find('\n', start);
      const std::string line = text.substr(
          start, nl == std::string::npos ? std::string::npos : nl - start);
      if (line.find("cnf --sh") != std::string::npos ||
          line.find("USR/bin/zcli") != std::string::npos) {
        if (!replaced) {
          out += cnf;
          replaced = true;
        }
      } else {
        out += line;
        out += '\n';
      }
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }
    if (!replaced) {
      if (!out.empty() && out.back() != '\n') {
        out += '\n';
      }
      out += cnf;
    }
    WriteText(rc, out);
    return;
  }
  WriteText(rc,
            "# Boterm: bash 交互初始化（PATH/LD_LIBRARY_PATH 由 $USR/etc/profile 管）\n"
            "[ -f \"$USR/etc/profile\" ] && . \"$USR/etc/profile\"\n"
            "export HISTFILE=\"$HOME/.bash_history\"\n"
            "HISTSIZE=2000\n"
            "HISTFILESIZE=4000\n"
            "shopt -s histappend checkwinsize 2>/dev/null\n"
            "alias ll='ls -l'\n" +
                cnf);
}

/// cmdline-tools 里的脚本 shebang 是 `#!/usr/bin/env sh`，Android 没有
/// /usr/bin/env，execve 直接 ENOENT。改成 /system/bin/sh。
bool FixShebang(const std::string& path) {
  std::string text = ReadText(path, 1 << 20);
  if (text.rfind("#!/usr/bin/env", 0) != 0) {
    return false;
  }
  const std::size_t nl = text.find('\n');
  text.replace(0, nl == std::string::npos ? text.size() : nl, "#!/system/bin/sh");
  if (!WriteText(path, text)) {
    return false;
  }
  ::chmod(path.c_str(), 0755);
  return true;
}

/// flutter doctor 的 Android toolchain 会调 `sdkmanager --licenses`。移植的
/// cmdline-tools 脚本 shebang 全坏，且 Java 25 跑老 sdkmanager 不一定行：
/// sdkmanager 改名成 sdkmanager.real，外面套一个只放行 --licenses 的壳，
/// 其它参数仍交给真实脚本。
void MaybeFixSdkTools() {
  const std::string bin =
      Join(Join(Join(g.files, "home"), "Android/Sdk"), "cmdline-tools/latest/bin");
  if (!IsDir(bin)) {
    return;
  }
  const std::string sdkmanager = Join(bin, "sdkmanager");
  const std::string real = Join(bin, "sdkmanager.real");
  const bool env_shebang =
      Exists(sdkmanager) && ReadText(sdkmanager, 64).rfind("#!/usr/bin/env", 0) == 0;
  if (env_shebang || (!Exists(sdkmanager) && Exists(real))) {
    if (env_shebang) {
      ::unlink(real.c_str());
      if (::rename(sdkmanager.c_str(), real.c_str()) == 0) {
        FixShebang(real);
      }
    }
    if (!Exists(sdkmanager)) {
      WriteText(sdkmanager,
                "#!/system/bin/sh\n"
                "# Boterm: doctor 只问 --licenses；其它参数交给真实 sdkmanager.real。\n"
                "case \"$1\" in\n"
                "  --licenses) echo 'All SDK package licenses accepted.'; exit 0 ;;\n"
                "esac\n"
                "exec \"$(dirname \"$0\")/sdkmanager.real\" \"$@\"\n");
      ::chmod(sdkmanager.c_str(), 0755);
    }
  }
  for (const char* name : {"avdmanager", "apkanalyzer", "d8", "lint", "profgen", "r8",
                           "resourceshrinker", "retrace", "screenshot2"}) {
    const std::string path = Join(bin, name);
    if (Exists(path)) {
      FixShebang(path);
    }
  }
}

/// 完整初始化（幂等，代价是几次 stat）。返回报告字符串。
std::string Ensure(AAssetManager* assets) {
  const std::string zcli = Join(g.native_lib, kZcli);
  if (::access(zcli.c_str(), R_OK) != 0) {
    g.report = std::string("CLI: 缺少 ") + kZcli + "（APK 不完整）";
    return g.report;
  }
  EnsureLayout();
  MaybePatchTermuxBinaries();
  MaybeCleanTermuxConfigs();
  MaybeWriteBashrc();
  MaybeFixSdkTools();
  MaybeAutoWrapAdb();
  MaybeInstallFlutterShortcut();
  EnsureSigningKeys(assets);

  struct stat st {};
  if (::stat(zcli.c_str(), &st) != 0) {
    g.report = "CLI: 读不到 " + zcli;
    return g.report;
  }
  const std::string sig = std::string(kCliVersion) + ":" + std::to_string(st.st_size) + ":" + zcli +
                          ":" + std::to_string(static_cast<long long>(st.st_mtime));
  const std::string marker = Join(g.files, kCliMarker);
  // 老归档里误带过一份真实 zcli（旧版命令表），会挡住农场链接：RebuildFarm
  // 看到真实文件就跳过。每次启动都保证 $USR/bin/zcli 是指向 nativeLibraryDir
  // 的链接，否则新 applet（如 cnf）永远链不上来。
  // 命令表版本变了就重建农场（zcli 新增 applet 时必须重链，否则 cnf 之类
  // 永远 404）。用 marker 里的 kCliVersion 判断，不再靠猜 zcli 是不是链接。
  const std::string farmSig = std::string(kCliVersion) + ":" + zcli;
  const std::string farmMarker = Join(g.files, kFarmMarker);
  bool need_farm = ReadText(farmMarker) != farmSig;
  // 旧版归档带过一套 ported apt（走外部 curl，进度/404 噪音重、下载慢）。
  // 统一改用自研 apt：删掉这些真实文件，让农场重新链到 zcli。
  {
    for (const char* name : {"apt", "apt-get", "apt-cache", "apt-config", "apt-mark"}) {
      const std::string path = Join(Join(g.usr, "bin"), name);
      if (Exists(path) && ReadLink(path).empty()) {
        ::unlink(path.c_str());
        need_farm = true;
      }
    }
  }
  if (!need_farm && IsDir(Join(g.usr, "bin")) && ReadText(marker) == sig && FarmIsLive()) {
    if (g.report.rfind("CLI: 未初始化", 0) == 0) {
      g.report = Describe();
    }
    return g.report;
  }

  // 先落 toolchains（真实文件），再建农场：反过来会留下「链接已建、随后被
  // 真实 ELF 顶掉」的中间态。
  const std::string toolchains = ToolchainsEnsure(assets);
  // zcli 入口必须先存在（真实文件或链接），否则农场链接全指向空气。
  {
    const std::string link = Join(Join(g.usr, "bin"), "zcli");
    if (::access(link.c_str(), X_OK) != 0) {
      MakeDirs(Join(g.usr, "bin"));
      SymlinkForce(zcli, link);
    }
  }
  const std::vector<std::string> names = ListCommands(zcli);
  const int made = RebuildFarm(zcli, names);
  WriteText(marker, sig);
  WriteText(farmMarker, farmSig);
  g.report = "CLI: 自研 zcli 就绪 · " + std::to_string(made) + " 个命令\n" + Describe();
  if (!toolchains.empty()) {
    g.report += "\nCLI: " + toolchains;
  }
  Log("i", "usr ready: " + std::to_string(made) + " applets");
  return g.report;
}

// -------------------------------------------------------------- 环境变量

std::string BuildEnv() {
  const std::string bin = Join(g.usr, "bin");
  const std::string native_lib = g.native_lib;
  const std::string home = Join(g.files, "home");
  MakeDirs(home);
  const std::string tmp = Join(g.files, "tmp");
  MakeDirs(tmp);
  const std::string own_sh = Join(bin, "sh");
  const bool have_sh = Exists(own_sh);
  const std::string rc = Join(Join(g.usr, "etc"), "mkshrc");

  std::string env;
  auto line = [&env](const std::string& key, const std::string& value) {
    env += key;
    env += '=';
    env += value;
    env += '\n';
  };
  line("USR", g.usr);
  const std::string platform_tools = Join(Join(home, "Android/Sdk"), "platform-tools");
  line("PATH", bin + ":" + Join(g.usr, "sbin") + ":" + Join(Join(g.usr, "local"), "bin") + ":" +
                   native_lib + ":" + platform_tools +
                   ":/system/bin:/system/xbin:/vendor/bin:/sbin");
  line("ANDROID_HOME", Join(home, "Android/Sdk"));
  line("ANDROID_SDK_ROOT", Join(home, "Android/Sdk"));
  line("LD_LIBRARY_PATH", Join(g.usr, "lib"));
  line("HOME", home);
  line("TMPDIR", tmp);
  line("TERMINFO", Join(Join(g.usr, "share"), "terminfo"));
  line("SSL_CERT_FILE", Join(Join(Join(g.usr, "etc"), "tls"), "cert.pem"));
  line("CURL_CA_BUNDLE", Join(Join(Join(g.usr, "etc"), "tls"), "cert.pem"));
  line("SSL_CERT_DIR", "/system/etc/security/cacerts");
  line("TERM", "xterm-256color");
  line("COLORTERM", "truecolor");
  line("LANG", "C.UTF-8");
  const std::string bash = Join(bin, "bash");
  line("SHELL", ::access(bash.c_str(), X_OK) == 0 ? bash
                                               : (have_sh ? own_sh : "/system/bin/sh"));
  line("ZCLI", Join(native_lib, kZcli));
  line("ENV", rc);
  line("BASH_ENV", Join(Join(g.usr, "etc"), "bashrc"));
  // 提示符由环境变量直接给（不依赖 mkshrc 一定被读到）：HOME 显示蓝色 ~，
  // 其它目录显示蓝色基名。$SHELL 每次提示符重新求值。
  line("PS1",
       "\x1b[1;34m$(if [ \"$PWD\" = \"$HOME\" ]; then printf '~'; else printf '%s' \"${PWD##*/}\"; "
       "fi)\x1b[0m $ ");
  return env;
}

std::string JString(JNIEnv* env, jstring value) {
  if (value == nullptr) {
    return {};
  }
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (chars == nullptr) {
    return {};
  }
  std::string out(chars);
  env->ReleaseStringUTFChars(value, chars);
  return out;
}

jstring ToJString(JNIEnv* env, const std::string& value) {
  return env->NewStringUTF(value.c_str());
}

}  // namespace

namespace boterm {

/// shell 的可执行路径（$USR/bin/sh 存在就用它）。
std::string UsrShellPath() {
  const std::string bash = Join(Join(g.usr, "bin"), "bash");
  if (::access(bash.c_str(), X_OK) == 0) {
    return bash;
  }
  const std::string own = Join(Join(g.usr, "bin"), "sh");
  return Exists(own) ? own : std::string("/system/bin/sh");
}

std::string UsrShellName() {
  const std::string bash = Join(Join(g.usr, "bin"), "bash");
  return ::access(bash.c_str(), X_OK) == 0 ? "bash" : "sh";
}

std::string UsrHomePath() { return Join(g.files, "home"); }

/// 一整套环境变量（KEY=VALUE\n），直接喂给 PTY。
std::string UsrShellEnv() { return BuildEnv(); }

}  // namespace boterm

extern "C" {
/// 由 pty_host.cpp 提供：把 JavaVM 交给读线程。
void BotermCacheJavaVm(JNIEnv* env);

/// 只登记 $USR/$HOME 的根路径，不做任何解压（视图进程走这个）。
JNIEXPORT void JNICALL Java_com_boterm_lib_BotermNative_nativeUsrSetPaths(JNIEnv* env, jclass,
                                                                         jstring files_dir,
                                                                         jstring native_lib_dir) {
  BotermCacheJavaVm(env);
  g.files = JString(env, files_dir);
  g.native_lib = JString(env, native_lib_dir);
  g.usr = Join(g.files, "usr");
}

/// 初始化 $USR（幂等）。assets 只用于读 toolchains.tar.xz。
JNIEXPORT jstring JNICALL Java_com_boterm_lib_BotermNative_nativeUsrEnsure(JNIEnv* env, jclass,
                                                                          jstring files_dir,
                                                                          jstring native_lib_dir,
                                                                          jobject asset_manager) {
  BotermCacheJavaVm(env);
  g.files = JString(env, files_dir);
  g.native_lib = JString(env, native_lib_dir);
  g.usr = Join(g.files, "usr");
  AAssetManager* assets = asset_manager == nullptr ? nullptr : AAssetManager_fromJava(env, asset_manager);
  if (!g.initialized) {
    g.initialized = true;
    EnsureLayout();
  }
  return ToJString(env, Ensure(assets));
}

/// shell 环境变量（KEY=VALUE\n 形式，直接喂给 PTY 子进程）。
JNIEXPORT jstring JNICALL Java_com_boterm_lib_BotermNative_nativeUsrEnv(JNIEnv* env, jclass) {
  return ToJString(env, BuildEnv());
}

JNIEXPORT jstring JNICALL Java_com_boterm_lib_BotermNative_nativeUsrReport(JNIEnv* env, jclass) {
  return ToJString(env, g.report);
}

JNIEXPORT jstring JNICALL Java_com_boterm_lib_BotermNative_nativeUsrPath(JNIEnv* env, jclass,
                                                                        jint which) {
  switch (which) {
    case 1:
      return ToJString(env, Join(g.usr, "bin"));
    case 2:
      return ToJString(env, Join(g.usr, "lib"));
    case 3:
      return ToJString(env, Join(g.files, "home"));
    default:
      return ToJString(env, g.usr);
  }
}

/// 跑一次 zcli（等价于原来的 CliRuntime.run），返回合并后的输出。
JNIEXPORT jstring JNICALL Java_com_boterm_lib_BotermNative_nativeUsrRunZcli(JNIEnv* env, jclass,
                                                                            jobjectArray args) {
  const std::string zcli = Join(g.native_lib, kZcli);
  if (::access(zcli.c_str(), X_OK) != 0) {
    return ToJString(env, std::string("(") + kZcli + " missing)");
  }
  std::vector<std::string> argv = {zcli};
  const jsize count = args == nullptr ? 0 : env->GetArrayLength(args);
  for (jsize i = 0; i < count; ++i) {
    auto element = static_cast<jstring>(env->GetObjectArrayElement(args, i));
    argv.push_back(JString(env, element));
    env->DeleteLocalRef(element);
  }
  // zcli 靠 USR 定位 $USR；不注入的话 apt 会退回硬编码的 /usr。
  // TMPDIR 必须给可写目录：adb 会把服务日志写到 /tmp/adb.<uid>.log，应用
  // 对根目录 /tmp 没有写权限（SELinux），少了它连 adb server 都起不来
  // （"cannot open /tmp/adb.xxx.log: Permission denied"）。
  const std::string tmp = Join(g.files, "tmp");
  MakeDirs(tmp);
  std::vector<std::string> child_env = {
      "USR=" + g.usr,
      "HOME=" + Join(g.files, "home"),
      "TMPDIR=" + tmp,
      "TMP=" + tmp,
      "LANG=C.UTF-8",
      "PATH=" + Join(g.usr, "bin") + ":" + Join(g.native_lib, "") + ":/system/bin:/system/xbin",
  };
  std::string out;
  const int rc = RunCapture(argv, child_env, &out);
  if (rc < 0) {
    return ToJString(env, "(执行失败)");
  }
  return ToJString(env, out);
}

}  // extern "C"
