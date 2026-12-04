// inflate.cpp - self-contained DEFLATE (RFC 1951) decoder + gzip (RFC 1952)
// member wrapper + CRC32.  No zlib, no third-party code.
//
// Decoder outline:
//   * LSB-first bit reader with a 64-bit accumulator.
//   * Canonical Huffman tables expanded into a flat lookup table indexed by the
//     next `maxbits` bits (entries carry their code length so a truncated tail
//     still decodes when enough bits remain).
//   * Stored / fixed / dynamic blocks, 32K history rebuilt from the output
//     buffer itself (overlapping copies handled byte by byte).
#include "inflate.h"

#include <cstring>
#include <vector>

namespace zarc {
namespace {

// ---------------------------------------------------------------------------
// CRC32
// ---------------------------------------------------------------------------
struct Crc32Table {
  uint32_t t[256];
  Crc32Table() {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++)
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      t[i] = c;
    }
  }
};

const Crc32Table& crc_table() {
  static const Crc32Table tab;
  return tab;
}

// ---------------------------------------------------------------------------
// Bit reader
// ---------------------------------------------------------------------------
struct InBits {
  const uint8_t* d;
  size_t len;
  size_t off;      // bytes consumed into buf
  uint64_t buf;    // pending bits, LSB first
  int cnt;         // number of valid bits in buf
  bool oob;        // ran out of input during a hard fill

  InBits(const uint8_t* p, size_t n)
      : d(p), len(n), off(0), buf(0), cnt(0), oob(false) {}

  // Load until at least `need` bits are buffered; fails at end of input.
  bool fill(int need) {
    while (cnt < need) {
      if (off >= len) {
        oob = true;
        return false;
      }
      buf |= static_cast<uint64_t>(d[off++]) << cnt;
      cnt += 8;
    }
    return true;
  }

  // Load up to `need` bits, stopping at end of input without failing.
  void fill_soft(int need) {
    while (cnt < need && off < len) {
      buf |= static_cast<uint64_t>(d[off++]) << cnt;
      cnt += 8;
    }
  }

  uint32_t get(int n) {
    if (n <= 0) return 0;
    if (!fill(n)) return 0;
    uint32_t v = static_cast<uint32_t>(buf & ((1ull << n) - 1));
    buf >>= n;
    cnt -= n;
    return v;
  }

  void drop(int n) {
    buf >>= n;
    cnt -= n;
  }

  void align_byte() {
    int r = cnt & 7;
    if (r) drop(r);
  }

  // Number of whole input bytes fully consumed so far (bits dropped included).
  size_t bit_position() const { return off * 8 - static_cast<size_t>(cnt); }
};

// ---------------------------------------------------------------------------
// Canonical Huffman decode table
// ---------------------------------------------------------------------------
uint32_t reverse_bits(uint32_t v, int n) {
  uint32_t r = 0;
  for (int i = 0; i < n; i++) {
    r = (r << 1) | (v & 1u);
    v >>= 1;
  }
  return r;
}

struct Huff {
  int maxbits = 0;
  std::vector<uint32_t> tab;  // (len << 16) | symbol; 0 == invalid

  bool build(const uint8_t* lens, int n, int max_allowed, const char* what,
             std::string& err) {
    tab.clear();
    maxbits = 0;
    int mb = 0;
    for (int i = 0; i < n; i++)
      if (lens[i] > mb) mb = lens[i];
    if (mb == 0) return true;  // empty tree: every decode fails
    if (mb > max_allowed) {
      err = std::string("bad ") + what + " Huffman code lengths";
      return false;
    }
    maxbits = mb;
    tab.assign(static_cast<size_t>(1) << mb, 0);

    std::vector<int> count(static_cast<size_t>(mb) + 1, 0);
    for (int i = 0; i < n; i++)
      if (lens[i]) count[lens[i]]++;
    int left = 1;
    for (int b = 1; b <= mb; b++) {
      left <<= 1;
      left -= count[b];
      if (left < 0) {
        err = std::string("over-subscribed ") + what + " Huffman tree";
        return false;
      }
    }
    std::vector<int> next(static_cast<size_t>(mb) + 1, 0);
    int code = 0;
    for (int b = 1; b <= mb; b++) {
      code = (code + count[b - 1]) << 1;
      next[b] = code;
    }
    for (int i = 0; i < n; i++) {
      int l = lens[i];
      if (!l) continue;
      int c = next[l]++;
      uint32_t r = reverse_bits(static_cast<uint32_t>(c), l);
      uint32_t entry = (static_cast<uint32_t>(l) << 16) | static_cast<uint32_t>(i);
      for (size_t j = r; j < tab.size(); j += (static_cast<size_t>(1) << l))
        tab[j] = entry;
    }
    return true;
  }

