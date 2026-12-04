// terminal_widget.cpp —— 终端作为 HuxerUI 的自绘控件（第二步）。
//
// 之前终端是「Android View + PlatformView」：Java 侧一个 View 负责触摸/按键/IME，
// 绘制再穿过 JNI 回到 C++。现在整个终端就是一个 C++ 节点：
//   * 绘制      NodeExtension::PaintBehind/AboveContent + PaintContext
//   * 输入      OnPointer（点按聚焦）、OnKey（功能键/可打印字符）
//   * 输入法    TextInputClient（UiWindow 的文本输入会话，IME 直接上屏）
//   * 会话      PtyHost（同进程 PTY，读线程喂 VT 网格）
//
// Java 侧不再有任何终端视图/服务/AIDL 参与。

#include "terminal_widget.h"

#include "pty_host.h"
#include "usr_env.h"

#include <android/log.h>
#include <huxerui/huxerui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace boterm {

using namespace huxerui;

namespace {

constexpr int kAttrBold = 1 << 0;
constexpr int kAttrDim = 1 << 1;
constexpr int kAttrItalic = 1 << 2;
constexpr int kAttrUnderline = 1 << 3;
constexpr int kAttrReverse = 1 << 5;
constexpr int kAttrStrike = 1 << 6;
constexpr int kAttrHidden = 1 << 7;
constexpr int kColorDefault = 0x0100'0000;
constexpr int kStyleMask =
    kAttrBold | kAttrUnderline | kAttrItalic | kAttrDim | kAttrHidden | kAttrStrike;

// 终端字号：13sp 在 360dp 宽的屏上只有 45 列。mksh 的行编辑在「提示符 + 输入行」
// 超过终端宽度 2/3 时会横向滚动，把提示符和行首藏到屏幕外（行尾留一个 '<'），
// 表现就是「输入的命令显示不全」。Termux 同尺寸约 50 列，13sp 比它大一档。
// 11sp ≈ 51 列：`hello $ flutter build apk --release`（35 列）也能完整落在 2/3 内。
constexpr float kTerminalFontSize = 11.0F;

inline int Resolve(int word, int fallback) {
  return (word & kColorDefault) != 0 ? fallback : (0xFF00'0000 | word);
}

/// 一条会话在 widget 侧的共享状态（扩展与输入法客户端共用）。
struct SessionRef {
  int id = -1;
  int rows = 0;
  int cols = 0;
  std::uint64_t revision = 0;      ///< 文本输入会话的同步计数
  std::uint64_t content_revision = 0;
  /// 折叠掉 Ctrl 之后要通知模型把高亮灭掉（输入法上屏拿不到模型）。
  BotermModel* model = nullptr;
  /// 选区模式下把键盘按住：框架在会话重启时会按 Automatic 策略重新弹键盘，
  /// 而「收起键盘 → insets 变化 → 会话重启」正好会触发一次重启，于是键盘又回来了。
  bool suppress_keyboard = false;
};

/// 单字节输入折成控制码（Ctrl+C → 0x03）。多字节（中文、粘贴）不折。
bool FoldControl(const std::string& in, std::string* out) {
  if (in.size() != 1) {
    return false;
  }
  unsigned char ch = static_cast<unsigned char>(in[0]);
  if (ch >= 'a' && ch <= 'z') {
    ch = static_cast<unsigned char>(ch - 32);
  }
  if (ch == ' ') {
    *out = std::string(1, '\0');
    return true;
  }
  if (ch >= '@' && ch <= '_') {
    *out = std::string(1, static_cast<char>(ch & 0x1F));
    return true;
  }
  if (ch == '?') {
    *out = std::string(1, '\x7f');
    return true;
  }
  return false;
}

double NowSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// 把按键/输入法送来的字节写进 PTY。任何一次输入都顺手回到底部（终端惯例：
/// 你在看历史时敲键盘，视线应该回到现场）。
void WriteBytes(int session, const std::string& data) {
  if (session < 0 || data.empty()) {
    return;
  }
  std::string normalized = data;
  std::replace(normalized.begin(), normalized.end(), '\n', '\r');
  PtyHost::Shared().ScrollBy(session, -1000000);
  PtyHost::Shared().Write(session, normalized.data(), normalized.size());
}

/// 功能键 → 字节序列（和终端语义一致：Enter=\r，方向键=CSI 等）。
bool KeySequence(Key key, std::string* out) {
  switch (key) {
    case Key::Enter:
      *out = "\r";
      return true;
    case Key::Backspace:
      *out = "\x7f";
      return true;
    case Key::Delete:
      *out = "\x1b[3~";
      return true;
    case Key::Tab:
      *out = "\t";
      return true;
    case Key::Escape:
      *out = "\x1b";
      return true;
    case Key::ArrowUp:
      *out = "\x1b[A";
      return true;
    case Key::ArrowDown:
      *out = "\x1b[B";
      return true;
    case Key::ArrowRight:
      *out = "\x1b[C";
      return true;
    case Key::ArrowLeft:
      *out = "\x1b[D";
      return true;
    case Key::Home:
      *out = "\x1b[H";
      return true;
    case Key::End:
      *out = "\x1b[F";
      return true;
    case Key::PageUp:
      *out = "\x1b[5~";
      return true;
    case Key::PageDown:
      *out = "\x1b[6~";
      return true;
    default:
      return false;
  }
}

/// 自定义编辑器的输入法客户端：终端没有文本缓冲，命令直接变成 PTY 字节。
class TerminalInputClient final : public TextInputClient {
public:
  explicit TerminalInputClient(std::shared_ptr<SessionRef> session) : session_(std::move(session)) {}

  TextInputConfiguration Configuration() const override {
    TextInputConfiguration configuration;
    configuration.type = TextInputType::Text;
    configuration.multiline = true;
    configuration.autocorrect = false;  // 终端不要联想/纠错
    configuration.capitalization = TextCapitalization::None;
    configuration.action = TextInputAction::Default;
    // 键盘由我们自己喊：框架的「自动」策略会在任何一次抬手上弹键盘，
    // 于是滑动翻历史也会把键盘顶出来。Manual + 轻点时 ShowKeyboard()。
    // Manual 会让框架在每次焦点抖动时结束并重建会话（真机日志：每按一次键
    // session id 就 +1，键盘被收起再弹出）。改成 Automatic，由框架维持会话。
    // 只有选区期间临时切回 Manual，防止「收键盘 → insets 变 → 会话重启」把键盘顶回来。
    configuration.keyboard_policy = session_->suppress_keyboard ? SoftwareKeyboardPolicy::Manual
                                                               : SoftwareKeyboardPolicy::Automatic;
    return configuration;
  }

  TextInputState State() const override {
    TextInputState state;
    state.session_id = session_id_;
    state.revision = session_->revision;
    state.content_revision = session_->content_revision;
    state.selection = TextSelection{0, 0};
    return state;
  }

  TextInputState BeginTextInput(TextInputSessionId session_id) override {
    __android_log_print(ANDROID_LOG_INFO, "BotermIME", "BeginTextInput session=%llu",
                        static_cast<unsigned long long>(session_id));
    session_id_ = session_id;
    ++session_->revision;
    return State();
  }

  TextInputApplyResult ApplyTextInput(const TextInputCommandBatch& batch) override {
    TextInputApplyResult result;
    __android_log_print(ANDROID_LOG_INFO, "BotermIME", "ApplyTextInput session=%llu cmds=%zu",
                        static_cast<unsigned long long>(batch.session_id), batch.commands.size());
    // 终端没有可编辑文档，文本命令本身是幂等的「往 PTY 写字节」。IME 会话在
    // 收起键盘/焦点抖动时会重启，重启窗口里第一批按键可能还带着旧 session id；
    // 以前这里直接返回 SessionMismatch，结果正好丢掉「收起键盘后输入的第一个
    // 字符」（真机：cd hello 变成 d hello）。对终端来说宁可照单全收。
    if (session_id_ == 0) {
      session_id_ = batch.session_id;
    }
    for (const TextInputCommand& command : batch.commands) {
      switch (command.kind) {
        case TextInputCommandKind::CommitText: {
          if (PtyHost::Shared().Ctrl(session_->id)) {
            std::string folded;
            if (FoldControl(command.text, &folded)) {
              WriteBytes(session_->id, folded);
              PtyHost::Shared().SetCtrl(session_->id, false);
              if (session_->model != nullptr) {
                session_->model->OnCtrl(false);  // Ctrl 键的高亮跟着灭
              }
              break;
            }
          }
          WriteBytes(session_->id, command.text);
          break;
        }
        case TextInputCommandKind::DeleteSurrounding: {
          std::string dels(static_cast<std::size_t>(command.delete_before), '\x7f');
          WriteBytes(session_->id, dels);
          break;
        }
        default:
          // 组合输入/选区同步在终端里没有意义，接受但不改文档。
          break;
      }
    }
    ++session_->revision;
    ++session_->content_revision;
    result.result_code = TextInputResultCode::Ok;
    return result;
  }

  TextInputContext QueryTextInputContext(TextInputSessionId session_id, TextOffset,
                                         TextOffset) const override {
    TextInputContext context;
    context.result_code = session_id == session_id_ ? TextInputResultCode::Ok
                                                    : TextInputResultCode::SessionMismatch;
    context.session_id = session_id;
    return context;
  }

  TextInputGeometry QueryTextInputGeometry(TextInputSessionId session_id, TextRange) const override {
    TextInputGeometry geometry;
    geometry.result_code = session_id == session_id_ ? TextInputResultCode::Rejected
                                                    : TextInputResultCode::SessionMismatch;
    geometry.session_id = session_id;
    return geometry;
  }

  TextInputPositionResult QueryTextInputPosition(TextInputSessionId session_id, Point) const override {
    TextInputPositionResult position;
    position.result_code = session_id == session_id_ ? TextInputResultCode::Rejected
                                                    : TextInputResultCode::SessionMismatch;
    position.session_id = session_id;
    return position;
  }

  TextInputKeyResult HandleTextKey(const KeyEvent& event) override {
    if (event.type != KeyEventType::Down) {
      return TextInputKeyResult::Unhandled;
    }
    std::string sequence;
    if (KeySequence(event.key, &sequence)) {
      WriteBytes(session_->id, sequence);
      return TextInputKeyResult::Handled;
    }
    if (!event.text.empty()) {
      if (PtyHost::Shared().Ctrl(session_->id)) {
        std::string folded;
        if (FoldControl(event.text, &folded)) {
          WriteBytes(session_->id, folded);
          PtyHost::Shared().SetCtrl(session_->id, false);
          if (session_->model != nullptr) {
            session_->model->OnCtrl(false);
          }
          return TextInputKeyResult::Handled;
        }
      }
      WriteBytes(session_->id, event.text);
      return TextInputKeyResult::Handled;
    }
    return TextInputKeyResult::Unhandled;
  }

  void EndTextInput(TextInputSessionId session_id, TextInputEndReason) override {
    // 焦点抖动导致的会话结束不要把手里的 id 清掉：下一次按键若还带着旧 session
    // 会被判成 SessionMismatch，触发框架再开一个会话，键盘就反复收起/弹出。
    // BeginTextInput 拿到新 id 时会直接覆盖这个值。
    (void)session_id;
  }

private:
  std::shared_ptr<SessionRef> session_;
  TextInputSessionId session_id_ = 0;
};

}  // namespace

struct TerminalSpec;

/// 终端控件：宽度占满、高度吃掉剩余空间，内部自己算行列。
class TerminalExtension final : public NodeExtension {
public:
  TerminalExtension(ViewNode& node, const TerminalSpec& spec);

