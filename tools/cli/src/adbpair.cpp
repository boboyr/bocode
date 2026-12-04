// adb-pair: pair this device's own ADB over Android wireless debugging.
//
// Android 11+ 的“无线调试”本身就提供 adb 配对服务（TLS + 6 位配对码），
// 配对只需要普通应用权限：用户点开“使用配对码配对设备”，把码告诉我们。
// 这里不做任何提权，也不需要 Shizuku：用 android-sdk 自带的 adb 客户端
// 走 mDNS 找到本机广播的 _adb-tls-pairing / _adb-tls-connect 端口，
// 再执行 adb pair / adb connect。之后 flutter 的 install/run 就能看到
// 本机设备，直接打包并安装 APK。
#include "common.h"

#include <ctype.h>
#include <unistd.h>
#include <sys/wait.h>

namespace {

std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
  return s.substr(a, b - a);
}

bool all_digits(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (!isdigit(static_cast<unsigned char>(c))) return false;
  return true;
}

std::string shell_quote(const std::string& s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'')
      out += "'\\''";
    else
      out += c;
  }
  return out + "'";
}

bool is_exec(const std::string& p) {
  return !p.empty() && ::access(p.c_str(), X_OK) == 0;
}

std::string find_adb() {
  const char* envs[] = {"ANDROID_HOME", "ANDROID_SDK_ROOT"};
  for (const char* e : envs) {
    const char* v = std::getenv(e);
    if (v && *v) {
      std::string p = std::string(v) + "/platform-tools/adb";
      if (is_exec(p)) return p;
    }
  }
  const char* home = std::getenv("HOME");
  if (home && *home) {
    std::string p = std::string(home) + "/Android/Sdk/platform-tools/adb";
    if (is_exec(p)) return p;
  }
  const char* usr = std::getenv("USR");
  if (usr && *usr) {
    // android-sdk 包默认装到 $USR/home/Android/Sdk；也有 $USR/opt/android-sdk 的历史布局
    std::string p = std::string(usr) + "/home/Android/Sdk/platform-tools/adb";
    if (is_exec(p)) return p;
    p = std::string(usr) + "/opt/android-sdk/platform-tools/adb";
    if (is_exec(p)) return p;
    p = std::string(usr) + "/bin/adb";
    if (is_exec(p)) return p;
  }
  // Fall back to PATH.
  const char* path = std::getenv("PATH");
  if (path) {
    for (const auto& dir : zc::split(path, ':')) {
      if (dir.empty()) continue;
      std::string p = zc::join_path(dir, "adb");
      if (is_exec(p)) return p;
    }
  }
  return "";
}

// Runs `cmd` through /system/bin/sh, optionally capturing/echoing output.
int sh(const std::string& cmd, std::string* out = nullptr, bool echo = false) {
  std::string full = cmd + " 2>&1";
  FILE* p = ::popen(full.c_str(), "r");
  if (!p) return 127;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) {
    if (out) out->append(buf, n);
    if (echo) std::fwrite(buf, 1, n, stdout);
  }
  if (out) out->push_back('\n');
  int st = ::pclose(p);
  if (st == -1) return 127;
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  return 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

std::string prompt(const char* msg) {
  std::fputs(msg, stdout);
  std::fflush(stdout);
  char line[256];
  if (!std::fgets(line, sizeof(line), stdin)) return "";
  return trim(line);
}

// One mDNS result line looks like:
//   adb-XXXX _adb-tls-pairing._tcp 192.168.1.5:36253
// We take the last whitespace-separated token as the host:port.
std::string last_token(const std::string& line) {
  std::string tok, last;
  for (char c : line) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!tok.empty()) {
        last = tok;
        tok.clear();
      }
    } else {
      tok += c;
    }
  }
  if (!tok.empty()) last = tok;
  return last;
}

struct MdnsPorts {
  std::vector<std::string> pair;     // _adb-tls-pairing._tcp
  std::vector<std::string> connect;  // _adb-tls-connect._tcp
};

void push_unique(std::vector<std::string>& list, const std::string& value) {
  if (value.empty()) return;
  for (const auto& have : list) {
    if (have == value) return;
  }
  list.push_back(value);
}

MdnsPorts parse_mdns(const std::string& out) {
  MdnsPorts r;
  for (const auto& line : zc::split(out, '\n')) {
    if (line.find("_adb-tls-pairing._tcp") != std::string::npos) {
      push_unique(r.pair, last_token(line));
    } else if (line.find("_adb-tls-connect._tcp") != std::string::npos) {
      push_unique(r.connect, last_token(line));
    }
  }
  return r;
}

