// net_tls.cpp - HTTPS/HTTP client inside zcli.
//
// mbedTLS is a link-time input only: the shipped zcli stays one file, with no
// helper binary and no CA bundle - the trust anchors come from Android's own
// /system/etc/security/cacerts, which are PEM and world-readable.
//
// Commands: zget (curl-lite), and the trust-store probe `zget --cas`.
// apt/pkg call zc::web_get() below, so the index and the .deb files travel the
// exact same verified TLS path.
#include "common.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <dirent.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/error.h"
// net_sockets.h is included only for the MBEDTLS_ERR_NET_* codes; we never
// call its transport functions.
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/version.h"
#include "mbedtls/x509_crt.h"
// mbedtls 3.x routes TLS 1.3 through PSA; the archive we link against is
// 2.28.x where PSA is off. Stay correct for both.
#if MBEDTLS_VERSION_MAJOR >= 3 && defined(MBEDTLS_PSA_CRYPTO_C)
#include "psa/crypto.h"
#define ZCLI_NEED_PSA 1
#endif

namespace zc {
namespace {

constexpr size_t kRespCap = 256u * 1024u * 1024u;

struct Url {
  bool https = true;
  std::string host;
  std::string port = "443";
  std::string path = "/";
  bool ok = false;
};

Url parse_url(const std::string& s) {
  Url u;
  size_t p = 0;
  if (s.compare(0, 8, "https://") == 0) {
    u.https = true;
    p = 8;
  } else if (s.compare(0, 7, "http://") == 0) {
    u.https = false;
    p = 7;
  } else {
    // no scheme: assume https, that is what an agent means 99% of the time
    u.https = true;
  }
  size_t slash = s.find('/', p);
  std::string authority = slash == std::string::npos ? s.substr(p)
                                                     : s.substr(p, slash - p);
  u.path = slash == std::string::npos ? "/" : s.substr(slash);
  size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(']') == std::string::npos) {
    u.host = authority.substr(0, colon);
    u.port = authority.substr(colon + 1);
  } else {
    u.host = authority;
  }
  if (u.host.empty()) return u;
  if (!u.https && u.port == "443") u.port = "80";
  u.ok = true;
  return u;
}

// Turns a possibly-relative Location header into an absolute URL.
std::string resolve_against(const Url& base, const std::string& loc) {
  if (loc.compare(0, 7, "http://") == 0 || loc.compare(0, 8, "https://") == 0)
    return loc;
  std::string root = (base.https ? "https://" : "http://") + base.host;
  if (!loc.empty() && loc[0] == '/') return root + loc;
  size_t slash = base.path.rfind('/');
  std::string dir = slash == std::string::npos ? "/" : base.path.substr(0, slash + 1);
  return root + dir + loc;
}

// Android ships its system trust anchors as PEM files named <hash>.0/.1.
// mbedtls_x509_crt_parse() skips the leading comment lines on its own.
size_t load_system_cas(mbedtls_x509_crt* chain, const std::string& dir) {
  size_t loaded = 0;
  DIR* d = ::opendir(dir.c_str());
  if (!d) return 0;
  struct dirent* e;
  std::vector<std::string> names;
  while ((e = ::readdir(d)) != nullptr) {
    const std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    if (n.size() > 2 && n[n.size() - 2] == '.') names.push_back(n);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());
  for (const auto& n : names) {
    std::string pem;
    if (!read_all(dir + "/" + n, pem)) continue;
    if (pem.find("-----BEGIN CERTIFICATE-----") == std::string::npos) continue;
    if (mbedtls_x509_crt_parse(chain,
                               reinterpret_cast<const unsigned char*>(
                                                   pem.c_str()),
                               pem.size() + 1) == 0)
      loaded++;
  }
  return loaded;
}

std::string mbedtls_strerror_text(int err) {
  char buf[256];
  mbedtls_strerror(err, buf, sizeof buf);
  return std::string(buf);
}

// The mbedTLS archive here is built with MBEDTLS_NO_PLATFORM_ENTROPY, so
// mbedtls_hardware_poll does not exist. Feed the DRBG straight from
// /dev/urandom instead - that keeps zcli self-contained (no entropy module,
// no extra link-time symbols).
int zcli_urandom_rng(void* /*p*/, unsigned char* out, size_t len) {
  int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t got = 0;
  while (got < len) {
    ssize_t n = ::read(fd, out + got, len - got);
    if (n <= 0) {
      ::close(fd);
      return -1;
    }
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  return 0;
}

struct HttpResult {
  int status = 0;
  std::string body;
  std::string headers;
  std::string location;
  std::string err;
  /** 请求带了 Range 但服务器回了 200（不支持续传），调用方清空重下。 */
  bool range_ignored = false;
};

// Transport is our own socket: mbedTLS 2.28's mbedtls_net_connect() fails on
// this device, and doing it here keeps HTTP (no TLS) and HTTPS on one path.
//
// connect 用非阻塞 + poll 强制定时（运营商网络里 SYN 可能长时间没回音）；
// 读写设 1s 超时，让上层能周期性回来，交给「多久没收到字节」的看门狗判定
// 卡死——旧实现把读超时设成 120s 且 WANT_READ 无限 continue，线路一断就是
// 永久卡在进度条不动。
int tcp_connect(const std::string& host, const std::string& port,
                int timeout_ms, std::string& err) {
  struct addrinfo hints;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  int rc = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
  if (rc != 0) {
    err = "解析 " + host + " 失败: " + std::string(::gai_strerror(rc));
    return -1;
  }
  // 每地址连接上限（请求自身超时可能很大，这里只用于建连）。
  int ct_ms = timeout_ms > 0 ? std::min(timeout_ms, 15000) : 15000;
  int fd = -1;
  for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
    fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    bool connected = (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0);
    if (!connected && errno == EINPROGRESS) {
      struct pollfd p;
      p.fd = fd;
      p.events = POLLOUT;
      p.revents = 0;
      int pr = ::poll(&p, 1, ct_ms);
      if (pr > 0) {
        int so_err = 0;
        socklen_t sl = sizeof so_err;
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 &&
            so_err == 0)
          connected = true;
      }
    }
    ::fcntl(fd, F_SETFL, flags);
    if (connected) break;
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(res);
  if (fd < 0) err = "连接 " + host + ":" + port + " 失败";
  return fd;
}

int bio_send(void* p, const unsigned char* buf, size_t len) {
  int fd = static_cast<int>(reinterpret_cast<intptr_t>(p));
  ssize_t n = ::send(fd, buf, len, MSG_NOSIGNAL);
  if (n >= 0) return static_cast<int>(n);
  if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
    return MBEDTLS_ERR_SSL_WANT_WRITE;
  return MBEDTLS_ERR_NET_SEND_FAILED;
}

int bio_recv(void* p, unsigned char* buf, size_t len) {
  int fd = static_cast<int>(reinterpret_cast<intptr_t>(p));
  ssize_t n = ::recv(fd, buf, len, 0);
  if (n == 0) return 0;  // orderly EOF
  if (n > 0) return static_cast<int>(n);
  if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
    return MBEDTLS_ERR_SSL_WANT_READ;
  return MBEDTLS_ERR_NET_RECV_FAILED;
}

// One request. `use_tls` decides whether the socket is wrapped by mbedTLS.
// `already` > 0 means the caller wants a resumable transfer: the request carries
// `Range: bytes=already-` and progress is reported as absolute bytes.
bool one_request(const Url& u, const std::string& method, bool insecure,
                 const std::string& ua, int timeout_ms,
                 const std::string& ca_file, HttpResult& out,
                 NetProgress prog = nullptr, void* prog_ctx = nullptr,
                 size_t total_hint = 0, FILE* sink = nullptr,
                 size_t already = 0,
                 const std::string& extra_headers = std::string()) {
  int fd = tcp_connect(u.host, u.port, timeout_ms, out.err);
  if (fd < 0) return false;
  void* bio = reinterpret_cast<void*>(static_cast<intptr_t>(fd));

  // 线路看门狗：15 秒没有任何新字节就判卡死。旧实现 WANT_READ 无限
  // continue（读超时 120s），运营商网络一断就永久停在进度条不动。
  using Clock = std::chrono::steady_clock;
  const int kStallSecs = 15;
  Clock::time_point last_rx = Clock::now();
  int last_idle_reported = 0;
  auto idle_secs = [&]() {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
        Clock::now() - last_rx).count());
  };
  auto heartbeat = [&](size_t recv_now, size_t total_now) {
    if (!prog) return;
    int idle = idle_secs();
    if (idle >= 1 && idle != last_idle_reported) {
      last_idle_reported = idle;
      prog(recv_now, total_now ? total_now : total_hint, idle, prog_ctx);
    }
  };

  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_x509_crt ca;
  mbedtls_ctr_drbg_context drbg;
  mbedtls_ssl_init(&ssl);
  mbedtls_ssl_config_init(&conf);
  mbedtls_x509_crt_init(&ca);
  mbedtls_ctr_drbg_init(&drbg);

  bool ok = false;
  char errbuf[128];
  int rc;
  (void)errbuf;

  if (u.https) {
#ifdef ZCLI_NEED_PSA
    if (psa_crypto_init() != PSA_SUCCESS) {
      out.err = "psa_crypto_init 失败";
      goto done;
    }
#endif
    rc = mbedtls_ctr_drbg_seed(&drbg, zcli_urandom_rng, nullptr,
                               reinterpret_cast<const unsigned char*>("zcli"),
                               4);
    if (rc) {
      out.err = "drbg seed: " + mbedtls_strerror_text(rc);
      goto done;
    }
    rc = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc) {
      out.err = "ssl config: " + mbedtls_strerror_text(rc);
      goto done;
    }
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
#else
    // 2.28: (major 3, minor 3) == TLS 1.2; keeps SSLv3/TLS1.0/1.1 out
    mbedtls_ssl_conf_min_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_max_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