  void Update(ViewNode&, const TerminalSpec& spec);

  PaintInvalidation PrepareGeometry(ViewNode& node, TextMeasurer& measurer) override {
    const TextStyle style{Font::Monospace(kTerminalFontSize * font_scale_), Color::Rgb(228, 228, 228)};
    const TextRunMetrics metrics = measurer.MeasureRun("M", style);
    cell_w_ = metrics.advance > 0.0F ? metrics.advance : 8.0F;
    ascent_ = metrics.font_metrics.ascent;
    descent_ = metrics.font_metrics.descent;
    const float line = ascent_ + descent_;
    cell_h_ = line + std::max(2.0F, line * 0.12F);

    const Rect bounds = node.ContentBounds();
    const int cols = std::max(1, static_cast<int>(bounds.width / cell_w_));
    const int rows = std::max(1, static_cast<int>(bounds.height / cell_h_));
    rows_ = rows;
    cols_ = cols;
    PublishViewState(false);
    EnsureSession(rows, cols);
    // 键盘弹出/收起会让这里每次都算出一个新的 rows：resize 之后必须当场重拉快照，
    // 否则这一帧的绘制还在用旧尺寸的缓冲（就是「键盘一弹就花屏，回车才好」的根因）。
    if (session_ != nullptr && session_->id >= 0 &&
        (session_->rows != snap_rows_ || session_->cols != snap_cols_)) {
      RefreshSnapshot();
      return PaintInvalidation::Both;
    }
    return PaintInvalidation::None;
  }

