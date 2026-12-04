// zcodec.cpp - 流式封装上游压缩库，避免把整份数据重复搬进中间缓冲。
#include "zcodec.h"

#include <bzlib.h>
#include <lzma.h>
#include <zlib.h>
#include <zstd.h>

#include <cstring>
#include <vector>
#include <unistd.h>

namespace zc {
namespace {

const size_t kChunk = 1u << 18;  // 256 KiB
const size_t kIo = 1u << 16;     // 64 KiB 流式 IO 块

bool bad(std::string& err, const char* what, const char* detail, int rc) {
  err = std::string(what) + ": " + (detail ? detail : "failed") +
        " (rc=" + std::to_string(rc) + ")";
  return false;
}

bool write_fd(int fd, const void* buf, size_t n) {
  const char* p = static_cast<const char*>(buf);
  while (n) {
    ssize_t w = ::write(fd, p, n);
    if (w > 0) { p += w; n -= static_cast<size_t>(w); continue; }
    if (w < 0 && errno == EINTR) continue;
    return false;
  }
  return true;
}

ssize_t read_fd(int fd, void* buf, size_t n) {
  for (;;) {
    ssize_t r = ::read(fd, buf, n);
    if (r >= 0) return r;
    if (errno == EINTR) continue;
    return -1;
  }
}

// ---------------------------------------------------------------- zlib / gzip
bool gz_compress(const std::string& in, int level, std::string& out,
                 std::string& err) {
  z_stream s;
  std::memset(&s, 0, sizeof(s));
  if (deflateInit2(&s, level < 1 ? 1 : (level > 9 ? 9 : level), Z_DEFLATED,
                   15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
    return bad(err, "gzip", "deflateInit2", -1);
  s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  s.avail_in = static_cast<uInt>(in.size());
  std::vector<char> buf(kChunk);
  int rc = Z_OK;
  do {
    s.next_out = reinterpret_cast<Bytef*>(buf.data());
    s.avail_out = static_cast<uInt>(buf.size());
    rc = deflate(&s, Z_FINISH);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
      deflateEnd(&s);
      return bad(err, "gzip", "deflate", rc);
    }
    out.append(buf.data(), buf.size() - s.avail_out);
  } while (rc != Z_STREAM_END);
  deflateEnd(&s);
  return true;
}

bool gz_decompress(const std::string& in, std::string& out, std::string& err) {
  z_stream s;
  std::memset(&s, 0, sizeof(s));
  // 15+32: 自动识别 gzip / zlib 头
  if (inflateInit2(&s, 15 + 32) != Z_OK)
    return bad(err, "gzip", "inflateInit2", -1);
  s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  s.avail_in = static_cast<uInt>(in.size());
  std::vector<char> buf(kChunk);
  int rc = Z_OK;
  do {
    s.next_out = reinterpret_cast<Bytef*>(buf.data());
    s.avail_out = static_cast<uInt>(buf.size());
    rc = inflate(&s, Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
      inflateEnd(&s);
      return bad(err, "gzip", "inflate", rc);
    }
    out.append(buf.data(), buf.size() - s.avail_out);
    if (rc == Z_STREAM_END && s.avail_in > 0) {
      // gzip 允许多 member 拼接；还有数据就继续解下一个
      if (inflateReset2(&s, 15 + 32) != Z_OK) {
        inflateEnd(&s);
        return bad(err, "gzip", "inflateReset2", -1);
      }
      rc = Z_OK;
    }
  } while (rc != Z_STREAM_END);
  inflateEnd(&s);
  return true;
}

// ------------------------------------------------------------------ xz / lzma
bool xz_compress(const std::string& in, int level, std::string& out,
                 std::string& err) {
  lzma_stream s = LZMA_STREAM_INIT;
  uint32_t preset = static_cast<uint32_t>(level < 0 ? 0 : (level > 9 ? 9 : level));
  if (level > 6) preset |= LZMA_PRESET_EXTREME;
  lzma_ret rc = lzma_easy_encoder(&s, preset, LZMA_CHECK_CRC64);
  if (rc != LZMA_OK) return bad(err, "xz", "lzma_easy_encoder", rc);
  s.next_in = reinterpret_cast<const uint8_t*>(in.data());
  s.avail_in = in.size();
  std::vector<uint8_t> buf(kChunk);
  do {
    s.next_out = buf.data();
    s.avail_out = buf.size();
    rc = lzma_code(&s, LZMA_FINISH);
    if (rc != LZMA_OK && rc != LZMA_STREAM_END) {
      lzma_end(&s);
      return bad(err, "xz", "lzma_code", rc);
    }
    out.append(reinterpret_cast<char*>(buf.data()), buf.size() - s.avail_out);
  } while (rc != LZMA_STREAM_END);
  lzma_end(&s);
  return true;
}

bool xz_decompress(const std::string& in, std::string& out, std::string& err) {
  lzma_stream s = LZMA_STREAM_INIT;
  // LZMA_CONCATENATED: 支持多流拼接（apt 的 Packages.xz 常见）
  lzma_ret rc = lzma_stream_decoder(&s, UINT64_MAX, LZMA_CONCATENATED);
  if (rc != LZMA_OK) return bad(err, "xz", "lzma_stream_decoder", rc);
  s.next_in = reinterpret_cast<const uint8_t*>(in.data());
  s.avail_in = in.size();
  std::vector<uint8_t> buf(kChunk);
  do {
    s.next_out = buf.data();
    s.avail_out = buf.size();
    rc = lzma_code(&s, LZMA_FINISH);
    if (rc != LZMA_OK && rc != LZMA_STREAM_END) {
      lzma_end(&s);
      return bad(err, "xz", "lzma_code", rc);
    }
    out.append(reinterpret_cast<char*>(buf.data()), buf.size() - s.avail_out);
  } while (rc != LZMA_STREAM_END);
  lzma_end(&s);
  return true;
}

// ----------------------------------------------------------------------- zstd
bool zst_compress(const std::string& in, int level, std::string& out,
                  std::string& err) {
  int lv = level < 1 ? 3 : (level > 19 ? 19 : level);
  size_t bound = ZSTD_compressBound(in.size());
  out.resize(bound);
  size_t n = ZSTD_compress(&out[0], bound, in.data(), in.size(), lv);
  if (ZSTD_isError(n)) {
    out.clear();
    return bad(err, "zstd", ZSTD_getErrorName(n), -1);
  }
  out.resize(n);
  return true;
}

bool zst_decompress(const std::string& in, std::string& out, std::string& err) {
  unsigned long long size = ZSTD_getFrameContentSize(in.data(), in.size());
  if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR) {
    // 流式解压，兼容不带内容大小的帧
    ZSTD_DStream* ds = ZSTD_createDStream();
    if (!ds) return bad(err, "zstd", "createDStream", -1);
    ZSTD_initDStream(ds);
    ZSTD_inBuffer ib{in.data(), in.size(), 0};
    std::vector<char> buf(kChunk);
    ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
    size_t rc;
    do {
      ob.pos = 0;
      rc = ZSTD_decompressStream(ds, &ob, &ib);
      if (ZSTD_isError(rc)) {
        ZSTD_freeDStream(ds);
        return bad(err, "zstd", ZSTD_getErrorName(rc), -1);
      }
      out.append(buf.data(), ob.pos);
    } while (ib.pos < ib.size || rc != 0);
    ZSTD_freeDStream(ds);
    return true;
  }
  out.resize(static_cast<size_t>(size));
  size_t n = ZSTD_decompress(&out[0], out.size(), in.data(), in.size());
  if (ZSTD_isError(n)) {
    out.clear();
    return bad(err, "zstd", ZSTD_getErrorName(n), -1);
  }
  out.resize(n);
  return true;
}

// ---------------------------------------------------------------------- bzip2
bool bz_compress(const std::string& in, int level, std::string& out,
                 std::string& err) {
  int lv = level < 1 ? 9 : (level > 9 ? 9 : level);
  unsigned int cap = static_cast<unsigned int>(in.size() + in.size() / 100 + 1024);
  out.resize(cap);
  unsigned int n = cap;
  int rc = BZ2_bzBuffToBuffCompress(&out[0], &n,
                                    const_cast<char*>(in.data()),
                                    static_cast<unsigned int>(in.size()),
                                    lv, 0, 30);
  if (rc != BZ_OK) {
    out.clear();
    return bad(err, "bzip2", "BZ2_bzBuffToBuffCompress", rc);
  }
  out.resize(n);
  return true;
}

bool bz_decompress(const std::string& in, std::string& out, std::string& err) {
  size_t cap = in.size() * 4 + 65536;
  for (int attempt = 0; attempt < 12; ++attempt) {
    out.resize(cap);
    unsigned int n = static_cast<unsigned int>(cap);
    int rc = BZ2_bzBuffToBuffDecompress(
        &out[0], &n, const_cast<char*>(in.data()),
        static_cast<unsigned int>(in.size()), 0, 0);
    if (rc == BZ_OK) {
      out.resize(n);
      return true;
    }
    if (rc != BZ_OUTBUFF_FULL) {
      out.clear();
      return bad(err, "bzip2", "BZ2_bzBuffToBuffDecompress", rc);
    }
    cap *= 2;
  }
  out.clear();
  return bad(err, "bzip2", "output too large", -1);
}

// ------------------------------------------------------------ 流式编解码
// 命令行工具直接用 fd → fd，全程 64 KiB 块，不做整文件内存副本。
bool gz_stream(int in, int out, int level, bool dec, std::string& err) {
  z_stream s{};
  std::vector<unsigned char> ib(kIo), ob(kIo);
  if (dec) {
    if (inflateInit2(&s, 15 + 32) != Z_OK)
      return bad(err, "gzip", "inflateInit2", -1);
  } else if (deflateInit2(&s, level < 1 ? 1 : (level > 9 ? 9 : level),
                          Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return bad(err, "gzip", "deflateInit2", -1);
  }
  bool ok = true;
  for (;;) {
    ssize_t n = read_fd(in, ib.data(), ib.size());
    if (n < 0) { ok = bad(err, "gzip", "read", -1); break; }
    bool eof = (n == 0);
    s.next_in = ib.data();
    s.avail_in = static_cast<uInt>(n);
    int rc = Z_OK;
    bool finished = false;
    do {
      s.next_out = ob.data();
      s.avail_out = static_cast<uInt>(ob.size());
      rc = dec ? inflate(&s, eof ? Z_FINISH : Z_NO_FLUSH)
               : deflate(&s, eof ? Z_FINISH : Z_NO_FLUSH);
      if (!write_fd(out, ob.data(), ob.size() - s.avail_out)) {
        ok = bad(err, "gzip", "write", -1);
        break;
      }
      if (rc == Z_STREAM_END) {
        if (dec && s.avail_in > 0) {
          if (inflateReset2(&s, 15 + 32) != Z_OK) {
            ok = bad(err, "gzip", "inflateReset2", -1);
            break;
          }
          continue;
        }
        finished = true;
        break;
      }
      if (rc != Z_OK && rc != Z_BUF_ERROR) {
        ok = bad(err, "gzip", "codec", rc);
        break;
      }
    } while (s.avail_in > 0 || s.avail_out == 0 ||
             (eof && rc != Z_STREAM_END));
    if (!ok || finished || eof) break;
  }
  if (dec) inflateEnd(&s); else deflateEnd(&s);
  return ok;
}

bool xz_stream(int in, int out, int level, bool dec, std::string& err) {
  lzma_stream s = LZMA_STREAM_INIT;
  uint32_t preset = static_cast<uint32_t>(level < 0 ? 0 : (level > 9 ? 9 : level));
  if (level > 6) preset |= LZMA_PRESET_EXTREME;
  lzma_ret init = dec ? lzma_stream_decoder(&s, UINT64_MAX, LZMA_CONCATENATED)
                      : lzma_easy_encoder(&s, preset, LZMA_CHECK_CRC64);
  if (init != LZMA_OK) return bad(err, "xz", "init", init);
  std::vector<uint8_t> ib(kIo), ob(kIo);
  bool ok = true;
  for (;;) {
    ssize_t n = read_fd(in, ib.data(), ib.size());
    if (n < 0) { ok = bad(err, "xz", "read", -1); break; }
    bool eof = (n == 0);
    s.next_in = ib.data();
    s.avail_in = static_cast<size_t>(n);
    lzma_ret rc = LZMA_OK;
    bool finished = false;
    do {
      s.next_out = ob.data();
      s.avail_out = ob.size();
      rc = lzma_code(&s, eof ? LZMA_FINISH : LZMA_RUN);
      if (!write_fd(out, ob.data(), ob.size() - s.avail_out)) {
        ok = bad(err, "xz", "write", -1);
        break;
      }
      if (rc == LZMA_STREAM_END) { finished = true; break; }
      if (rc != LZMA_OK) { ok = bad(err, "xz", "lzma_code", rc); break; }
    } while (s.avail_in > 0 || s.avail_out == 0 ||
             (eof && rc != LZMA_STREAM_END));
    if (!ok || finished || eof) break;
  }
  lzma_end(&s);
  return ok;
}

bool zst_stream(int in, int out, int level, bool dec, std::string& err) {
  std::vector<char> ib(kIo), ob(kIo);
  if (!dec) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    if (!c) return bad(err, "zstd", "createCCtx", -1);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel,
                           level < 1 ? 3 : (level > 19 ? 19 : level));
    bool ok = true;
    for (;;) {
      ssize_t n = read_fd(in, ib.data(), ib.size());
      if (n < 0) { ok = bad(err, "zstd", "read", -1); break; }
      bool eof = (n == 0);
      ZSTD_inBuffer input{ib.data(), static_cast<size_t>(n), 0};
      size_t rc;
      do {
        ZSTD_outBuffer output{ob.data(), ob.size(), 0};
        rc = ZSTD_compressStream2(c, &output, &input,
                                  eof ? ZSTD_e_end : ZSTD_e_continue);
        if (!write_fd(out, ob.data(), output.pos)) {
          ok = bad(err, "zstd", "write", -1);
          break;
        }
        if (ZSTD_isError(rc)) {
          ok = bad(err, "zstd", ZSTD_getErrorName(rc), -1);
          break;
        }
      } while (input.pos < input.size || (eof && rc != 0));
      if (!ok || eof) break;
    }
    ZSTD_freeCCtx(c);
    return ok;
  }
  ZSTD_DStream* d = ZSTD_createDStream();
  if (!d) return bad(err, "zstd", "createDStream", -1);
  ZSTD_initDStream(d);
  bool ok = true;
  for (;;) {
    ssize_t n = read_fd(in, ib.data(), ib.size());
    if (n < 0) { ok = bad(err, "zstd", "read", -1); break; }
    bool eof = (n == 0);
    ZSTD_inBuffer input{ib.data(), static_cast<size_t>(n), 0};
    do {
      ZSTD_outBuffer output{ob.data(), ob.size(), 0};
      size_t rc = ZSTD_decompressStream(d, &output, &input);
      if (!write_fd(out, ob.data(), output.pos)) {
        ok = bad(err, "zstd", "write", -1);
        break;
      }
      if (ZSTD_isError(rc)) {
        ok = bad(err, "zstd", ZSTD_getErrorName(rc), -1);
        break;
      }
      if (rc == 0 && input.pos < input.size) {
        ZSTD_initDStream(d);  // 下一帧
        continue;
      }
      if (rc == 0 && eof) break;
    } while (input.pos < input.size || (eof && n > 0));
    if (!ok || eof) break;
  }
  ZSTD_freeDStream(d);
  return ok;
}

bool bz2_stream(int in, int out, int level, bool dec, std::string& err) {
  bz_stream s{};
  int lv = level < 1 ? 9 : (level > 9 ? 9 : level);
  if (dec) {
    if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK)
      return bad(err, "bzip2", "decompressInit", -1);
  } else if (BZ2_bzCompressInit(&s, lv, 0, 30) != BZ_OK) {
    return bad(err, "bzip2", "compressInit", -1);
  }
  std::vector<char> ib(kIo), ob(kIo);
  bool ok = true;
  for (;;) {
    ssize_t n = read_fd(in, ib.data(), ib.size());
    if (n < 0) { ok = bad(err, "bzip2", "read", -1); break; }
    bool eof = (n == 0);
    s.next_in = ib.data();
    s.avail_in = static_cast<unsigned int>(n);
    int rc = BZ_OK;
    bool finished = false;
    do {
      s.next_out = ob.data();
      s.avail_out = static_cast<unsigned int>(ob.size());
      rc = dec ? BZ2_bzDecompress(&s)
               : BZ2_bzCompress(&s, eof ? BZ_FINISH : BZ_RUN);
      if (!write_fd(out, ob.data(), ob.size() - s.avail_out)) {
        ok = bad(err, "bzip2", "write", -1);
        break;
      }
      if (rc == BZ_STREAM_END) {
        if (dec && s.avail_in > 0) {
          BZ2_bzDecompressEnd(&s);
          if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK) {
            ok = bad(err, "bzip2", "reinit", -1);
            break;
          }
          continue;
        }
        finished = true;
        break;
      }
      // bzip2 的成功返回值不止 BZ_OK：BZ_RUN_OK=1 / BZ_FLUSH_OK=2 /
      // BZ_FINISH_OK=3 都是正常，只有负数才是错误。
      if (rc < 0) { ok = bad(err, "bzip2", "codec", rc); break; }
    } while (s.avail_in > 0 || s.avail_out == 0 ||
             (eof && rc != BZ_STREAM_END));
    if (!ok || finished || eof) break;
  }
  if (dec) BZ2_bzDecompressEnd(&s); else BZ2_bzCompressEnd(&s);
  return ok;
}

}  // namespace