  // Returns the decoded symbol, or -1 on invalid/truncated input.
  int decode(InBits& b) const {
    if (maxbits == 0) return -1;
    b.fill_soft(maxbits);
    uint32_t idx = static_cast<uint32_t>(b.buf & ((1ull << maxbits) - 1));
    uint32_t e = tab[idx];
    if (!e) return -1;
    int l = static_cast<int>(e >> 16);
    if (l > b.cnt) return -1;
    b.drop(l);
    return static_cast<int>(e & 0xFFFFu);
  }
};

// ---------------------------------------------------------------------------
// Fixed Huffman trees (RFC 1951 3.2.6)
// ---------------------------------------------------------------------------
void fixed_trees(Huff& lit, Huff& dist) {
  static bool init = false;
  static Huff L, D;
  if (!init) {
    uint8_t l[288];
    for (int i = 0; i < 144; i++) l[i] = 8;
    for (int i = 144; i < 256; i++) l[i] = 9;
    for (int i = 256; i < 280; i++) l[i] = 7;
    for (int i = 280; i < 288; i++) l[i] = 8;
    std::string e;
    L.build(l, 288, 15, "fixed literal/length", e);
    uint8_t d[30];
    for (int i = 0; i < 30; i++) d[i] = 5;
    D.build(d, 30, 15, "fixed distance", e);
    init = true;
  }
  lit = L;
  dist = D;
}

// Length / distance code tables (RFC 1951 3.2.5).
const uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10,  11,  13,
                               15, 17, 19, 23, 27, 31, 35, 43,  51,  59,
                               67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,
                                13,   17,   25,   33,   49,   65,    97,
                                129,  193,  257,  385,  513,  769,   1025,
                                1537, 2049, 3073, 4097, 6145, 8193,  12289,
                                16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

const size_t kOutLimit = static_cast<size_t>(1) << 31;  // 2 GiB safety cap

}  // namespace