#endif
    size_t anchors = 0;
    if (!ca_file.empty()) {
      std::string pem;
      if (!read_all(ca_file, pem)) {
        out.err = ca_file + ": 读取失败";
        goto done;
      }
      if (mbedtls_x509_crt_parse(
              &ca, reinterpret_cast<const unsigned char*>(pem.c_str()),
              pem.size() + 1) != 0) {
        out.err = ca_file + ": 不是可用的 PEM 证书";
        goto done;
      }
      anchors = 1;
      mbedtls_ssl_conf_ca_chain(&conf, &ca, nullptr);
    } else if (!insecure) {
      anchors = load_system_cas(&ca, "/system/etc/security/cacerts");
      if (anchors == 0) {
        out.err =
            "系统信任库为空：/system/etc/security/cacerts 读不到证书，"
            "可用 --insecure 或 --ca <pem>";
        goto done;
      }
      mbedtls_ssl_conf_ca_chain(&conf, &ca, nullptr);
    }
    mbedtls_ssl_conf_authmode(&conf, insecure ? MBEDTLS_SSL_VERIFY_NONE
                                              : MBEDTLS_SSL_VERIFY_REQUIRED);
    rc = mbedtls_ssl_setup(&ssl, &conf);
    if (rc) {
      out.err = "ssl_setup: " + mbedtls_strerror_text(rc);
      goto done;
    }
    // hostname must be set after ssl_setup
    if (!insecure &&
        (rc = mbedtls_ssl_set_hostname(&ssl, u.host.c_str())) != 0) {
      out.err = "set_hostname: " + mbedtls_strerror_text(rc);
      goto done;
    }
    mbedtls_ssl_set_bio(&ssl, bio, bio_send, bio_recv, nullptr);
    while ((rc = mbedtls_ssl_handshake(&ssl)) != 0) {
      if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
        out.err = "handshake: " + mbedtls_strerror_text(rc);
        goto done;
      }
      if (idle_secs() >= kStallSecs) {
        out.err = "TLS 握手超时（" + std::to_string(kStallSecs) + "s 无响应）";
        goto done;
      }
      heartbeat(already, total_hint);
    }
  }

  {
    std::string req = method + " " + u.path + " HTTP/1.1\r\n";
    req += "Host: " + u.host + "\r\n";
    req += "User-Agent: " + ua + "\r\n";
    req += "Accept: */*\r\n";
    // no content-coding is implemented, so ask the server not to transform
    req += "Accept-Encoding: identity\r\n";
    req += "Connection: close\r\n";
    req += extra_headers;  // e.g. Range for a resumed download
    req += "\r\n";
    auto send_all = [&](const std::string& data) -> bool {
      size_t off = 0;
      while (off < data.size()) {
        const unsigned char* p =
            reinterpret_cast<const unsigned char*>(data.data()) + off;
        size_t left = data.size() - off;
        int n = u.https ? mbedtls_ssl_write(&ssl, p, left)
                        : bio_send(bio, p, left);
        if (n == MBEDTLS_ERR_SSL_WANT_WRITE) {
          if (idle_secs() >= kStallSecs) return false;
          continue;
        }
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
        last_rx = Clock::now();
      }
      return true;
    };
    if (!send_all(req)) {
      out.err = "发送请求失败";
      goto done;
    }

    // sink != null：body 边收边写文件（大包下载，不在内存里囤整份）；
    // sink == null：body 累积进 raw（小请求，如索引），受 kRespCap 限制。
    std::string raw;
    unsigned char buf[16384];
    size_t header_end = 0, content_len = 0, last_report = 0, received = 0;
    bool sink_mode = sink != nullptr, write_err = false, chunked = false;
    bool reported = false, stalled = false;
    auto body_received = [&]() {
      return already + (sink_mode
                            ? received
                            : (raw.size() > header_end ? raw.size() - header_end : 0));
    };
    auto report = [&](bool final) {
      if (!prog || header_end == 0) return;
      size_t recv = body_received();
      // 首批数据立刻回调（哪怕不足 64KB），之后每 64KB 一次，慢网也不干等。
      if (!final && reported && recv - last_report < 65536) return;
      reported = true;
      last_report = recv;
      prog(recv, content_len > 0 ? content_len : total_hint, 0, prog_ctx);
    };
    auto emit_body = [&](const char* data, size_t len) {
      if (sink_mode) {
        if (std::fwrite(data, 1, len, sink) != len) write_err = true;
        else received += len;
      } else if (raw.size() < kRespCap) {
        size_t room = kRespCap - raw.size();
        raw.append(data, len < room ? len : room);
      }
    };
    for (;;) {
      if (!sink_mode && raw.size() >= kRespCap) break;
      int n = u.https ? mbedtls_ssl_read(&ssl, buf, sizeof buf)
                      : bio_recv(bio, buf, sizeof buf);
      if (n == MBEDTLS_ERR_SSL_WANT_READ) {
        if (idle_secs() >= kStallSecs) {
          stalled = true;
          break;
        }
        // 每秒刷新一次进度行（显示"等待 Ns"），让线路卡住时不再无声无息。
        heartbeat(body_received(), content_len);
        continue;
      }
      if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
      if (n <= 0) break;
      last_rx = Clock::now();
      last_idle_reported = 0;
      const char* data = reinterpret_cast<char*>(buf);
      size_t nn = static_cast<size_t>(n);
      if (header_end == 0) {
        raw.append(data, nn);
        size_t sep = raw.find("\r\n\r\n");
        if (sep != std::string::npos) {
          header_end = sep + 4;
          std::string hl = lower(raw.substr(0, sep));
          size_t cl = hl.find("\r\ncontent-length:");
          if (cl != std::string::npos)
            content_len = std::strtoul(hl.c_str() + cl + 17, nullptr, 10);
          chunked = hl.find("\r\ntransfer-encoding: chunked") != std::string::npos;
          if (raw.size() > header_end) {
            emit_body(raw.data() + header_end, raw.size() - header_end);
            if (sink_mode) raw.resize(header_end);  // 释放已写出的 body
          }
          // Range 请求却回了 200：服务器不支持续传，立刻停（别把整份又写进半截
          // 文件里白下几十/上百 MB），让上层清空重下。
          if (already > 0 && raw.compare(0, 5, "HTTP/") == 0) {
            size_t sp = raw.find(' ');
            int st = sp == std::string::npos ? 0 : std::atoi(raw.c_str() + sp + 1);
            if (st == 200) {
              out.range_ignored = true;
              break;
            }
          }
        }
      } else {
        emit_body(data, nn);
      }
      if (write_err) break;
      report(false);
    }
    if (stalled) {
      // 保留已写出的部分文件，交给上层带 Range 续传。
      out.err = "下载中断（" + std::to_string(kStallSecs) + " 秒无数据）";
      goto done;
    }
    report(true);
    if (u.https) mbedtls_ssl_close_notify(&ssl);
    if (write_err) { out.err = "写入下载文件失败"; goto done; }
    if (sink_mode && chunked) { out.err = "下载不支持 chunked 响应"; goto done; }

    size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) {
      out.err = "响应没有头部分隔（可能被截断）";
      goto done;
    }
    out.headers = raw.substr(0, sep);
    out.body = raw.substr(sep + 4);
    if (out.headers.compare(0, 5, "HTTP/") == 0) {
      // "HTTP/1.1 200 OK" -> take the token after the first space
      size_t sp = out.headers.find(' ');
      out.status = sp == std::string::npos ? 0
                                           : std::atoi(out.headers.c_str() + sp + 1);
      std::string hl = out.headers;
      std::string low = lower(hl);
      size_t pos = 0;
      while ((pos = low.find("\r\nlocation:", pos)) != std::string::npos) {
        size_t e = hl.find("\r\n", pos + 2);
        std::string v = trim(hl.substr(pos + 11, e - (pos + 11)));
        if (!v.empty()) out.location = v;
        pos += 2;
      }
      // chunked transfer: de-chunk so callers get the plain bytes
      if (low.find("\r\ntransfer-encoding: chunked") != std::string::npos) {
        std::string plain;
        size_t p = 0;
        while (p < out.body.size()) {
          size_t eol = out.body.find("\r\n", p);
          if (eol == std::string::npos) break;
          std::string hex = out.body.substr(p, eol - p);
          size_t semi = hex.find(';');
          if (semi != std::string::npos) hex = hex.substr(0, semi);
          unsigned long sz = std::strtoul(hex.c_str(), nullptr, 16);
          p = eol + 2;
          if (!sz) break;
          if (p + sz > out.body.size()) break;
          plain.append(out.body, p, sz);
          p += sz + 2;
        }
        out.body = plain;
      }
    }
    ok = out.status > 0;
  }

