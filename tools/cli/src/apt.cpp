// apt.cpp - Linux 风格的包管理（zcli 的一部分）。
//
// 设计要点（与 Termux 的 pkg/apt 完全不同）：
//   * 安装根目录只来自环境变量 $USR（等价于 Linux 的 /usr），
//     由终端 App 设为自己的私有目录；源码里没有任何 App/Termux 私有路径。
//   * 目录布局完全照 Linux：
//       $USR/bin  $USR/lib  $USR/share  $USR/etc/apt/sources.list
//       $USR/var/lib/apt/lists/*_Packages
//       $USR/var/lib/dpkg/status + info/<pkg>.list
//       $USR/var/cache/apt/archives/*.deb
//   * 仓库 .deb 里若带任何 ".../usr/..." 前缀，统一把 usr 之后的相对路径
//     映射进 $USR（即 Linux 安装语义），绝不保留原包的前缀目录结构。
//   * 索引/包体解压用 zcodec.cpp（从上游源码编译的 zlib/liblzma/libzstd）。
//
// 支持：apt / apt-get update|install|remove|purge|list|search|show|clean
//       apt-cache show|search|policy|depends|pkgnames
//       pkg install|remove|search|show（兼容老习惯，内部仍走 $USR）
//       dpkg -i|-l|-L|-r|-S
#include "common.h"
#include "zcodec.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ctime>

