// codec.cpp - self-written bzip2 decoder and zip writer.  No third-party code:
// the Huffman/BWT/MTF decode is written here, and DEFLATE comes from
// zarc::deflate_raw (also this repository).
//
//   bzip2 -d / -c, bunzip2, bzcat : full bzip2 container decode
//   zip                           : store + deflate archive writer
#include "common.h"
#include "inflate.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

namespace zc {
namespace {

// ===========================================================================
// bzip2
// ===========================================================================
struct BitIn {
  const uint8_t* p;
  size_t n;
  size_t pos = 0;  // bit position
  bool bad = false;

  BitIn(const std::string& s)
      : p(reinterpret_cast<const uint8_t*>(s.data())), n(s.size()) {}

  uint32_t read(int bits) {
    uint32_t v = 0;
    for (int i = 0; i < bits; i++) {
      if (pos >= n * 8) {
        bad = true;
        return v;
      }
      uint32_t b = (p[pos >> 3] >> (7 - (pos & 7))) & 1u;
      v = (v << 1) | b;
      pos++;
    }
    return v;
  }
};

// Canonical Huffman table over symbol indices 0..m-1 with the given lengths.
struct Huff {
  std::vector<int> len;
  std::vector<int> next_code;
  std::vector<std::vector<int>> by_len;  // len -> symbols in ascending order

  void build(const std::vector<int>& lengths) {
    len = lengths;
    int maxl = 0;
    for (int l : len) maxl = std::max(maxl, l);
    std::vector<int> bl_count(maxl + 2, 0);
    for (int l : len)
      if (l > 0) bl_count[l]++;
    next_code.assign(maxl + 2, 0);
    int code = 0;
    for (int bits = 1; bits <= maxl; bits++) {
      code = (code + bl_count[bits - 1]) << 1;
      next_code[bits] = code;
    }
    by_len.assign(maxl + 1, {});
    for (size_t s = 0; s < len.size(); s++)
      if (len[s] > 0) by_len[len[s]].push_back(static_cast<int>(s));
    max_len_ = maxl;
  }

  int decode(BitIn& br) const {
    uint32_t c = 0;
    for (int l = 1; l <= max_len_; l++) {
      c = (c << 1) | br.read(1);
      uint32_t base = static_cast<uint32_t>(next_code[l]);
      uint32_t cnt = static_cast<uint32_t>(by_len[l].size());
      if (c >= base && c < base + cnt) return by_len[l][c - base];
    }
    return -1;
  }

