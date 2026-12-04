// inflate.h - self-contained DEFLATE / gzip / CRC32 support for zcli.
//
// No zlib.  Raw DEFLATE decode + encode, plus the gzip member wrapper and
// the IEEE CRC32 used by both gzip and zip.
//
// Everything works on in-memory buffers (the rest of zcli reads whole files
// anyway); callers feed byte ranges and receive std::string output.
//
// namespace zarc keeps these symbols out of the way of the command code.
#ifndef ZCLI_INFLATE_H
#define ZCLI_INFLATE_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace zarc {

// ---------------------------------------------------------------------------
// CRC32 (IEEE 802.3, reflected, poly 0xEDB88320) - as used by gzip and zip.
// crc32_update() lets callers chain chunks; crc32_buf() is the one-shot form.
// ---------------------------------------------------------------------------
uint32_t crc32_update(uint32_t crc, const void* data, size_t len);
inline uint32_t crc32_buf(const void* data, size_t len) {
  return crc32_update(0, data, len);
}

// ---------------------------------------------------------------------------
// Raw DEFLATE (RFC 1951)
// ---------------------------------------------------------------------------
// Decompress a raw deflate stream.  *consumed (optional) receives the number
// of input bytes the stream occupied, rounded up to a byte boundary, which is
// where a gzip trailer would start.  Returns false and fills `err` on corrupt
// input.
bool inflate_raw(const uint8_t* in, size_t in_len, std::string& out,
                 size_t* consumed, std::string& err);

// Compress to a raw deflate stream.  level is 1..9 (6 is the default).
bool deflate_raw(const uint8_t* in, size_t in_len, int level, std::string& out,
                 std::string& err);

// ---------------------------------------------------------------------------
// gzip (RFC 1952)
// ---------------------------------------------------------------------------
bool gzip_magic(const std::string& in);

// Decode all concatenated gzip members in `in`.  *mtime (optional) receives
// the MTIME field of the first member (0 when absent).
bool gunzip_mem(const std::string& in, std::string& out, uint32_t* mtime,
                std::string& err);

// Produce a single-member gzip file.  `orig_name`, when non-empty, is stored
// in the FNAME field (must not contain NUL).  mtime is the MTIME field.
bool gzip_compress_mem(const std::string& in, int level, uint32_t mtime,
                       const std::string& orig_name, std::string& out,
                       std::string& err);

}  // namespace zarc

#endif  // ZCLI_INFLATE_H