  FrameResult OnFrame(ViewNode& node, const FrameInfo&) override {
    if (session_ == nullptr || session_->id < 0) {
      return {};
    }
    // 长按 450ms 且没移动 → 进入选区模式（终端里复制命令输出的主要入口）。
    if (pressed_ && !moved_ && model_ != nullptr && !model_->sel_active &&
        NowSeconds() - press_at_ > 0.30) {
      EnterSelection(node, press_pos_.y);
    }
    // 选区结束（复制/粘贴/轻点取消）后把键盘策略还给框架，下次轻点照常弹键盘。
    if (session_ != nullptr && session_->suppress_keyboard &&
        (model_ == nullptr || !model_->sel_active)) {
      session_->suppress_keyboard = false;
    }
    const int history = PtyHost::Shared().HistoryCount(session_->id);
    const int offset = PtyHost::Shared().ScrollOffset(session_->id);
    if (history != history_ || offset != scroll_) {
      history_ = history;
      scroll_ = offset;
      // 这里要通知模型：粘贴/输入法打字会自己回到底部，顶栏的「回滚 N 行」
      // 必须跟着灭。只在真的变化时才 Touch，不会每帧重组。
      PublishViewState(true);
    }
    const long long version = PtyHost::Shared().Version(session_->id);
    if (version != last_version_ || session_->rows != snap_rows_ || session_->cols != snap_cols_) {
      RefreshSnapshot();
      if (model_ != nullptr) {
        model_->FlushPending();  // 启动命令等提示符出来才发
      }
      InvalidatePaint(PaintInvalidation::Both);
    }
    // 轮询版本号很便宜，16ms 一次足够跟上输出节奏。
    return FrameResult{.needs_frame = false, .wake_after = 0.016};
  }

  bool HitTest(ViewNode&, Point) const override { return true; }

  /// 重新拉一块与当前会话尺寸严格一致的网格。
  /// 之前是「先按新尺寸 resize 缓冲、再拷旧内容」，中间那帧会拿新步长读旧数据，
  /// 屏幕上就是一行里拼了两行字的错乱（键盘弹出/收起时最容易撞上）。
  void RefreshSnapshot() {
    if (session_ == nullptr || session_->id < 0) {
      return;
    }
    const int rows = session_->rows;
    const int cols = session_->cols;
    const long long cells = static_cast<long long>(rows) * cols * 4;
    if (rows <= 0 || cols <= 0) {
      return;
    }
    std::vector<int> fresh(static_cast<std::size_t>(cells), 0);
    const long long version = PtyHost::Shared().Snapshot(session_->id, fresh.data(),
                                                        static_cast<int>(cells));
    if (version < 0) {
      // 拉不到就保留上一份：绘制只认 snap_* 的尺寸，旧快照最多是「晚一帧」，
      // 不会出现新步长配旧数据的花屏。下一帧还会再试。
      return;
    }
    cells_ = std::move(fresh);
    snap_rows_ = rows;
    snap_cols_ = cols;
    last_version_ = version;
    cursor_ = PtyHost::Shared().Cursor(session_->id);
    // 回滚状态下不画光标：那是历史，光标在底部看不见的地方。
    if (scroll_ > 0) {
      cursor_ = 0;
    }
  }

  /// 双指缩放：框架只给 pointer_id，没有内置 pinch 手势，这里自己跟两个触点。
  float font_scale_ = 1.0F;
  std::map<std::int64_t, Point> touches_;
  float pinch_start_dist_ = 0.0F;
  float pinch_start_scale_ = 1.0F;
  bool pinching_ = false;

  // 选区手柄与浮动菜单的命中矩形（PaintAboveContent 每帧刷新）。
  struct Box { float x = 0, y = 0, w = 0, h = 0; };
  mutable Box sel_handle_a_{}, sel_handle_b_{};
  mutable Box menu_copy_{}, menu_paste_{}, menu_select_all_{};
  int drag_handle_ = 0;  // 1 = anchor, 2 = focus
  struct SelPoint { int row = 0, col = 0; };
  mutable SelPoint sel_a_{}, sel_b_{};  // 绝对行号 + 列号