bool codec_stream(int in_fd, int out_fd, Codec c, int level, bool decompress,
                  std::string& err) {
  switch (c) {
    case kRaw: {
      std::vector<char> b(kIo);
      for (;;) {
        ssize_t n = read_fd(in_fd, b.data(), b.size());
        if (n < 0) return bad(err, "raw", "read", -1);
        if (n == 0) return true;
        if (!write_fd(out_fd, b.data(), static_cast<size_t>(n)))
          return bad(err, "raw", "write", -1);
      }
    }
    case kGzip: return gz_stream(in_fd, out_fd, level, decompress, err);
    case kXz: return xz_stream(in_fd, out_fd, level, decompress, err);
    case kZstd: return zst_stream(in_fd, out_fd, level, decompress, err);
    case kBzip2: return bz2_stream(in_fd, out_fd, level, decompress, err);
  }
  return bad(err, "codec", "unknown format", -1);
}

Codec codec_detect(const std::string& d) {
  if (d.size() >= 2 && static_cast<unsigned char>(d[0]) == 0x1f &&
      static_cast<unsigned char>(d[1]) == 0x8b)
    return kGzip;
  if (d.size() >= 6 && std::memcmp(d.data(), "\xfd\x37\x7a\x58\x5a\x00", 6) == 0)
    return kXz;
  if (d.size() >= 4) {
    uint32_t m;
    std::memcpy(&m, d.data(), 4);
    if (m == 0xFD2FB528u || m == 0x184D2A50u || m == 0x184D2A51u ||
        m == 0x184D2A52u || m == 0x184D2A53u || m == 0x184D2A54u ||
        m == 0x184D2A55u || m == 0x184D2A56u || m == 0x184D2A57u ||
        m == 0x184D2A58u || m == 0x184D2A59u || m == 0x184D2A5Au ||
        m == 0x184D2A5Bu || m == 0x184D2A5Cu || m == 0x184D2A5Du ||
        m == 0x184D2A5Eu || m == 0x184D2A5Fu)
      return kZstd;  // 小端序魔数
  }
  if (d.size() >= 3 && d[0] == 'B' && d[1] == 'Z' && d[2] == 'h')
    return kBzip2;
  return kRaw;
}

const char* codec_name(Codec c) {
  switch (c) {
    case kGzip: return "gzip";
    case kXz: return "xz";
    case kZstd: return "zstd";
    case kBzip2: return "bzip2";
    default: return "raw";
  }
}

bool codec_compress(const std::string& in, Codec c, int level,
                    std::string& out, std::string& err) {
  switch (c) {
    case kRaw: out = in; return true;
    case kGzip: return gz_compress(in, level, out, err);
    case kXz: return xz_compress(in, level, out, err);
    case kZstd: return zst_compress(in, level, out, err);
    case kBzip2: return bz_compress(in, level, out, err);
  }
  return bad(err, "codec", "unknown format", -1);
}

bool codec_decompress(const std::string& in, Codec c,
                      std::string& out, std::string& err) {
  switch (c) {
    case kRaw: out = in; return true;
    case kGzip: return gz_decompress(in, out, err);
    case kXz: return xz_decompress(in, out, err);
    case kZstd: return zst_decompress(in, out, err);
    case kBzip2: return bz_decompress(in, out, err);
  }
  return bad(err, "codec", "unknown format", -1);
}

}  // namespace zc
