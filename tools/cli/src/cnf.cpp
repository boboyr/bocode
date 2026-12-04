// cnf.cpp - "命令没装" 的提示（Termux 的 command-not-found 体验）
//
// mksh R59 不支持 command_not_found_handle（实测钩子不触发），所以这里生成
// 一组 shell 函数由 $USR/etc/mkshrc 通过 ENV 加载。用函数而不是在 bin/ 里放
// 占位可执行文件，是为了不让脚本里的 `command -v go` 变成假阳性：函数只在
// 交互式 shell 里定义，`sh -c` 起的非交互 shell 完全不受影响。
//
// 每个函数先 `whence -p` 查 PATH 上有没有真实二进制：有就直接 exec，
// 这样在同一个会话里 `pkg install golang` 之后立刻 `go` 就能用，
// 不会继续被提示挡住。
#include "common.h"

#include <cctype>
#include <string>
#include <vector>

namespace zc {
namespace {

struct Hint {
  const char* cmd;
  const char* pkg;
};

// 命令 → 软件包。仓库里现在只有 golang / boterm-doctor，但表按“用户会敲的
// 常见开发命令”写全，换源之后同一份提示就直接生效。
const Hint kHints[] = {
    {"go", "golang"}, {"gofmt", "golang"}, {"gopls", "golang"},
    {"python", "python"}, {"python3", "python"}, {"pip", "python-pip"},
    {"pip3", "python-pip"}, {"node", "nodejs"}, {"npm", "nodejs"},
    {"npx", "nodejs"}, {"yarn", "nodejs"}, {"git", "git"}, {"vim", "vim"},
    {"vi", "vim"}, {"nvim", "neovim"}, {"nano", "nano"}, {"emacs", "emacs"},
    {"rg", "ripgrep"}, {"fd", "fd"}, {"jq", "jq"}, {"yq", "yq"},
    {"make", "make"}, {"cmake", "cmake"}, {"ninja", "ninja"},
    {"gcc", "clang"}, {"g++", "clang"}, {"cc", "clang"}, {"c++", "clang"},
    {"ld", "binutils"}, {"ar", "binutils"}, {"nm", "binutils"},
    {"objdump", "binutils"}, {"strip", "binutils"},
    {"ssh", "openssh"}, {"scp", "openssh"}, {"sftp", "openssh"},
    {"ssh-keygen", "openssh"}, {"tmux", "tmux"}, {"screen", "screen"},
    {"rsync", "rsync"}, {"curl", "curl"}, {"wget", "wget"},
    {"sqlite3", "sqlite"}, {"7z", "p7zip"}, {"unrar", "unrar"},
    {"openssl", "openssl"}, {"java", "openjdk-17"}, {"javac", "openjdk-17"},
    {"jar", "openjdk-17"}, {"mvn", "maven"}, {"gradle", "gradle"},
    {"kotlin", "kotlin"}, {"dart", "dart"}, {"flutter", "flutter"},
    {"ruby", "ruby"}, {"gem", "ruby"}, {"php", "php"}, {"lua", "lua"},
    {"dotnet", "dotnet"}, {"cargo", "rust"}, {"rustc", "rust"},
    {"rustup", "rust"}, {"ffmpeg", "ffmpeg"}, {"ffprobe", "ffmpeg"},
    {"convert", "imagemagick"}, {"magick", "imagemagick"},
    {"dot", "graphviz"}, {"gnuplot", "gnuplot"}, {"docker", "docker"},
    {"kubectl", "kubectl"}, {"htop", "htop"}, {"btop", "btop"},
    {"nc", "netcat-tools"}, {"telnet", "netcat-tools"},
    {"dig", "dnsutils"}, {"nslookup", "dnsutils"}, {"traceroute", "traceroute"},
    {"man", "man"}, {"patch", "patch"}, {"watch", "coreutils"},
    {"netstat", "net-tools"}, {"ifconfig", "net-tools"},
};

const char* package_for(const std::string& cmd) {
  for (const auto& h : kHints)
    if (cmd == h.cmd) return h.pkg;
  return nullptr;
}

// zcli 自己实现的命令绝不生成函数，否则会把内置 applet 提示成“没装”。
bool is_applet(const std::string& cmd) { return find_command(cmd) != nullptr; }

// mksh 的函数名只能是 [A-Za-z_][A-Za-z0-9_]*；g++ / c++ / 7z 这类不是，
// 硬写 `g++() {...}` 会在 shell 启动时抛 "sh: g++(): inaccessible or not found"。
bool valid_sh_name(const std::string& s) {
  if (s.empty()) return false;
  unsigned char c0 = (unsigned char)s[0];
  if (!(std::isalpha(c0) || c0 == '_')) return false;
  for (char c : s) {
    unsigned char u = (unsigned char)c;
    if (!(std::isalnum(u) || c == '_')) return false;
  }
  return true;
}

}  // namespace

/** 命令名 → 软件包名；apt 用它把 `apt install go` 纠正成 golang。 */
const char* cnf_package_for(const std::string& cmd) {
  if (find_command(cmd) != nullptr) return nullptr;
  return package_for(cmd);
}

namespace {

int emit_sh(void) {
  // bash：原生支持 command_not_found_handle，比逐个定义函数更可靠
  // （别名在非交互/脚本里不展开，函数还会挡住 `command -v` 的判断）。
  wrln("if [ -n \"$BASH_VERSION\" ]; then");
  wrln("  command_not_found_handle() {");
  wrln("    __b_cmd=$1; shift");
  wrln("    case \"$__b_cmd\" in");
  for (const auto& h : kHints) {
    if (is_applet(h.cmd)) continue;
    wrln("      " + std::string(h.cmd) + ") echo \"The program '$__b_cmd' is not installed. To install it, run:\" >&2;"
         " echo '  pkg install " + h.pkg + "' >&2; return 127 ;;");
  }
  wrln("      *) echo \"bash: $__b_cmd: command not found\" >&2;");
  wrln("         echo \"Try 'apt search $__b_cmd'.\" >&2; return 127 ;;");
  wrln("    esac");
  wrln("  }");
  wrln("else");
  // mksh（$USR/bin/sh）：不支持 command_not_found_handle，继续用函数 + whence。
  wrln("__boterm_cnf() {");
  wrln("  __b_cmd=$1; __b_pkg=$2; shift 2");
  wrln("  __b_p=$(whence -p \"$__b_cmd\" 2>/dev/null) && { \"$__b_p\" \"$@\"; return $?; }");
  wrln("  echo \"The program '$__b_cmd' is not installed. To install it, run:\" >&2");
  wrln("  echo \"  pkg install $__b_pkg\" >&2");
  wrln("  return 127;");
  wrln("}");
  for (const auto& h : kHints) {
    std::string c = h.cmd;
    if (is_applet(c)) continue;
    if (valid_sh_name(c)) {
      wrln(c + "() { __boterm_cnf " + c + " " + h.pkg + " \"$@\"; }");
    } else {
      // g++ / c++ / 7z：函数名不合法，但别名可以带这些字符
      wrln("alias '" + c + "=__boterm_cnf " + c + " " + h.pkg + "'");
    }
  }
  wrln("fi");
  return 0;
}

int cmd_cnf(const Args& a) {
  if (!a.empty() && (a[0] == "--sh" || a[0] == "--mkshrc")) return emit_sh();
  if (!a.empty() && a[0] == "--list") {
    for (const auto& h : kHints)
      if (!is_applet(h.cmd)) wrln(std::string(h.cmd) + "\t" + h.pkg);
    return 0;
  }
  if (a.empty()) {
    err("用法: cnf --sh | cnf <命令>");
    return 2;
  }
  std::string c = a[0];
  if (is_applet(c)) return 0;  // 内置命令，不该走到这里
  const char* pkg = package_for(c);
  err2("The program '" + c + "' is not installed.",
       pkg ? std::string("To install it, run: pkg install ") + pkg
           : "It is not in the package index either; try 'apt search " + c +
                 "'.");
  return 127;
}

}  // namespace

ZC_CMD("cnf", cmd_cnf, "command-not-found hints (cnf --sh prints shell functions)");

}  // namespace zc