namespace {

// ------------------------------------------------------------------ 路径与配置
std::string usr_root() {
  const char* u = std::getenv("USR");
  if (u && *u) return u;
  // 没有 $USR 时，把 $HOME 的同级 usr 目录当作 Linux /usr；再退回 /usr。
  // 所有安装路径都由环境决定，源码里不写死任何 App 私有目录。
  const char* h = std::getenv("HOME");
  if (h && *h) {
    std::string home(h);
    if (home.size() >= 5 && home.compare(home.size() - 5, 5, "/home") == 0)
      return home.substr(0, home.size() - 5) + "/usr";
    return home + "/usr";
  }
  return "/usr";
}

std::string p(const std::string& rel) { return zc::join_path(usr_root(), rel); }

std::string host_arch() {
#if defined(__aarch64__)
  return "aarch64";
#elif defined(__x86_64__) || defined(__amd64__)
  return "x86_64";
#elif defined(__arm__)
  return "arm";
#elif defined(__i386__)
  return "i686";
#else
  return "all";
#endif
}

void ensure_dirs() {
  zc::mkdir_p(p("bin"));
  zc::mkdir_p(p("lib"));
  zc::mkdir_p(p("etc/apt/sources.list.d"));
  zc::mkdir_p(p("var/lib/apt/lists"));
  zc::mkdir_p(p("var/lib/dpkg/info"));
  zc::mkdir_p(p("var/cache/apt/archives"));
  zc::mkdir_p(p("share"));
}

// Boterm 自己的软件仓库（阿里云 ECS + nginx，/srv/boterm-apt）。
// 不再默认用 Termux 的源：仓库里是移植产物与工具链包，索引布局与本 apt 对齐。
const char* kDefaultRepo = "https://botr.top/apt";

// 同一个仓库的其它入口（证书失效或 DNS 不通时用明文 IP 入口），
// 只有默认仓库才会走这份回退表——用户自换的源绝不回退，避免装错包。
const char* kRepoAlternates[] = {
    "https://botr.top/apt",
    "http://47.86.30.235/apt",
};

const char* kDefaultSources =
    "# Boterm: Linux-like layout. $USR is the app private /usr.\n"
    "# 默认仓库是 Boterm 自有源（ECS/nginx）。换源：apt -repo <仓库地址>\n"
    "# TLS 由 zcli 内置（mbedTLS + 系统信任库），https 源直接可用。\n"
    "deb https://botr.top/apt stable main\n"
    "# deb http://47.86.30.235/apt stable main\n"
    "# deb https://mirrors.tuna.tsinghua.edu.cn/termux/apt/termux-main stable main\n";

std::vector<std::string> mirror_candidates(const std::string& uri) {
  std::vector<std::string> out;
  out.push_back(uri);
  bool is_ours = false;
  for (const char* m : kRepoAlternates)
    if (uri == m) { is_ours = true; break; }
  if (!is_ours) return out;  // 用户自换的源：只用它自己，失败就报错
  for (const char* m : kRepoAlternates)
    if (std::find(out.begin(), out.end(), std::string(m)) == out.end())
      out.push_back(m);
  return out;
}

// apt -repo 用：规范化仓库地址（补 scheme、去尾部斜杠）。
std::string normalize_repo(const std::string& in) {
  std::string s = zc::trim(in);
  if (s.empty()) return s;
  if (s.find("://") == std::string::npos) s = "https://" + s;
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

// 写入唯一一条 deb 行；同时清掉旧源的索引，避免 apt install 拿旧仓库的
// Filename/SHA256 去新地址取包。（set_repo / show_repo 在 lists_dir 之后定义。）

std::string sources_file() {
  std::string f = p("etc/apt/sources.list");
  if (!zc::path_exists(f)) zc::write_all(f, kDefaultSources);
  return f;
}

struct Source {
  std::string uri, dist;
  std::vector<std::string> comps;
};

std::vector<Source> read_sources() {
  bool ok = false;
  std::vector<std::string> lines = zc::read_lines(sources_file(), ok);
  std::vector<Source> out;
  if (!ok) return out;
  for (auto l : lines) {
    std::string s = zc::trim(l);
    if (s.empty() || s[0] == '#') continue;
    auto v = zc::split_ws(s);
    if (v.size() < 4 || v[0] != "deb") continue;
    Source src;
    src.uri = v[1];
    while (!src.uri.empty() && src.uri.back() == '/') src.uri.pop_back();
    src.dist = v[2];
    for (size_t i = 3; i < v.size(); i++) {
      if (!v[i].empty() && v[i][0] != '[') src.comps.push_back(v[i]);
    }
    out.push_back(src);
  }
  return out;
}

// --------------------------------------------------------------------- SHA-256
struct Sha256 {
  uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  uint64_t bits = 0;
  unsigned char buf[64]{};
  size_t blen = 0;
  static const uint32_t K[64];

  static uint32_t rr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const unsigned char* b) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = (uint32_t(b[4 * i]) << 24) | (uint32_t(b[4 * i + 1]) << 16) |
             (uint32_t(b[4 * i + 2]) << 8) | uint32_t(b[4 * i + 3]);
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = rr(w[i - 15], 7) ^ rr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rr(w[i - 2], 17) ^ rr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b2 = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
      uint32_t S1 = rr(e, 6) ^ rr(e, 11) ^ rr(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = hh + S1 + ch + K[i] + w[i];
      uint32_t S0 = rr(a, 2) ^ rr(a, 13) ^ rr(a, 22);
      uint32_t mj = (a & b2) ^ (a & c) ^ (b2 & c);
      uint32_t t2 = S0 + mj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b2; b2 = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b2; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  void update(const void* data, size_t n) {
    const unsigned char* s = static_cast<const unsigned char*>(data);
    bits += uint64_t(n) * 8;
    while (n) {
      size_t take = std::min(n, size_t(64) - blen);
      std::memcpy(buf + blen, s, take);
      blen += take; s += take; n -= take;
      if (blen == 64) { block(buf); blen = 0; }
    }
  }
  std::string hex() {
    uint64_t total = bits;
    unsigned char pad = 0x80;
    update(&pad, 1);
    unsigned char z = 0;
    while (blen != 56) update(&z, 1);
    unsigned char len8[8];
    for (int i = 0; i < 8; i++) len8[i] = (unsigned char)(total >> (56 - 8 * i));
    // 直接补长度，避免再改 bits
    std::memcpy(buf + blen, len8, 8);
    block(buf);
    char out[65];
    for (int i = 0; i < 8; i++) std::snprintf(out + 8 * i, 9, "%08x", h[i]);
    out[64] = 0;
    return out;
  }
};
const uint32_t Sha256::K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

// -------------------------------------------------------------------- HTTP 客户端
// 传输统一交给 net_tls.cpp：明文 http 与经系统信任库校验的 https 走同一条路，
// 重定向与 chunked 也在那里处理，所以 Termux 官方源可以直接用。

std::string lcase(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

bool http_get(const std::string& url, std::string& body, std::string& err) {
  return zc::web_get(url, body, err, "Boterm-apt/1.0");
}

// ------------------------------------------------------------------ deb822 / 索引
using Fields = std::map<std::string, std::string>;

std::vector<Fields> deb822(const std::string& text) {
  std::vector<Fields> out;
  Fields cur;
  std::vector<std::string> lines = zc::split_str(text, "\n");
  std::string last;
  for (auto raw : lines) {
    if (!raw.empty() && raw.back() == '\r') raw.pop_back();
    if (raw.empty()) {
      if (!cur.empty()) { out.push_back(cur); cur.clear(); }
      last.clear();
      continue;
    }
    if (raw[0] == ' ' || raw[0] == '\t') continue;  // 续行（Description 等）
    size_t c = raw.find(':');
    if (c == std::string::npos) continue;
    std::string k = raw.substr(0, c);
    cur[k] = zc::trim(raw.substr(c + 1));
    last = k;
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string safe_name(const std::string& s) {
  std::string o;
  for (char c : s)
    o += (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.') ? c : '_';
  return o;
}

std::string lists_dir() { return p("var/lib/apt/lists"); }

int set_repo(const std::string& url, const std::string& dist,
             const std::vector<std::string>& comps) {
  std::string u = normalize_repo(url);
  if (u.empty()) { zc::err("仓库地址为空"); return 2; }
  size_t k = u.find("://");
  if (u.compare(0, k, "http") != 0 && u.compare(0, k, "https") != 0) {
    zc::err("只支持 http/https 仓库地址: " + u);
    return 2;
  }
  std::string d = dist.empty() ? "stable" : dist;
  std::vector<std::string> cs = comps.empty() ? std::vector<std::string>{"main"} : comps;
  std::string body = "# Boterm 软件源（apt -repo 写入）\ndeb " + u + " " + d;
  for (const auto& c : cs) body += " " + c;
  body += "\n";
  zc::mkdir_p(p("etc/apt"));
  std::string f = p("etc/apt/sources.list");
  if (!zc::write_all(f, body)) { zc::err2(f, "写入失败"); return 1; }
  // 旧源的缓存索引作废，否则 apt install 会拿旧仓库的 Filename/SHA256
  std::vector<std::string> names;
  zc::list_dir(lists_dir(), names);
  for (const auto& n : names) ::unlink(zc::join_path(lists_dir(), n).c_str());
  zc::wrln("仓库已设为: " + u + "  (" + d + " " + zc::join(cs, " ") + ")");
  zc::wrln("旧索引已清除，请运行 apt update 拉取新仓库。");
  return 0;
}

int show_repo() {
  std::vector<Source> srcs = read_sources();
  if (srcs.empty()) {
    zc::wrln("当前没有可用 deb 行（" + sources_file() + "）");
    return 1;
  }
  for (const auto& s : srcs)
    zc::wrln("deb " + s.uri + " " + s.dist + " " + zc::join(s.comps, " "));
  zc::wrln("# file: " + sources_file());
  zc::wrln("# default: " + std::string(kDefaultRepo));
  return 0;
}

std::vector<Fields> load_index() {
  std::vector<Fields> out;
  std::set<std::string> seen;  // 按 Package 去重：多个 *Packages 文件（旧源残留）不再重复
  std::vector<std::string> names;
  if (zc::list_dir(lists_dir(), names) != 0) return out;
  for (const auto& n : names) {
    if (n.find("Packages") == std::string::npos) continue;
    std::string data;
    if (!zc::read_all(zc::join_path(lists_dir(), n), data)) continue;
    std::vector<Fields> v = deb822(data);
    for (auto& f : v) {
      auto pn = f.find("Package");
      if (pn != f.end() && !seen.insert(pn->second).second) continue;
      out.push_back(f);
    }
  }
  return out;
}

std::vector<std::string> split_dep_alts(const std::string& s);  // 定义在依赖解析一节

const Fields* find_pkg(const std::vector<Fields>& idx, const std::string& name) {
  const Fields* best = nullptr;
  for (const auto& f : idx) {
    bool hit = false;
    auto it = f.find("Package");
    if (it != f.end() && it->second == name) hit = true;
    if (!hit) {
      // 虚拟包名：Debian/Termux 习惯把 Go 叫 golang，同时 Provides: go，
      // 两个名字都该能用，否则用户只能猜仓库的命名口味。
      auto pr = f.find("Provides");
      if (pr != f.end()) {
        for (const auto& alt : split_dep_alts(pr->second)) {
          if (alt == name) { hit = true; break; }
        }
      }
    }
    if (!hit) continue;
    auto a = f.find("Architecture");
    if (a != f.end() && a->second == host_arch()) return &f;
    if (!best) best = &f;
  }
  return best;
}

// ------------------------------------------------------------------ dpkg 状态库
std::vector<Fields> load_status() {
  std::string data;
  if (!zc::read_all(p("var/lib/dpkg/status"), data)) return {};
  return deb822(data);
}

bool save_status(const std::vector<Fields>& v) {
  std::string out;
  for (const auto& f : v) {
    for (const auto& kv : f) out += kv.first + ": " + kv.second + "\n";
    out += "\n";
  }
  return zc::write_all(p("var/lib/dpkg/status"), out);
}

bool installed(const std::string& name) {
  for (const auto& f : load_status()) {
    auto i = f.find("Package");
    auto s = f.find("Status");
    if (i != f.end() && i->second == name && s != f.end() &&
        s->second.find("installed") != std::string::npos)
      return true;
  }
  return false;
}

void mark_installed(const std::string& name, const std::string& ver,
                    const std::string& arch, const std::string& desc,
                    long long size_bytes = 0) {
  std::string size_str = std::to_string(size_bytes > 0 ? size_bytes : 0);
  std::vector<Fields> v = load_status();
  for (auto& f : v) {
    auto i = f.find("Package");
    if (i != f.end() && i->second == name) {
      f["Status"] = "install ok installed";
      f["Version"] = ver;
      f["Architecture"] = arch;
      if (!desc.empty()) f["Description"] = desc;
      if (size_bytes > 0) f["Size"] = size_str;
      save_status(v);
      return;
    }
  }
  Fields f;
  f["Package"] = name;
  f["Status"] = "install ok installed";
  f["Priority"] = "optional";
  f["Section"] = "misc";
  f["Installed-Size"] = "0";
  f["Maintainer"] = "Boterm apt";
  f["Architecture"] = arch;
  f["Version"] = ver;
  f["Size"] = size_str;
  f["Description"] = desc.empty() ? name : desc;
  v.push_back(f);
  save_status(v);
}

void mark_removed(const std::string& name) {
  std::vector<Fields> v = load_status();
  std::vector<Fields> out;
  for (auto& f : v) {
    auto i = f.find("Package");
    if (i != f.end() && i->second == name) continue;
    out.push_back(f);
  }
  save_status(out);
}

// ------------------------------------------------------- .deb (ar) 与 tar 解包
// 把包内路径映射为 $USR 下的 Linux 风格路径。
// 规则：找到路径里名为 usr 的目录分量，取它之后的相对部分；
//       没有 usr 则原样使用（Debian 官方包常见 ./usr/... 或 ./bin/...）。
// 这样仓库包里无论带什么前缀目录，都只装进 $USR，不保留其目录结构。
bool map_member(const std::string& name, std::string& rel) {
  std::string s = name;
  while (s.compare(0, 2, "./") == 0) s.erase(0, 2);
  while (!s.empty() && s[0] == '/') s.erase(0, 1);
  std::vector<std::string> parts = zc::split(s, '/');
  size_t at = std::string::npos;
  for (size_t i = 0; i < parts.size(); i++)
    if (parts[i] == "usr") at = i;
  if (at != std::string::npos) {
    std::string r;
    for (size_t i = at + 1; i < parts.size(); i++) {
      if (!r.empty()) r += "/";
      r += parts[i];
    }
    rel = r;
  } else {
    // 没有 usr 分量、又从 data/ 开头的，是包自带的私有前缀目录（只作为
    // 目录占位，不含内容），不要把它们复制进 $USR。
    if (!parts.empty() && (parts[0] == "data" || parts[0] == "system" ||
                           parts[0] == "sdcard" || parts[0] == "storage"))
      return false;
    rel.clear();
    for (const auto& x : parts) {
      if (x.empty() || x == "." || x == "..") continue;
      if (!rel.empty()) rel += "/";
      rel += x;
    }
  }
  if (rel.empty()) return false;
  if (rel.find("..") != std::string::npos) return false;
  return true;
}

long long octal(const std::string& s) {
  long long v = 0;
  for (char c : s) {
    if (c < '0' || c > '7') break;
    v = v * 8 + (c - '0');
  }
  return v;
}

std::string tar_str(const std::string& d, size_t off, size_t n) {
  if (off + n > d.size()) return "";
  size_t e = off;
  while (e < off + n && d[e] != '\0') e++;
  return d.substr(off, e - off);
}

// GNU 长名 / PAX 扩展头
void apply_pax(const std::string& rec, std::string& name, std::string& link,
               long long& size) {
  size_t q = 0;
  while (q < rec.size()) {
    size_t sp = rec.find(' ', q);
    if (sp == std::string::npos) break;
    size_t len = std::strtoul(rec.substr(q, sp - q).c_str(), nullptr, 10);
    if (len == 0 || sp + len > rec.size()) break;
    std::string body = rec.substr(sp + 1, len - (sp - q) - 1);
    if (!body.empty() && body.back() == '\n') body.pop_back();
    size_t eq = body.find('=');
    if (eq != std::string::npos) {
      std::string k = body.substr(0, eq), v = body.substr(eq + 1);
      if (k == "path") name = v;
      else if (k == "linkpath") link = v;
      else if (k == "size") size = std::atoll(v.c_str());
    }
    q = sp + len;
  }
}

bool extract_tar(std::string_view tar, std::vector<std::string>& files,
                 std::string& err) {
  const size_t B = 512;
  size_t q = 0;
  std::string long_name, long_link;
  std::vector<std::pair<std::string, mode_t>> dir_modes;
  while (q + B <= tar.size()) {
    const std::string h(tar.substr(q, B));
    bool zero = true;
    for (char c : h) if (c) { zero = false; break; }
    if (zero) break;
    std::string name = tar_str(h, 0, 100);
    std::string prefix = tar_str(h, 345, 155);
    if (!prefix.empty() && name.find('/') == std::string::npos)
      name = prefix + "/" + name;
    std::string link = tar_str(h, 157, 100);
    long long size = octal(tar_str(h, 124, 12));
    mode_t mode = (mode_t)octal(tar_str(h, 100, 8)) & 07777;
    char type = h.size() > 156 ? h[156] : '0';
    q += B;
    size_t bytes = size < 0 ? 0 : (size_t)size;
    if (q + bytes > tar.size()) { err = "truncated tar body"; return false; }
    std::string body(tar.substr(q, bytes));
    q += (bytes + B - 1) / B * B;

    if (type == 'L') {
      long_name = body;
      while (!long_name.empty() && (long_name.back() == '\0' || long_name.back() == '\n'))
        long_name.pop_back();
      continue;
    }
    if (type == 'K') {
      long_link = body;
      while (!long_link.empty() && (long_link.back() == '\0' || long_link.back() == '\n'))
        long_link.pop_back();
      continue;
    }
    if (type == 'x' || type == 'g') {
      apply_pax(body, name, link, size);
      // PAX 的 size 只影响后续头，本块已按头里的 size 跳过
      continue;
    }
    if (!long_name.empty()) { name = long_name; long_name.clear(); }
    if (!long_link.empty()) { link = long_link; long_link.clear(); }

    std::string rel;
    if (!map_member(name, rel)) continue;
    std::string dst = zc::join_path(usr_root(), rel);
    std::string parent = zc::dir_name(dst);
    if (!parent.empty()) zc::mkdir_p(parent);

    if (type == '5') {  // directory
      zc::mkdir_p(dst);
      dir_modes.push_back({dst, mode ? mode : 0755});
      continue;
    }
    if (type == '2') {  // symlink
      ::unlink(dst.c_str());
      if (::symlink(link.c_str(), dst.c_str()) != 0) {
        err = "symlink " + rel + ": " + std::strerror(errno);
        return false;
      }
      files.push_back(rel);
      continue;
    }
    if (type == '1') {  // hardlink
      std::string lrel;
      if (map_member(link, lrel)) {
        std::string lsrc = zc::join_path(usr_root(), lrel);
        ::unlink(dst.c_str());
        ::link(lsrc.c_str(), dst.c_str());
      }
      files.push_back(rel);
      continue;
    }
    if (type != '0' && type != '\0' && type != '7') continue;
    ::unlink(dst.c_str());
    if (!zc::write_all(dst, body)) {
      err = "write " + rel + ": " + std::strerror(errno);
      return false;
    }
    ::chmod(dst.c_str(), mode ? mode : 0644);
    files.push_back(rel);
  }
  for (auto it = dir_modes.rbegin(); it != dir_modes.rend(); ++it)
    ::chmod(it->first.c_str(), it->second);
  return true;
}

std::string trim_ar_name(const std::string& s) {
  std::string o = zc::trim(s);
  while (!o.empty() && o.back() == '/') o.pop_back();
  return o;
}

// 基于文件的 .deb 解包：mmap 只读解析 ar 头，data.tar 成员用 codec_stream
// 流式解压到临时 tar 文件，再 mmap 该 tar 解包。全程不在堆上囤整份数据，
// 支持 GB 级大包（手机内存有限，旧实现会把压缩成员+解压 tar 全拷进内存）。
bool extract_deb_file(const std::string& path, std::vector<std::string>& files,
                      std::string& err) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) { err = "open " + path + ": " + std::strerror(errno); return false; }
  struct stat st;
  if (::fstat(fd, &st) != 0 || st.st_size < 8) { ::close(fd); err = "stat " + path; return false; }
  size_t fsize = (size_t)st.st_size;
  const char* base = (const char*)::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
  if (base == MAP_FAILED) { ::close(fd); err = "mmap " + path; return false; }
  std::string_view deb(base, fsize);
  bool ok = false;
  if (deb.compare(0, 8, "!<arch>\n") != 0) { err = "not a .deb (ar magic missing)"; goto cleanup; }
  {
    size_t q = 8;
    long long member_off = -1, member_sz = 0;
    zc::Codec codec = zc::kRaw;
    std::string mname;
    while (q + 60 <= deb.size()) {
      std::string h(deb.substr(q, 60));
      std::string name = trim_ar_name(h.substr(0, 16));
      long long sz = 0;
      for (char c : h.substr(48, 10)) { if (c < '0' || c > '9') break; sz = sz * 10 + (c - '0'); }
      q += 60;
      if (sz < 0 || q + (size_t)sz > deb.size()) break;
      if (name.compare(0, 8, "data.tar") == 0) {
        member_off = (long long)q; member_sz = sz; mname = name;
        std::string magic(deb.substr(q, (size_t)(sz < 16 ? sz : 16)));
        codec = zc::codec_detect(magic);
        if (codec == zc::kRaw) {
          if (name.find(".xz") != std::string::npos) codec = zc::kXz;
          else if (name.find(".gz") != std::string::npos) codec = zc::kGzip;
          else if (name.find(".zst") != std::string::npos) codec = zc::kZstd;
          else if (name.find(".bz2") != std::string::npos) codec = zc::kBzip2;
        }
        break;
      }
      q += (size_t)sz + ((size_t)sz & 1);
    }
    if (member_off < 0) { err = "no data.tar.* member in .deb"; goto cleanup; }
    if (codec == zc::kRaw) {
      ok = extract_tar(deb.substr((size_t)member_off, (size_t)member_sz), files, err);
      goto cleanup;
    }
    // 压缩成员：流式解压到临时 tar。codec_stream 在压缩流结束处停，不会读到
    // ar 里的下一个成员；解压输出写盘而非内存。
    std::string tarpath = p("var/cache/apt/archives/_extracting.tar");
    int tarfd = ::open(tarpath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (tarfd < 0) { err = "create temp tar: " + std::string(std::strerror(errno)); goto cleanup; }
    if (::lseek(fd, (off_t)member_off, SEEK_SET) < 0) {
      ::close(tarfd); ::unlink(tarpath.c_str()); err = "lseek member"; goto cleanup;
    }
    std::string derr;
    bool dec = zc::codec_stream(fd, tarfd, codec, 0, true, derr);
    ::close(tarfd);
    if (!dec) { ::unlink(tarpath.c_str()); err = "decompress " + mname + ": " + derr; goto cleanup; }
    int tfd = ::open(tarpath.c_str(), O_RDONLY);
    if (tfd < 0) { ::unlink(tarpath.c_str()); err = "open temp tar"; goto cleanup; }
    struct stat ts;
    if (::fstat(tfd, &ts) != 0) { ::close(tfd); ::unlink(tarpath.c_str()); err = "stat temp tar"; goto cleanup; }
    size_t tsize = (size_t)ts.st_size;
    const char* tbase = tsize ? (const char*)::mmap(nullptr, tsize, PROT_READ, MAP_PRIVATE, tfd, 0) : nullptr;
    if (tsize && tbase == MAP_FAILED) { ::close(tfd); ::unlink(tarpath.c_str()); err = "mmap temp tar"; goto cleanup; }
    ok = extract_tar(std::string_view(tbase ? tbase : "", tsize), files, err);
    if (tsize) ::munmap((void*)tbase, tsize);
    ::close(tfd);
    ::unlink(tarpath.c_str());
  }
cleanup:
  ::munmap((void*)base, fsize);
  ::close(fd);
  return ok;
}

// ------------------------------------------------------------------ 下载并装包
std::string fmt_size(long long b) {
  char buf[64];
  if (b >= 1024LL * 1024 * 1024)
    std::snprintf(buf, sizeof buf, "%.1f GB", b / (1024.0 * 1024 * 1024));
  else if (b >= 1024 * 1024)
    std::snprintf(buf, sizeof buf, "%.1f MB", b / (1024.0 * 1024));
  else if (b >= 1024)
    std::snprintf(buf, sizeof buf, "%.1f kB", b / 1024.0);
  else
    std::snprintf(buf, sizeof buf, "%lld B", b);
  return buf;
}

namespace {
struct DlCtx { std::string name; };
void dl_progress(size_t received, size_t total, int idle_secs, void* p) {
  auto* c = static_cast<DlCtx*>(p);
  char line[192];
  char wait[48] = "";
  if (idle_secs > 0) std::snprintf(wait, sizeof wait, "  · 等待 %ds", idle_secs);
  if (total > 0) {
    int pct = (int)(received * 100 / total);
    if (pct > 100) pct = 100;
    // 末尾 ESC[K：百分比/尺寸变短时清掉上一行残留（否则光标格会留下旧字符）。
    std::snprintf(line, sizeof line, "\r  %s  %s / %s  %d%%%s\033[K",
                  c->name.c_str(), fmt_size((long long)received).c_str(),
                  fmt_size((long long)total).c_str(), pct, wait);
  } else {
    std::snprintf(line, sizeof line, "\r  %s  %s%s\033[K", c->name.c_str(),
                  fmt_size((long long)received).c_str(), wait);
  }
  zc::wr(line);
  zc::flush_out();  // pty 行缓冲，\r 进度需手动刷新才能实时显示
}
}  // namespace

namespace {

/// $USR/bin/curl 或 PATH 上的 curl；有就用它下载（OpenSSL，比内进程快）。
std::string curl_path() {
  const char* usr = std::getenv("USR");
  if (usr && *usr) {
    const std::string p = std::string(usr) + "/bin/curl";
    if (::access(p.c_str(), X_OK) == 0) return p;
  }
  const char* path = std::getenv("PATH");
  if (path == nullptr) return std::string();
  std::string all(path);
  std::size_t start = 0;
  while (start <= all.size()) {
    const std::size_t colon = all.find(':', start);
    const std::string dir = all.substr(
        start, colon == std::string::npos ? std::string::npos : colon - start);
    if (!dir.empty()) {
      const std::string p = dir + "/curl";
      if (::access(p.c_str(), X_OK) == 0) return p;
    }
    if (colon == std::string::npos) break;
    start = colon + 1;
  }
  return std::string();
}

/// 跑 curl 下载，同时轮询文件大小打印进度（curl 自己静音，避免进度打两遍）。
bool curl_to_file(const std::string& curl, const std::string& url, const std::string& dst,
                  std::string& err, long long total, std::size_t already, DlCtx* ctx) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    err = "fork failed";
    return false;
  }
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, 1);
      ::dup2(devnull, 2);
      ::close(devnull);
    }
    ::execl(curl.c_str(), curl.c_str(), "-fsSL", "--connect-timeout", "20", "--retry", "2",
            "-C", "-", "-o", dst.c_str(), url.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  struct stat st;
  std::size_t last = already;
  std::time_t grown = std::time(nullptr);
  std::string why = "curl";
  for (;;) {
    int status = 0;
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    std::size_t now = last;
    if (::stat(dst.c_str(), &st) == 0 && st.st_size > 0) {
      now = static_cast<std::size_t>(st.st_size);
    }
    const std::time_t t = std::time(nullptr);
    if (now != last) {
      last = now;
      grown = t;
    }
    const int idle = static_cast<int>(t - grown);
    dl_progress(last, total > 0 ? static_cast<std::size_t>(total) : 0, idle > 1 ? idle : 0, ctx);
    if (w == pid) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && last > 0) {
        zc::wr("\n");
        return true;
      }
      err = "curl exit " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
      return false;
    }
    if (w < 0) {
      err = "waitpid failed";
      return false;
    }
    ::usleep(150000);
  }
}

}  // namespace

