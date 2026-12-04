// deflate.cpp - self-contained DEFLATE (RFC 1951) encoder.
//
// No zlib.  Structure:
//   * LZ77 over a 32 KiB window: 3-byte hash chains, greedy matching with
//     one-step lazy evaluation (chain length / nice match tuned by level).
//   * Symbols are buffered into blocks of ~16K tokens; each block is emitted as
//     stored, fixed-Huffman or dynamic-Huffman, whichever costs fewest bits.
//   * Huffman code lengths come from a normal Huffman build; if the tree gets
//     deeper than the format allows, frequencies are halved and rebuilt (the
//     classic length-limiting trick, which always converges).
#include "inflate.h"

#include <algorithm>
#include <cstring>
#include <queue>
#include <utility>
#include <vector>

namespace zarc {
namespace {

const int kWindow = 32768;
const int kHashBits = 15;
const int kHashSize = 1 << kHashBits;
const int kMinMatch = 3;
const int kMaxMatch = 258;
const size_t kMaxTokens = 16384;
const size_t kMaxBlockBytes = 1u << 20;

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

// ---------------------------------------------------------------------------
// LSB-first bit writer
// ---------------------------------------------------------------------------
struct OutBits {
  std::string& out;
  uint64_t buf = 0;
  int cnt = 0;

  explicit OutBits(std::string& o) : out(o) {}

  void put(uint32_t v, int nbits) {
    if (nbits <= 0) return;
    uint64_t mask = (nbits >= 32) ? 0xFFFFFFFFull : ((1ull << nbits) - 1);
    buf |= (static_cast<uint64_t>(v) & mask) << cnt;
    cnt += nbits;
    while (cnt >= 8) {
      out.push_back(static_cast<char>(buf & 0xFF));
      buf >>= 8;
      cnt -= 8;
    }
  }

  void align() {
    if (cnt > 0) {
      out.push_back(static_cast<char>(buf & 0xFF));
      buf = 0;
      cnt = 0;
    }
  }
};

// ---------------------------------------------------------------------------
// Huffman code-length construction with a maximum depth
// ---------------------------------------------------------------------------
void huff_lengths(const uint32_t* freq, int n, int maxlen,
                  std::vector<uint8_t>& lens) {
  lens.assign(static_cast<size_t>(n), 0);
  std::vector<uint32_t> f(freq, freq + n);
  for (int attempt = 0; attempt < 64; attempt++) {
    std::vector<int> syms;
    syms.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; i++)
      if (f[i]) syms.push_back(i);
    std::fill(lens.begin(), lens.end(), static_cast<uint8_t>(0));
    if (syms.empty()) return;
    size_t k = syms.size();
    if (k == 1) {
      lens[syms[0]] = 1;
      return;
    }
    using P = std::pair<uint64_t, int>;
    std::priority_queue<P, std::vector<P>, std::greater<P>> pq;
    std::vector<int> parent(2 * k, -1);
    for (size_t j = 0; j < k; j++) pq.push(P(f[syms[j]], static_cast<int>(j)));
    int next = static_cast<int>(k);
    while (pq.size() > 1) {
      P a = pq.top();
      pq.pop();
      P b = pq.top();
      pq.pop();
      parent[a.second] = next;
      parent[b.second] = next;
      pq.push(P(a.first + b.first, next));
      next++;
    }
    int maxd = 0;
    for (size_t j = 0; j < k; j++) {
      int d = 0;
      int p = static_cast<int>(j);
      while (parent[p] != -1) {
        p = parent[p];
        d++;
      }
      lens[syms[j]] = static_cast<uint8_t>(d);
      if (d > maxd) maxd = d;
    }
    if (maxd <= maxlen) return;
    for (int i = 0; i < n; i++)
      if (f[i]) f[i] = (f[i] + 1) / 2;
  }
}

uint32_t reverse_bits(uint32_t v, int n) {
  uint32_t r = 0;
  for (int i = 0; i < n; i++) {
    r = (r << 1) | (v & 1u);
    v >>= 1;
  }
  return r;
}

// Canonical codes, stored bit-reversed (ready for the LSB-first writer).
struct EncTab {
  std::vector<uint16_t> code;
  std::vector<uint8_t> len;

  void build(const std::vector<uint8_t>& lens) {
    size_t n = lens.size();
    code.assign(n, 0);
    len.assign(lens.begin(), lens.end());
    int maxbits = 0;
    for (size_t i = 0; i < n; i++)
      if (lens[i] > maxbits) maxbits = lens[i];
    if (maxbits == 0) return;
    std::vector<int> count(static_cast<size_t>(maxbits) + 1, 0);
    for (size_t i = 0; i < n; i++) count[lens[i]]++;
    count[0] = 0;
    std::vector<int> next(static_cast<size_t>(maxbits) + 1, 0);
    int c = 0;
    for (int b = 1; b <= maxbits; b++) {
      c = (c + count[b - 1]) << 1;
      next[b] = c;
    }
    for (size_t i = 0; i < n; i++) {
      int l = lens[i];
      if (!l) continue;
      code[i] = static_cast<uint16_t>(reverse_bits(static_cast<uint32_t>(next[l]++), l));
    }
  }

