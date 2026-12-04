// pty_host.h —— 应用进程内的 PTY 会话宿主（纯 C++）。
//
// Zig 核心（libboterm-core.so）导出的是一组 JNI 入口，这里用 dlopen/dlsym 拿函数
// 指针直接调，不依赖加载顺序；每个会话一条读线程，把 PTY 输出喂进 VT 网格并递增
// 版本号，UI 侧只按版本号决定要不要拉帧。
//
// 以前这套活在 BotermTerminalService（Java + AIDL）里，第二步把它搬到这里，
// Java 不再参与会话生命周期。

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace boterm {

class PtyHost {
public:
  static PtyHost& Shared();

  /// 新建会话：成功返回非负 id；失败返回 -1。
  int Create(int rows, int cols, const std::string& shell, const std::string& cwd,
             const std::string& argv_blob, const std::string& env_blob);

  void Write(int id, const void* data, std::size_t len);
  void Resize(int id, int rows, int cols);

  /// 网格版本号（每喂进一次新输出就 +1）。会话不存在返回 0。
  long long Version(int id);

  /// 把网格快照拉进 dst（长度必须是 rows*cols*4）。成功返回版本号，失败返回 -1。
  /// 快照内容跟随核心里的回滚偏移：ScrollBy() 之后再拉就是历史画面。
  long long Snapshot(int id, int* dst, int cells);

  /// 回滚：delta>0 往历史翻，delta<0 回到底部。返回夹紧后的偏移（0 = 最新）。
  int ScrollBy(int id, int delta);
  int ScrollOffset(int id);
  /// 回滚缓冲里的历史行数（不含当前屏幕）。
  int HistoryCount(int id);

  /// 绝对行区间 [from, to] 的文本（行号 0 = 历史最老一行）。
  std::string LineText(int id, int from, int to);

  /// 光标字（bit0 可见，bit2.. 列，bit17.. 行）。
  int Cursor(int id);

  /// Ctrl 锁存（虚拟键行的 Ctrl 键）。输入法上屏也要按它折叠成控制码。
  void SetCtrl(int id, bool armed);
  bool Ctrl(int id);

  int Pid(int id);
  bool Alive(int id);
  int ExitStatus(int id);
  void Release(int id);

  std::vector<int> Ids();

private:
  PtyHost();
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace boterm