bool fetch_to_file(const std::string& url, const std::string& dst,
                   std::string& err, const std::string& name, long long total) {
  DlCtx ctx{name};
  struct stat st;
  size_t have = (::stat(dst.c_str(), &st) == 0 && st.st_size > 0)
                    ? static_cast<size_t>(st.st_size)
                    : 0;
  if (total > 0 && have > static_cast<size_t>(total)) {
    ::unlink(dst.c_str());
    have = 0;
  }
  dl_progress(have, total > 0 ? (size_t)total : 0, 0, &ctx);  // 立刻显示，不让用户干等
  // 最快通道：有 curl（OpenSSL）就交给它，进度由我们轮询文件大小打印，
  // 避免 curl 自带进度条和 apt 进度「下载两次」的观感。失败再回落到内进程。
  const char* no_curl = std::getenv("BOTERM_APT_NO_CURL");
  if (!(no_curl != nullptr && *no_curl != '\0' && std::strcmp(no_curl, "0") != 0)) {
    const std::string curl = curl_path();
    if (!curl.empty()) {
      std::string cerr_msg;
      if (curl_to_file(curl, url, dst, cerr_msg, total, have, &ctx)) return true;
      if (::stat(dst.c_str(), &st) == 0 && st.st_size > 0) {
        have = static_cast<std::size_t>(st.st_size);
      }
    }
  }
  // 流式写盘：不在内存囤整份 .deb，GB 级大包也不会 OOM/截断。
  // 断流时线路看门狗会判超时；这里自动重试，并从已下载的字节带 Range 续传，
  // 不再「一断就永久卡在 0%/38%」。
  std::string last_err = "request failed";
  for (int attempt = 1; attempt <= 3; attempt++) {
    if (zc::web_download(url, dst, last_err, "Boterm-apt/1.0", dl_progress, &ctx,
                         total > 0 ? (size_t)total : 0, have)) {
      zc::wr("\n");  // 结束进度行（\r 刷新不换行）
      return true;
    }
    if (::stat(dst.c_str(), &st) == 0 && st.st_size > 0)
      have = static_cast<size_t>(st.st_size);
    else
      have = 0;
    if (attempt < 3) {
      zc::wr("\n");
      zc::wrln("W: " + last_err + "；重试 " + std::to_string(attempt) + "/3" +
               (have ? "，从 " + fmt_size((long long)have) + " 续传" : ""));
      dl_progress(have, total > 0 ? (size_t)total : 0, 0, &ctx);
    }
  }
  err = last_err;
  return false;
}