// ---------------------------------------------------------------------------
// CRC32
// ---------------------------------------------------------------------------
uint32_t crc32_update(uint32_t crc, const void* data, size_t len) {
  const Crc32Table& tab = crc_table();
  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint32_t c = crc ^ 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) c = tab.t[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// Raw inflate
// ---------------------------------------------------------------------------
bool inflate_raw(const uint8_t* in, size_t in_len, std::string& out,
                 size_t* consumed, std::string& err) {
  out.clear();
  InBits b(in, in_len);
  bool last = false;

  while (!last) {
    last = b.get(1) != 0;
    if (b.oob) {
      err = "truncated deflate stream";
      return false;
    }
    uint32_t type = b.get(2);
    if (b.oob) {
      err = "truncated deflate stream";
      return false;
    }

    if (type == 0) {
      // Stored block.
      b.align_byte();
      if (!b.fill(32)) {
        err = "truncated stored block header";
        return false;
      }
      uint32_t len = b.get(16);
      uint32_t nlen = b.get(16);
      if ((len ^ 0xFFFFu) != nlen) {
        err = "stored block length check failed";
        return false;
      }
      if (b.cnt > 0) {
        // Drain buffered whole bytes first.
        while (b.cnt >= 8 && len > 0) {
          out.push_back(static_cast<char>(b.get(8)));
          len--;
        }
      }
      if (len > 0) {
        if (b.off + len > b.len) {
          err = "truncated stored block";
          return false;
        }
        out.append(reinterpret_cast<const char*>(b.d + b.off), len);
        b.off += len;
      }
      if (out.size() > kOutLimit) {
        err = "inflated data too large";
        return false;
      }
      continue;
    }

    Huff lit, dist;
    if (type == 1) {
      fixed_trees(lit, dist);
    } else if (type == 2) {
      int hlit = static_cast<int>(b.get(5)) + 257;
      int hdist = static_cast<int>(b.get(5)) + 1;
      int hclen = static_cast<int>(b.get(4)) + 4;
      if (b.oob) {
        err = "truncated dynamic block header";
        return false;
      }
      if (hlit > 286 || hdist > 30) {
        err = "bad dynamic block code counts";
        return false;
      }
      static const uint8_t order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                        11, 4,  12, 3, 13, 2, 14, 1, 15};
      uint8_t cl[19];
      std::memset(cl, 0, sizeof cl);
      for (int i = 0; i < hclen; i++) {
        cl[order[i]] = static_cast<uint8_t>(b.get(3));
        if (b.oob) {
          err = "truncated code-length table";
          return false;
        }
      }
      Huff clh;
      if (!clh.build(cl, 19, 7, "code-length", err)) return false;
      uint8_t lens[286 + 30];
      std::memset(lens, 0, sizeof lens);
      int n = hlit + hdist;
      int i = 0;
      while (i < n) {
        int s = clh.decode(b);
        if (s < 0) {
          err = "invalid code-length symbol";
          return false;
        }
        if (s < 16) {
          lens[i++] = static_cast<uint8_t>(s);
        } else if (s == 16) {
          if (i == 0) {
            err = "repeat with no previous code length";
            return false;
          }
          int r = 3 + static_cast<int>(b.get(2));
          if (i + r > n) {
            err = "code-length repeat overflows";
            return false;
          }
          uint8_t prev = lens[i - 1];
          while (r-- > 0) lens[i++] = prev;
        } else if (s == 17) {
          int r = 3 + static_cast<int>(b.get(3));
          if (i + r > n) {
            err = "code-length zero repeat overflows";
            return false;
          }
          i += r;
        } else {
          int r = 11 + static_cast<int>(b.get(7));
          if (i + r > n) {
            err = "code-length zero repeat overflows";
            return false;
          }
          i += r;
        }
        if (b.oob) {
          err = "truncated code lengths";
          return false;
        }
      }
      if (lens[256] == 0) {
        err = "missing end-of-block code";
        return false;
      }
      if (!lit.build(lens, hlit, 15, "literal/length", err)) return false;
      if (!dist.build(lens + hlit, hdist, 15, "distance", err)) return false;
    } else {
      err = "invalid deflate block type";
      return false;
    }

    // Decode the block body.
    for (;;) {
      int sym = lit.decode(b);
      if (sym < 0) {
        err = "invalid literal/length code";
        return false;
      }
      if (sym < 256) {
        out.push_back(static_cast<char>(sym));
        if (out.size() > kOutLimit) {
          err = "inflated data too large";
          return false;
        }
        continue;
      }
      if (sym == 256) break;
      int li = sym - 257;
      if (li >= 29) {
        err = "invalid length code";
        return false;
      }
      size_t len = kLenBase[li];
      if (kLenExtra[li]) {
        len += b.get(kLenExtra[li]);
        if (b.oob) {
          err = "truncated length extra bits";
          return false;
        }
      }
      int dsym = dist.decode(b);
      if (dsym < 0 || dsym >= 30) {
        err = "invalid distance code";
        return false;
      }
      size_t d = kDistBase[dsym];
      if (kDistExtra[dsym]) {
        d += b.get(kDistExtra[dsym]);
        if (b.oob) {
          err = "truncated distance extra bits";
          return false;
        }
      }
      if (d == 0 || d > out.size()) {
        err = "distance exceeds available history";
        return false;
      }
      size_t src = out.size() - d;
      for (size_t k = 0; k < len; k++) out.push_back(out[src + k]);
      if (out.size() > kOutLimit) {
        err = "inflated data too large";
        return false;
      }
    }
  }

  if (consumed) {
    size_t bits = b.bit_position();
    *consumed = (bits + 7) / 8;
    if (*consumed > in_len) *consumed = in_len;
  }
  return true;
}

// ---------------------------------------------------------------------------
// gzip
// ---------------------------------------------------------------------------
bool gzip_magic(const std::string& in) {
  return in.size() >= 2 && static_cast<uint8_t>(in[0]) == 0x1f &&
         static_cast<uint8_t>(in[1]) == 0x8b;
}

static uint32_t rd_le32(const std::string& s, size_t o) {
  return static_cast<uint32_t>(static_cast<uint8_t>(s[o])) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[o + 3])) << 24);
}

static void put_le32(std::string& s, uint32_t v) {
  s.push_back(static_cast<char>(v & 0xFF));
  s.push_back(static_cast<char>((v >> 8) & 0xFF));
  s.push_back(static_cast<char>((v >> 16) & 0xFF));
  s.push_back(static_cast<char>((v >> 24) & 0xFF));
}