 private:
  int max_len_ = 0;
};

// inverse Burrows-Wheeler + RLE1 for one block
bool bz_unsort(const std::vector<uint8_t>& data, uint32_t orig, std::string& out,
               std::string& err) {
  const size_t n = data.size();
  std::vector<uint32_t> t2f(n);
  {
    std::vector<uint32_t> occ(256, 0);
    for (uint8_t c : data) occ[c]++;
    std::vector<uint32_t> base(256, 0);  // base[c] = #chars strictly less than c
    uint32_t acc = 0;
    for (int c = 0; c < 256; c++) { base[c] = acc; acc += occ[c]; }
    std::vector<uint32_t> ptr = base;
    for (size_t i = 0; i < n; i++) t2f[ptr[data[i]]++] = static_cast<uint32_t>(i);
  }
  std::string plain;
  plain.reserve(n);
  uint32_t curr = t2f[orig < n ? orig : 0];
  for (size_t i = 0; i < n; i++) {
    plain.push_back(static_cast<char>(data[curr]));
    curr = t2f[curr];
  }
  // RLE1: four equal bytes followed by a count byte n -> 4+n copies
  size_t i = 0;
  while (i < plain.size()) {
    char c = plain[i];
    if (i + 4 <= plain.size() && plain[i + 1] == c && plain[i + 2] == c &&
        plain[i + 3] == c) {
      i += 4;
      if (i >= plain.size()) {
        err = "bzip2 RLE 计数越界";
        return false;
      }
      int extra = static_cast<unsigned char>(plain[i]);
      i++;
      for (int k = 0; k < 4 + extra; k++) out.push_back(c);
    } else {
      out.push_back(c);
      i++;
    }
  }
  return true;
}

bool bz_decode(const std::string& in, std::string& out, std::string& err) {
  if (in.size() < 4 || in.compare(0, 3, "BZh") != 0) {
    err = "不是 bzip2 数据";
    return false;
  }
  int level = in[3] - '0';
  if (level < 1 || level > 9) {
    err = "bzip2 块大小字段非法";
    return false;
  }
  size_t block_max = static_cast<size_t>(level) * 100000;
  BitIn br(in);
  br.pos = 32;  // skip 'BZh' + level
  bool any_block = false;

  while (true) {
    // NOTE: two separate statements - the operands of `|` have unspecified
    // evaluation order, and each read() advances the cursor.
    uint32_t hi = br.read(24);
    uint32_t lo = br.read(24);
    uint64_t magic = (static_cast<uint64_t>(hi) << 24) | lo;
    if (br.bad) {
      err = "bzip2 数据被截断";
      return false;
    }
    if (magic == 0x177245385090ull) {  // stream footer (17 72 45 38 50 90)
      br.read(32);
      return any_block;
    }
    if (magic != 0x314159265359ull) {
      err = "bzip2 块魔数不匹配";
      return false;
    }
    br.read(32);                        // combined CRC
    br.read(1);                         // randomized (payload never is)
    uint32_t orig = br.read(24);        // primary index

    // ---- symbol map: first 16 single bits mark which groups are used, then
    // for each used group 16 more single bits mark its symbols. ----
    bool in_use[256] = {false};
    int n_used = 0;
    bool group_used[16] = {false};
    for (int i = 0; i < 16; i++) group_used[i] = br.read(1) != 0;
    for (int i = 0; i < 16; i++) {
      if (!group_used[i]) continue;
      for (int j = 0; j < 16; j++)
        if (br.read(1)) in_use[i * 16 + j] = true;
    }
    for (bool b : in_use)
      if (b) n_used++;
    if (n_used == 0) {
      err = "bzip2 块没有符号表";
      return false;
    }
    std::vector<int> seq2sym(n_used);
    {
      int j = 0;
      for (int i = 0; i < 256; i++)
        if (in_use[i]) seq2sym[j++] = i;
    }

    // ---- selectors ----
    int n_groups = static_cast<int>(br.read(3));
    int n_selectors = static_cast<int>(br.read(15));
    if (n_groups < 2 || n_groups > 6 || n_selectors <= 0 || n_selectors > 18000) {
      err = "bzip2 selector 头损坏";
      return false;
    }
    std::vector<int> mtf(n_groups);
    for (int i = 0; i < n_groups; i++) mtf[i] = i;
    std::vector<int> sel(n_selectors);
    for (int i = 0; i < n_selectors; i++) {
      int z = 0;
      while (br.read(1)) {
        if (++z >= n_groups) {
          err = "bzip2 selector 越界";
          return false;
        }
      }
      sel[i] = mtf[z];
      for (int k = z; k > 0; k--) mtf[k] = mtf[k - 1];
      mtf[0] = sel[i];
    }

    // ---- coding tables.  Alphabet is nUsed+2: 0=RUNA, 1=RUNB, 2..nUsed+1,
    // and the last value is EOB.  Per group: a 5-bit initial length, then for
    // each symbol 0 = stop, 10 = +1, 11 = -1 (repeatable). ----
    const int alpha = n_used + 2;
    const int eob = alpha - 1;
    std::vector<Huff> tables(n_groups);
    for (int g = 0; g < n_groups; g++) {
      int curr = static_cast<int>(br.read(5));
      std::vector<int> len(alpha, 0);
      for (int i = 0; i < alpha; i++) {
        while (true) {
          if (curr < 1 || curr > 20) {
            err = "bzip2 码长越界";
            return false;
          }
          if (br.read(1) == 0) break;
          if (br.read(1) == 0) curr++;
          else curr--;
        }
        len[i] = curr;
      }
      tables[g].build(len);
    }

    // ---- decode the transformed stream ----
    std::vector<uint8_t> data;
    data.reserve(block_max);
    std::vector<int> m(n_used);
    for (int i = 0; i < n_used; i++) m[i] = seq2sym[i];

    int group_no = -1, group_pos = 0;
    auto next_sym = [&](int* out) -> bool {
      if (group_pos == 0) {
        group_no++;
        if (group_no >= n_selectors) return false;
        group_pos = 50;
      }
      group_pos--;
      int s = tables[sel[group_no]].decode(br);
      if (s < 0 || s >= alpha || br.bad) return false;
      *out = s;
      return true;
    };

    int sym = -1;
    if (!next_sym(&sym)) {
      err = "bzip2 数据流损坏";
      return false;
    }
    while (true) {
      if (sym == eob) break;
      if (sym == 0 || sym == 1) {  // RUNA / RUNB -> repeats of the MTF front
        long long es = -1, n = 1;
        do {
          es += static_cast<long long>(sym + 1) * n;
          n <<= 1;
          if (!next_sym(&sym)) {
            err = "bzip2 selector 用尽或符号越界";
            return false;
          }
        } while (sym == 0 || sym == 1);
        es++;
        if (data.size() + static_cast<size_t>(es) > block_max) {
          err = "bzip2 块超出声明大小";
          return false;
        }
        for (long long k = 0; k < es; k++)
          data.push_back(static_cast<uint8_t>(m[0]));
        continue;  // sym is already loaded for the next iteration
      }
      // normal symbol: MTF index = sym - 1 (index 0 only ever arrives as a run)
      size_t nn = static_cast<size_t>(sym - 1);
      if (nn == 0 || nn >= static_cast<size_t>(n_used)) {
        err = "bzip2 MTF 索引越界";
        return false;
      }
      int ch = m[nn];
      for (size_t k = nn; k > 0; k--) m[k] = m[k - 1];
      m[0] = ch;
      if (data.size() >= block_max) {
        err = "bzip2 块超出声明大小";
        return false;
      }
      data.push_back(static_cast<uint8_t>(ch));
      if (!next_sym(&sym)) {
        err = "bzip2 selector 用尽或符号越界";
        return false;
      }
    }
    if (data.empty()) {
      err = "bzip2 块为空";
      return false;
    }
    if (orig >= data.size()) {
      err = "bzip2 primary index 越界";
      return false;
    }
    if (!bz_unsort(data, orig, out, err)) return false;
    any_block = true;
  }
}

// ===========================================================================
// zip writer
// ===========================================================================
void put16(std::string& s, uint16_t v) {
  s.push_back(static_cast<char>(v & 0xff));
  s.push_back(static_cast<char>((v >> 8) & 0xff));
}
void put32(std::string& s, uint32_t v) {
  for (int i = 0; i < 4; i++) s.push_back(static_cast<char>((v >> (i * 8)) & 0xff));
}

void dos_stamp(time_t t, uint16_t* dosdate, uint16_t* dostime) {
  struct tm tb;
  memset(&tb, 0, sizeof tb);
  time_t tt = t;
  tb = *localtime(&tt);
  int year = tb.tm_year + 1900;
  if (year < 1980) year = 1980;
  *dosdate = static_cast<uint16_t>(((year - 1980) << 9) | ((tb.tm_mon + 1) << 5) |
                                   tb.tm_mday);
  *dostime = static_cast<uint16_t>((tb.tm_hour << 11) | (tb.tm_min << 5) |
                                   (tb.tm_sec / 2));
}

struct ZipItem {
  std::string path;
  std::string name;
  bool dir = false;
  uint32_t size = 0;
  uint32_t mtime = 0;
};

void collect_zip(const std::string& p, const std::string& base, bool recursive,
                 bool junk, std::vector<ZipItem>& out) {
  struct stat st;
  if (lstat(p.c_str(), &st) != 0) {
    err2(p, strerror(errno));
    return;
  }
  std::string leaf = junk ? base_name(p) : base_name(p);
  std::string name = base.empty() ? leaf : join_path(base, leaf);
  uint16_t dd = 0, dt = 0;
  dos_stamp(st.st_mtime, &dd, &dt);
  uint32_t stamp = (static_cast<uint32_t>(dd) << 16) | dt;
  if (S_ISDIR(st.st_mode)) {
    if (!recursive) return;
    out.push_back(ZipItem{p, name + "/", true, 0, stamp});
    std::vector<std::string> names;
    if (list_dir(p, names) == 0) {
      std::sort(names.begin(), names.end());
      for (const auto& n : names)
        if (n != "." && n != "..")
          collect_zip(join_path(p, n), junk ? "" : name, true, junk, out);
    }
    return;
  }
  out.push_back(ZipItem{p, name, false, static_cast<uint32_t>(st.st_size), stamp});
}

int make_zip(const std::string& archive, std::vector<ZipItem> items, int level,
             std::string& err) {
  // stable order
  std::sort(items.begin(), items.end(),
            [](const ZipItem& a, const ZipItem& b) { return a.name < b.name; });
  std::string body, central;
  for (const auto& it : items) {
    std::string payload;
    uint32_t crc = 0;
    uint16_t method = 0;
    uint32_t uncomp = it.size;
    if (!it.dir) {
      if (!read_all(it.path, payload)) {
        err = it.path + ": 读取失败";
        return 1;
      }
      crc = zarc::crc32_buf(payload.data(), payload.size());
      uncomp = static_cast<uint32_t>(payload.size());
      if (level > 0) {
        std::string original = payload;
        std::string defl;
        if (zarc::deflate_raw(reinterpret_cast<const uint8_t*>(original.data()),
                              original.size(), level, defl, err) &&
            defl.size() + 12 < original.size()) {
          payload = defl;
          method = 8;
        }
        err.clear();
      }
    }
    uint16_t dd = static_cast<uint16_t>((it.mtime >> 16) & 0xffff);
    uint16_t dt = static_cast<uint16_t>(it.mtime & 0xffff);
    uint32_t offset = static_cast<uint32_t>(body.size());

    std::string lh;
    put32(lh, 0x04034b50);
    put16(lh, 20);
    put16(lh, 0);
    put16(lh, method);
    put16(lh, dt);
    put16(lh, dd);
    put32(lh, crc);
    put32(lh, static_cast<uint32_t>(payload.size()));
    put32(lh, uncomp);
    put16(lh, static_cast<uint16_t>(it.name.size()));
    put16(lh, 0);
    lh += it.name;
    body += lh;
    body += payload;

    std::string ch;
    put32(ch, 0x02014b50);
    put16(ch, 20);
    put16(ch, 20);
    put16(ch, 0);
    put16(ch, method);
    put16(ch, dt);
    put16(ch, dd);
    put32(ch, crc);
    put32(ch, static_cast<uint32_t>(payload.size()));
    put32(ch, uncomp);
    put16(ch, static_cast<uint16_t>(it.name.size()));
    put16(ch, 0);
    put16(ch, 0);
    put16(ch, 0);
    put16(ch, 0);
    put32(ch, it.dir ? 0x10u : 0u);
    put32(ch, offset);
    ch += it.name;
    central += ch;
  }
  std::string end;
  put32(end, 0x06054b50);
  put16(end, 0);
  put16(end, 0);
  put16(end, static_cast<uint16_t>(items.size()));
  put16(end, static_cast<uint16_t>(items.size()));
  put32(end, static_cast<uint32_t>(central.size()));
  put32(end, static_cast<uint32_t>(body.size()));
  put16(end, 0);

  if (!write_all(archive, body + central + end)) {
    err = archive + ": 写入失败";
    return 1;
  }
  return 0;
}

// ===========================================================================
// commands
// ===========================================================================
int do_bunzip(std::vector<std::string> files, bool to_stdout,
              const std::string& caller) {
  (void)caller;
  if (files.empty()) files.push_back("-");
  int rc = 0;
  for (const auto& p : files) {
    std::string data;
    if (!read_all(p, data)) {
      if (p != "-") err2(p, strerror(errno));
      rc = 1;
      continue;
    }
    std::string out, e;
    if (!bz_decode(data, out, e)) {
      err(p + ": " + e);
      rc = 1;
      continue;
    }
    if (to_stdout || p == "-") {
      wr(out);
      flush_out();
      continue;
    }
    std::string dst = ends_with(p, ".bz2") ? p.substr(0, p.size() - 4) : p + ".out";
    if (!write_all(dst, out)) {
      err2(dst, strerror(errno));
      rc = 1;
      continue;
    }
    ::unlink(p.c_str());
  }
  return rc;
}

int cmd_bzip2(const Args& a) {
  bool dec = false, to_stdout = false;
  std::vector<std::string> files;
  for (const auto& s : a) {
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c == 'd') dec = true;
        else if (c == 'c' || c == 't') to_stdout = true;
        else if (c == 'k' || c == 'f' || c == 'v' || (c >= '1' && c <= '9')) ;
        else {
          err2("未知选项", std::string(1, c));
          return 1;
        }
      }
    } else {
      files.push_back(s);
    }
  }
  if (dec) return do_bunzip(files, to_stdout, "bzip2");
  err("本包的 bzip2 只做解压（-d / -c）；压缩请用 gzip 或 zip");
  return 1;
}