// 流式 SHA256：分块读文件，常量内存，顺便返回文件大小。
bool sha256_file(const std::string& path, std::string& hex_out,
                 long long& size_out) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  Sha256 h;
  std::vector<char> buf(1 << 20);
  long long total = 0;
  for (;;) {
    ssize_t r = ::read(fd, buf.data(), buf.size());
    if (r < 0) { ::close(fd); return false; }
    if (r == 0) break;
    h.update(buf.data(), (size_t)r);
    total += r;
  }
  ::close(fd);
  hex_out = h.hex();
  size_out = total;
  return true;
}

bool install_one(const Fields& rec, bool force, std::string& err) {
  auto n = rec.find("Package"), v = rec.find("Version");
  auto fn = rec.find("Filename"), src = rec.find("ZSource");
  if (n == rec.end() || fn == rec.end()) { err = "broken index record"; return false; }
  const std::string& name = n->second;
  if (installed(name) && !force) return true;
  if (src == rec.end()) { err = "index record has no source"; return false; }
  std::string url = src->second;
  if (!url.empty() && url.back() == '/') url.pop_back();
  url += "/" + fn->second;
  std::string cache = zc::join_path(p("var/cache/apt/archives"),
                                    safe_name(name) + "_" +
                                        safe_name(v == rec.end() ? "0" : v->second) +
                                        "_" + host_arch() + ".deb");
  auto szrec = rec.find("Size");
  long long deb_size = szrec != rec.end() ? std::atoll(szrec->second.c_str()) : 0;
  struct stat cst;
  bool have_cache = (::stat(cache.c_str(), &cst) == 0 && cst.st_size > 0);
  // 缓存比索引还大（旧版本/坏包）直接作废；比索引小则是上次断流留下的半截，
  // 保留下来交给 fetch_to_file 带 Range 续传，不用从头再下 GB 级大包。
  if (have_cache && deb_size > 0 && (long long)cst.st_size > deb_size) {
    ::unlink(cache.c_str());
    have_cache = false;
  }
  if (!have_cache) {
    zc::wrln("Get: " + url);
    if (!fetch_to_file(url, cache, err, name, deb_size)) return false;
  }
  std::string actual_hex;
  long long actual_size = 0;
  if (!sha256_file(cache, actual_hex, actual_size)) { err = "read cache failed"; return false; }
  if (deb_size <= 0) deb_size = actual_size;
  auto sha = rec.find("SHA256");
  if (sha != rec.end() && !sha->second.empty()) {
    if (lcase(actual_hex) != lcase(sha->second)) {
      ::unlink(cache.c_str());
      err = "SHA256 mismatch for " + name;
      return false;
    }
  }
  std::vector<std::string> files;
  if (!extract_deb_file(cache, files, err)) {
    ::unlink(cache.c_str());  // 坏包/旧缓存：删掉让重试重新下载
    return false;
  }
  std::string list;
  for (const auto& f : files) list += f + "\n";
  zc::write_all(p("var/lib/dpkg/info/" + name + ".list"), list);
  auto d = rec.find("Description");
  auto a = rec.find("Architecture");
  mark_installed(name, v == rec.end() ? "0" : v->second,
                 a == rec.end() ? host_arch() : a->second,
                 d == rec.end() ? "" : d->second, deb_size);
  zc::wrf("Setting up %s (%s) ...\n", name.c_str(),
          (v == rec.end() ? "0" : v->second.c_str()));
  return true;
}