  PointerResult OnPointer(ViewNode& node, const PointerEvent& event) override {
    // 终端铺满整屏，DrawerLayout 的左边缘滑动手势到不了（PointerResult::Ignored
    // 并不会把序列交回父节点）。所以边缘拖拽自己识别：起点在最左边一条、
    // 往右拖过阈值就开侧栏。
    switch (event.type) {
      case PointerEventType::Down:
        {
          auto in_rect = [](const Box& r, Point p) {
            return p.x >= r.x && p.x <= r.x + r.w &&
                   p.y >= r.y && p.y <= r.y + r.h;
          };
          if (model_ != nullptr && model_->sel_active) {
            if (in_rect(Grab(sel_handle_a_), event.position)) {
              drag_handle_ = 1; pressed_ = false; return PointerResult::Handled;
            }
            if (in_rect(Grab(sel_handle_b_), event.position)) {
              drag_handle_ = 2; pressed_ = false; return PointerResult::Handled;
            }
            if (in_rect(menu_copy_, event.position)) {
              const std::string text = SelectionText();
              if (!text.empty()) {
                model_->CopyText(text);
              } else {
                model_->SetStatus("选区为空");
              }
              model_->ClearSelection();
              selecting_ = false;
              InvalidatePaint(PaintInvalidation::Both);
              return PointerResult::Handled;
            }
            if (in_rect(menu_select_all_, event.position)) {
              // 手柄只能停在可见屏内，全选也只覆盖当前这一屏，跟拖动能做到的一致。
              const int first = history_ - scroll_;
              sel_a_ = {first, 0};
              sel_b_ = {first + std::max(0, rows_ - 1), cols_};
              model_->sel_anchor = first;
              model_->sel_focus = first + std::max(0, rows_ - 1);
              model_->SetStatus("全选 " + std::to_string(rows_) + " 行");
              InvalidatePaint(PaintInvalidation::Both);
              return PointerResult::Handled;
            }
            if (in_rect(menu_paste_, event.position)) {
              PasteFromClipboard();
              return PointerResult::Handled;
            }
          }
        }
        touches_[event.pointer_id] = event.position;
        if (touches_.size() == 2) {
          auto it = touches_.begin();
          const Point a = it->second;
          ++it;
          const Point b = it->second;
          pinch_start_dist_ = std::hypot(b.x - a.x, b.y - a.y);
          pinch_start_scale_ = font_scale_;
          pinching_ = pinch_start_dist_ > 1.0F;
          if (pinching_) {
            pressed_ = false;
            focus_pending_ = false;
            return PointerResult::Handled;
          }
        }
        edge_drag_ = event.position.x <= 26.0F;
        edge_start_x_ = event.position.x;
        last_y_ = event.position.y;
        press_pos_ = event.position;
        press_at_ = NowSeconds();
        pressed_ = true;
        moved_ = false;
        scroll_accum_ = 0.0F;
        selecting_ = model_ != nullptr && model_->sel_active;
        if (selecting_) {
          // 已经有选区时再按下：先取消旧选区，但这次按压仍然有效——
          // 保持 pressed_，这样直接长按就能另选一段，不用先点一下再长按。
          model_->ClearSelection();
          selecting_ = false;
          InvalidatePaint(PaintInvalidation::Both);
          focus_pending_ = false;  // 轻点只是取消选区，不该弹键盘
          return PointerResult::Handled;
        }
        // 焦点（弹键盘）留到抬手时给：拖动是滚动，不该为看一眼历史就把键盘顶出来。
        focus_pending_ = !edge_drag_;
        return PointerResult::Handled;
      case PointerEventType::Move: {
        touches_[event.pointer_id] = event.position;
        if (drag_handle_ != 0 && model_ != nullptr) {
          const int line = LineAt(event.position.y);
          const int col = std::max(0, std::min(cols_ - 1,
              static_cast<int>(event.position.x / std::max(1.0F, cell_w_))));
          if (drag_handle_ == 1) {
            sel_a_ = {line, col};
          } else {
            sel_b_ = {line, col};
          }
          model_->sel_anchor = sel_a_.row;
          model_->sel_focus = sel_b_.row;
          // 拖动只改本地格子区间：OnFrame 只在 PTY 有新数据时才重绘，这里必须自己失效。
          InvalidatePaint(PaintInvalidation::Both);
          return PointerResult::Handled;
        }
        if (pinching_ && touches_.size() >= 2) {
          auto it = touches_.begin();
          const Point a = it->second;
          ++it;
          const Point b = it->second;
          const float d = std::hypot(b.x - a.x, b.y - a.y);
          if (pinch_start_dist_ > 1.0F && d > 1.0F) {
            float s = pinch_start_scale_ * (d / pinch_start_dist_);
            s = std::max(0.6F, std::min(2.5F, s));
            if (std::abs(s - font_scale_) > 0.02F) {
              font_scale_ = s;
              InvalidatePaint();
            }
          }
          return PointerResult::Handled;
        }
        if (!pressed_ || session_ == nullptr) {
          return PointerResult::Handled;
        }
        const float dx = event.position.x - press_pos_.x;
        const float dy = event.position.y - press_pos_.y;
        if (std::abs(dx) > 8.0F || std::abs(dy) > 8.0F) {
          moved_ = true;
        }
        if (selecting_) {
          // 选区：按行扩展（从手指当前行一直覆盖到锚点行）。
          if (model_ != nullptr) {
            const int line = LineAt(event.position.y);
            if (line != model_->sel_focus) {
              model_->ExtendSelection(line);
            }
          }
          return PointerResult::Handled;
        }
        if (edge_drag_) {
          if (model_ != nullptr && event.position.x - edge_start_x_ > 56.0F) {
            edge_drag_ = false;
            moved_ = false;
            model_->OpenDrawer();
          }
          return PointerResult::Handled;
        }
        // 纵向拖动 = 滚回滚缓冲。往下拖看更早的输出。
        const float step = event.position.y - last_y_;
        last_y_ = event.position.y;
        scroll_accum_ += step;
        const int lines = static_cast<int>(scroll_accum_ / std::max(1.0F, cell_h_));
        if (lines != 0) {
          scroll_accum_ -= static_cast<float>(lines) * cell_h_;
          scroll_ = PtyHost::Shared().ScrollBy(session_->id, lines);
          PublishViewState(true);
        }
        return PointerResult::Handled;
      }
      case PointerEventType::Up:
      case PointerEventType::Cancel:
        __android_log_print(ANDROID_LOG_INFO, "BotermSEL", "Up type=%d pressed=%d moved=%d focus=%d dt=%f sel=%d",
                            static_cast<int>(event.type), pressed_ ? 1 : 0, moved_ ? 1 : 0,
                            focus_pending_ ? 1 : 0, NowSeconds() - press_at_,
                            model_ != nullptr && model_->sel_active ? 1 : 0);
        // 框架若在 0.45s 前 Cancel 掉指针（键盘/insets 抖动），OnFrame 里的长按判定
        // 就来不及跑；在 Up 这里补一次判定，保证长按一定进入选区。
        if (pressed_ && !moved_ &&
            focus_pending_ && NowSeconds() - press_at_ > 0.30 &&
            model_ != nullptr && !model_->sel_active) {
          EnterSelection(node, press_pos_.y);
          focus_pending_ = false;
        }
        drag_handle_ = 0;
        touches_.erase(event.pointer_id);
        if (touches_.size() < 2) {
          pinching_ = false;
        }
        if (edge_drag_ && model_ != nullptr && event.position.x - edge_start_x_ > 24.0F) {
          model_->OpenDrawer();
        }
        edge_drag_ = false;
        if (focus_pending_ && !moved_ && focus_handle_.has_value() &&
            (model_ == nullptr || !model_->sel_active)) {
          focus_handle_->RequestFocus(false);  // 轻点终端 = 拿焦点 + 弹键盘
          ShowKeyboard();
        }
        focus_pending_ = false;
        pressed_ = false;
        moved_ = false;
        return PointerResult::Handled;
      default:
        return PointerResult::Handled;
    }
  }

  bool OnKey(ViewNode&, const KeyEvent& event) override {
    if (event.type != KeyEventType::Down || session_ == nullptr) {
      return false;
    }
    std::string sequence;
    if (KeySequence(event.key, &sequence)) {
      WriteBytes(session_->id, sequence);
      return true;
    }
    // 单字符：硬件 Ctrl 或者虚拟键行的锁存 Ctrl 都要折成控制码。
    const bool latched = PtyHost::Shared().Ctrl(session_->id);
    if (!event.text.empty() && (event.modifiers.control || latched)) {
      std::string folded;
      if (FoldControl(event.text, &folded)) {
        WriteBytes(session_->id, folded);
        if (latched) {
          PtyHost::Shared().SetCtrl(session_->id, false);
          if (model_ != nullptr) {
            model_->OnCtrl(false);
          }
        }
        return true;
      }
    }
    if (!event.text.empty()) {
      WriteBytes(session_->id, event.text);
      return true;
    }
    return false;
  }

