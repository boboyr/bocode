// terminal_widget.h —— 终端作为 HuxerUI 自绘控件（第二步）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <huxerui/huxerui.h>

#include "app_model.h"

namespace boterm {

/// 终端面板：内部自己画网格、自己接管按键与输入法；PTY 会话由 PtyHost 持有。
huxerui::View TerminalPane(const std::shared_ptr<BotermModel>& model);

// ---------------------------------------------------------------------------
// widget 模式下模型直接驱动 PTY（不再经 Java service / AIDL）。
// 这几个只是 PtyHost 的薄封装，放在这里是为了让 app.cpp 不用自己拼 shell 环境。
// ---------------------------------------------------------------------------

/// 新建会话（shell / cwd / 环境由 usr.cpp 提供）。失败返回 -1。
std::int64_t WidgetCreateSession(int rows, int cols);

/// 往会话写字节（\n 会折成 \r）。会话不存在返回 false。
bool WidgetWrite(std::int64_t session, const std::string& bytes);

/// 同步 Ctrl 锁存状态到控件（输入法上屏也要按 Ctrl 折叠）。
void WidgetSetCtrl(std::int64_t session, bool armed);

/// 回滚：delta>0 往历史翻。返回夹紧后的偏移。
int WidgetScrollBy(std::int64_t session, int delta);

/// 绝对行区间 [from, to] 的纯文本（行号 0 = 回滚缓冲最老一行）。
std::string WidgetTextRange(std::int64_t session, int from, int to);

void WidgetResize(std::int64_t session, int rows, int cols);

bool WidgetSessionAlive(std::int64_t session);

/// 会话网格版本号（>0 表示 shell 已经出过输出）。
long long WidgetSessionVersion(std::int64_t session);

void WidgetReleaseSession(std::int64_t session);

}  // namespace boterm