std::vector<std::string> split_dep_alts(const std::string& s) {
  std::vector<std::string> out;
  for (const auto& part : zc::split(s, ',')) {
    std::string t = zc::trim(part);
    if (t.empty()) continue;
    std::string first = zc::trim(zc::split(t, '|')[0]);
    size_t k = first.find_first_of(" ([:<");
    if (k != std::string::npos) first = first.substr(0, k);
    if (!first.empty()) out.push_back(first);
  }
  return out;
}

// 查不到包时别把锅甩给「你没 apt update」——最常见的真实原因是仓库里只有
// 别的架构的包。失败路径上多问一次其它架构的索引，把结论说清楚。
std::string locate_other_arch(const std::string& name) {
  static const char* others[] = {"aarch64", "arm64", "x86_64", "amd64", "all"};
  for (const auto& s : read_sources()) {
    for (const auto& comp : s.comps) {
      for (const char* a : others) {
        if (std::string(a) == host_arch()) continue;
        std::string base = s.uri + "/dists/" + s.dist + "/" + comp +
                           "/binary-" + a + "/Packages.gz";
        std::string raw, e, text, derr;
        if (!http_get(base, raw, e)) continue;
        if (!zc::codec_decompress(raw, zc::kGzip, text, derr)) continue;
        for (const auto& f : deb822(text)) {
          auto n = f.find("Package");
          if (n != f.end() && n->second == name) return a;
          auto pr = f.find("Provides");
          if (pr != f.end())
            for (const auto& alt : split_dep_alts(pr->second))
              if (alt == name) return a;
        }
      }
    }
  }
  return std::string();
}