  void OnFocusChanged(ViewNode&, bool, bool) override { InvalidatePaint(); }

  std::shared_ptr<TextInputClient> GetTextInputClient() noexcept override { return client_; }

  void PaintBehindContent(const ViewNode&, PaintContext& context) const override {
    // 只按「快照自己的行列数」画：会话尺寸刚变、快照还没重拉的那一帧里，
    // 拿新步长读旧缓冲会画出一行串两行字的错乱。
    if (session_ == nullptr || snap_rows_ <= 0 || snap_cols_ <= 0 ||
        cells_.size() < static_cast<std::size_t>(snap_rows_) * snap_cols_ * 4) {
      return;
    }
    // Canvas 节点的 PaintContext 原点是「节点本地 0,0」，不是窗口坐标；
    // 用 ContentBounds() 会把节点的绝对位置再加一遍（整块内容往下偏一个顶栏）。
    const Rect bounds = context.Bounds();
    const int cols = snap_cols_;
    const int rows = snap_rows_;
    const int stride = cols * 4;
    // 整块先铺一遍主题背景：`\r` 覆盖写、CSI K 擦除之后，比新内容短的那截旧字符
    // 如果只依赖「非默认底色才画矩形」就会残留下来（表现为上一行被顶花）。
    context.DrawRect(Rect{bounds.x, bounds.y, cols * cell_w_, rows * cell_h_},
                     Color::Argb32(static_cast<uint32_t>(theme_bg_)));
    for (int row = 0; row < rows; ++row) {
      const int base = row * stride;
      int run_start = 0;
      int run_color = BgOf(base);
      for (int col = 1; col <= cols; ++col) {
        const int color = col < cols ? BgOf(base + col * 4) : 0;
        if (col == cols || color != run_color) {
          if ((run_color & 0x00FF'FFFF) != (theme_bg_ & 0x00FF'FFFF)) {
            context.DrawRect(Rect{bounds.x + run_start * cell_w_, bounds.y + row * cell_h_,
                                  (col - run_start) * cell_w_ + 0.5F, cell_h_},
                             Color::Argb32(static_cast<uint32_t>(run_color)));
          }
          run_start = col;
          run_color = color;
        }
      }
    }

    // 选区底色：按 [sel_a, sel_b] 的格子范围逐格涂，不再整行覆盖。
    if (model_ != nullptr && model_->sel_active) {
      SelPoint a = sel_a_, b = sel_b_;
      if (b.row < a.row || (b.row == a.row && b.col < a.col)) { SelPoint t = a; a = b; b = t; }
      const int base_line = history_ - scroll_;
      for (int row = std::max(a.row, base_line); row <= std::min(b.row, base_line + rows - 1); ++row) {
        const int vr = row - base_line;
        const int c0 = row == a.row ? a.col : 0;
        const int c1 = row == b.row ? b.col : cols;
        if (c1 > c0) {
          context.DrawRect(Rect{bounds.x + c0 * cell_w_, bounds.y + vr * cell_h_,
                                static_cast<float>(c1 - c0) * cell_w_, cell_h_},
                           Color::Argb32(0x992F6FE0));
        }
      }
    }
  }