done:
  ::close(fd);
  mbedtls_x509_crt_free(&ca);
  mbedtls_ssl_free(&ssl);
  mbedtls_ssl_config_free(&conf);
  mbedtls_ctr_drbg_free(&drbg);
  return ok;
}

int cmd_zget(const Args& a) {
  std::string url, out_file, ua = "zcli/1.0", ca_file;
  std::string method = "GET";
  bool insecure = false, show_headers = false, to_stdout = false;
  bool list_cas = false;
  int max_redir = 8, timeout_ms = 30000;

  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s == "-o" && i + 1 < a.size()) out_file = a[++i];
    else if (s == "-O" && i + 1 < a.size()) {
      out_file = base_name(parse_url(a[++i]).path);
      if (out_file.empty() || out_file == "/") out_file = "index.html";
    }
    else if (s == "--header" || s == "-H") { if (i + 1 < a.size()) i++; }
    else if (s == "--user-agent" && i + 1 < a.size()) ua = a[++i];
    else if (s == "--ca" && i + 1 < a.size()) ca_file = a[++i];
    else if (s == "--max-redirs" && i + 1 < a.size()) max_redir = std::atoi(a[++i].c_str());
    else if (s == "--timeout" && i + 1 < a.size()) timeout_ms = std::atoi(a[++i].c_str()) * 1000;
    else if (s == "-I" || s == "--head") method = "HEAD";
    else if (s == "-i" || s == "--include") show_headers = true;
    else if (s == "-s" || s == "--silent") ;
    else if (s == "-L" || s == "--location") ;
    else if (s == "--insecure") insecure = true;
    else if (s == "--cas") list_cas = true;
    else if (s == "-h" || s == "--help") { wrln("用法: zget [-o 文件|-O] [-i] [--insecure] [--cas] URL"); return 0; }
    else if (!s.empty() && s[0] != '-') url = s;
  }

  if (list_cas) {
    mbedtls_x509_crt ca;
    mbedtls_x509_crt_init(&ca);
    size_t n = load_system_cas(&ca, "/system/etc/security/cacerts");
    mbedtls_x509_crt* it = &ca;
    size_t shown = 0;
    while (it) {
      char buf[256];
      if (mbedtls_x509_dn_gets(buf, sizeof buf, &it->subject) > 0 && shown < 8)
        wrln(std::string("  ") + buf);
      shown++;
      it = it->next;
    }
    mbedtls_x509_crt_free(&ca);
    wrln("系统信任锚 " + num(static_cast<long long>(n)) + " 张（来自 /system/etc/security/cacerts）");
    return n ? 0 : 1;
  }

  if (url.empty()) {
    err("缺少 URL");
    return 2;
  }

  std::string cur_url = url;
  HttpResult res;
  int hops = 0;
  while (true) {
    Url u = parse_url(cur_url);
    if (!u.ok) {
      err2("URL 无法解析", cur_url);
      return 2;
    }
    res = HttpResult{};
    if (!one_request(u, method, insecure, ua, timeout_ms, ca_file, res)) {
      err(res.err.empty() ? "请求失败" : res.err);
      return 1;
    }
    if (res.status >= 300 && res.status < 400 && !res.location.empty() &&
        hops < max_redir) {
      cur_url = resolve_against(u, res.location);
      hops++;
      continue;
    }
    break;
  }

  if (show_headers) {
    wr(res.headers);
    wrln("\n");
  }
  if (out_file.empty()) to_stdout = true;
  if (to_stdout) {
    wr(res.body);
    flush_out();
  } else if (!write_all(out_file, res.body)) {
    err2(out_file, strerror(errno));
    return 1;
  }
  if (!to_stdout)
    wrln("已写入 " + out_file + " (" + num(static_cast<long long>(res.body.size())) +
         " 字节, HTTP " + num(res.status) + ")");
  return res.status >= 200 && res.status < 400 ? 0 : 22;
}

}  // namespace