bool resolve_and_install(const std::string& name,
                         const std::vector<Fields>& idx,
                         std::set<std::string>& seen, bool force,
                         std::string& err) {
  if (seen.count(name)) return true;
  seen.insert(name);
  const Fields* rec = find_pkg(idx, name);
  if (!rec) {
    if (installed(name)) return true;
    if (idx.empty()) {
      err = "E: 索引是空的，先运行 apt update";
      return false;
    }
    std::string other = locate_other_arch(name);
    if (!other.empty()) {
      err = "E: " + name + " 在仓库里只有 binary-" + other + " 版本，本机跑的是 "
            + host_arch() + " ABI，装不了（要装请用对应架构的设备）";
    } else {
      // 用户常把命令名当包名敲（apt install go）。即使那个包在本机架构装不了，
      // 也要把「包名是 golang」和「为什么装不了」一起说清楚，别只丢一句没有。
      std::string hint;
      const char* via = zc::cnf_package_for(name);
      if (via) {
        std::string v = via;
        if (find_pkg(idx, v)) {
          hint = "；'" + name + "' 是命令名，包名是 " + v + "，请用: apt install " + v;
        } else {
          std::string other = locate_other_arch(v);
          if (!other.empty())
            hint = "；'" + name + "' 对应的包名是 " + v + "，而它只有 binary-" +
                   other + " 版本，本机 " + host_arch() + " ABI 装不了";
          else
            hint = "；'" + name + "' 对应的包名是 " + v + "，当前索引里没有它（先 apt update）";
        }
      } else {
        std::vector<std::string> near;
        std::string lo = lcase(name);
        for (const auto& f : idx) {
          auto n = f.find("Package");
          if (n == f.end()) continue;
          std::string p = lcase(n->second);
          if (p.find(lo) != std::string::npos || lo.find(p) != std::string::npos)
            near.push_back(n->second);
        }
        if (!near.empty()) hint = "；相近的包: " + zc::join(near, ", ");
      }
      err = "E: 当前索引（" + std::to_string(idx.size()) + " 条）里没有 " + name +
            hint + "；apt search <词> 可以看仓库里有什么";
    }
    return false;
  }
  auto dep = rec->find("Depends");
  if (dep != rec->end()) {
    for (const auto& d : split_dep_alts(dep->second)) {
      if (d == name || seen.count(d) || installed(d)) continue;
      if (!find_pkg(idx, d)) {
        zc::err("W: dependency '" + d + "' not in index, skipped");
        continue;
      }
      if (!resolve_and_install(d, idx, seen, force, err)) return false;
    }
  }
  return install_one(*rec, force, err);
}

// ------------------------------------------------------------------------ 命令
int do_update(bool quiet = false) {
  ensure_dirs();
  std::vector<Source> srcs = read_sources();
  if (srcs.empty()) {
    zc::err("no usable 'deb' lines in " + sources_file());
    return 1;
  }
  int total = 0, failed = 0;
  std::set<std::string> written;  // 本次写出的索引文件名，用于清理残留
  for (const auto& s : srcs) {
    for (const auto& comp : s.comps) {
      std::string text, err, used, used_mirror;
      for (const auto& mirror : mirror_candidates(s.uri)) {
        std::string base = mirror + "/dists/" + s.dist + "/" + comp +
                           "/binary-" + host_arch() + "/";
        const char* tries[] = {"Packages.gz", "Packages.xz", "Packages.zst",
                               "Packages"};
        for (const char* t : tries) {
          std::string raw;
          if (!http_get(base + t, raw, err)) continue;
          zc::Codec c = zc::kRaw;
          if (std::string(t).find(".gz") != std::string::npos) c = zc::kGzip;
          else if (std::string(t).find(".xz") != std::string::npos) c = zc::kXz;
          else if (std::string(t).find(".zst") != std::string::npos) c = zc::kZstd;
          std::string derr;
          if (!zc::codec_decompress(raw, c, text, derr)) continue;
          used = t;
          used_mirror = mirror;
          break;
        }
        if (!used.empty()) break;
      }
      if (used.empty()) {
        zc::err("W: component '" + comp + "' index unavailable (" + err + ")");
        failed++;
        continue;
      }
      std::string out;
      for (const auto& f : deb822(text)) {
        for (const auto& kv : f) out += kv.first + ": " + kv.second + "\n";
        out += "ZSource: " + used_mirror + "\n\n";
      }
      std::string lf = zc::join_path(lists_dir(),
                                     safe_name(s.uri + "_" + s.dist + "_" + comp +
                                               "_" + host_arch()) + "_Packages");
      if (!zc::write_all(lf, out)) {
        zc::err("write " + lf);
        return 1;
      }
      written.insert(zc::base_name(lf));
      int n = 0;
      for (char c : out) if (c == '\n') n++;
      total += n;
      if (!quiet)
        zc::wrln("Get: " + used_mirror + "/dists/" + s.dist + "/" + comp +
                 "/binary-" + host_arch() + "/" + used +
                 " [" + std::to_string(text.size()) + " B]");
    }
  }
  // 清理旧源/旧版本残留的索引文件，避免 apt list 出现重复条目。
  if (!written.empty()) {
    std::vector<std::string> names;
    if (zc::list_dir(lists_dir(), names) == 0) {
      for (const auto& n : names) {
        if (n.find("Packages") == std::string::npos) continue;
        if (written.count(n)) continue;
        ::unlink(zc::join_path(lists_dir(), n).c_str());
      }
    }
  }
  if (total == 0 && failed) {
    // 一个索引都没拉到还返 0，脚本和用户都会以为换源成功了
    zc::err("apt: 没有拉到任何索引（" + std::to_string(failed)
            + " 个组件不可用），检查仓库地址：apt -repo");
    return 1;
  }
  if (!quiet)
    zc::wrln("Fetched index (" + std::to_string(total) + " lines). "
             "Run 'apt list' / 'apt install <pkg>'.");
  return 0;
}