  void PaintAboveContent(const ViewNode&, PaintContext& context) const override {
    if (session_ == nullptr || snap_rows_ <= 0 || snap_cols_ <= 0 ||
        cells_.size() < static_cast<std::size_t>(snap_rows_) * snap_cols_ * 4) {
      return;
    }
    const Rect bounds = context.Bounds();
    const int cols = snap_cols_;
    const int rows = snap_rows_;
    const int stride = cols * 4;
    // FontMetrics.ascent 是「基线到顶部」的正距离，不是 Windows 那种负值：
    // 基线 = 行顶 + ascent。写成 -ascent 会把整屏文字抬到节点外面一行去。
    const float baseline_offset = ascent_;

    std::string run;
    for (int row = 0; row < rows; ++row) {
      const int base = row * stride;
      const float baseline = bounds.y + row * cell_h_ + baseline_offset;
      int col = 0;
      while (col < cols) {
        const int index = base + col * 4;
        const int cp = cells_[static_cast<std::size_t>(index)];
        if (cp == 0) {
          ++col;
          continue;
        }
        const int start_attr = cells_[static_cast<std::size_t>(index + 3)];
        const int base_fg = BaseFg(index);
        int fg = base_fg;
        if ((start_attr & kAttrDim) != 0) {
          fg = (fg & 0x00FF'FFFF) | 0xB000'0000;
        }
        if ((start_attr & kAttrHidden) != 0) {
          fg = BgOf(index);
        }
        const int start_col = col;
        run.clear();
        while (col < cols) {
          const int j = base + col * 4;
          const int cpj = cells_[static_cast<std::size_t>(j)];
          if (cpj != 0) {
            const int attr = cells_[static_cast<std::size_t>(j + 3)];
            if (BaseFg(j) != base_fg || ((attr ^ start_attr) & kStyleMask) != 0) {
              break;
            }
            AppendUtf8(static_cast<std::uint32_t>(cpj), &run);
          } else if (!run.empty()) {
            run.push_back(' ');
          }
          ++col;
        }
        if (run.empty()) {
          // 理论上不会走到：内层循环至少吃掉起始那格。留作保险，别死循环。
          ++col;
          continue;
        }
        Font font = Font::Monospace(kTerminalFontSize * font_scale_);
        if ((start_attr & kAttrBold) != 0) {
          font = font.WithWeight(FontWeight::Bold);
        }
        const TextStyle style{font, Color::Argb32(static_cast<uint32_t>(fg))};
        context.DrawTextRun(Rect{bounds.x + start_col * cell_w_, bounds.y + row * cell_h_,
                                 static_cast<float>(col - start_col) * cell_w_, cell_h_},
                            Point{bounds.x + start_col * cell_w_, baseline}, run, style);
        // 内层循环因样式变化退出时 col 正好指着**下一个 run 的第一格**，
        // 这里再 ++ 就会把它吃掉（GREEN 显示成 REEN 那种）。
      }
    }

    // 光标：实心块 + 反色字符。
    if ((cursor_ & 1) != 0) {
      const int cursor_row = (cursor_ >> 17) & 0x7FFF;
      const int cursor_col = (cursor_ >> 2) & 0x7FFF;
      if (cursor_row < rows && cursor_col < cols) {
        const float x = bounds.x + cursor_col * cell_w_;
        const float y = bounds.y + cursor_row * cell_h_;
        context.DrawRect(Rect{x, y, cell_w_, cell_h_}, Color::Argb32(0xE63B82F6));
        const int cp = cells_[static_cast<std::size_t>((cursor_row * cols + cursor_col) * 4)];
        if (cp > 0x20) {
          std::string glyph;
          AppendUtf8(static_cast<std::uint32_t>(cp), &glyph);
          const TextStyle style{Font::Monospace(kTerminalFontSize * font_scale_),
                                Color::Argb32(static_cast<uint32_t>(theme_bg_))};
          context.DrawTextRun(Rect{x, y, cell_w_, cell_h_}, Point{x, y + ascent_}, glyph, style);
        }
      }
    }

    // 选区手柄 + 浮动菜单（Termux 风格）：手柄在选区两端的字外侧，菜单悬浮在上方。
    if (model_ != nullptr && model_->sel_active) {
      const int base_line = history_ - scroll_;
      SelPoint ha = sel_a_, hb = sel_b_;
      if (hb.row < ha.row || (hb.row == ha.row && hb.col < ha.col)) { SelPoint t = ha; ha = hb; hb = t; }
      const int ra = ha.row - base_line;
      const int rb = hb.row - base_line;
      // 手柄挂在文字外面（起点在左上、终点在右下），压在字上会挡住内容也抢不到拖动。
      const float hr = 9.0F * font_scale_;
      const Color handle_color = Color::Argb32(0xFF3B82F6);
      sel_handle_a_ = Box{};
      sel_handle_b_ = Box{};
      if (ra >= 0 && ra < rows) {
        const float cx = bounds.x + ha.col * cell_w_;
        const float cy = bounds.y + ra * cell_h_ - hr * 0.35F;
        context.DrawRect(Rect{cx - 1.0F, cy, 2.0F, hr * 1.35F}, handle_color);
        context.DrawCircle(Point{cx, cy - hr * 0.6F}, hr * 0.9F, handle_color);
        sel_handle_a_ = Box{cx - hr, cy - hr * 1.9F, hr * 2.0F, hr * 2.0F};
      }
      if (rb >= 0 && rb < rows) {
        const float cx = bounds.x + hb.col * cell_w_;
        const float cy = bounds.y + (rb + 1) * cell_h_ + hr * 0.35F;
        context.DrawRect(Rect{cx - 1.0F, cy - hr * 1.35F, 2.0F, hr * 1.35F}, handle_color);
        context.DrawCircle(Point{cx, cy + hr * 0.6F}, hr * 0.9F, handle_color);
        sel_handle_b_ = Box{cx - hr, cy - hr * 0.1F, hr * 2.0F, hr * 2.0F};
      }
      // 菜单贴在选区上方；贴着屏幕顶就挪到选区下面，别被状态栏吃掉。
      const int top_line = std::min(ra, rb);
      const float mh = 30.0F * font_scale_;
      float my = static_cast<float>(std::max(0, top_line)) * cell_h_ - mh - 8.0F;
      if (my < 0.0F) {
        my = static_cast<float>(std::min(rows, std::max(ra, rb) + 1)) * cell_h_ + 8.0F;
      }
      my += bounds.y;
      float mw = 56.0F * font_scale_;
      const float gap = 1.0F;
      const float mx = bounds.x + std::max(4.0F, cell_w_);
      // 菜单比屏幕宽时按剩下一半缩，避免第三个按钮跑到屏幕外面点不到。
      const float avail = bounds.width - mx + bounds.x - 8.0F;
      if (mw * 3.0F + gap * 2.0F > avail) {
        mw = std::max(40.0F, (avail - gap * 2.0F) / 3.0F);
      }
      menu_copy_ = Box{mx, my, mw, mh};
      menu_paste_ = Box{mx + mw + gap, my, mw, mh};
      menu_select_all_ = Box{mx + 2.0F * (mw + gap), my, mw, mh};
      context.DrawRect(Rect{mx - 6.0F, my - 4.0F, 3.0F * mw + 2.0F * gap + 12.0F, mh + 8.0F},
                       Color::Argb32(0xFF2B2B2B), CornerRadii{6.0F});
      context.DrawBorder(Rect{mx - 6.0F, my - 4.0F, 3.0F * mw + 2.0F * gap + 12.0F, mh + 8.0F},
                         Color::Argb32(0xFF4A4A4A), StrokeStyle{1.0F}, CornerRadii{6.0F});
      const TextStyle menu_style{Font::Monospace(12.0F * font_scale_), Color::Argb32(0xFFFFFFFF)};
      const float ty = my + mh * 0.5F + 4.0F * font_scale_;
      const char* labels[3] = {"复制", "粘贴", "全选"};
      const Box boxes[3] = {menu_copy_, menu_paste_, menu_select_all_};
      // 两个汉字 = 4 个等宽格，按格子宽度居中比按字节数算靠谱。
      const float label_w = 4.0F * cell_w_;
      for (int i = 0; i < 3; ++i) {
        const float tx = boxes[i].x + std::max(2.0F, (boxes[i].w - label_w) * 0.5F);
        context.DrawTextRun(Rect{boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h},
                            Point{tx, ty}, labels[i], menu_style);
      }
    }

    // 回滚位置条：右侧一条细线，滑块越高表示离现场越远。
    const int total = history_ + rows;
    if (history_ > 0 && total > rows) {
      const float track_x = bounds.x + cols * cell_w_ - 3.0F;
      const float track_h = rows * cell_h_;
      const float thumb_h = std::max(18.0F, track_h * static_cast<float>(rows) / total);
      const float max_scroll = static_cast<float>(std::max(1, history_));
      const float t = static_cast<float>(scroll_) / max_scroll;  // 0 = 底部
      const float thumb_y = bounds.y + (track_h - thumb_h) * (1.0F - t);
      context.DrawRect(Rect{track_x, thumb_y, 3.0F, thumb_h}, Color::Argb32(0x66FFFFFF));
    }
  }

private:
  /// 屏幕 y → 绝对行号（0 = 回滚缓冲最老一行）。
  int LineAt(float y) const {
    const int row = std::max(0, std::min(rows_ - 1, static_cast<int>(y / std::max(1.0F, cell_h_))));
    const int line = history_ - scroll_ + row;
    return std::max(0, std::min(history_ + rows_ - 1, line));
  }

  /// 手柄本体只有十几像素，手指戳不中；命中判定时往外放宽一圈。
  static Box Grab(const Box& r) {
    constexpr float kPad = 16.0F;
    return Box{r.x - kPad, r.y - kPad, r.w + kPad * 2.0F, r.h + kPad * 2.0F};
  }

  /// 菜单里的「粘贴」：读系统剪贴板，按行折成 \r 喂给 PTY。
  void PasteFromClipboard() {
    if (session_ == nullptr || session_->id < 0) {
      return;
    }
    std::string text;
    try {
      const auto clipboard = UseApplication().Clipboard();
      if (clipboard != nullptr && clipboard->IsAvailable()) {
        if (const auto value = clipboard->ReadText(); value.has_value()) {
          text = *value;
        }
      }
    } catch (...) {
      text.clear();
    }
    if (text.empty()) {
      if (model_ != nullptr) {
        model_->SetStatus("剪贴板没有文本");
        model_->ClearSelection();
        InvalidatePaint(PaintInvalidation::Both);
      }
      selecting_ = false;
      return;
    }
    // shell 里回车是 \r；多行直接粘 \n 会被行编辑器当成一次上屏。
    for (char& c : text) {
      if (c == '\n') {
        c = '\r';
      }
    }
    WriteBytes(session_->id, text);
    if (model_ != nullptr) {
      model_->SetStatus("已粘贴");
      model_->ClearSelection();
    }
    selecting_ = false;
    InvalidatePaint(PaintInvalidation::Both);
  }

  void EnterSelection(ViewNode&, float y) {
    __android_log_print(ANDROID_LOG_INFO, "BotermSEL", "EnterSelection y=%f", y);
    if (model_ == nullptr) {
      return;
    }
    selecting_ = true;
    focus_pending_ = false;  // 长按后抬手不要再弹键盘
    if (session_ != nullptr) {
      session_->suppress_keyboard = true;  // 先关掉自动弹键盘，再收一次，避免又被顶回来
    }
    HideKeyboard();  // 选区要把屏幕让出来
    const int line = LineAt(y);
    const int col = std::max(0, std::min(cols_ - 1, static_cast<int>(press_pos_.x / std::max(1.0F, cell_w_))));
    auto is_word = [](int cp) {
      return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') ||
             (cp >= 'A' && cp <= 'Z') || cp == '_' || cp >= 0x80;
    };
    const int vr = line - (history_ - scroll_);
    auto cp_at = [&](int c) {
      if (vr < 0 || vr >= rows_) return 0;
      return cells_[static_cast<std::size_t>(vr * cols_ * 4 + c * 4)];
    };
    int s = col, e = col;
    if (is_word(cp_at(col))) {
      while (s > 0 && is_word(cp_at(s - 1))) --s;
      while (e + 1 < cols_ && is_word(cp_at(e + 1))) ++e;
      ++e;
    } else {
      e = col + 1;
    }
    sel_a_ = {line, s};
    sel_b_ = {line, e};
    // 之前只写了 sel_anchor/sel_focus，忘了打开开关：sel_active 一直是 false，
    // 于是手柄、菜单、底色全都进不了绘制分支，抬手还被当成「轻点」弹出键盘。
    model_->sel_active = true;
    model_->sel_anchor = line;
    model_->sel_focus = line;
    InvalidatePaint(PaintInvalidation::Both);
    __android_log_print(ANDROID_LOG_INFO, "BotermSEL", "sel %d:%d -> %d:%d active=%d", line, s, line, e,
                        model_->sel_active ? 1 : 0);
  }

  /// 按格子取选区文本：手柄只可能在可见屏内，所以直接读 cells_ 就够了，
  /// 不用绕回 zig 侧的整行导出（那样只能整行复制，Tab/空格全带出来）。
  std::string SelectionText() const {
    if (model_ == nullptr || !model_->sel_active || session_ == nullptr || cells_.empty()) {
      return {};
    }
    SelPoint a = sel_a_, b = sel_b_;
    if (b.row < a.row || (b.row == a.row && b.col < a.col)) {
      std::swap(a, b);
    }
    const int cols = snap_cols_;
    const int rows = snap_rows_;
    const int base_line = history_ - scroll_;
    std::string out;
    for (int line = a.row; line <= b.row; ++line) {
      const int vr = line - base_line;
      if (vr < 0 || vr >= rows) {
        continue;
      }
      const int c0 = line == a.row ? std::max(0, a.col) : 0;
      const int c1 = line == b.row ? std::min(cols, b.col) : cols;
      std::string row;
      for (int c = c0; c < c1; ++c) {
        const std::size_t i = static_cast<std::size_t>((vr * cols + c) * 4);
        if (i + 3 >= cells_.size()) {
          break;
        }
        const int cp = cells_[i];
        if (cp > 0) {
          AppendUtf8(static_cast<std::uint32_t>(cp), &row);
        } else {
          row.push_back(' ');
        }
      }
      while (!row.empty() && row.back() == ' ') {
        row.pop_back();
      }
      if (line != b.row) {
        out += row;
        out += '\n';
      } else {
        out += row;  // 最后一行不补换行，方便粘到命令行里
      }
    }
    return out;
  }

  /// 把「可见行数 / 历史行数 / 回滚偏移」同步给模型，供复制按钮算区间。
  /// notify 只在事件回调里传 true：布局/帧回调里 Touch 会踩到合成。
  void PublishViewState(bool notify) {
    if (model_ == nullptr) {
      return;
    }
    if (model_->term_rows != rows_ || model_->term_history != history_ ||
        model_->term_scroll != scroll_) {
      model_->term_rows = rows_;
      model_->term_history = history_;
      model_->term_scroll = scroll_;
      if (notify) {
        model_->Touch();
      }
    }
  }

  /// 接管 model 的活动会话；没有就让 model 建一个（$USR 没就绪时它会等）。
  void EnsureSession(int rows, int cols) {
    const std::int64_t target = model_ != nullptr ? model_->ActiveId() : -1;
    if (session_ != nullptr && session_->id == target) {
      if (rows != session_->rows || cols != session_->cols) {
        session_->rows = rows;
        session_->cols = cols;
        PtyHost::Shared().Resize(session_->id, rows, cols);
      }
      return;
    }
    if (target < 0) {
      // 第一次进来（或刚切走又切回）：让模型把会话补齐，下一帧再接上。
      model_->EnsureSession(rows, cols);
      return;
    }
    session_ = std::make_shared<SessionRef>();
    session_->rows = rows;
    session_->cols = cols;
    session_->id = static_cast<int>(target);
    session_->model = model_.get();
    PtyHost::Shared().SetCtrl(session_->id, model_ != nullptr && model_->ctrl_armed);
    client_ = std::make_shared<TerminalInputClient>(session_);
    cells_.clear();
    snap_rows_ = 0;
    snap_cols_ = 0;
    last_version_ = -1;
    PtyHost::Shared().Resize(session_->id, rows, cols);
    InvalidatePaint(PaintInvalidation::Both);
    __android_log_print(ANDROID_LOG_INFO, "BotermWidget", "adopt session %lld %dx%d",
                        static_cast<long long>(target), rows, cols);
  }

  int BgOf(int index) const {
    const int attr = cells_[static_cast<std::size_t>(index + 3)];
    const int bg_word = (attr & kAttrReverse) != 0 ? cells_[static_cast<std::size_t>(index + 1)]
                                                   : cells_[static_cast<std::size_t>(index + 2)];
    return Resolve(bg_word, theme_bg_);
  }

  int BaseFg(int index) const {
    const int attr = cells_[static_cast<std::size_t>(index + 3)];
    const int fg_word = (attr & kAttrReverse) != 0 ? cells_[static_cast<std::size_t>(index + 2)]
                                                   : cells_[static_cast<std::size_t>(index + 1)];
    return Resolve(fg_word, theme_fg_);
  }

  static void AppendUtf8(std::uint32_t cp, std::string* out) {
    if (cp <= 0x7F) {
      out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  std::shared_ptr<BotermModel> model_;
  std::shared_ptr<SessionRef> session_;
  std::shared_ptr<TerminalInputClient> client_;
  std::optional<ViewHandle> focus_handle_;
  std::vector<int> cells_;
  int snap_rows_ = 0;  ///< cells_ 对应的行数（可能落后于 session_->rows 一帧）
  int snap_cols_ = 0;  ///< cells_ 对应的列数
  long long last_version_ = -1;
  int cursor_ = 0;
  float cell_w_ = 8.0F;
  float cell_h_ = 16.0F;
  float ascent_ = -12.0F;
  float descent_ = 3.0F;
  int rows_ = 0;
  int cols_ = 0;
  int history_ = 0;   ///< 回滚缓冲行数（镜像核心，供命中测试/条状指示）
  int scroll_ = 0;    ///< 从底部往上翻了多少行
  bool edge_drag_ = false;
  float edge_start_x_ = 0.0F;
  // 手势 / 长按选区
  bool pressed_ = false;
  bool moved_ = false;
  bool selecting_ = false;
  bool focus_pending_ = false;
  Point press_pos_{};
  double press_at_ = 0.0;
  float last_y_ = 0.0F;
  float scroll_accum_ = 0.0F;
  int theme_fg_ = 0xFFE4E4E4;
  int theme_bg_ = 0xFF0E0E12;
};

struct TerminalSpec {
  using Extension = TerminalExtension;
  std::shared_ptr<BotermModel> model;
  ViewHandle handle;
  bool operator==(const TerminalSpec&) const = default;
};

TerminalExtension::TerminalExtension(ViewNode& node, const TerminalSpec& spec) {
  Update(node, spec);
}

void TerminalExtension::Update(ViewNode&, const TerminalSpec& spec) {
  model_ = spec.model;
  focus_handle_ = spec.handle;
}

[[huxerui::composable]]
View TerminalPane(const std::shared_ptr<BotermModel>& model) {
  const ViewHandle handle = UseViewHandle();
  // 焦点环是框架按主题给所有可聚焦节点画的（键盘聚焦时才可见）。终端本身就是
  // 一屏文字，再套一圈蓝边很脏，所以只在这个子树里把环宽归零。
  ThemeSpec theme = UseTheme();
  theme.interactions.focus_ring.width = 0.0F;
  return ProvideEnvironment(
      theme, Canvas([](PaintContext&, Size) {})
                 .With(Grow(), Focusable{}, Background(Color::Rgb(14, 14, 18)),
                       TerminalSpec{.model = model, .handle = handle}, handle)
                 .Key("boterm-terminal-widget"));
}

std::int64_t WidgetCreateSession(int rows, int cols) {
  const std::string env = UsrShellEnv();
  if (env.empty()) {
    __android_log_print(ANDROID_LOG_WARN, "BotermWidget", "create skipped: $USR not ready");
    return -1;
  }
  const std::string shell = UsrShellPath();
  const int id = PtyHost::Shared().Create(rows, cols, shell, UsrHomePath(), UsrShellName(), env);
  __android_log_print(ANDROID_LOG_INFO, "BotermWidget", "create rows=%d cols=%d shell=%s -> %d",
                      rows, cols, shell.c_str(), id);
  return id >= 0 ? static_cast<std::int64_t>(id) : -1;
}

bool WidgetWrite(std::int64_t session, const std::string& bytes) {
  if (session < 0 || bytes.empty() || !PtyHost::Shared().Alive(static_cast<int>(session))) {
    return false;
  }
  std::string normalized = bytes;
  std::replace(normalized.begin(), normalized.end(), '\n', '\r');
  // 虚拟键行/粘贴也是输入：顺手回到底部，别让人对着历史画面敲命令。
  PtyHost::Shared().ScrollBy(static_cast<int>(session), -1000000);
  PtyHost::Shared().Write(static_cast<int>(session), normalized.data(), normalized.size());
  return true;
}

void WidgetResize(std::int64_t session, int rows, int cols) {
  if (session >= 0) {
    PtyHost::Shared().Resize(static_cast<int>(session), rows, cols);
  }
}

void WidgetSetCtrl(std::int64_t session, bool armed) {
  if (session >= 0) {
    PtyHost::Shared().SetCtrl(static_cast<int>(session), armed);
  }
}

int WidgetScrollBy(std::int64_t session, int delta) {
  return session >= 0 ? PtyHost::Shared().ScrollBy(static_cast<int>(session), delta) : 0;
}

std::string WidgetTextRange(std::int64_t session, int from, int to) {
  if (session < 0 || to < from) {
    return {};
  }
  return PtyHost::Shared().LineText(static_cast<int>(session), from, to);
}

long long WidgetSessionVersion(std::int64_t session) {
  return session >= 0 ? PtyHost::Shared().Version(static_cast<int>(session)) : 0;
}

bool WidgetSessionAlive(std::int64_t session) {
  return session >= 0 && PtyHost::Shared().Alive(static_cast<int>(session));
}

void WidgetReleaseSession(std::int64_t session) {
  if (session >= 0) {
    PtyHost::Shared().Release(static_cast<int>(session));
  }
}

}  // namespace boterm
