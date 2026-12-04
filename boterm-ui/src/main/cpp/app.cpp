#include "app_model.h"
#include "bridge.h"
#include "terminal_widget.h"

#include <android/log.h>
#include <huxerui/huxerui.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace huxerui;

namespace boterm {
namespace {

// 旧版 UI 的调色板（MainActivity.java 硬编码色值）：近黑画布、炭灰栏、
// 一个蓝强调（活动标题/按钮），终端视图本体仍是 Java 自绘。
constexpr Color kBg = Color::Rgb(14, 14, 18);         // 0xFF0E0E12
constexpr Color kBar = Color::Rgb(21, 22, 28);        // 0xFF15161C
constexpr Color kActiveBg = Color::Rgb(34, 35, 43);   // 0xFF22232B
constexpr Color kBlue = Color::Rgb(59, 130, 246);     // 0xFF3B82F6
constexpr Color kBlueSoft = Color::Rgb(138, 180, 248);  // 0xFF8AB4F8
constexpr Color kText = Color::Rgb(201, 201, 212);    // 0xFFC9C9D4
constexpr Color kTextBright = Color::Rgb(214, 214, 222);  // 0xFFD6D6DE
constexpr Color kMuted = Color::Rgb(122, 122, 134);   // 0xFF7A7A86
constexpr Color kInkOnBlue = Color::Rgb(14, 14, 18);  // 蓝底上的深字

ThemeSpec TerminalThemeSpec() {
  ThemeSpec theme = ThemeSpec::Default();
  theme.brightness = ThemeBrightness::Dark;
  theme.colors.background = kBg;
  theme.colors.surface = kBar;
  theme.colors.surface_container_low = kBar;
  theme.colors.surface_container = kBar;
  theme.colors.surface_container_high = kActiveBg;
  theme.colors.surface_container_highest = kActiveBg;
  theme.colors.on_surface = kTextBright;
  theme.colors.on_surface_variant = kMuted;
  theme.colors.outline = kActiveBg;
  theme.colors.primary = kBlue;
  theme.colors.on_primary = kInkOnBlue;
  theme.typography.body_large = 15.0F;
  theme.typography.body_medium = 13.0F;
  theme.typography.body_small = 11.0F;
  theme.typography.label_large = 12.0F;
  return theme;
}

ThemeDefinition TerminalTheme() {
  ThemeDefinition definition = MaterialDarkThemeDefinition();
  definition.Set(TerminalThemeSpec());

  definition.Set(ButtonStyle{
      .background = kActiveBg,
      .label_style = TextStyle{Font::System(14.0F), kTextBright},
      .padding = EdgeInsets::Symmetric(14.0F, 10.0F),
      .corner_radii = CornerRadii{8.0F},
  });

  DrawerStyle drawer;
  drawer.background = kBar;
  drawer.scrim = Color::Rgb(0, 0, 0, 0.6F);
  drawer.preferred_width = 300.0F;
  drawer.minimum_width = 280.0F;
  // 手机屏宽 412dp：抽屉 300 + 露出 56 正好。原来写 320 会把抽屉挤到
  // 「内容优先」的取值上，实测拿到的是 Material 默认的 360dp。
  drawer.minimum_content_width = 120.0F;
  drawer.modal_content_reveal = 56.0F;
  drawer.corner_radius = 0.0F;
  definition.Set(drawer);

  TextFieldStyle field;
  field.variant = TextFieldVariant::Filled;
  field.show_label = false;
  field.filled.background = kActiveBg;
  field.filled.border = Color::Transparent();
  field.filled.hovered_border = kMuted;
  field.filled.focused_border = kBlue;
  field.filled.corner_radii = CornerRadii{8.0F};
  field.filled.minimum_height = 42.0F;
  field.text_style = TextStyle{Font::System(14.0F), kTextBright};
  field.placeholder_style = TextStyle{Font::System(13.0F), kMuted};
  field.caret = kBlue;
  definition.Set(field);

  return definition;
}

View Glyph(std::string glyph, float size, Color color) {
  return Text(std::move(glyph)).Style({Font::System(size), color});
}

View GlyphButton(std::string glyph, Color color, std::function<void()> action, float size = 20.0F,
                 float frame_size = 40.0F) {
  return Stack{Glyph(std::move(glyph), size, color)}
      .With(Frame{.width = frame_size, .height = frame_size},
            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
      .OnClick(std::move(action));
}

/// 侧栏/对话框里的按钮：炭灰底、浅字、通宽（旧 panelButton 的样子）。
View PanelButton(std::string label, std::function<void()> action) {
  return Stack{Text(std::move(label)).Style({Font::System(14.0F), kTextBright})}
      .With(Frame{.min_height = 44.0F}, Padding(EdgeInsets::Symmetric(12.0F, 0.0F)),
            Background(kActiveBg), CornerRadius(8.0F),
            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
      .OnClick(std::move(action));
}

/// 蓝底深字的强调按钮，用于面板内联编辑的「保存 / 确定」。
View PrimaryButton(std::string label, std::function<void()> action) {
  return Stack{Text(std::move(label))
                   .Style({Font::System(14.0F).WithWeight(FontWeight::SemiBold), kInkOnBlue})}
      .With(Frame{.min_height = 44.0F}, Padding(EdgeInsets::Symmetric(12.0F, 0.0F)),
            Background(kBlue), CornerRadius(8.0F),
            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
      .OnClick(std::move(action));
}

View Caption(std::string label) {
  return Text(std::move(label)).Style({Font::System(12.0F), kMuted});
}

// ---------------------------------------------------------------------------
// 终端面板（PlatformView）
// ---------------------------------------------------------------------------

View TerminalPaneBody(const std::shared_ptr<BotermModel>& model) {
  // 终端是 C++ 自绘控件（terminal_widget.cpp）：没有 PlatformView、没有
  // 子 View、没有 AIDL。会话由 PtyHost 持有，模型只存 id 和名字。
  return TerminalPane(model);
}

// ---------------------------------------------------------------------------
// 扩展键行
// ---------------------------------------------------------------------------

View ExtraKey(std::string label, std::function<void()> action) {
  return Stack{Text(std::move(label)).Style({Font::System(13.5F), kTextBright})}
      .With(Frame{.min_height = 40.0F}, Padding(EdgeInsets::Symmetric(13.0F, 0.0F)),
            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
      .OnClick(std::move(action));
}

[[huxerui::composable]]
View ExtraKeysRow(const std::shared_ptr<BotermModel>& model) {
  const uint64_t revision = model->revision;
  const bool armed = model->ctrl_armed;
  const bool selecting = model->sel_active;
  (void)revision;
  const auto clipboard = UseApplication().Clipboard();

  auto send = [model](std::string bytes) { return [model, bytes = std::move(bytes)] { model->SendRaw(bytes); }; };

  // 选区浮条：终端里长按选中若干行后，这里换成「复制 / 全选 / 取消」。
  if (false && selecting) {  // 选区操作已移到终端内的浮动菜单，底部旧浮条不再显示
    const int from = std::min(model->sel_anchor, model->sel_focus);
    const int to = std::max(model->sel_anchor, model->sel_focus);
    const std::string label = "复制 " + std::to_string(to - from + 1) + " 行";
    std::vector<View> actions;
    actions.push_back(Stack{Text(label).Style({Font::System(13.5F).WithWeight(FontWeight::Bold),
                                               kInkOnBlue})}
                          .With(Frame{.min_height = 40.0F}, Padding(EdgeInsets::Symmetric(16.0F, 0.0F)),
                                Background(kBlue), CornerRadius(8.0F),
                                Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                          .OnClick([model] { model->CopySelectionOrScreen(); }));
    actions.push_back(ExtraKey("全选", [model] {
      model->sel_anchor = 0;
      model->sel_focus = std::max(0, model->term_history + model->term_rows - 1);
      WidgetScrollBy(model->ActiveId(), 1000000);
      model->Touch();
    }));
    actions.push_back(ExtraKey("取消", [model] { model->ClearSelection(); }));
    return Row(std::move(actions))
        .With(Frame{.height = 46.0F}, Padding(EdgeInsets::Symmetric(10.0F, 0.0F)), Spacing(10.0F),
              Background(kBar), CrossAlign(CrossAxisAlignment::Center));
  }

  std::vector<View> keys;
  // Ctrl 是锁存键：armed 时蓝底深字（旧 setCtrlListener 的视觉）。
  keys.push_back(Stack{Text("Ctrl").Style({Font::System(13.5F).WithWeight(FontWeight::Bold),
                                           armed ? kInkOnBlue : kTextBright})}
                     .With(Frame{.min_height = 40.0F}, Padding(EdgeInsets::Symmetric(13.0F, 0.0F)),
                           Background(armed ? kBlue : Color::Transparent()),
                           Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                     .OnClick([model] { model->ToggleCtrl(); }));
  keys.push_back(ExtraKey("复制", [model] { model->CopySelectionOrScreen(); }));
  keys.push_back(ExtraKey("粘贴", [model, clipboard] {
    const std::optional<std::string> text = clipboard->ReadText();
    if (!text.has_value() || text->empty()) {
      model->SetStatus("剪贴板没有文本");
      return;
    }
    std::string payload = *text;
    std::replace(payload.begin(), payload.end(), '\n', '\r');
    model->SendRaw(std::move(payload));
  }));
  keys.push_back(ExtraKey("Esc", send("\x1b")));
  keys.push_back(ExtraKey("Tab", send("\t")));
  keys.push_back(ExtraKey("/", send("/")));
  keys.push_back(ExtraKey("-", send("-")));
  keys.push_back(ExtraKey("|", send("|")));
  keys.push_back(ExtraKey("~", send("~")));
  keys.push_back(ExtraKey("空格", send(" ")));
  keys.push_back(ExtraKey("←", send("\x1b[D")));
  keys.push_back(ExtraKey("↑", send("\x1b[A")));
  keys.push_back(ExtraKey("↓", send("\x1b[B")));
  keys.push_back(ExtraKey("→", send("\x1b[C")));
  keys.push_back(ExtraKey("Enter", send("\r")));

  return ScrollView(Row(std::move(keys)).With(CrossAlign(CrossAxisAlignment::Stretch)))
      .ScrollAxis(Axis::Horizontal)
      .With(Frame{.height = 46.0F}, Background(kBar));
}

// ---------------------------------------------------------------------------
// 侧栏
// ---------------------------------------------------------------------------

[[huxerui::composable]]
View SessionRows(const std::shared_ptr<BotermModel>& model) {
  const uint64_t revision = model->revision;
  (void)revision;
  // 会话行不放进任何「行尾按钮」：长按直接在本行弹出菜单（UseMenu + 手势坐标），
  // 菜单贴着手指出现，不会跑到屏幕顶端去。
  const MenuHandle menu = UseMenu();

  std::vector<View> rows;
  for (int index = 0; index < static_cast<int>(model->sessions.size()); ++index) {
    const SessionEntry& entry = model->sessions[static_cast<std::size_t>(index)];
    const bool active = index == model->active;
    // 重命名同样内联在这一行里（浮层对话框的输入框拿不到焦点）。
    if (model->dialog == BotermModel::Dialog::Rename && model->dialog_session == index) {
      rows.push_back(
          Column{
              TextField(TextEditingValue::FromText(model->rename_input))
                  .Variant(TextFieldVariant::Filled)
                  .Placeholder("会话名")
                  .OnChanged([model](const TextEditingValue& value) {
                    model->rename_input = value.text;
                    model->Touch();
                  }),
              Row{
                  Stack{Text("取消").Style({Font::System(13.5F), kTextBright})}
                      .With(Frame{.min_height = 38.0F}, Padding(EdgeInsets::Symmetric(14.0F, 0.0F)),
                            Background(kActiveBg), CornerRadius(8.0F),
                            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                      .OnClick([model] {
                        model->dialog = BotermModel::Dialog::None;
                        model->Touch();
                      }),
                  Stack{Text("确定").Style({Font::System(13.5F).WithWeight(FontWeight::SemiBold),
                                            kInkOnBlue})}
                      .With(Frame{.min_height = 38.0F}, Padding(EdgeInsets::Symmetric(14.0F, 0.0F)),
                            Background(kBlue), CornerRadius(8.0F),
                            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                      .OnClick([model, index] {
                        model->RenameSession(index, model->rename_input);
                        model->dialog = BotermModel::Dialog::None;
                        model->Touch();
                      }),
              }.With(Spacing(10.0F), Align(HorizontalAlignment::End, VerticalAlignment::Center)),
          }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch))
              .Key("boterm-session-edit-" + std::to_string(entry.id)));
      continue;
    }
    // 菜单锚在这一行上（Show(row_handle)），不依赖手指坐标。
    // 长按会和系统「文本选择」抢手势（有时弹出的是剪切/复制/粘贴），所以主入口是
    // 「点当前会话行」——非当前行点一下是切换，当前行点一下是重命名/删除。
    const ViewHandle row_handle = UseViewHandle();
    auto show_menu = [model, index, menu, row_handle] {
      menu.Show(row_handle,
                {
                    MenuItem("重命名", [model, index] {
                      if (index >= 0 && index < static_cast<int>(model->sessions.size())) {
                        model->rename_input =
                            model->sessions[static_cast<std::size_t>(index)].name;
                        model->dialog = BotermModel::Dialog::Rename;
                        model->dialog_session = index;
                        model->Touch();
                      }
                    }),
                    MenuItem("删除会话", [model, index] {
                      model->dialog = BotermModel::Dialog::Delete;
                      model->dialog_session = index;
                      model->Touch();
                    }),
                });
    };

    rows.push_back(
        Row{
            Text((active ? "▶ " : "    ") + entry.name + (entry.exited ? "（已退出）" : ""))
                .Style({Font::System(14.0F), active ? kBlueSoft : kTextBright})
                .With(Grow()),
        }
            .With(Frame{.min_height = 44.0F}, Padding(EdgeInsets::Symmetric(10.0F, 0.0F)),
                  Background(active ? kActiveBg : Color::Transparent()),
                  CrossAlign(CrossAxisAlignment::Center), LongPressGesture{}, row_handle)
            .OnClick([model, index, active, show_menu] {
              if (active) {
                show_menu();
                return;
              }
              model->SwitchTo(index);
              model->CloseDrawer();
            })
            .On<LongPressEvents::Started>([show_menu](const LongPressEvent&) { show_menu(); })
            .Key("boterm-session-" + std::to_string(entry.id)));
  }
  if (rows.empty()) {
    rows.push_back(Caption("还没有会话").With(Padding(8.0F)));
  }
  return Column(std::move(rows)).With(CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View SidePanel(const std::shared_ptr<BotermModel>& model) {
  const uint64_t revision = model->revision;
  const bool granted = model->perm_granted;
  (void)revision;

  // 分区块 + 统一留白。中段放进 ScrollView：面板高度不够时只有中段滚动，
  // 标题和底部「新建会话」永远钉住，不会像以前那样把整列压扁、按钮被挤到
  // 屏幕外。SaveAreaPadding 让底部避开手势条。
  View header = Column{
      Text("Boterm").Style({Font::System(20.0F).WithWeight(FontWeight::Bold), kTextBright}),
      Text("版本 " BOTERM_VERSION " · 内嵌 PTY · C++ 界面").Style({Font::System(11.5F), kMuted}),
  }.With(Spacing(3.0F), CrossAlign(CrossAxisAlignment::Start));

  View repo_card = Column{
      Text(model->repo.empty() ? "（读取中…）" : model->repo).Style({Font::System(12.0F), kText}),
  }.With(Padding(EdgeInsets::All(14.0F)), Background(kActiveBg), CornerRadius(10.0F),
         CrossAlign(CrossAxisAlignment::Stretch));

  // 换源改成「面板内联编辑」：抽屉开着时焦点被 trap 在面板里，浮层对话框里的
  // 输入框永远拿不到焦点（IME 也就不会出现）。输入框放在面板内部就没这个问题。
  const bool editing_source = model->dialog == BotermModel::Dialog::Source;
  View repo_block;
  if (editing_source) {
    repo_block = Column{
        TextField(TextEditingValue::FromText(model->source_input))
            .Variant(TextFieldVariant::Filled)
            .Placeholder("https://…/apt")
            .OnChanged([model](const TextEditingValue& value) {
              model->source_input = value.text;
              model->Touch();
            }),
        Row{
            Stack{Text("取消").Style({Font::System(14.0F), kTextBright})}
                .With(Frame{.min_height = 44.0F}, Padding(EdgeInsets::Symmetric(18.0F, 0.0F)),
                      Background(kActiveBg), CornerRadius(8.0F),
                      Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                .OnClick([model] {
                  model->dialog = BotermModel::Dialog::None;
                  model->Touch();
                }),
            PrimaryButton("保存", [model] {
              model->ApplyRepoUrl(model->source_input);
              model->dialog = BotermModel::Dialog::None;
              model->Touch();
            }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center),
               Align(HorizontalAlignment::End, VerticalAlignment::Center)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
  } else {
    repo_block = Column{repo_card}.With(CrossAlign(CrossAxisAlignment::Stretch));
  }

  std::vector<View> action_items;
  if (!editing_source) {
    action_items.push_back(PanelButton("切换软件源", [model] {
      model->source_input = model->repo;
      model->dialog = BotermModel::Dialog::Source;
      model->Touch();
    }));
  }
  action_items.push_back(PanelButton("刷新索引（apt update）", [model] {
    model->SendRaw("apt update\r");
  }));
  action_items.push_back(PanelButton("已装包（apt list --installed）", [model] {
    model->SendRaw("apt list --installed\r");
  }));
  // 权限申请（存储/ADB 配对）统一放在 bocode 设置页，终端侧栏不再重复。
  View actions = Column(std::move(action_items))
                     .With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch));

  View sections = Column{
      header,
      Divider(),
      Caption(editing_source ? "输入新的 apt 仓库地址" : "当前软件源"),
      repo_block,
      actions,
      Divider(),
      Caption("会话（长按重命名 / 删除）"),
      SessionRows(model),
  }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch),
         Padding(EdgeInsets{20.0F, 6.0F, 20.0F, 10.0F}));

  View new_session = Stack{Text("＋ 新建会话")
                               .Style({Font::System(15.0F).WithWeight(FontWeight::Bold), kInkOnBlue})}
                         .With(Frame{.height = 48.0F}, Padding(EdgeInsets::Symmetric(14.0F, 0.0F)),
                               Background(kBlue), CornerRadius(10.0F),
                               Align(HorizontalAlignment::Center, VerticalAlignment::Center))
                         .OnClick([model] { model->RequestNewSession(); });

  return Column{
      ScrollView(std::move(sections)).With(Grow()),
      Column{new_session}
          .With(Padding(EdgeInsets{20.0F, 8.0F, 20.0F, 20.0F}), SafeAreaPadding{.top = false},
                CrossAlign(CrossAxisAlignment::Stretch)),
  }
      // 不给 Grow：面板宽度由 DrawerStyle.preferred_width 决定（Grow 会把面板
      // 撑到「屏宽 - 露出宽度」，抽屉就变成几乎满屏）。
      .With(Background(kBar), CrossAlign(CrossAxisAlignment::Stretch));
}

// ---------------------------------------------------------------------------
// 对话框（Stack 浮层，不用系统 AlertDialog）
// ---------------------------------------------------------------------------

View Scrim(std::function<void()> close) {
  return Stack{}
      .With(Grow(), Background(Color::Rgb(0, 0, 0, 0.6F)))
      .OnClick(std::move(close));
}

/// 居中卡片：内容 + 可选的底部按钮行。
View DialogCard(View content, std::vector<View> actions) {
  std::vector<View> rows;
  rows.push_back(std::move(content));
  if (!actions.empty()) {
    rows.push_back(Row(std::move(actions))
                       .With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center),
                             Align(HorizontalAlignment::End, VerticalAlignment::Center)));
  }
  return Column(std::move(rows))
      .With(Frame{.width = 320.0F}, Padding(16.0F), Spacing(12.0F), Background(kBar),
            CornerRadius(14.0F), CrossAlign(CrossAxisAlignment::Stretch),
            Align(HorizontalAlignment::Center, VerticalAlignment::Center));
}

View DialogButton(std::string label, std::function<void()> action, bool primary = false) {
  return Stack{Text(std::move(label))
                   .Style({Font::System(13.5F).WithWeight(FontWeight::SemiBold),
                           primary ? kInkOnBlue : kTextBright})}
      .With(Frame{.min_height = 38.0F}, Padding(EdgeInsets::Symmetric(14.0F, 0.0F)),
            Background(primary ? kBlue : kActiveBg), CornerRadius(8.0F),
            Align(HorizontalAlignment::Center, VerticalAlignment::Center))
      .OnClick(std::move(action));
}

[[huxerui::composable]]
View DialogOverlay(const std::shared_ptr<BotermModel>& model) {
  const uint64_t revision = model->revision;
  const BotermModel::Dialog which = model->dialog;
  const int index = model->dialog_session;
  (void)revision;

  // 只剩「删除会话」这一个确认框：它没有输入框，不受抽屉焦点 trap 影响。
  // 换源 / 重命名都要写字，已改成面板内联编辑（Sheet 里的 TextField 拿不到
  // 焦点，因为抽屉开着时焦点被困在面板里）。
  if (which != BotermModel::Dialog::Delete) {
    return View();
  }
  const SessionEntry* entry =
      index >= 0 && index < static_cast<int>(model->sessions.size())
          ? &model->sessions[static_cast<std::size_t>(index)]
          : nullptr;
  auto close = [model] {
    model->dialog = BotermModel::Dialog::None;
    model->Touch();
  };
  View card = DialogCard(
      Column{
          Text("删除会话").Style({Font::System(15.0F).WithWeight(FontWeight::Bold), kText}),
          Text("删除「" + (entry != nullptr ? entry->name : std::string()) +
               "」？该终端进程会被关闭。")
              .Style({Font::System(13.0F), kText}),
      }
          .With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
      {DialogButton("取消", close),
       DialogButton("删除", [model, index, close] {
         model->DeleteSession(index);
         close();
       }, true)});

  return Stack{
      Scrim(close),
      Stack{std::move(card)}.With(Grow(), Padding(24.0F),
                                  Align(HorizontalAlignment::Center, VerticalAlignment::Center)),
  }
      .With(Grow())
      .Key("boterm-dialog");
}

// ---------------------------------------------------------------------------
// 主界面
// ---------------------------------------------------------------------------

[[huxerui::composable]]
View TopBar(const std::shared_ptr<BotermModel>& model) {
  const uint64_t revision = model->revision;
  // 状态文字优先；没有状态时如果在看历史，就提示回滚位置。
  const std::string status =
      !model->status.empty()
          ? model->status
          : (model->term_scroll > 0 ? ("↑ 回滚 " + std::to_string(model->term_scroll) + " 行")
                                    : std::string());
  (void)revision;

  // 侧栏入口 = DrawerLayout 自带的左边缘滑动（edge_drag_width 默认 24dp），
  // 与旧版 SidePanel 的边缘手势一致，顶栏不放菜单按钮。
  return Row{
      Text("Boterm")
          .Style({Font::System(15.0F).WithWeight(FontWeight::Bold), kBlueSoft})
          .With(Padding(EdgeInsets::Symmetric(12.0F, 0.0F))),
      status.empty()
          ? View()
          : Text(status)
                .Style({Font::System(11.0F), kMuted})
                .With(Grow(), Padding(EdgeInsets::Symmetric(8.0F, 0.0F)),
                      Align(HorizontalAlignment::End, VerticalAlignment::Center)),
      status.empty() ? Spacer() : View(),
  }
      .With(Frame{.height = 48.0F}, Padding(EdgeInsets::Symmetric(6.0F, 0.0F)), Spacing(6.0F),
            CrossAlign(CrossAxisAlignment::Center), Background(kBar))
      .Key("boterm-topbar");
}

[[huxerui::composable]]
View MainScreen() {
  const auto model = UseService<BotermModel>();
  // 订阅 revision：侧栏开合、会话列表这些都要靠它驱动本层重组。
  // （子组件各自读 revision，但「要不要叠侧栏那一层」是本层的决定。）
  const uint64_t revision = model->revision;
  (void)revision;

  View content = Column{
      TopBar(model),
      TerminalPaneBody(model).With(Grow()),
      ExtraKeysRow(model),
  }
      .With(Grow(), CrossAlign(CrossAxisAlignment::Stretch), Background(kBg));

  // 侧栏 = 自己画的浮层（不再用 DrawerLayout）。
  //
  // DrawerLayout 的 .Open() 只认挂载时那一次，之后每次重组都会把状态压回挂载值：
  // 手势划开后我们会 setState + 重组，抽屉立刻被「压回去」；程序化打开也无效。
  // 自己画就没有这些坑：drawer_open 直接决定要不要叠这一层，顺带把焦点陷阱
  // （抽屉开着时面板内的 TextField 抢不到焦点）一起解决。
  std::vector<View> layers;
  layers.push_back(std::move(content));
  if (model->drawer_open) {
    auto close = [model] { model->CloseDrawer(); };
    layers.push_back(Scrim(close));
    // 宽度用 Row 里的定宽单元格钉住：直接给 Stack 子节点 Frame{.width} 会被
    // 父 Stack 的 Stretch 覆盖，面板会铺满整屏。
    layers.push_back(Row{
        Stack{SidePanel(model)}.With(Frame{.width = 300.0F, .max_width = 300.0F}, Background(kBar)),
        Spacer(),
    }.With(Grow(), CrossAlign(CrossAxisAlignment::Stretch)));
  }
  layers.push_back(DialogOverlay(model));

  View root = Stack(std::move(layers))
                  .With(Grow(), Align(HorizontalAlignment::Stretch, VerticalAlignment::Stretch));

  return root;
}

}  // namespace

// ---------------------------------------------------------------------------
// 模型实现（bridge.cpp / JNI 回调也会调用；全部在 UI 线程执行）
// ---------------------------------------------------------------------------

int BotermModel::IndexOf(std::int64_t id) const {
  for (std::size_t i = 0; i < sessions.size(); ++i) {
    if (sessions[i].id == id) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

std::int64_t BotermModel::ActiveId() const {
  if (active < 0 || active >= static_cast<int>(sessions.size())) {
    return -1;
  }
  return sessions[static_cast<std::size_t>(active)].id;
}

std::string BotermModel::AdoptIdsCsv() const {
  std::string csv;
  for (std::size_t i = 0; i < sessions.size(); ++i) {
    if (i > 0) {
      csv += ',';
    }
    csv += std::to_string(sessions[i].id);
  }
  return csv;
}

void BotermModel::RestoreSessions(const std::string& ids_csv, const std::string& names_joined,
                                   int active_index, int counter_value) {
  if (ids_csv.empty() || !sessions.empty()) {
    return;  // 已经有会话（Runtime 存活的窗口重建）→ 不重复恢复
  }
  std::vector<std::string> names;
  {
    std::size_t start = 0;
    while (true) {
      const std::size_t pos = names_joined.find('\n', start);
      names.push_back(names_joined.substr(start, pos == std::string::npos ? std::string::npos
                                                                          : pos - start));
      if (pos == std::string::npos) {
        break;
      }
      start = pos + 1;
    }
  }
  std::size_t start = 0;
  int index = 0;
  while (start <= ids_csv.size()) {
    const std::size_t pos = ids_csv.find(',', start);
    const std::string part =
        ids_csv.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
    if (!part.empty()) {
      SessionEntry entry;
      entry.id = std::strtoll(part.c_str(), nullptr, 10);
      entry.name = index < static_cast<int>(names.size())
                       ? names[static_cast<std::size_t>(index)]
                       : ("会话" + std::to_string(index + 1));
      sessions.push_back(std::move(entry));
      ++index;
    }
    if (pos == std::string::npos) {
      break;
    }
    start = pos + 1;
  }
  if (active_index >= 0 && active_index < static_cast<int>(sessions.size())) {
    active = active_index;
  } else {
    active = sessions.empty() ? -1 : static_cast<int>(sessions.size()) - 1;
  }
  counter = counter_value;
  Touch();
  UpdateKeepAlive();
}

void BotermModel::FlushPending() {
  if (pending_run.empty() && !pending_bench) {
    return;
  }
  const std::int64_t id = ActiveId();
  if (id < 0) {
    return;
  }
  const int index = IndexOf(id);
  if (index < 0 || sessions[static_cast<std::size_t>(index)].exited) {
    return;
  }
  // 启动参数（am start --es run ...）在会话可用后才真正下发。
  // 必须等 shell 真出过输出（提示符）再写：太早写进去会被 tty 先回显一遍，
  // 然后 shell 起来又回显一遍，屏幕上命令会出现两行。
  if (WidgetSessionVersion(id) <= 0) {
    return;
  }
  if (!pending_run.empty()) {
    std::string line = pending_run;
    pending_run.clear();
    WidgetWrite(id, line + "\r");
  }
  pending_bench = false;  // bench 页随 PlatformView 一起去掉了
}

void BotermModel::PullIntent(std::string run_value, bool bench_value, bool drawer_value) {
  if (!run_value.empty()) {
    // 同一条启动命令在 onCreate 与 onNewIntent 里会被送两次（真机上表现为
    // 命令被敲了两遍），2 秒内的重复直接忽略。
    const double now = std::chrono::duration<double>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    const bool duplicate = run_value == last_run_text && now - last_run_at < 2.0;
    last_run_text = run_value;
    last_run_at = now;
    if (!duplicate) {
      pending_run = run_value;
    }
  }
  pending_bench = pending_bench || bench_value;
  if (drawer_value && !drawer_open) {
    OpenDrawer();
  }
  FlushPending();
  Touch();
}

void BotermModel::EnsureSession(int rows, int cols) {
  if (ActiveId() >= 0 && WidgetSessionAlive(ActiveId())) {
    return;
  }
  const std::int64_t id = WidgetCreateSession(rows, cols);
  if (id >= 0) {
    OnSessionReady(id, 0);
  }
}

void BotermModel::RequestNewSession() {
  // 直接建会话；$USR 未就绪时退化成空操作，控件下一次 PrepareGeometry 会
  // 通过 EnsureSession 补上。
  const std::int64_t id = WidgetCreateSession(24, 80);
  if (id >= 0) {
    OnSessionReady(id, 0);
    return;
  }
  ++new_seq;
  Touch();
}

void BotermModel::OnSessionReady(std::int64_t id, std::int64_t) {
  if (IndexOf(id) < 0) {
    SessionEntry entry;
    entry.id = id;
    entry.name = "会话" + std::to_string(++counter);
    sessions.push_back(std::move(entry));
    active = static_cast<int>(sessions.size()) - 1;
  }
  status.clear();
  FlushPending();
  Touch();
  UpdateKeepAlive();
}

void BotermModel::OnSessionExit(std::int64_t id, std::int64_t status_code) {
  const int index = IndexOf(id);
  if (index < 0) {
    return;
  }
  sessions[static_cast<std::size_t>(index)].exited = true;
  if (index == active) {
    status = "已退出(" + std::to_string(status_code) + ")";
  }
  Touch();
  UpdateKeepAlive();
}

void BotermModel::OnCtrl(bool armed) {
  ctrl_armed = armed;
  Touch();
}

void BotermModel::OnData() {
  // 视图已把新快照拉进 cells（它自己的 onData → pullFrame），这里只需推进
  // 一次合成帧让 drawChild 重绘。连续 onData 由 HuxerUI 帧调度自然合并。
  Touch();
}

void BotermModel::OnStall() {
  RecoverWindow();  // Java 侧限频 + recreate；会话在 :terminal 进程里不动
}

void BotermModel::OpenDrawer() {
  if (drawer_open) {
    return;
  }
  drawer_open = true;
  Touch();
  // 与旧版一致：打开侧栏时回读软件源与「所有文件访问」授权状态。
  RequestRepoRefresh();
  perm_granted = StorageGranted();
}

void BotermModel::CloseDrawer() {
  if (!drawer_open) {
    return;
  }
  drawer_open = false;
  Touch();
}

void BotermModel::SwitchTo(int index) {
  if (index < 0 || index >= static_cast<int>(sessions.size())) {
    return;
  }
  active = index;
  ++focus_seq;
  Touch();
}

void BotermModel::DeleteSession(int index) {
  if (index < 0 || index >= static_cast<int>(sessions.size())) {
    return;
  }
  WidgetReleaseSession(sessions[static_cast<std::size_t>(index)].id);
  sessions.erase(sessions.begin() + index);
  UpdateKeepAlive();
  if (sessions.empty()) {
    active = -1;
    RequestNewSession();  // 与旧版一致：删光后自动补一个
    return;
  }
  if (index < active) {
    --active;
  } else if (index == active) {
    active = static_cast<int>(sessions.size()) - 1;
    ++focus_seq;
  }
  Touch();
}

void BotermModel::RenameSession(int index, std::string name) {
  if (index < 0 || index >= static_cast<int>(sessions.size())) {
    return;
  }
  sessions[static_cast<std::size_t>(index)].name = std::move(name);
  Touch();
}

void BotermModel::RequestFocus() {
  ++focus_seq;
  Touch();
}

void BotermModel::SendRaw(std::string bytes) {
  const std::int64_t id = ActiveId();
  if (ctrl_armed && bytes.size() == 1) {
    // Ctrl 是锁存键：下一次输入折成控制码（与旧 setCtrl 行为一致）。
    unsigned char ch = static_cast<unsigned char>(bytes[0]);
    if (ch >= 'a' && ch <= 'z') {
      ch = static_cast<unsigned char>(ch - 32);
    }
    if (ch == ' ') {
      bytes.assign(1, '\0');
    } else if (ch >= '@' && ch <= '_') {
      bytes.assign(1, static_cast<char>(ch & 0x1F));
    }
  }
  const bool was_armed = ctrl_armed;
  ctrl_armed = false;
  if (was_armed) {
    WidgetSetCtrl(id, false);  // 锁存用完就灭，输入法那边看到的也是灭的
  }
  if (WidgetWrite(id, bytes)) {
    if (was_armed) {
      ++ctrl_seq;
    }
    Touch();
    return;
  }
  // 会话还没建出来：记下来（首帧后 model 会重试发送）。
  raw = std::move(bytes);
  ++raw_seq;
  Touch();
}

void BotermModel::CopySelectionOrScreen() {
  const std::int64_t id = ActiveId();
  if (id < 0) {
    SetStatus("没有可复制的会话");
    return;
  }
  int from = 0;
  int to = 0;
  const bool source_selection = sel_active;
  if (source_selection) {
    from = std::min(sel_anchor, sel_focus);
    to = std::max(sel_anchor, sel_focus);
  } else {
    // 没选区就整屏复制（回滚状态下复制的是当前看到的那一屏）。
    from = std::max(0, term_history - term_scroll);
    to = from + std::max(0, term_rows - 1);
  }
  const std::string text = WidgetTextRange(id, from, to);
  if (text.empty()) {
    SetStatus("没有可复制的文本");
    return;
  }
  int lines = 1;
  for (char c : text) {
    if (c == '\n') {
      ++lines;
    }
  }
  bool ok = false;
  try {
    const auto clipboard = UseApplication().Clipboard();
    ok = clipboard != nullptr && clipboard->IsAvailable() && clipboard->WriteText(text);
  } catch (...) {
    ok = false;
  }
  if (ok) {
    status = "已复制 " + std::to_string(lines) + " 行";
    if (source_selection) {
      sel_active = false;
    }
    Touch();
  } else {
    SetStatus("复制失败（剪贴板不可用）");
  }
}

void BotermModel::CopyText(const std::string& text) {
  if (text.empty()) {
    SetStatus("没有可复制的文本");
    return;
  }
  bool ok = false;
  try {
    const auto clipboard = UseApplication().Clipboard();
    ok = clipboard != nullptr && clipboard->IsAvailable() && clipboard->WriteText(text);
  } catch (...) {
    ok = false;
  }
  if (!ok) {
    SetStatus("复制失败（剪贴板不可用）");
    return;
  }
  int lines = 1;
  for (char c : text) {
    if (c == '\n') {
      ++lines;
    }
  }
  status = "已复制 " + std::to_string(lines) + " 行";
  sel_active = false;
  Touch();
}

void BotermModel::ToggleCtrl() {
  ctrl_armed = !ctrl_armed;
  ++ctrl_seq;
  WidgetSetCtrl(ActiveId(), ctrl_armed);
  Touch();
}

void BotermModel::SetRepo(std::string text) {
  repo = std::move(text);
  Touch();
}

void BotermModel::SetStatus(std::string text) {
  status = std::move(text);
  Touch();
}

void BotermModel::RequestRepoRefresh() {
  RequestRepo();
}

void BotermModel::ApplyRepoUrl(const std::string& url) {
  if (url.empty()) {
    return;
  }
  status = "切换中…";
  ApplyRepo(url);
  Touch();
}

void InstallApplication(ApplicationContext& context) {
  auto model = std::make_shared<BotermModel>();
  context.Provide(model);
  // 消费 MainActivity 在 super.onCreate 前推来的恢复数据 / 启动参数。
  SetBridgeModel(model);
  if (model->sessions.empty()) {
    model->RequestNewSession();  // 与旧版一致：首个会话默认建出来
  }
}

}  // namespace boterm

namespace {

huxerui::View App() {
  return huxerui::Theme(boterm::TerminalTheme(), boterm::MainScreen());
}

const huxerui::Application application{
    App,
    {
        .window = {.title = "Boterm", .initial_size = {412.0F, 860.0F}},
        .application_hooks = {boterm::InstallApplication},
    },
};

}  // namespace