int do_install(const std::vector<std::string>& pkgs, bool force) {
  ensure_dirs();
  if (pkgs.empty()) { zc::err("install needs at least one package"); return 2; }
  std::vector<Fields> idx = load_index();
  // 全新安装还没有索引：自动拉一次，用户不必先手动 apt update。
  if (idx.empty()) {
    zc::wrln("索引为空，自动拉取软件源…");
    do_update(true);
    idx = load_index();
    if (idx.empty()) {
      zc::err("E: 拉不到软件源索引，检查仓库地址：apt -repo");
      return 100;
    }
  }
  // 最多两轮：先用现有索引；若有包查不到，静默刷新一次再试（应对过期索引），
  // 仍失败才把错误抛给用户。已装上的包在重试时会被 installed() 跳过，安全。
  for (int attempt = 0; attempt < 2; attempt++) {
    std::set<std::string> seen;
    std::string err;
    bool ok = true;
    for (const auto& name : pkgs) {
      if (!resolve_and_install(name, idx, seen, force, err)) { ok = false; break; }
    }
    if (ok) return 0;
    if (attempt == 0) {
      do_update(true);
      std::vector<Fields> fresh = load_index();
      if (!fresh.empty()) idx.swap(fresh);
      continue;
    }
    zc::err(err);
    return 100;
  }
  return 100;
}

int do_remove(const std::vector<std::string>& pkgs) {
  for (const auto& name : pkgs) {
    if (!installed(name)) {
      zc::err("package '" + name + "' is not installed");
      continue;
    }
    std::string data;
    if (zc::read_all(p("var/lib/dpkg/info/" + name + ".list"), data)) {
      std::vector<std::string> lines = zc::split_str(data, "\n");
      for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        std::string rel = zc::trim(*it);
        if (rel.empty()) continue;
        std::string f = zc::join_path(usr_root(), rel);
        ::unlink(f.c_str());
        ::rmdir(f.c_str());
      }
    }
    ::unlink(p("var/lib/dpkg/info/" + name + ".list").c_str());
    mark_removed(name);
    // 删掉缓存的 .deb：否则下次 install 直接命中缓存，不会重新从仓库下载。
    std::string prefix = safe_name(name) + "_";
    std::string archives = p("var/cache/apt/archives");
    std::vector<std::string> cached;
    zc::list_dir(archives, cached);
    for (const auto& n : cached) {
      if (n.compare(0, prefix.size(), prefix) == 0)
        ::unlink(zc::join_path(archives, n).c_str());
    }
    zc::wrln("Removing " + name + " ...");
  }
  return 0;
}

std::string size_suffix(const Fields& f) {
  auto s = f.find("Size");
  if (s == f.end()) return "";
  long long b = std::atoll(s->second.c_str());
  return b > 0 ? " " + fmt_size(b) : "";
}

int do_list(const zc::Args& a) {
  bool inst = false;
  for (const auto& x : a) if (x == "--installed") inst = true;
  if (inst) {
    for (const auto& f : load_status()) {
      auto n = f.find("Package"), v = f.find("Version"), s = f.find("Status");
      if (n == f.end() || (s != f.end() && s->second.find("installed") == std::string::npos))
        continue;
      zc::wrln(n->second + "/" + host_arch() + " " +
               (v == f.end() ? "?" : v->second) + size_suffix(f) + " [installed]");
    }
    return 0;
  }
  for (const auto& f : load_index()) {
    auto n = f.find("Package"), v = f.find("Version"), ar = f.find("Architecture");
    if (n == f.end()) continue;
    zc::wrln(n->second + "/" + (ar == f.end() ? "?" : ar->second) + " " +
             (v == f.end() ? "?" : v->second) + size_suffix(f));
  }
  return 0;
}

int do_search(const std::string& pat) {
  std::string lo = lcase(pat);
  for (const auto& f : load_index()) {
    auto n = f.find("Package"), d = f.find("Description");
    if (n == f.end()) continue;
    if (lcase(n->second).find(lo) == std::string::npos &&
        (d == f.end() || lcase(d->second).find(lo) == std::string::npos))
      continue;
    zc::wrln(n->second + " - " + (d == f.end() ? "" : d->second));
  }
  return 0;
}

int do_show(const std::string& name) {
  const std::vector<Fields> idx = load_index();
  const Fields* r = find_pkg(idx, name);
  if (!r) { zc::err("E: No packages found"); return 100; }
  for (const auto& kv : *r)
    if (kv.first != "ZSource") zc::wrln(kv.first + ": " + kv.second);
  return 0;
}

// apt 的开关（-y / --assume-yes / -q / --no-install-recommends …）不改变我们的
// 行为，但必须先从参数里摘掉，否则会被当成包名（"Unable to locate package -y"）。
std::vector<std::string> strip_flags(const std::vector<std::string>& in) {
  std::vector<std::string> out;
  for (const auto& s : in) {
    if (s.size() > 1 && s[0] == '-' && s != "--") continue;
    out.push_back(s);
  }
  return out;
}