  void put(OutBits& ob, int sym) const {
    ob.put(code[static_cast<size_t>(sym)], len[static_cast<size_t>(sym)]);
  }
};

// Fixed block code lengths.
void fixed_lens(std::vector<uint8_t>& ll, std::vector<uint8_t>& dl) {
  ll.assign(288, 8);
  for (int i = 0; i < 144; i++) ll[i] = 8;
  for (int i = 144; i < 256; i++) ll[i] = 9;
  for (int i = 256; i < 280; i++) ll[i] = 7;
  for (int i = 280; i < 288; i++) ll[i] = 8;
  dl.assign(30, 5);
}

const std::vector<uint8_t>& len_code_table() {
  static std::vector<uint8_t> t;
  if (t.empty()) {
    t.assign(259, 0);
    for (int code = 0; code < 29; code++) {
      int base = kLenBase[code];
      int span = 1 << kLenExtra[code];
      for (int k = 0; k < span && base + k <= 258; k++)
        t[base + k] = static_cast<uint8_t>(code);
    }
  }
  return t;
}

const std::vector<uint8_t>& dist_code_table() {
  static std::vector<uint8_t> t;
  if (t.empty()) {
    t.assign(32769, 0);
    for (int code = 0; code < 30; code++) {
      int base = kDistBase[code];
      int span = 1 << kDistExtra[code];
      for (int k = 0; k < span && base + k <= 32768; k++)
        t[base + k] = static_cast<uint8_t>(code);
    }
  }
  return t;
}

// ---------------------------------------------------------------------------
// Tokens
// ---------------------------------------------------------------------------
struct Tok {
  uint16_t lit;     // literal byte, or 257..285 length code
  uint16_t lextra;  // length extra-bit value
  uint16_t dsym;    // distance code
  uint16_t dextra;  // distance extra-bit value
  uint8_t lbits;    // length extra-bit count
  uint8_t dbits;    // distance extra-bit count
};

// ---------------------------------------------------------------------------
// Deflater
// ---------------------------------------------------------------------------
struct Deflater {
  const uint8_t* data;
  size_t n;
  size_t pos = 0;
  size_t block_start = 0;
  size_t max_chain = 128;
  int nice_len = 128;
  int max_lazy = 8;
  std::vector<int32_t> head;
  std::vector<int32_t> prev;
  std::vector<Tok> toks;
  std::string* out;
  std::string err;

  Deflater(const uint8_t* d, size_t len, int level, std::string* o)
      : data(d), n(len), out(o) {
    head.assign(kHashSize, -1);
    prev.assign(kWindow, -1);
    static const size_t chain[10] = {0, 4, 8, 16, 32, 48, 96, 192, 384, 640};
    if (level < 1) level = 1;
    if (level > 9) level = 9;
    max_chain = chain[level];
    nice_len = level <= 3 ? 32 : (level <= 6 ? 128 : 258);
    max_lazy = level <= 3 ? 4 : (level <= 6 ? 8 : 16);
    toks.reserve(kMaxTokens + 16);
  }

  static uint32_t hash3(const uint8_t* p) {
    return ((static_cast<uint32_t>(p[0]) << 10) ^
            (static_cast<uint32_t>(p[1]) << 5) ^ static_cast<uint32_t>(p[2])) &
           (kHashSize - 1);
  }

  void insert(size_t p) {
    if (p + 2 >= n) return;
    uint32_t h = hash3(data + p);
    prev[p & (kWindow - 1)] = head[h];
    head[h] = static_cast<int32_t>(p);
  }

  int longest_match(size_t p, int& dist_out) {
    dist_out = 0;
    if (p + kMinMatch > n) return 0;
    int maxlen = static_cast<int>(std::min<size_t>(kMaxMatch, n - p));
    if (maxlen < kMinMatch) return 0;
    uint32_t h = hash3(data + p);
    int32_t cand = head[h];
    size_t limit = p > kWindow ? p - kWindow : 0;
    int best = 0;
    size_t chain = 0;
    const uint8_t* b = data + p;
    while (cand >= 0 && static_cast<size_t>(cand) >= limit &&
           static_cast<size_t>(cand) < p && chain < max_chain) {
      const uint8_t* a = data + cand;
      if (best == 0 || a[best] == b[best]) {
        int l = 0;
        while (l < maxlen && a[l] == b[l]) l++;
        if (l > best) {
          best = l;
          dist_out = static_cast<int>(p - static_cast<size_t>(cand));
          if (best >= maxlen || best >= nice_len) break;
        }
      }
      cand = prev[static_cast<size_t>(cand) & (kWindow - 1)];
      chain++;
    }
    if (best < kMinMatch) {
      dist_out = 0;
      return 0;
    }
    return best;
  }