int cmd_bunzip2(const Args& a) {
  bool to_stdout = false;
  std::vector<std::string> files;
  for (const auto& s : a) {
    if (s == "-c" || s == "--stdout") to_stdout = true;
    else if (s.size() > 1 && s[0] == '-') ;
    else files.push_back(s);
  }
  return do_bunzip(files, to_stdout, "bunzip2");
}

int cmd_bzcat(const Args& a) {
  std::vector<std::string> files;
  for (const auto& s : a) {
    if (s.size() > 1 && s[0] == '-') ;
    else files.push_back(s);
  }
  return do_bunzip(files, true, "bzcat");
}

int cmd_zip(const Args& a) {
  bool recursive = false, store_only = false, verbose = false, junk = false;
  std::string out;
  std::vector<std::string> inputs;
  int level = 6;
  for (size_t i = 0; i < a.size(); i++) {
    const std::string& s = a[i];
    if (s.size() > 1 && s[0] == '-' && s != "-") {
      for (size_t k = 1; k < s.size(); k++) {
        char c = s[k];
        if (c == 'r') recursive = true;
        else if (c == '0') store_only = true;
        else if (c == 'v') verbose = true;
        else if (c == 'j') junk = true;
        else if (c >= '1' && c <= '9') level = c - '0';
        else if (c == 'q' || c == 'X' || c == 'D') ;
        else {
          err2("未知选项", std::string(1, c));
          return 1;
        }
      }
    } else if (out.empty()) {
      out = s;
    } else {
      inputs.push_back(s);
    }
  }
  if (out.empty() || inputs.empty()) {
    err("用法: zip [-r] [-0] [-j] 归档.zip 文件...");
    return 1;
  }
  std::vector<ZipItem> items;
  for (const auto& p : inputs) collect_zip(p, "", recursive, junk, items);
  if (items.empty()) {
    err("没有可写入的文件");
    return 1;
  }
  std::string e;
  int rc = make_zip(out, items, store_only ? 0 : level, e);
  if (rc) {
    err("zip: " + e);
    return rc;
  }
  if (verbose)
    for (const auto& it : items) wrln("  加入 " + it.name);
  wrln(out + ": 写入 " + num(static_cast<long long>(items.size())) + " 项");
  return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("bzip2", cmd_bzip2, "decompress bzip2 (-d / -c; compressing not built)");
ZC_CMD("bunzip2", cmd_bunzip2, "decompress bzip2 files (-c to stdout)");
ZC_CMD("bzcat", cmd_bzcat, "write bzip2-compressed files to stdout");
ZC_CMD("zip", cmd_zip, "create a zip archive (-r recursive -0 store -j junk -v)");

}  // namespace zc