int cmd_apt(const zc::Args& a) {
  if (a.empty()) {
    zc::wr("usage: apt update | install <pkg>... | uninstall/remove <pkg>... | list "
           "[--installed] | search <word> | show <pkg> | clean\n"
           "       install 会自动拉索引（无需先 apt update），并显示下载进度\n"
           "       apt -repo [<仓库地址> [dist] [组件...]]   显示或切换软件源\n"
           "       $USR=" + usr_root() + " (Linux-like /usr)\n"
           "       当前源: " + (read_sources().empty()
                                    ? std::string("(none)")
                                    : read_sources()[0].uri) + "\n");
    return 0;
  }
  std::string sub = a[0];
  std::vector<std::string> rest(a.begin() + 1, a.end());
  if (sub == "-repo" || sub == "--repo" || sub == "repo") {
    if (rest.empty()) return show_repo();
    std::string dist = rest.size() > 1 ? rest[1] : std::string();
    std::vector<std::string> comps(rest.begin() + (rest.size() > 2 ? 2 : rest.size()),
                                   rest.end());
    return set_repo(rest[0], dist, comps);
  }
  if (sub == "update" || sub == "-o" ) return do_update();
  if (sub == "install" || sub == "reinstall" || sub == "add")
    return do_install(strip_flags(rest), sub == "reinstall");
  if (sub == "remove" || sub == "uninstall" || sub == "purge" ||
      sub == "autoremove" || sub == "del")
    return do_remove(strip_flags(rest));
  if (sub == "list") return do_list(rest);
  if (sub == "search") {
    rest = strip_flags(rest);
    if (rest.empty()) { zc::err("search needs a pattern"); return 2; }
    return do_search(rest[0]);
  }
  if (sub == "show") {
    rest = strip_flags(rest);
    if (rest.empty()) { zc::err("show needs a package"); return 2; }
    return do_show(rest[0]);
  }
  if (sub == "clean") {
    std::vector<std::string> names;
    zc::list_dir(p("var/cache/apt/archives"), names);
    for (const auto& n : names)
      ::unlink(zc::join_path(p("var/cache/apt/archives"), n).c_str());
    zc::wrln("Cleaned " + std::to_string(names.size()) + " cached .deb files.");
    return 0;
  }
  if (sub == "--version" || sub == "-v") {
    zc::wrln("apt (Boterm) 1.0 · arch " + host_arch() + " · USR=" + usr_root());
    return 0;
  }
  // 用户可能直接敲 `pkg flutter`：若它是个已收录包，提示正确的 install 写法。
  if (find_pkg(load_index(), sub)) {
    zc::err("apt: '" + sub + "' 是软件包名，安装请用: pkg install " + sub);
    return 2;
  }
  zc::err("apt: unknown subcommand '" + sub + "'");
  return 2;
}

int cmd_apt_cache(const zc::Args& a) {
  if (a.empty()) { zc::err("usage: apt-cache show|search|policy|depends|pkgnames"); return 2; }
  std::string sub = a[0];
  std::vector<std::string> rest(a.begin() + 1, a.end());
  if (sub == "show" && !rest.empty()) return do_show(rest[0]);
  if (sub == "search" && !rest.empty()) return do_search(rest[0]);
  if (sub == "pkgnames") {
    for (const auto& f : load_index()) {
      auto n = f.find("Package");
      if (n != f.end()) zc::wrln(n->second);
    }
    return 0;
  }
  if ((sub == "depends" || sub == "policy") && !rest.empty()) {
    const std::vector<Fields> idx = load_index();
    const Fields* r = find_pkg(idx, rest[0]);
    if (!r) { zc::err("E: No packages found"); return 100; }
    auto d = r->find("Depends");
    auto v = r->find("Version");
    zc::wrln(rest[0] + ":");
    zc::wrln("  Installed: " + std::string(installed(rest[0]) ? "yes" : "no"));
    zc::wrln("  Candidate: " + (v == r->end() ? "?" : v->second));
    zc::wrln("  Depends: " + (d == r->end() ? "<none>" : d->second));
    return 0;
  }
  zc::err("apt-cache: invalid arguments");
  return 2;
}

int cmd_apt_config(const zc::Args& a) {
  if (!a.empty() && a[0] == "dump") {
    zc::wrln("USR \"" + usr_root() + "\";");
    zc::wrln("Dir::Etc::sourcelist \"" + sources_file() + "\";");
    zc::wrln("Dir::State::lists \"" + lists_dir() + "/\";");
    return 0;
  }
  zc::wrln("USR=" + usr_root());
  return 0;
}

int cmd_apt_mark(const zc::Args& a) {
  if (!a.empty() && a[0] == "showmanual") {
    for (const auto& f : load_status()) {
      auto n = f.find("Package");
      if (n != f.end()) zc::wrln(n->second);
    }
    return 0;
  }
  zc::wrln("apt-mark: manual/auto flags are not persisted in this build");
  return 0;
}

int dpkg_install(const std::string& file) {
  ensure_dirs();
  std::string name = zc::base_name(file);
  size_t u = name.find('_');
  if (u != std::string::npos) name = name.substr(0, u);
  std::vector<std::string> files;
  std::string err;
  if (!extract_deb_file(file, files, err)) { zc::err(err); return 1; }
  std::string list;
  for (const auto& f : files) list += f + "\n";
  zc::write_all(p("var/lib/dpkg/info/" + name + ".list"), list);
  mark_installed(name, "local", host_arch(), name);
  zc::wrln("Selecting previously unselected package " + name + ".");
  return 0;
}

int cmd_dpkg(const zc::Args& a) {
  if (a.empty()) { zc::err("usage: dpkg -i <deb> | -l | -L <pkg> | -r <pkg> | -S <path>"); return 2; }
  std::string o = a[0];
  std::vector<std::string> rest(a.begin() + 1, a.end());
  if (o == "-i" || o == "--install") {
    for (const auto& f : rest) if (dpkg_install(f)) return 1;
    return 0;
  }
  if (o == "-r" || o == "--remove") return do_remove(rest);
  if (o == "-l" || o == "--list") return do_list({"--installed"});
  if (o == "-L" && !rest.empty()) {
    std::string data;
    if (!zc::read_all(p("var/lib/dpkg/info/" + rest[0] + ".list"), data)) return 1;
    for (const auto& l : zc::split_str(data, "\n"))
      if (!l.empty()) zc::wrln(zc::join_path(usr_root(), zc::trim(l)));
    return 0;
  }
  if (o == "-S" && !rest.empty()) {
    std::vector<std::string> names;
    zc::list_dir(p("var/lib/dpkg/info"), names);
    for (const auto& n : names) {
      if (n.size() < 5 || n.compare(n.size() - 5, 5, ".list") != 0) continue;
      std::string d;
      if (zc::read_all(zc::join_path(p("var/lib/dpkg/info"), n), d) &&
          d.find(rest[0]) != std::string::npos)
        zc::wrln(n.substr(0, n.size() - 5) + ": " + zc::join_path(usr_root(), rest[0]));
    }
    return 0;
  }
  zc::err("dpkg: unsupported option '" + o + "'");
  return 2;
}

}  // namespace

ZC_CMD("apt", cmd_apt, "Linux-style package manager rooted at $USR (update/install/uninstall/list/search/show)");
ZC_CMD("apt-get", cmd_apt, "compat alias of apt (script-friendly)");
ZC_CMD("apt-cache", cmd_apt_cache, "query package index (show/search/policy/depends/pkgnames)");
ZC_CMD("apt-config", cmd_apt_config, "show apt paths (dump)");
ZC_CMD("apt-mark", cmd_apt_mark, "showmanual / minimal marker");
ZC_CMD("pkg", cmd_apt, "compat alias: pkg install/uninstall/search/list");
ZC_CMD("dpkg", cmd_dpkg, ".deb install/query/remove (-i -l -L -r -S)");