  void emit_lit(uint8_t c) {
    Tok t;
    t.lit = c;
    t.lextra = 0;
    t.dsym = 0;
    t.dextra = 0;
    t.lbits = 0;
    t.dbits = 0;
    toks.push_back(t);
  }

  void emit_match(int len, int dist) {
    int li = len_code_table()[static_cast<size_t>(len)];
    int di = dist_code_table()[static_cast<size_t>(dist)];
    Tok t;
    t.lit = static_cast<uint16_t>(257 + li);
    t.lbits = kLenExtra[li];
    t.lextra = static_cast<uint16_t>(len - kLenBase[li]);
    t.dsym = static_cast<uint16_t>(di);
    t.dbits = kDistExtra[di];
    t.dextra = static_cast<uint16_t>(dist - kDistBase[di]);
    toks.push_back(t);
  }

  void run() {
    OutBits ob(*out);
    while (pos < n) {
      int d1 = 0;
      int l1 = longest_match(pos, d1);
      if (l1 >= kMinMatch) {
        if (l1 < max_lazy && pos + 1 < n) {
          int d2 = 0;
          int l2 = longest_match(pos + 1, d2);
          if (l2 > l1) {
            emit_lit(data[pos]);
            insert(pos);
            pos++;
            if (need_flush()) flush_block(ob, false);
            continue;
          }
        }
        emit_match(l1, d1);
        for (int k = 0; k < l1; k++) insert(pos + static_cast<size_t>(k));
        pos += static_cast<size_t>(l1);
      } else {
        emit_lit(data[pos]);
        insert(pos);
        pos++;
      }
      if (need_flush()) flush_block(ob, false);
    }
    flush_block(ob, true);
    ob.align();
  }

  bool need_flush() const {
    return toks.size() >= kMaxTokens || (pos - block_start) >= kMaxBlockBytes;
  }

  // ---- block emission -----------------------------------------------------
  void flush_block(OutBits& ob, bool last) {
    size_t blen = pos - block_start;

    uint32_t lf[286];
    uint32_t df[30];
    std::memset(lf, 0, sizeof lf);
    std::memset(df, 0, sizeof df);
    uint64_t extra_bits = 0;
    for (const auto& t : toks) {
      lf[t.lit]++;
      extra_bits += t.lbits;
      if (t.lit >= 257) {
        df[t.dsym]++;
        extra_bits += t.dbits;
      }
    }
    lf[256]++;  // end-of-block
    // The format wants at least two codes in each tree, even if unused.
    int used = 0;
    for (int i = 0; i < 286; i++)
      if (lf[i]) used++;
    for (int i = 0; i < 286 && used < 2; i++)
      if (!lf[i]) {
        lf[i] = 1;
        used++;
      }
    int usedd = 0;
    for (int i = 0; i < 30; i++)
      if (df[i]) usedd++;
    for (int i = 0; i < 30 && usedd < 2; i++)
      if (!df[i]) {
        df[i] = 1;
        usedd++;
      }

    std::vector<uint8_t> ll, dl;
    huff_lengths(lf, 286, 15, ll);
    huff_lengths(df, 30, 15, dl);
    int hlit = 286;
    while (hlit > 257 && ll[static_cast<size_t>(hlit - 1)] == 0) hlit--;
    int hdist = 30;
    while (hdist > 1 && dl[static_cast<size_t>(hdist - 1)] == 0) hdist--;

    // Run-length encode the combined code lengths.
    static const uint8_t order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                      11, 4,  12, 3, 13, 2, 14, 1, 15};
    std::vector<uint8_t> all;
    all.reserve(static_cast<size_t>(hlit + hdist));
    for (int i = 0; i < hlit; i++) all.push_back(ll[static_cast<size_t>(i)]);
    for (int i = 0; i < hdist; i++) all.push_back(dl[static_cast<size_t>(i)]);