bool web_get(const std::string& url, std::string& body, std::string& err,
             const std::string& ua, NetProgress prog, void* ctx,
             size_t total_hint) {
  const int kMaxRedir = 8;
  std::string cur = url;
  for (int hop = 0;; hop++) {
    Url u = parse_url(cur);
    if (!u.ok) {
      err = "bad url: " + cur;
      return false;
    }
    HttpResult res;
    if (!one_request(u, "GET", false, ua, 30000, std::string(), res, prog, ctx,
                     total_hint)) {
      err = res.err.empty() ? "request failed" : res.err;
      return false;
    }
    if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
      if (hop >= kMaxRedir) {
        err = "too many redirects";
        return false;
      }
      cur = resolve_against(u, res.location);
      continue;
    }
    if (res.status != 200) {
      err = "HTTP " + num(res.status) + " for " + u.path;
      return false;
    }
    body.swap(res.body);
    return true;
  }
}

bool web_download(const std::string& url, const std::string& dst,
                  std::string& err, const std::string& ua, NetProgress prog,
                  void* ctx, size_t total_hint, size_t already) {
  const int kMaxRedir = 8;
  std::string cur = url;
  bool resume = already > 0;
  int restarted = 0;
  for (int hop = 0;; hop++) {
    Url u = parse_url(cur);
    if (!u.ok) { err = "bad url: " + cur; return false; }
    FILE* f = std::fopen(dst.c_str(), resume ? "ab" : "wb");
    if (!f) { err = "open " + dst + ": " + std::strerror(errno); return false; }
    HttpResult res;
    std::string hdr;
    if (resume) hdr = "Range: bytes=" + std::to_string(already) + "-\r\n";
    // 每次 recv 的超时放宽到 2 分钟，适应大文件慢速网络；body 直接写盘。
    bool ok = one_request(u, "GET", false, ua, 120000, std::string(), res, prog,
                          ctx, total_hint, f, resume ? already : 0, hdr);
    std::fclose(f);
    if (res.range_ignored) {
      // 服务器不支持 Range：清空半截文件，无 Range 重下一次（不算失败）。
      ::unlink(dst.c_str());
      resume = false;
      already = 0;
      if (restarted++ >= 1) {
        err = "服务器不支持断点续传";
        return false;
      }
      continue;
    }
    if (!ok) {
      // 保留已下载的部分：上层重试时带 Range 续传，不再从头再来。
      err = res.err.empty() ? "request failed" : res.err;
      return false;
    }
    if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
      if (hop >= kMaxRedir) { ::unlink(dst.c_str()); err = "too many redirects"; return false; }
      cur = resolve_against(u, res.location);
      continue;
    }
    if (resume && res.status == 200 && restarted == 0) {
      // 服务器忽略 Range：清掉半截文件，重下一次完整的。
      restarted++;
      ::unlink(dst.c_str());
      resume = false;
      already = 0;
      continue;
    }
    if (res.status != 200 && res.status != 206) {
      ::unlink(dst.c_str());
      err = "HTTP " + num(res.status) + " for " + u.path;
      return false;
    }
    return true;
  }
}

ZC_CMD("zget", cmd_zget, "HTTPS/HTTP GET with the system trust store (-o file -O -i --insecure --cas)");

}  // namespace zc
