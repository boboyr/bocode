#pragma once

#include <huxerui/state.h>

#include <cstdint>
#include <string>
#include <vector>

namespace boterm {

/// 一条终端会话的元数据。id 是 :terminal 进程里的会话号；名字/顺序/活动索引
/// 只活在 C++ 模型里（Java 侧不关心名字）。
struct SessionEntry {
  std::int64_t id = -1;
  std::string name;
  bool exited = false;
};

/// 会话列表 / 顶栏状态 / 侧栏数据 / 平台视图指令通道的唯一事实来源。
/// 所有字段只在 HuxerUI UI 线程读写；Touch() 推一帧重组。
struct BotermModel {
  huxerui::State<uint64_t> revision{1};

  std::vector<SessionEntry> sessions;
  int active = -1;        // sessions 的下标；-1 表示还没有活动会话
  int counter = 0;        // 「会话N」命名计数
  std::string repo;       // 当前软件源（apt -repo 的回显）
  std::string status;     // 顶栏右侧状态（空 = 不显示）；初始「启动中…」
  bool ctrl_armed = false;
  bool perm_granted = false;  // 「所有文件访问」授权状态（打开侧栏时刷新）
  bool drawer_open = false;  // 侧栏是自绘浮层：这个字段直接决定是否叠那一层

  // 历史遗留字段（PlatformView 属性通道）。终端改成 C++ 控件后 new_seq /
  // delete_seq / run_seq / bench_seq 都不再有人消费；raw/ctrl_seq 仍用于
  // 「会话还没建好时把输入排起来」。
  std::int64_t new_seq = 0;
  std::int64_t delete_seq = 0;
  std::int64_t delete_id = -1;
  std::string run;
  std::int64_t run_seq = 0;
  std::int64_t bench = 0;
  std::int64_t bench_seq = 0;
  std::string raw;
  std::int64_t raw_seq = 0;
  std::int64_t ctrl_seq = 0;
  std::int64_t focus_seq = 0;

  // 待投递的启动参数（会话 ready 后真正下发）。
  std::string pending_run;
  bool pending_bench = false;
  // am start --es run 在同一次启动里会被 onCreate 和 onNewIntent 各送一遍，
  // 记一下刚下发的命令，短时间内重复的直接丢掉。
  std::string last_run_text;
  double last_run_at = 0.0;

  // 侧栏对话框状态。
  enum class Dialog { None, Menu, Rename, Delete, Source };
  Dialog dialog = Dialog::None;
  int dialog_session = -1;  // Menu/Rename/Delete 的会话下标
  std::string rename_input;
  std::string source_input;

  void Touch() { revision.Update([](uint64_t& value) { ++value; }); }

  // ---- 终端视图状态（widget 每帧回填；复制/选区靠它算行区间）----------------
  int term_rows = 0;     ///< 可见行数
  int term_history = 0;  ///< 回滚缓冲行数
  int term_scroll = 0;   ///< 从底部往上翻了多少行（0 = 现场）

  // 选区：绝对行号（0 = 回滚缓冲最老一行），sel_anchor 是起点、sel_focus 是手指。
  bool sel_active = false;
  int sel_anchor = 0;
  int sel_focus = 0;

  void BeginSelection(int line) {
    sel_active = true;
    sel_anchor = line;
    sel_focus = line;
    Touch();
  }

  void ExtendSelection(int line) {
    if (!sel_active || line == sel_focus) {
      return;
    }
    sel_focus = line;
    Touch();
  }

  void ClearSelection() {
    if (!sel_active) {
      return;
    }
    sel_active = false;
    Touch();
  }

  /// 复制当前选区；没有选区就复制整个可见屏。
  void CopySelectionOrScreen();

  /// 终端控件按格子算好的精确文本：直接送剪贴板并给状态提示。
  void CopyText(const std::string& text);

  /// adopt_ids 属性：已登记会话 id 的 csv（窗口重建/进程恢复后接管）。
  [[nodiscard]] std::string AdoptIdsCsv() const;

  /// 恢复（窗口重建 / 进程重建）：ids csv + \n 连接的名字 + 活动下标 + 计数。
  void RestoreSessions(const std::string& ids_csv, const std::string& names_joined, int active_index,
                       int counter_value);

  /// 启动参数 run/bench/drawer。run/bench 挂起等 ready；drawer 直接开侧栏。
  void PullIntent(std::string run_value, bool bench_value, bool drawer_value);

  /// widget 模式下：没有活动会话就建一个（$USR 没就绪时静默跳过，下一帧再试）。
  void EnsureSession(int rows, int cols);
  /// 打开/收起侧栏（打开时回读软件源与授权状态）。
  void OpenDrawer();
  void CloseDrawer();
  void RequestNewSession();
  void OnSessionReady(std::int64_t id, std::int64_t pid);
  void OnSessionExit(std::int64_t id, std::int64_t status_code);
  void OnCtrl(bool armed);
  /// PTY 有新数据：推进一次 C++ 合成帧（drawChild 用最新快照重绘终端）。
  /// 服务端已按 ≥16ms 节流；HuxerUI 帧调度会把连续 Touch 合并到同一帧。
  void OnData();
  /// 渲染卡死：交给 Java recoverWindow（限频 + recreate，会话不动）。
  void OnStall();
  void SwitchTo(int index);
  void DeleteSession(int index);
  void RenameSession(int index, std::string name);
  void RequestFocus();
  void SendRaw(std::string bytes);
  void ToggleCtrl();
  void SetRepo(std::string text);
  void SetStatus(std::string text);
  void RequestRepoRefresh();
  void ApplyRepoUrl(const std::string& url);

  [[nodiscard]] int ActiveIndex() const { return active; }
  [[nodiscard]] std::int64_t ActiveId() const;

  [[nodiscard]] int IndexOf(std::int64_t id) const;
  void FlushPending();
};

}  // namespace boterm