    struct ClRec {
      uint8_t sym;
      uint8_t ebits;
      uint8_t extra;
    };
    std::vector<ClRec> recs;
    recs.reserve(all.size());
    uint32_t clf[19];
    std::memset(clf, 0, sizeof clf);
    size_t i = 0;
    while (i < all.size()) {
      uint8_t v = all[i];
      size_t run = 1;
      while (i + run < all.size() && all[i + run] == v) run++;
      i += run;
      if (v == 0) {
        size_t left = run;
        while (left >= 11) {
          size_t r = left > 138 ? 138 : left;
          recs.push_back(ClRec{18, 7, static_cast<uint8_t>(r - 11)});
          clf[18]++;
          left -= r;
        }
        while (left >= 3) {
          size_t r = left > 10 ? 10 : left;
          recs.push_back(ClRec{17, 3, static_cast<uint8_t>(r - 3)});
          clf[17]++;
          left -= r;
        }
        while (left > 0) {
          recs.push_back(ClRec{0, 0, 0});
          clf[0]++;
          left--;
        }
      } else {
        recs.push_back(ClRec{v, 0, 0});
        clf[v]++;
        size_t left = run - 1;
        while (left >= 3) {
          size_t r = left > 6 ? 6 : left;
          recs.push_back(ClRec{16, 2, static_cast<uint8_t>(r - 3)});
          clf[16]++;
          left -= r;
        }
        while (left > 0) {
          recs.push_back(ClRec{v, 0, 0});
          clf[v]++;
          left--;
        }
      }
    }
    std::vector<uint8_t> cll;
    huff_lengths(clf, 19, 7, cll);
    int hclen = 19;
    while (hclen > 4 && cll[order[hclen - 1]] == 0) hclen--;

    // Cost of the dynamic block.
    uint64_t bits = 3 + 5 + 5 + 4 + static_cast<uint64_t>(3 * hclen);
    for (int k = 0; k < 19; k++) bits += static_cast<uint64_t>(clf[k]) * cll[k];
    uint64_t dyn = bits + extra_bits;
    for (int k = 0; k < hlit; k++)
      dyn += static_cast<uint64_t>(lf[k]) * ll[static_cast<size_t>(k)];
    for (int k = 0; k < hdist; k++)
      dyn += static_cast<uint64_t>(df[k]) * dl[static_cast<size_t>(k)];

    // Cost of a fixed block.
    std::vector<uint8_t> fll, fdl;
    fixed_lens(fll, fdl);
    uint64_t fix = 3 + extra_bits;
    for (int k = 0; k < 286; k++) fix += static_cast<uint64_t>(lf[k]) * fll[static_cast<size_t>(k)];
    for (int k = 0; k < 30; k++) fix += static_cast<uint64_t>(df[k]) * 5;

    // Cost of a stored block (single block only, so <= 65535 bytes).
    uint64_t stored = static_cast<uint64_t>(1) << 62;
    if (blen <= 65535) {
      stored = 3 + 7 + 32 + static_cast<uint64_t>(blen) * 8;
    }

    if (stored <= dyn && stored <= fix) {
      ob.put(last ? 1 : 0, 1);
      ob.put(0, 2);
      ob.align();
      uint32_t len = static_cast<uint32_t>(blen);
      ob.put(len & 0xFFFF, 16);
      ob.put((~len) & 0xFFFF, 16);
      for (size_t k = 0; k < blen; k++)
        ob.put(data[block_start + k], 8);
    } else if (fix <= dyn) {
      EncTab le, de;
      le.build(fll);
      de.build(fdl);
      ob.put(last ? 1 : 0, 1);
      ob.put(1, 2);
      emit_tokens(ob, le, de);
    } else {
      EncTab cle, le, de;
      cle.build(cll);
      le.build(ll);
      de.build(dl);
      ob.put(last ? 1 : 0, 1);
      ob.put(2, 2);
      ob.put(static_cast<uint32_t>(hlit - 257), 5);
      ob.put(static_cast<uint32_t>(hdist - 1), 5);
      ob.put(static_cast<uint32_t>(hclen - 4), 4);
      for (int k = 0; k < hclen; k++)
        ob.put(cll[order[k]], 3);
      for (const auto& r : recs) {
        cle.put(ob, r.sym);
        if (r.ebits) ob.put(r.extra, r.ebits);
      }
      emit_tokens(ob, le, de);
    }

    toks.clear();
    block_start = pos;
  }

  void emit_tokens(OutBits& ob, const EncTab& le, const EncTab& de) {
    for (const auto& t : toks) {
      le.put(ob, t.lit);
      if (t.lit >= 257) {
        if (t.lbits) ob.put(t.lextra, t.lbits);
        de.put(ob, t.dsym);
        if (t.dbits) ob.put(t.dextra, t.dbits);
      }
    }
    le.put(ob, 256);
  }
};

}  // namespace

bool deflate_raw(const uint8_t* in, size_t in_len, int level, std::string& out,
                 std::string& err) {
  out.clear();
  err.clear();
  // Deflate of an empty input still needs one final block; the loop below
  // emits it because flush_block(true) always runs.
  Deflater d(in, in_len, level, &out);
  d.run();
  if (!d.err.empty()) {
    err = d.err;
    return false;
  }
  return true;
}

}  // namespace zarc