bool gunzip_mem(const std::string& in, std::string& out, uint32_t* mtime,
                std::string& err) {
  out.clear();
  size_t pos = 0;
  size_t members = 0;
  if (mtime) *mtime = 0;
  while (pos < in.size()) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(in.data());
    size_t remaining = in.size() - pos;
    // Trailing zero padding between/after members is tolerated.
    if (remaining < 2) {
      bool all_zero = true;
      for (size_t i = pos; i < in.size(); i++)
        if (p[i] != 0) all_zero = false;
      if (all_zero) break;
      err = "trailing garbage after gzip data";
      return false;
    }
    if (!(p[pos] == 0x1f && p[pos + 1] == 0x8b)) {
      bool all_zero = true;
      for (size_t i = pos; i < in.size(); i++)
        if (p[i] != 0) all_zero = false;
      if (all_zero) break;
      err = (members == 0) ? "not in gzip format"
                           : "trailing garbage after gzip data";
      return false;
    }
    if (remaining < 10) {
      err = "truncated gzip header";
      return false;
    }
    uint8_t cm = p[pos + 2];
    uint8_t flg = p[pos + 3];
    if (cm != 8) {
      err = "unsupported gzip compression method (only deflate)";
      return false;
    }
    if (flg & 0xE0) {
      err = "reserved gzip header flags are set";
      return false;
    }
    uint32_t mt = rd_le32(in, pos + 4);
    if (members == 0 && mtime) *mtime = mt;
    size_t h = pos + 10;
    if (flg & 0x04) {  // FEXTRA
      if (h + 2 > in.size()) {
        err = "truncated gzip FEXTRA";
        return false;
      }
      size_t xlen = static_cast<uint8_t>(in[h]) |
                    (static_cast<size_t>(static_cast<uint8_t>(in[h + 1])) << 8);
      h += 2 + xlen;
      if (h > in.size()) {
        err = "truncated gzip FEXTRA";
        return false;
      }
    }
    if (flg & 0x08) {  // FNAME
      size_t start = h;
      while (h < in.size() && in[h] != '\0') h++;
      if (h >= in.size()) {
        err = "unterminated gzip FNAME";
        return false;
      }
      (void)start;
      h++;
    }
    if (flg & 0x10) {  // FCOMMENT
      while (h < in.size() && in[h] != '\0') h++;
      if (h >= in.size()) {
        err = "unterminated gzip FCOMMENT";
        return false;
      }
      h++;
    }
    if (flg & 0x02) {  // FHCRC
      h += 2;
      if (h > in.size()) {
        err = "truncated gzip FHCRC";
        return false;
      }
    }
    std::string body;
    size_t used = 0;
    if (!inflate_raw(p + h, in.size() - h, body, &used, err)) {
      err = std::string("gzip: ") + err;
      return false;
    }
    size_t trailer = h + used;
    if (trailer + 8 > in.size()) {
      err = "truncated gzip trailer";
      return false;
    }
    uint32_t want_crc = rd_le32(in, trailer);
    uint32_t want_size = rd_le32(in, trailer + 4);
    uint32_t got_crc = crc32_buf(body.data(), body.size());
    if (got_crc != want_crc) {
      err = "gzip CRC32 mismatch";
      return false;
    }
    if ((static_cast<uint32_t>(body.size()) & 0xFFFFFFFFu) != want_size) {
      err = "gzip length mismatch";
      return false;
    }
    out += body;
    if (out.size() > kOutLimit) {
      err = "gunzipped data too large";
      return false;
    }
    pos = trailer + 8;
    members++;
  }
  if (members == 0) {
    err = "not in gzip format";
    return false;
  }
  return true;
}

bool gzip_compress_mem(const std::string& in, int level, uint32_t mtime,
                       const std::string& orig_name, std::string& out,
                       std::string& err) {
  std::string body;
  if (!deflate_raw(reinterpret_cast<const uint8_t*>(in.data()), in.size(),
                   level, body, err))
    return false;
  out.clear();
  out.reserve(body.size() + 32 + orig_name.size());
  out.push_back(static_cast<char>(0x1f));
  out.push_back(static_cast<char>(0x8b));
  out.push_back(static_cast<char>(8));  // deflate
  uint8_t flg = orig_name.empty() ? 0 : 0x08;
  out.push_back(static_cast<char>(flg));
  put_le32(out, mtime);
  out.push_back(static_cast<char>(level >= 9 ? 2 : (level <= 1 ? 4 : 0)));  // XFL
  out.push_back(static_cast<char>(255));  // OS: unknown
  if (flg & 0x08) {
    out += orig_name;
    out.push_back('\0');
  }
  out += body;
  put_le32(out, crc32_buf(in.data(), in.size()));
  put_le32(out, static_cast<uint32_t>(in.size() & 0xFFFFFFFFu));
  return true;
}

}  // namespace zarc
