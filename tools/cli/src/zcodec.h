// zcodec.h - 上游压缩库的内存态统一封装（zlib / liblzma / libzstd / libbz2）。
//
// 这些库全部由 命令移植/命令源码/zcore-build 从上游源码为 Android 交叉编译，
// 没有引入任何 Termux 的二进制或路径。tar/gzip/apt 共用它，压缩解压速度与
// Termux 原版同源（同一份上游算法实现，NDK clang -O2）。
#ifndef ZCLI_ZCODEC_H
#define ZCLI_ZCODEC_H

#include <string>

namespace zc {

enum Codec { kRaw = 0, kGzip = 1, kXz = 2, kZstd = 3, kBzip2 = 4 };

// 按文件头魔数判断压缩格式。
Codec codec_detect(const std::string& data);
const char* codec_name(Codec c);

bool codec_compress(const std::string& in, Codec c, int level,
                    std::string& out, std::string& err);
bool codec_decompress(const std::string& in, Codec c,
                      std::string& out, std::string& err);

// 流式版本：in_fd 读、out_fd 写，不在用户态缓存整份数据。
// 命令行工具（xz/zstd/bzip2/gzip）走这条路，避免多份 16 MiB 级的内存拷贝，
// 吞吐与上游原生 CLI 一致。
bool codec_stream(int in_fd, int out_fd, Codec c, int level, bool decompress,
                  std::string& err);

}  // namespace zc
#endif