bool valid_addr(const std::string& s) {
  return !s.empty() && s.find(':') != std::string::npos &&
         s.find(':') > 0 && s.find(':') + 1 < s.size();
}

// 本机配对 / 本机 connect 走 127.0.0.1（Shizuku 同款）：mDNS 解析出来的
// 地址经常只有 IPv6，而且 LAN 地址在 VPN / 双栈环境下不一定可达。
std::string loopback_of(const std::string& addr) {
  const std::size_t colon = addr.rfind(':');
  if (colon == std::string::npos || colon + 1 >= addr.size()) return std::string();
  const std::string port = addr.substr(colon + 1);
  if (!all_digits(port)) return std::string();
  return "127.0.0.1:" + port;
}

}  // namespace

int adbpair_main(const zc::Args& a) {
  // --pair-addr/--code/--connect-addr/--mdns-wait/--no-open-settings：
  // Boterm 通知栏流程用（Java 侧发现配对服务后把地址和码传进来），
  // 不带 --code 时保持原来的终端交互模式。
  std::string pair_addr;
  std::string code;
  std::string connect_addr;
  int mdns_wait = 90;
  bool open_settings = true;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const std::string& arg = a[static_cast<std::size_t>(i)];
    auto value = [&](const char* name) -> std::string {
      if (i + 1 >= a.size()) {
        zc::err(std::string("缺少参数值：") + name);
        return std::string();
      }
      return a[++i];
    };
    if (arg == "--pair-addr") {
      pair_addr = value("--pair-addr");
    } else if (arg == "--code") {
      code = value("--code");
    } else if (arg == "--connect-addr") {
      connect_addr = value("--connect-addr");
    } else if (arg == "--mdns-wait") {
      long long seconds = 0;
      const std::string raw = value("--mdns-wait");
      if (!zc::parse_ll(raw, seconds) || seconds < 0 || seconds > 600) {
        zc::err("--mdns-wait 需要 0..600 的秒数");
        return 2;
      }
      mdns_wait = static_cast<int>(seconds);
    } else if (arg == "--no-open-settings") {
      open_settings = false;
    } else {
      zc::err("未知参数：" + arg);
      zc::err("用法：adb-pair [--pair-addr IP:PORT] [--code 123456] "
              "[--connect-addr IP:PORT] [--mdns-wait 秒] [--no-open-settings]");
      return 2;
    }
  }
  const bool non_interactive = !code.empty();

  const std::string adb = find_adb();
  zc::wrln("== ADB 本机配对（无线调试，无需 Shizuku）==");
  if (adb.empty()) {
    zc::err("未找到 adb：请先 `apt install android-sdk`（含 platform-tools），"
            "或设置 ANDROID_HOME 指向 SDK");
    return 1;
  }
  zc::wrln("adb: " + adb);
  if (!non_interactive) {
    zc::wrln("步骤：");
    zc::wrln("  1. 打开 设置 → 开发者选项 → 无线调试（需已开启）");
    zc::wrln("  2. 点「使用配对码配对设备」，保持对话框打开");
    zc::wrln("  3. 回到 Boterm，按提示输入屏幕上的 6 位配对码");
    zc::wrln("");
  }
  sh(shell_quote(adb) + " start-server", nullptr, false);
  if (open_settings) {
    // 顺手把开发者选项打开；失败也不影响手动操作。
    sh("am start -a android.settings.APPLICATION_DEVELOPMENT_SETTINGS", nullptr, false);
  }

  MdnsPorts ports;
  // 配对服务只在「使用配对码配对设备」对话框前台时广播，且每开一次端口都会变。
  // 上层（Boterm 通知栏）传来的地址可能已经过期：这里扫 mDNS 拿当前端口优先，
  // 扫不到（或 --mdns-wait 0 跳过扫描）才用传进来的地址兜底。
  std::vector<std::string> mdns_pair;  // 本轮 mDNS 扫到的（新鲜）
  auto add_mdns_pair = [&](const std::string& addr) {
    if (valid_addr(addr)) push_unique(mdns_pair, addr);
  };
  auto scan_mdns = [&] {
    std::string out;
    if (sh(shell_quote(adb) + " mdns services", &out) != 0) return;
    ports = parse_mdns(out);
    for (const auto& addr : ports.pair) add_mdns_pair(addr);
  };
  if (mdns_wait > 0) {
    scan_mdns();
    if (mdns_pair.empty()) {
      zc::wrln("等待无线调试配对服务（最长 " + std::to_string(mdns_wait) +
               " 秒，请先点开配对对话框）...");
      for (int i = 0; i < mdns_wait; ++i) {
        scan_mdns();
        if (!mdns_pair.empty()) break;
        if (!non_interactive && i % 5 == 0) {
          zc::wr(".");
          zc::flush_out();
        }
        ::sleep(1);
      }
      if (!non_interactive) zc::wrln("");
    }
  }
  std::vector<std::string> pair_addrs = mdns_pair;
  auto add_pair_addr = [&](const std::string& addr) {
    if (!valid_addr(addr)) return;
    for (const auto& have : pair_addrs) {
      if (have == addr) return;
    }
    pair_addrs.push_back(addr);
  };
  // 上层传来的地址无条件兜底登记：通知栏流程在地址都已知时用
  // --mdns-wait 0 跳过扫描，旧逻辑会把它丢掉。
  if (!pair_addr.empty()) add_pair_addr(pair_addr);

  if (pair_addrs.empty() && !non_interactive) {
    zc::wrln("mDNS 未发现配对服务，请从配对对话框抄下「IP:端口」。");
    add_pair_addr(prompt("配对地址 (IP:端口): "));
  }
  if (pair_addrs.empty()) {
    zc::err("没有有效的配对地址（配对对话框是否还开着？）");
    return 1;
  }
  zc::wrln("PAIR_ADDR " + pair_addrs.front());

  if (code.empty()) code = prompt("配对码(6位): ");
  if (code.size() != 6 || !all_digits(code)) {
    zc::err("配对码必须是 6 位数字");
    return 1;
  }

  // 每个地址都先试 loopback（本机配对最稳），再试原地址；全部失败才算失败。
  std::vector<std::string> pair_candidates;
  for (const auto& addr : pair_addrs) {
    const std::string loop = loopback_of(addr);
    if (!loop.empty()) pair_candidates.push_back(loop);
    if (addr != loop) pair_candidates.push_back(addr);
  }

  std::string paired_addr;
  bool pair_ok = false;
  for (const auto& candidate : pair_candidates) {
    zc::wrln("== adb pair " + candidate + " ******");
    std::string out;
    int rc = sh(shell_quote(adb) + " pair " + shell_quote(candidate) + " " + code, &out, true);
    if (out.find("Successfully paired") != std::string::npos) {
      paired_addr = candidate;
      pair_ok = true;
      break;
    }
    if (rc != 0) zc::wrln("(rc=" + std::to_string(rc) + ")");
  }
  if (!pair_ok) {
    zc::err("配对失败（配对码/端口是否已过期？重新打开配对对话框再试）");
    return 1;
  }
  zc::wrln("PAIR_OK " + paired_addr);

  // 连接端口同样可能有多条广播记录：扫描结果 + 传入地址都作为候选。
  std::vector<std::string> connect_addrs;
  scan_mdns();
  for (const auto& addr : ports.connect) push_unique(connect_addrs, addr);
  if (!connect_addr.empty()) push_unique(connect_addrs, connect_addr);
  if (connect_addrs.empty() && !non_interactive) {
    zc::wrln("mDNS 未发现连接端口，请从「无线调试」主页面抄下 IP:端口。");
    push_unique(connect_addrs, prompt("连接地址 (IP:端口): "));
  }
  if (connect_addrs.empty()) {
    zc::wrln("CONNECT_SKIP 配对已成功，但没发现无线调试的连接端口");
    return 0;
  }

  std::vector<std::string> connect_candidates;
  for (const auto& addr : connect_addrs) {
    const std::string loop = loopback_of(addr);
    if (!loop.empty()) push_unique(connect_candidates, loop);
    if (addr != loop) push_unique(connect_candidates, addr);
  }

  std::string connected_addr;
  for (const auto& candidate : connect_candidates) {
    zc::wrln("== adb connect " + candidate);
    std::string out;
    sh(shell_quote(adb) + " connect " + shell_quote(candidate), &out, true);
    if (out.find("connected to") != std::string::npos ||
        out.find("already connected") != std::string::npos) {
      connected_addr = candidate;
      break;
    }
  }
  zc::wrln("");
  zc::wrln("== adb devices");
  sh(shell_quote(adb) + " devices -l", nullptr, true);
  if (connected_addr.empty()) {
    zc::wrln("CONNECT_FAIL " + connect_addrs.front());
    return 3;
  }
  zc::wrln("CONNECT_OK " + connected_addr);
  zc::wrln("");
  zc::wrln("完成。现在可以直接:");
  zc::wrln("  flutter install -d " + connected_addr);
  zc::wrln("  flutter run -d " + connected_addr);
  return 0;
}

ZC_CMD("adb-pair", adbpair_main,
       "pair this device's own ADB via wireless debugging (no Shizuku)");