package com.bocode.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import com.boterm.lib.CliRuntime;
import com.boterm.app.AdbPairManager;
import com.boterm.app.TerminalActivity;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * bocode 主界面：聊天页（agent）与内置终端页同 Activity 切换，
 * 左侧抽屉在「会话 / 文件树」之间切换。终端视图始终保持 attach，
 * 切回聊天页不会杀掉 PTY。
 */
public class MainActivity extends Activity {

    private static final int REQ_SKILL_FILE = 1001;
    private static final int REQ_WORKSPACE_DIR = 1002;
    private static final int REQ_IMAGE = 1003;
    private static final int REQ_KEY_FILE = 1004;
    private static final int REQ_VOICE = 1005;
    private static final int REQ_CAMERA = 1006;
    private static final int REQ_VIDEO = 1007;
    private static final int REQ_SSH_KEY = 1008;

    private FrameLayout pages;
    private LinearLayout chatPage;

    private LinearLayout messageList;
    private ScrollView chatScroll;
    /** 右侧自定义滚动条（可拖动快速滚动）。 */
    private View chatThumb;
    private EditText input;
    private ImageButton sendBtn;
    /** 运行中带文字时出现的「插话/排队发送」按钮。 */
    private ImageButton interjectBtn;
    /** 运行中发出的消息：当前轮结束后自动开始下一轮。 */
    private boolean queuedSendPending;
    /** 待发送队列（任务结束后依次发送），输入框上方可见、可删除。 */
    private static final class QueuedMsg {
        final ChatSession session;
        final String text;
        final List<String> images = new ArrayList<>();
        final String histText;

        QueuedMsg(ChatSession session, String text, List<String> images, String histText) {
            this.session = session;
            this.text = text;
            this.images.addAll(images);
            this.histText = histText;
        }
    }

    private final List<QueuedMsg> sendQueue = new ArrayList<>();
    /** 输入框上方的待发送队列条。 */
    private LinearLayout queueBar;
    /** 队列卡片是否折叠。 */
    private boolean queueCollapsed;
    /** 顶栏标题：bocode · 当前会话名。 */
    private TextView barTitle;
    /** 输入 / 前缀时弹出的命令面板。 */
    private LinearLayout slashBox;
    private TextView modeLabel;
    private TextView permLabel;
    private TextView modelLabel;
    private View modelDot;
    /** 设置页「系统提示词」行（片段增删后刷新副标题）。 */
    private TextView settingsSysPromptRow;
    private ImageButton scrollDownBtn;
    private LinearLayout statsRow;
    private RingView ctxRing;
    private TextView ctxPctText;
    private View pendingBubble;
    /** 运行中的「思考中/执行中 · 用时」状态行。 */
    private View timingRow;
    private TextView timingText;
    /** 等待用户作答的询问卡片（ask_user）。 */
    private ChatSession.Msg pendingAsk;
    private CountDownLatch askLatch;
    /** 流式输出时就地增长的气泡（不在 session 列表里）。 */
    private TextView liveText;
    private View liveRow;
    /** 当前流式回合已生成的部分文本，停止时保留。 */
    private String livePartial;
    /** 思考链流式行与累计文本。 */
    private View liveThinkRow;
    private TextView liveThinkTitle;
    private String reasoningBuf;
    /** 正在等待结果的工具步骤。 */
    private ChatSession.Msg lastStep;
    private long turnStartMs;
    private long toolStartMs;
    /** 上一轮总用时（回合结束后显示）。 */
    private long lastTurnMs;
    private int lastTokPerSec;
    private long lastCtxTokens = -1;
    private int lastCachePct = -1;
    private GoAgent.CancelToken token;
    private boolean busy;
    /** 本轮是否调用了工具（用于回合结束后做 Skill 自进化）。 */
    private boolean usedToolsThisTurn;

    /** 批量导入 API Key：文件选择返回后把行交给这个回调。 */
    private java.util.function.Consumer<List<String>> keyImportTarget;
    /** 输入框里待发送的图片附件。 */
    private final List<File> pendingImages = new ArrayList<>();
    /** 输入区上方的图片预览条。 */
    private LinearLayout imageStrip;
    private android.widget.HorizontalScrollView imageStripScroll;
    /** 图片缩略图缓存（路径 → 解码后的位图）。 */
    private final java.util.Map<String, android.graphics.Bitmap> thumbCache =
            new java.util.HashMap<>();

    private final List<ChatSession> chatSessions = new ArrayList<>();
    private ChatSession currentChat;
    private int chatCounter;

    private SidePanel drawer;
    private LinearLayout sessionListContainer;
    private LinearLayout fileTreeContainer;
    private TextView tabSessions;
    private TextView tabFiles;
    private View sessionsPage;
    private View filesPage;
    private EditText sessionSearch;
    private String sessionFilter = "";
    /** 从我们这里跳去无障碍设置后，期望服务处于开启状态。 */
    private boolean a11yExpectedOn;
    private Button drawerAction;
    private boolean filesTab;
    private boolean pendingSkillGlobal;
    private File filesRootOverride;
    private TextView filesPathCaption;

    /** 推荐技能：{url, 显示名, 简介, 安装后的技能名, 图标字符, 图标底色}。 */
    private static final String[][] RECOMMENDED_SKILLS = {
            {"https://github.com/boboyr/TiecodePluginSkills",
                    "结绳插件开发 Skill",
                    "结绳 IDE 插件开发：补全、灯泡、运行配置等完整指南",
                    "TiecodePluginSkills", "结", "#F97316"},
            {"https://gitee.com/mobile-ipe/tiecode-skills",
                    "结绳4.7绳包封装 Skill",
                    "4.7 原生代码绳包封装、声明生成与 @输出名 规则",
                    "tiecode-native-wrapper", "包", "#0EA5E9"}
    };
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    /** 图片导入/解码专用线程：不能和对话 worker 共用，否则任务运行时选图会卡住。 */
    private final ExecutorService imageWorker = Executors.newSingleThreadExecutor();
    /** 存档写盘线程：主线程只做一次序列化，磁盘 IO 放这里。 */
    private final ExecutorService saveWorker = Executors.newSingleThreadExecutor();
    /** 图片缩略图解码线程。 */
    private final ExecutorService thumbWorker = Executors.newSingleThreadExecutor();
    /** Skill 自进化分析线程（不占用对话 worker）。 */
    private final ExecutorService evolveWorker = Executors.newSingleThreadExecutor();
    private boolean saveScheduled;
    private boolean renderScheduled;
    /** 单个会话最多渲染的消息数（很长的会话只渲染最近部分，避免卡顿）。 */
    private static final int MAX_RENDER_MSGS = 400;
    private final Handler ui = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Palette.init(AppPrefs.light(this));
        setTheme(AppPrefs.light(this) ? R.style.AppTheme_Light : R.style.AppTheme);
        if (android.os.Build.VERSION.SDK_INT >= 33 &&
                checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                        != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 1);
        }
        requestPermissions(new String[]{
                android.Manifest.permission.READ_EXTERNAL_STORAGE,
                android.Manifest.permission.WRITE_EXTERNAL_STORAGE}, 2);
        // agent 本地命令与终端共用一套 $USR；服务进程也会 ensure，这里幂等预热
        worker.execute(() -> CliRuntime.ensure(getApplicationContext()));
        // 前台保活服务（设置里可关）与屏幕常亮
        AgentKeepAliveService.start(this);
        applyKeepScreenOn();

        ChatStore.Data data = ChatStore.load(this);
        chatSessions.addAll(data.sessions);
        chatCounter = chatSessions.size();
        if (chatSessions.isEmpty()) {
            ChatSession s = new ChatSession("会话1");
            chatSessions.add(s);
            currentChat = s;
        } else {
            currentChat = chatSessions.get(0);
            for (ChatSession s : chatSessions) {
                if (s.id.equals(data.currentId)) {
                    currentChat = s;
                    break;
                }
            }
        }

        chatPage = buildChatPage();
        pages = new FrameLayout(this);
        pages.addView(chatPage, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        drawer = new SidePanel(this, pages, buildDrawer());
        drawer.setListener(this::refreshDrawer);
        setContentView(drawer);

        renderMessages();
        refreshModeLabel();
        refreshSessionList();

        if ("terminal".equals(getIntent().getStringExtra("page"))) {
            pages.post(this::showTerminal);
        }
        // 调试/自动化：--es prefill "文本" 预填输入框（不自动发送）
        String prefill = getIntent().getStringExtra("prefill");
        if (prefill != null && input != null) input.setText(prefill);
    }

    @Override
    protected void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (intent == null) return;
        String prefill = intent.getStringExtra("prefill");
        if (prefill != null && input != null) input.setText(prefill);
        // 调试/自动化：--es queue "文本" 在运行中直接进待发送队列
        String queued = intent.getStringExtra("queue");
        if (queued != null && busy) enqueueWhileBusy(queued);
    }

    // ------------------------------------------------------------ 聊天页 UI

    private LinearLayout buildChatPage() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Palette.bg);

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(10), dp(8), dp(12), dp(8));
        bar.setBackgroundColor(Palette.bar);
        bar.setElevation(dp(3));

        ImageButton drawerBtn = iconButton(R.drawable.ic_drawer, Palette.icon);
        drawerBtn.setOnClickListener(v -> drawer.toggle());
        bar.addView(drawerBtn, new LinearLayout.LayoutParams(dp(40), dp(40)));

        barTitle = new TextView(this);
        barTitle.setText("bocode");
        barTitle.setTextColor(Palette.accent);
        barTitle.setTextSize(16);
        barTitle.setTypeface(Typeface.DEFAULT_BOLD);
        barTitle.setSingleLine(true);
        barTitle.setEllipsize(android.text.TextUtils.TruncateAt.END);
        barTitle.setOnClickListener(v -> drawer.toggle());
        // 顶栏：应用名 + 会话名
        LinearLayout titleStack = new LinearLayout(this);
        titleStack.setOrientation(LinearLayout.VERTICAL);
        titleStack.setGravity(Gravity.CENTER_VERTICAL);
        titleStack.addView(barTitle, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        bar.addView(titleStack, new LinearLayout.LayoutParams(0, dp(42), 1f));

        // 右上角：终端 → 菜单（统计由输入区用量圈的点击入口承担）

        // 右上角：终端模拟器图标在菜单图标左边（图标略右移，靠近菜单）
        ImageButton terminalBtn = iconButton(R.drawable.ic_terminal, Palette.icon);
        terminalBtn.setPadding(dp(10), dp(8), 0, dp(8));
        terminalBtn.setOnClickListener(v -> showTerminal());
        bar.addView(terminalBtn, new LinearLayout.LayoutParams(dp(40), dp(40)));

        ImageButton menuBtn = iconButton(R.drawable.ic_menu, Palette.icon);
        menuBtn.setOnClickListener(this::showMenu);
        bar.addView(menuBtn, new LinearLayout.LayoutParams(dp(40), dp(40)));

        root.addView(bar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        // 顶栏细分割线
        View barDivider = new View(this);
        barDivider.setBackgroundColor(Palette.divider);
        root.addView(barDivider, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1)));

        FrameLayout chatArea = new FrameLayout(this);
        chatScroll = new ScrollView(this);
        chatScroll.setFillViewport(true);
        messageList = new LinearLayout(this);
        messageList.setOrientation(LinearLayout.VERTICAL);
        messageList.setPadding(dp(16), dp(18), dp(16), dp(24));
        chatScroll.addView(messageList, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        chatArea.addView(chatScroll, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // 快速回到底部的浮动按钮
        scrollDownBtn = new ImageButton(this);
        scrollDownBtn.setImageResource(R.drawable.ic_arrow_down);
        scrollDownBtn.setColorFilter(0xFFFFFFFF);
        GradientDrawable fabBg = new GradientDrawable();
        fabBg.setShape(GradientDrawable.OVAL);
        fabBg.setColor(Palette.fabBg);
        scrollDownBtn.setBackground(fabBg);
        scrollDownBtn.setElevation(dp(8));
        scrollDownBtn.setPadding(dp(10), dp(10), dp(10), dp(10));
        scrollDownBtn.setVisibility(View.GONE);
        scrollDownBtn.setOnClickListener(v -> scrollBottom());
        FrameLayout.LayoutParams fabLp = new FrameLayout.LayoutParams(dp(46), dp(46),
                Gravity.BOTTOM | Gravity.END);
        fabLp.rightMargin = dp(16);
        fabLp.bottomMargin = dp(12);
        chatArea.addView(scrollDownBtn, fabLp);

        // 右侧加宽滚动条：可长按拖动快速定位
        chatThumb = new View(this);
        GradientDrawable thumbBg = new GradientDrawable();
        thumbBg.setColor(Palette.light ? 0x553C4452 : 0x66C9C9D4);
        thumbBg.setCornerRadius(dp(4));
        chatThumb.setBackground(thumbBg);
        chatThumb.setVisibility(View.GONE);
        FrameLayout.LayoutParams thumbLp = new FrameLayout.LayoutParams(dp(8), dp(48),
                Gravity.TOP | Gravity.END);
        thumbLp.rightMargin = dp(1);
        chatArea.addView(chatThumb, thumbLp);
        chatThumb.setOnTouchListener((v, ev) -> {
            View content = chatScroll.getChildAt(0);
            if (content == null) return false;
            int viewport = chatScroll.getHeight();
            int maxScroll = Math.max(1, content.getHeight() - viewport);
            switch (ev.getActionMasked()) {
                case android.view.MotionEvent.ACTION_DOWN:
                case android.view.MotionEvent.ACTION_MOVE: {
                    FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) chatThumb.getLayoutParams();
                    int thumbH = lp.height;
                    float avail = Math.max(1, viewport - thumbH);
                    float top = ev.getRawY() - chatArea.getY() - thumbH / 2f;
                    top = Math.max(0, Math.min(avail, top));
                    chatScroll.scrollTo(0, (int) (maxScroll * (top / avail)));
                    v.getParent().requestDisallowInterceptTouchEvent(true);
                    return true;
                }
                default:
                    v.getParent().requestDisallowInterceptTouchEvent(false);
                    return true;
            }
        });

        chatScroll.setOnScrollChangeListener((v, sx, sy, osx, osy) -> {
            updateScrollFab();
            updateScrollThumb();
        });
        messageList.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            scrollDownBtn.post(this::updateScrollFab);
            chatThumb.post(this::updateScrollThumb);
        });
        root.addView(chatArea, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        // 底部输入卡片：输入框和工具行都在同一张圆角卡片里
        LinearLayout composerCard = new LinearLayout(this);
        composerCard.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable cardBg = new GradientDrawable();
        cardBg.setColor(Palette.card);
        cardBg.setCornerRadius(dp(16));
        cardBg.setStroke(dp(1), Palette.divider);
        composerCard.setBackground(cardBg);
        composerCard.setElevation(dp(1));
        composerCard.setPadding(dp(6), dp(10), dp(6), dp(9));

        // 待发送队列（运行中排队发送的消息，任务结束后自动发出）
        queueBar = new LinearLayout(this);
        queueBar.setOrientation(LinearLayout.VERTICAL);
        queueBar.setPadding(0, 0, 0, dp(4));
        queueBar.setVisibility(View.GONE);
        composerCard.addView(queueBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 待发送图片缩略图条（有图片时显示）
        imageStripScroll = new android.widget.HorizontalScrollView(this);
        imageStripScroll.setHorizontalScrollBarEnabled(false);
        imageStrip = new LinearLayout(this);
        imageStrip.setOrientation(LinearLayout.HORIZONTAL);
        imageStrip.setPadding(0, 0, 0, dp(4));
        imageStripScroll.addView(imageStrip);
        imageStripScroll.setVisibility(View.GONE);
        composerCard.addView(imageStripScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        input = new EditText(this);
        input.setHint("给 agent 发消息，/ 指令，@ 引用文件");
        input.setHintTextColor(Palette.sub);
        input.setTextColor(Palette.text);
        input.setTextSize(15);
        input.setMinLines(2);
        input.setMaxLines(5);
        input.setBackgroundColor(Color.TRANSPARENT);
        input.setPadding(dp(6), dp(5), dp(6), dp(5));
        composerCard.addView(input, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 斜杠命令面板：输入 / 前缀时在输入框上方展开
        slashBox = new LinearLayout(this);
        slashBox.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable sbBg = new GradientDrawable();
        sbBg.setColor(Palette.light ? 0xFFF3F5F9 : 0xFF20222B);
        sbBg.setCornerRadius(dp(12));
        slashBox.setBackground(sbBg);
        slashBox.setVisibility(View.GONE);
        LinearLayout.LayoutParams sbLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        sbLp.topMargin = dp(6);
        composerCard.addView(slashBox, sbLp);

        input.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                updateSlashPalette();
                updateSendButton();
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });

        // 上下文 / 缓存状态条（点开用量面板）
        statsRow = new LinearLayout(this);
        statsRow.setOrientation(LinearLayout.HORIZONTAL);
        statsRow.setGravity(Gravity.CENTER_VERTICAL);
        statsRow.setPadding(dp(4), dp(2), dp(4), dp(2));
        ctxRing = new RingView(this);
        ctxRing.setStrokeWidth(dp(3));
        statsRow.addView(ctxRing, new LinearLayout.LayoutParams(dp(15), dp(15)));
        ctxPctText = new TextView(this);
        ctxPctText.setTextSize(10);
        ctxPctText.setTextColor(Palette.sub);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = dp(5);
        statsRow.addView(ctxPctText, clp);
        View stSpacer = new View(this);
        statsRow.addView(stSpacer, new LinearLayout.LayoutParams(0, 1, 1f));
        statsRow.setOnClickListener(v -> showStats());
        composerCard.addView(statsRow, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        View divider = new View(this);
        divider.setBackgroundColor(Palette.divider);
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        divLp.topMargin = dp(6);
        composerCard.addView(divider, divLp);

        LinearLayout tools = new LinearLayout(this);
        tools.setOrientation(LinearLayout.HORIZONTAL);
        tools.setGravity(Gravity.CENTER_VERTICAL);
        tools.setPadding(0, dp(9), 0, 0);

        ImageButton plusBtn = iconButton(R.drawable.ic_add, Palette.icon);
        plusBtn.setOnClickListener(v -> showAttachMenu());
        // 无底色、无圆角框的轻量样式；与权限状态之间留出明确间距
        plusBtn.setBackgroundColor(Color.TRANSPARENT);
        plusBtn.setPadding(dp(3), dp(3), dp(3), dp(3));
        LinearLayout.LayoutParams plusLp = new LinearLayout.LayoutParams(dp(30), dp(30));
        plusLp.rightMargin = dp(0);
        plusLp.leftMargin = dp(0);
        tools.addView(plusBtn, plusLp);

        // 工作区切换（文件夹图标）：紧挨 ＋
        ImageButton workspaceBtn = iconButton(R.drawable.ic_folder, Palette.icon);
        workspaceBtn.setBackgroundColor(Color.TRANSPARENT);
        workspaceBtn.setPadding(dp(3), dp(3), dp(3), dp(3));
        workspaceBtn.setOnClickListener(v -> workspaceSheet());
        LinearLayout.LayoutParams wsLp = new LinearLayout.LayoutParams(dp(30), dp(30));
        wsLp.rightMargin = dp(0);
        tools.addView(workspaceBtn, wsLp);

        permLabel = new TextView(this);
        permLabel.setTextSize(12);
        permLabel.setTextColor(Palette.icon);
        permLabel.setSingleLine(true);
        permLabel.setPadding(0, dp(6), dp(4), dp(6));
        permLabel.setBackgroundColor(Color.TRANSPARENT);
        permLabel.setOnClickListener(v -> permissionDialog());
        tools.addView(permLabel, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        View spacer = new View(this);
        tools.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        modelDot = new View(this);
        LinearLayout.LayoutParams dotLp = new LinearLayout.LayoutParams(dp(10), dp(10));
        dotLp.rightMargin = dp(4);
        tools.addView(modelDot, dotLp);

        modelLabel = new TextView(this);
        modelLabel.setTextSize(12);
        modelLabel.setTextColor(Palette.icon);
        modelLabel.setSingleLine(true);
        modelLabel.setEllipsize(android.text.TextUtils.TruncateAt.END);
        modelLabel.setMaxWidth(dp(88));
        modelLabel.setPadding(dp(2), dp(8), dp(6), dp(8));
        modelLabel.setOnClickListener(v -> modelDialog());
        tools.addView(modelLabel, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 语音输入：发送按钮左边
        ImageButton micBtn = iconButton(R.drawable.ic_mic, Palette.icon);
        micBtn.setBackgroundColor(Color.TRANSPARENT);
        micBtn.setContentDescription("语音输入");
        micBtn.setOnClickListener(v -> startVoiceInput());
        LinearLayout.LayoutParams micLp = new LinearLayout.LayoutParams(dp(38), dp(38));
        micLp.leftMargin = dp(2);
        tools.addView(micBtn, micLp);

        // 运行中插话/排队发送：仅在忙碌且输入框有文字时出现
        interjectBtn = new ImageButton(this);
        interjectBtn.setImageResource(R.drawable.ic_arrow_up);
        interjectBtn.setColorFilter(0xFFFFFFFF);
        interjectBtn.setScaleType(android.widget.ImageView.ScaleType.CENTER_INSIDE);
        interjectBtn.setPadding(dp(7), dp(7), dp(7), dp(7));
        GradientDrawable interBg = new GradientDrawable();
        interBg.setShape(GradientDrawable.OVAL);
        interBg.setColor(Palette.accent);
        interjectBtn.setBackground(interBg);
        interjectBtn.setOnClickListener(v -> onSend());
        interjectBtn.setVisibility(View.GONE);
        LinearLayout.LayoutParams interLp = new LinearLayout.LayoutParams(dp(34), dp(34));
        interLp.leftMargin = dp(6);
        tools.addView(interjectBtn, interLp);

        sendBtn = new ImageButton(this);
        sendBtn.setImageResource(R.drawable.ic_arrow_up);
        sendBtn.setColorFilter(0xFFFFFFFF);
        sendBtn.setScaleType(android.widget.ImageView.ScaleType.CENTER_INSIDE);
        sendBtn.setPadding(dp(7), dp(7), dp(7), dp(7));
        GradientDrawable sendBg = new GradientDrawable();
        sendBg.setShape(GradientDrawable.OVAL);
        sendBg.setColor(Palette.accent);
        sendBtn.setBackground(sendBg);
        sendBtn.setOnClickListener(v -> onSendOrStop());
        LinearLayout.LayoutParams sendLp = new LinearLayout.LayoutParams(dp(34), dp(34));
        sendLp.leftMargin = dp(4);
        tools.addView(sendBtn, sendLp);

        composerCard.addView(tools, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout composerWrap = new LinearLayout(this);
        composerWrap.setPadding(dp(6), dp(8), dp(8), dp(10));
        composerWrap.setBackgroundColor(Palette.bg);
        composerWrap.addView(composerCard, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        root.addView(composerWrap, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return root;
    }

    /** 右上角菜单：只放常用动作（其余在设置页）。 */
    private void showMenu(View anchor) {
        final Sheet sheet = newSheet("菜单");
        sheetRow(sheet, R.drawable.ic_plan, Palette.cTools, "压缩上下文", "AI 摘要节省 token",
                this::compressContext);
        sheetRow(sheet, R.drawable.ic_chat, Palette.cMsgs, "搜索本会话", "按关键词查找消息",
                this::searchMessages);
        sheetRow(sheet, R.drawable.ic_copy, Palette.icon, "导出对话", "保存为 Markdown",
                this::exportChat);
        sheetRow(sheet, R.drawable.ic_image, Palette.think, "虚拟屏", "独立虚拟显示器展示内容",
                this::virtualScreenDialog);
        sheetRow(sheet, R.drawable.ic_tool, Palette.toolIcon, "设置", "模型、工具、权限、后台",
                this::toolSettingsDialog);
    }

    // ------------------------------------------------------------ 工具设置

    // -------------------------------------------------- 设置页（卡片式）

    private LinearLayout settingsSection(LinearLayout parent, String title) {
        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(12);
        t.setTextColor(Palette.sub);
        t.setPadding(dp(10), dp(18), dp(10), dp(6));
        parent.addView(t);
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadius(dp(16));
        bg.setStroke(dp(1), Palette.divider);
        card.setBackground(bg);
        parent.addView(card, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return card;
    }

    private void settingsDivider(LinearLayout card) {
        View v = new View(this);
        v.setBackgroundColor(Palette.divider);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        lp.leftMargin = dp(54);
        card.addView(v, lp);
    }

    /** 卡片里的一行：图标 + 标题 + 副标题 + ›，返回标题 TextView（用于动态改文字）。 */
    private TextView settingsRow(LinearLayout card, int iconRes, int tint,
                                 String title, String subtitle, Runnable onClick) {
        if (card.getChildCount() > 0) settingsDivider(card);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(12), dp(11), dp(12), dp(11));

        FrameLayout iconBox = new FrameLayout(this);
        GradientDrawable ib = new GradientDrawable();
        ib.setShape(GradientDrawable.OVAL);
        ib.setColor(Palette.fieldBg);
        iconBox.setBackground(ib);
        ImageView icon = new ImageView(this);
        icon.setImageResource(iconRes);
        icon.setColorFilter(tint);
        iconBox.addView(icon, new FrameLayout.LayoutParams(dp(18), dp(18), Gravity.CENTER));
        row.addView(iconBox, new LinearLayout.LayoutParams(dp(34), dp(34)));

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(14);
        t.setTextColor(Palette.text);
        col.addView(t);
        if (subtitle != null && !subtitle.isEmpty()) {
            TextView s = new TextView(this);
            s.setText(subtitle);
            s.setTextSize(11);
            s.setTextColor(Palette.sub);
            s.setPadding(0, dp(2), 0, 0);
            s.setSingleLine(true);
            s.setEllipsize(android.text.TextUtils.TruncateAt.END);
            col.addView(s);
        }
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.leftMargin = dp(12);
        row.addView(col, clp);

        if (onClick != null) {
            TextView chev = new TextView(this);
            chev.setText("›");
            chev.setTextSize(16);
            chev.setTextColor(Palette.sub);
            row.addView(chev);
            row.setOnClickListener(v -> onClick.run());
        }
        card.addView(row);
        return t;
    }

    /** 给已创建的行重新绑定点击（用于需要在 lambda 里引用自身文字的行）。 */
    private void rebindRow(TextView title, Runnable onClick) {
        View col = title.getParent() instanceof View ? (View) title.getParent() : null;
        View row = col != null && col.getParent() instanceof View
                ? (View) col.getParent() : null;
        if (row != null) row.setOnClickListener(v -> onClick.run());
    }

    /** 卡片里的开关行。 */
    private void settingsSwitchRow(LinearLayout card, int iconRes, int tint,
                                   String title, String subtitle,
                                   final android.widget.Switch sw) {
        if (card.getChildCount() > 0) settingsDivider(card);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(12), dp(8), dp(12), dp(8));

        FrameLayout iconBox = new FrameLayout(this);
        GradientDrawable ib = new GradientDrawable();
        ib.setShape(GradientDrawable.OVAL);
        ib.setColor(Palette.fieldBg);
        iconBox.setBackground(ib);
        ImageView icon = new ImageView(this);
        icon.setImageResource(iconRes);
        icon.setColorFilter(tint);
        iconBox.addView(icon, new FrameLayout.LayoutParams(dp(18), dp(18), Gravity.CENTER));
        row.addView(iconBox, new LinearLayout.LayoutParams(dp(34), dp(34)));

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(14);
        t.setTextColor(Palette.text);
        col.addView(t);
        if (subtitle != null && !subtitle.isEmpty()) {
            TextView s = new TextView(this);
            s.setText(subtitle);
            s.setTextSize(11);
            s.setTextColor(Palette.sub);
            s.setPadding(0, dp(2), 0, 0);
            col.addView(s);
        }
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.leftMargin = dp(12);
        row.addView(col, clp);

        sw.setText("");
        row.addView(sw);
        row.setOnClickListener(v -> sw.toggle());
        card.addView(row);
    }

    /** 卡片里的输入框（带内边距与分割线）。 */
    private void settingsInput(LinearLayout card, View input) {
        if (card.getChildCount() > 0) settingsDivider(card);
        LinearLayout holder = new LinearLayout(this);
        holder.setOrientation(LinearLayout.VERTICAL);
        holder.setPadding(dp(12), dp(8), dp(12), dp(8));
        holder.addView(input, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        card.addView(holder);
    }

    private void settingsNote(LinearLayout parent, String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(11);
        t.setTextColor(Palette.sub);
        t.setPadding(dp(10), dp(6), dp(10), dp(2));
        parent.addView(t);
    }

    /** 设置项里的输入弹窗：确定后回调输入值。 */
    private void inputDialog(String title, String hint, String initial,
                             boolean multiline,
                             final java.util.function.Consumer<String> onSave) {
        FrameLayout wrap = new FrameLayout(this);
        int pad = dp(20);
        wrap.setPadding(pad, dp(8), pad, dp(4));
        final EditText input = multiline
                ? styledInputMulti(hint, initial, 4)
                : styledInput(hint, initial);
        wrap.addView(input, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        new AlertDialog.Builder(this)
                .setTitle(title)
                .setView(wrap)
                .setNegativeButton("取消", null)
                .setPositiveButton("保存", (d, w) ->
                        onSave.accept(input.getText().toString().trim()))
                .show();
        input.requestFocus();
    }

    private void toolSettingsDialog() {
        final Sheet sheet = newPage("设置");
        final LinearLayout box = sheet.body;

        // -------------------------------------------------- 通用设置
        LinearLayout general = settingsSection(box, "通用设置");
        final android.widget.Switch light = new android.widget.Switch(this);
        light.setChecked(AppPrefs.light(this));
        light.setOnCheckedChangeListener((b, c) -> {
            if (c != AppPrefs.light(this)) {
                AppPrefs.setLight(this, c);
                recreate();
            }
        });
        settingsSwitchRow(general, R.drawable.ic_spark, Palette.think,
                "亮色模式", "关闭为深色主题", light);

        settingsRow(general, R.drawable.ic_folder, Palette.accent,
                "工作区：" + AppPrefs.workspace(this), "命令与文件树的根目录",
                this::workspaceDialog);

        // -------------------------------------------------- AI 配置
        LinearLayout ai = settingsSection(box, "AI 配置");
        settingsRow(ai, R.drawable.ic_bolt, Palette.accent,
                "模型提供商", "接口 / Key / 模型目录", this::providerListDialog);
        final TextView defModel = settingsRow(ai, R.drawable.ic_chart, Palette.cMsgs,
                "默认模型：" + ModelPrefs.currentId(ModelPrefs.load(this)),
                "模型切换与分组", () -> { });
        rebindRow(defModel, () -> {
            modelDialog();
            defModel.setText("默认模型："
                    + ModelPrefs.currentId(ModelPrefs.load(this)));
        });
        settingsRow(ai, R.drawable.ic_spark, Palette.think,
                "技能", "SKILL 扩展", this::skillsDialog);
        settingsRow(ai, R.drawable.ic_memory, Palette.cCache,
                "记忆", "全局与项目记忆", this::memoryDialog);
        settingsRow(ai, R.drawable.ic_terminal, Palette.run,
                "连接 SSH", "远程执行命令", this::sshDialog);
        settingsRow(ai, R.drawable.ic_chart, Palette.cMsgs,
                "MCP 连接", "外部工具服务", this::mcpDialog);

        // -------------------------------------------------- 智能体
        LinearLayout agents = settingsSection(box, "智能体");
        final android.widget.Switch sub = new android.widget.Switch(this);
        sub.setChecked(AppPrefs.subAgentOn(this));
        sub.setOnCheckedChangeListener((b, c) -> AppPrefs.setSubAgentOn(this, c));
        settingsSwitchRow(agents, R.drawable.ic_chat, Palette.accent,
                "启用子 agent（delegate_task）", null, sub);
        final TextView subModel = settingsRow(agents, R.drawable.ic_tool, Palette.toolIcon,
                modelRow("子 agent 模型", AppPrefs.subAgentModel(this)), null, () -> { });
        rebindRow(subModel, () ->
                pickModel("子 agent 模型", AppPrefs.subAgentModel(this), id -> {
                    AppPrefs.setSubAgentModel(this, id);
                    subModel.setText(modelRow("子 agent 模型", id));
                }));
        final android.widget.Switch proxy = new android.widget.Switch(this);
        proxy.setChecked(AppPrefs.proxyOn(this));
        proxy.setOnCheckedChangeListener((b, c) -> AppPrefs.setProxyOn(this, c));
        settingsSwitchRow(agents, R.drawable.ic_chat, Palette.accent,
                "启用子代理（proxy_task）", null, proxy);
        final TextView proxyModel = settingsRow(agents, R.drawable.ic_tool, Palette.toolIcon,
                modelRow("子代理模型", AppPrefs.proxyModel(this)), null, () -> { });
        rebindRow(proxyModel, () ->
                pickModel("子代理模型", AppPrefs.proxyModel(this), id -> {
                    AppPrefs.setProxyModel(this, id);
                    proxyModel.setText(modelRow("子代理模型", id));
                }));

        final android.widget.Switch teamOn = new android.widget.Switch(this);
        teamOn.setChecked(AppPrefs.teamOn(this));
        teamOn.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setTeamOn(this, c);
            if (c && GoAgent.team(this) == null) {
                Toast.makeText(this, "还没有团队，请先创建或从模板创建",
                        Toast.LENGTH_SHORT).show();
            }
        });
        settingsSwitchRow(agents, R.drawable.ic_people, Palette.cMsgs,
                "智能体团队协作", "负责人分派成员并汇总进展", teamOn);
        final TextView teamRow = settingsRow(agents, R.drawable.ic_plan, Palette.cMsgs,
                teamLabel(), "创建 / 编辑团队与成员", () -> { });
        rebindRow(teamRow, () -> teamSheet(() -> teamRow.setText(teamLabel())));

        final android.widget.Switch skillEvolve = new android.widget.Switch(this);
        skillEvolve.setChecked(AppPrefs.skillEvolveOn(this));
        skillEvolve.setOnCheckedChangeListener((b, c) -> AppPrefs.setSkillEvolveOn(this, c));
        settingsSwitchRow(agents, R.drawable.ic_spark, Palette.think,
                "Skill 自进化", "回合结束后自动沉淀可复用经验", skillEvolve);

        // -------------------------------------------------- 模型能力
        LinearLayout gen = settingsSection(box, "模型能力");
        final TextView imageModel = settingsRow(gen, R.drawable.ic_image, Palette.think,
                modelRow("图片理解模型", AppPrefs.imageModel(this)), null, () -> { });
        rebindRow(imageModel, () ->
                pickModel("图片理解模型", AppPrefs.imageModel(this), id -> {
                    AppPrefs.setImageModel(this, id);
                    imageModel.setText(modelRow("图片理解模型", id));
                }));
        final TextView imageGen = settingsRow(gen, R.drawable.ic_image, Palette.think,
                modelRow("图片生成模型", AppPrefs.imageGenModel(this)), null, () -> { });
        rebindRow(imageGen, () ->
                pickModel("图片生成模型", AppPrefs.imageGenModel(this), id -> {
                    AppPrefs.setImageGenModel(this, id);
                    imageGen.setText(modelRow("图片生成模型", id));
                }));
        final TextView videoModel = settingsRow(gen, R.drawable.ic_image, Palette.think,
                modelRow("视频识别模型", AppPrefs.videoModel(this)), null, () -> { });
        rebindRow(videoModel, () ->
                pickModel("视频识别模型", AppPrefs.videoModel(this), id -> {
                    AppPrefs.setVideoModel(this, id);
                    videoModel.setText(modelRow("视频识别模型", id));
                }));
        final TextView videoGen = settingsRow(gen, R.drawable.ic_image, Palette.think,
                modelRow("视频生成模型", AppPrefs.videoGenModel(this)), null, () -> { });
        rebindRow(videoGen, () ->
                pickModel("视频生成模型", AppPrefs.videoGenModel(this), id -> {
                    AppPrefs.setVideoGenModel(this, id);
                    videoGen.setText(modelRow("视频生成模型", id));
                }));
        final TextView audioIn = settingsRow(gen, R.drawable.ic_phone, Palette.accent,
                modelRow("语音输入模型", AppPrefs.audioInModel(this)), null, () -> { });
        rebindRow(audioIn, () ->
                pickModel("语音输入模型", AppPrefs.audioInModel(this), id -> {
                    AppPrefs.setAudioInModel(this, id);
                    audioIn.setText(modelRow("语音输入模型", id));
                }));
        final TextView audioOut = settingsRow(gen, R.drawable.ic_phone, Palette.accent,
                modelRow("语音输出模型", AppPrefs.audioOutModel(this)), null, () -> { });
        rebindRow(audioOut, () ->
                pickModel("语音输出模型", AppPrefs.audioOutModel(this), id -> {
                    AppPrefs.setAudioOutModel(this, id);
                    audioOut.setText(modelRow("语音输出模型", id));
                }));
        final TextView titleModel = settingsRow(gen, R.drawable.ic_chat, Palette.cMsgs,
                modelRow("会话标题模型", AppPrefs.titleModel(this)), null, () -> { });
        rebindRow(titleModel, () ->
                pickModel("会话标题模型", AppPrefs.titleModel(this), id -> {
                    AppPrefs.setTitleModel(this, id);
                    titleModel.setText(modelRow("会话标题模型", id));
                }));
        final TextView compactModel = settingsRow(gen, R.drawable.ic_plan, Palette.cTools,
                modelRow("压缩模型", AppPrefs.compactModel(this)), null, () -> { });
        rebindRow(compactModel, () ->
                pickModel("压缩模型", AppPrefs.compactModel(this), id -> {
                    AppPrefs.setCompactModel(this, id);
                    compactModel.setText(modelRow("压缩模型", id));
                }));
        final TextView thinkingModelRow = settingsRow(gen, R.drawable.ic_spark, Palette.think,
                modelRow("思考翻译模型", ModelPrefs.load(this).thinkingModel), null, () -> { });
        rebindRow(thinkingModelRow, () ->
                pickModel("思考翻译模型", ModelPrefs.load(this).thinkingModel, id -> {
                    ModelPrefs.Profile p = ModelPrefs.load(this);
                    p.thinkingModel = id;
                    ModelPrefs.save(this, p);
                    thinkingModelRow.setText(modelRow("思考翻译模型", id));
                }));
        final TextView skillEvolveModelRow = settingsRow(gen, R.drawable.ic_spark,
                Palette.think, modelRow("技能进化模型", AppPrefs.skillEvolveModel(this)),
                "对话中自动完善技能的子代理模型", () -> { });
        rebindRow(skillEvolveModelRow, () ->
                pickModel("技能进化模型", AppPrefs.skillEvolveModel(this), id -> {
                    AppPrefs.setSkillEvolveModel(this, id);
                    skillEvolveModelRow.setText(modelRow("技能进化模型", id));
                }));
        final TextView memoryModelRow = settingsRow(gen, R.drawable.ic_memory,
                Palette.cCache, modelRow("记忆整理模型", AppPrefs.memoryModel(this)),
                "整理全局/项目记忆时使用", () -> { });
        rebindRow(memoryModelRow, () ->
                pickModel("记忆整理模型", AppPrefs.memoryModel(this), id -> {
                    AppPrefs.setMemoryModel(this, id);
                    memoryModelRow.setText(modelRow("记忆整理模型", id));
                }));

        // -------------------------------------------------- 网页搜索
        LinearLayout web = settingsSection(box, "网页搜索");
        final TextView backend = settingsRow(web, R.drawable.ic_web, Palette.accent,
                "搜索后端：" + WebSearch.label(AppPrefs.searchBackend(this)), null,
                () -> { });
        rebindRow(backend, () -> {
            String[] labels = new String[WebSearch.BACKENDS.length];
            for (int i = 0; i < labels.length; i++) {
                labels[i] = WebSearch.BACKENDS[i][1];
            }
            new AlertDialog.Builder(this)
                    .setTitle("网页搜索后端")
                    .setItems(labels, (d, which) -> {
                        AppPrefs.setSearchBackend(this, WebSearch.BACKENDS[which][0]);
                        backend.setText("搜索后端："
                                + WebSearch.BACKENDS[which][1]);
                    })
                    .show();
        });
        final TextView keyRow = settingsRow(web, R.drawable.ic_key, Palette.toolIcon,
                "搜索 Key：" + (AppPrefs.searchKey(this).isEmpty() ? "未设置" : "已设置"),
                "Bing RSS 免费后端不需要", () -> { });
        rebindRow(keyRow, () -> inputDialog("搜索 Key", "搜索服务商提供的 Key",
                AppPrefs.searchKey(this), false, value -> {
                    AppPrefs.setSearchKey(this, value);
                    keyRow.setText("搜索 Key：" + (value.isEmpty() ? "未设置" : "已设置"));
                }));
        final TextView tplRow = settingsRow(web, R.drawable.ic_web, Palette.accent,
                "自定义 URL 模板",
                AppPrefs.searchUrl(this).isEmpty() ? "默认" : AppPrefs.searchUrl(this),
                () -> { });
        rebindRow(tplRow, () -> inputDialog("自定义 URL 模板",
                "{q} 为搜索关键词，如 https://example.com/search?q={q}",
                AppPrefs.searchUrl(this), false, value -> {
                    AppPrefs.setSearchUrl(this, value);
                    tplRow.setText("自定义 URL 模板");
                }));
        settingsRow(web, R.drawable.ic_search, Palette.accent, "测试搜索", null, () -> {
            Toast.makeText(this, "搜索中…", Toast.LENGTH_SHORT).show();
            worker.execute(() -> {
                String out = WebSearch.search(this, "bocode agent");
                ui.post(() -> new AlertDialog.Builder(this)
                        .setTitle("搜索测试")
                        .setMessage(out.length() > 1500 ? out.substring(0, 1500) : out)
                        .setPositiveButton("关闭", null)
                        .show());
            });
        });

        // -------------------------------------------------- 上下文与提示词
        LinearLayout ctx = settingsSection(box, "上下文与提示词");
        final TextView sysRow = settingsRow(ctx, R.drawable.ic_edit, Palette.sub2,
                "系统提示词", promptSummary(), () -> { });
        settingsSysPromptRow = sysRow;
        rebindRow(sysRow, this::promptsPage);
        final TextView compactRow = settingsRow(ctx, R.drawable.ic_chart, Palette.sub2,
                "自动压缩阈值：" + AppPrefs.compactPct(this) + "%",
                "上下文占用达到该比例时自动压缩", () -> { });
        rebindRow(compactRow, () -> inputDialog("自动压缩阈值",
                "填 1-100 的整数百分比", String.valueOf(AppPrefs.compactPct(this)), false,
                value -> {
                    int pct;
                    try {
                        pct = Integer.parseInt(value);
                    } catch (Exception e) {
                        pct = 90;
                    }
                    pct = Math.max(1, Math.min(100, pct));
                    AppPrefs.setCompactPct(this, pct);
                    compactRow.setText("自动压缩阈值：" + pct + "%");
                }));

        // -------------------------------------------------- 工具与展示
        LinearLayout toolsCard = settingsSection(box, "工具与展示");
        final android.widget.Switch autoExpand = new android.widget.Switch(this);
        autoExpand.setChecked(AppPrefs.autoExpandSteps(this));
        autoExpand.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setAutoExpandSteps(this, c);
            renderMessages();
        });
        settingsSwitchRow(toolsCard, R.drawable.ic_tool, Palette.toolIcon,
                "自动展开「执行工具 N 次」分组", null, autoExpand);
        final android.widget.Switch stepDetail = new android.widget.Switch(this);
        stepDetail.setChecked(AppPrefs.stepDetail(this));
        stepDetail.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setStepDetail(this, c);
            renderMessages();
        });
        settingsSwitchRow(toolsCard, R.drawable.ic_file, Palette.run,
                "展开步骤时显示详细输出", null, stepDetail);
        final TextView busyRow = settingsRow(toolsCard, R.drawable.ic_send, Palette.accent,
                "运行中发消息：" + (AppPrefs.steerWhileBusy(this)
                        ? "插话发送（立即打断当前任务）" : "排队发送（当前任务结束后发送）"),
                null, () -> { });
        rebindRow(busyRow, () -> new AlertDialog.Builder(this)
                .setTitle("运行中发消息")
                .setItems(new String[]{"插话发送（立即打断当前任务）",
                        "排队发送（当前任务结束后发送）"}, (d, which) -> {
                    AppPrefs.setSteerWhileBusy(this, which == 0);
                    busyRow.setText("运行中发消息：" + (which == 0
                            ? "插话发送（立即打断当前任务）"
                            : "排队发送（当前任务结束后发送）"));
                })
                .show());

        // -------------------------------------------------- 后台与通知
        LinearLayout bgCard = settingsSection(box, "后台与通知");
        final android.widget.Switch keepAlive = new android.widget.Switch(this);
        keepAlive.setChecked(AppPrefs.keepAliveOn(this));
        keepAlive.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setKeepAliveOn(this, c);
            if (c) AgentKeepAliveService.start(this);
            else AgentKeepAliveService.stop(this);
        });
        settingsSwitchRow(bgCard, R.drawable.ic_terminal, Palette.run,
                "前台保活服务", "通知栏常驻，后台长任务不被冻结", keepAlive);
        final android.widget.Switch screenOn = new android.widget.Switch(this);
        screenOn.setChecked(AppPrefs.keepScreenOn(this));
        screenOn.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setKeepScreenOn(this, c);
            applyKeepScreenOn();
        });
        settingsSwitchRow(bgCard, R.drawable.ic_phone, Palette.accent,
                "屏幕常亮", "对话页不熄屏", screenOn);
        final android.widget.Switch notifyDone = new android.widget.Switch(this);
        notifyDone.setChecked(AppPrefs.notifyDoneOn(this));
        notifyDone.setOnCheckedChangeListener((b, c) -> AppPrefs.setNotifyDoneOn(this, c));
        settingsSwitchRow(bgCard, R.drawable.ic_bolt, Palette.warn,
                "agent 完成通知", "回后台时提醒任务结果", notifyDone);

        // -------------------------------------------------- 自定义子代理
        LinearLayout subCard = settingsSection(box, "自定义子代理");
        final LinearLayout subAgentList = new LinearLayout(this);
        subAgentList.setOrientation(LinearLayout.VERTICAL);
        settingsInput(subCard, subAgentList);
        final Runnable refreshSubAgents = () -> renderSubAgentList(subAgentList);
        refreshSubAgents.run();
        settingsRow(subCard, R.drawable.ic_add, Palette.accent, "添加子代理", null,
                () -> subAgentEditPage(null, refreshSubAgents));

        // -------------------------------------------------- 系统权限
        LinearLayout perm = settingsSection(box, "系统权限");
        settingsRow(perm, R.drawable.ic_help, Palette.sub2, "应用详情", "权限总览 / 卸载",
                () -> tryStart(new Intent(
                        android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                        android.net.Uri.parse("package:" + getPackageName()))));
        settingsRow(perm, R.drawable.ic_attach, Palette.sub2, "安装未知应用",
                "允许安装本应用来源的更新包", this::openUnknownSourcesSettings);
        settingsRow(perm, R.drawable.ic_folder, Palette.accent, "所有文件访问",
                "工作区 /sdcard 完整读写（推荐开启）", this::openAllFilesSettings);
        settingsRow(perm, R.drawable.ic_bolt, Palette.warn, "忽略电池优化",
                "防止系统冻结后台 agent（国产 ROM 必开）", this::openBatteryOptSettings);
        settingsRow(perm, R.drawable.ic_chart, Palette.sub2, "电池优化列表",
                "查看全部应用的优化策略",
                () -> tryStart(new Intent(
                        android.provider.Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS)));
        final boolean a11yOn = DeviceTools.accessibilityEnabled(this);
        settingsRow(perm, R.drawable.ic_phone, Palette.accent,
                "无障碍服务" + (a11yOn ? "（已开启）" : "（未开启）"),
                a11yOn ? "agent 点击/滑动/返回/打开应用"
                        : "点此开启：无障碍 → 已下载的服务 → bocode",
                () -> {
                    if (DeviceTools.accessibilityEnabled(this)) {
                        a11yOptions();
                    } else {
                        a11yGuide();
                    }
                });
        final android.widget.Switch floating = new android.widget.Switch(this);
        floating.setChecked(AppPrefs.floatingMenuOn(this));
        floating.setOnCheckedChangeListener((b, c) -> {
            AppPrefs.setFloatingMenuOn(this, c);
            BocodeAccessibilityService svc = BocodeAccessibilityService.instance;
            if (svc != null) svc.setFloatingMenuEnabled(c);
            if (c && !DeviceTools.accessibilityEnabled(this)) {
                Toast.makeText(this, "开启无障碍服务后悬浮菜单才会显示",
                        Toast.LENGTH_SHORT).show();
            }
        });
        settingsSwitchRow(perm, R.drawable.ic_menu, Palette.sub2,
                "右侧无障碍悬浮菜单", "自动吸附、可拖动", floating);
        settingsRow(perm, R.drawable.ic_terminal, Palette.run,
                "ADB 无线调试配对", "打开开发者选项的无线调试配对流程",
                () -> AdbPairManager.begin(this, true));

    }

    // -------------------------------------------------- 子代理 / 权限入口

    /** 设置页里的自定义子代理列表（点条目编辑，长按删除）。 */
    private void renderSubAgentList(LinearLayout list) {
        list.removeAllViews();
        List<JSONObject> agents = new ArrayList<>();
        try {
            JSONArray arr = new JSONArray(AppPrefs.subAgents(this));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject a = arr.optJSONObject(i);
                if (a != null && AppPrefs.agentVisible(this, a)) agents.add(a);
            }
        } catch (Exception ignored) {
        }
        if (agents.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("还没有子代理；模型可直接调用 delegate_task / proxy_task");
            empty.setTextSize(12);
            empty.setTextColor(Palette.sub);
            list.addView(empty);
            return;
        }
        for (JSONObject a : agents) {
            final JSONObject agent = a;
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.fieldBg);
            bg.setCornerRadius(dp(12));
            row.setBackground(bg);
            row.setPadding(dp(12), dp(9), dp(10), dp(9));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(6);
            row.setLayoutParams(lp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView name = new TextView(this);
            name.setText(a.optString("name", ""));
            name.setTextSize(14);
            name.setTypeface(Typeface.DEFAULT_BOLD);
            name.setTextColor(Palette.text);
            name.setSingleLine(true);
            name.setEllipsize(android.text.TextUtils.TruncateAt.END);
            col.addView(name);
            String model = a.optString("model", "").trim();
            String desc = a.optString("desc", "").trim();
            TextView sub = new TextView(this);
            sub.setText((desc.isEmpty() ? "通用子代理" : desc)
                    + (model.isEmpty() ? "" : "  ·  " + model));
            sub.setTextSize(11);
            sub.setTextColor(Palette.sub);
            sub.setSingleLine(true);
            sub.setEllipsize(android.text.TextUtils.TruncateAt.END);
            sub.setPadding(0, dp(2), 0, 0);
            col.addView(sub);
            row.addView(col, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            boolean project = "project".equals(a.optString("scope", "global"));
            row.addView(badge(project ? "项目" : "全局", !project));
            TextView chev = new TextView(this);
            chev.setText("›");
            chev.setTextSize(16);
            chev.setTextColor(Palette.sub);
            chev.setPadding(dp(8), 0, 0, 0);
            row.addView(chev);

            row.setOnClickListener(v -> subAgentEditPage(agent,
                    () -> renderSubAgentList(list)));
            row.setOnLongClickListener(v -> {
                new AlertDialog.Builder(this)
                        .setTitle("删除子代理")
                        .setMessage("确定删除「" + agent.optString("name", "") + "」？")
                        .setNegativeButton("取消", null)
                        .setPositiveButton("删除", (d, w) ->
                                removeSubAgent(agent.optString("name", ""),
                                        () -> renderSubAgentList(list)))
                        .show();
                return true;
            });
            list.addView(row);
        }
    }

    /** 新增 / 编辑子代理：全屏页（作用域 / 模型 / 思考强度 / 权限 / 注入提示词）。 */
    private void subAgentEditPage(JSONObject existing, Runnable onChange) {
        final Sheet page = newPage(existing == null ? "新建子代理" : "编辑子代理");
        LinearLayout box = page.body;

        // ---------------------------------------------- 基本信息
        LinearLayout basic = settingsSection(box, "基本信息");
        final EditText name = styledInput("名称（英文/数字，如 reviewer）",
                existing == null ? "" : existing.optString("name", ""));
        settingsInput(basic, name);
        final EditText desc = styledInputMulti("用途描述（模型据此决定何时调用）",
                existing == null ? "" : existing.optString("desc", ""), 2);
        settingsInput(basic, desc);
        final int[] scope = {existing != null
                && "project".equals(existing.optString("scope", "global")) ? 0 : 1};
        settingsControlRow(basic, "作用域",
                segmentControl(new String[]{"当前项目", "全局"}, scope[0], true,
                        i -> scope[0] = i));

        // ---------------------------------------------- 模型
        LinearLayout modelCard = settingsSection(box, "模型");
        final String[] pickedModel = {existing == null
                ? "" : existing.optString("model", "")};
        final TextView modelRow = settingsRow(modelCard, R.drawable.ic_spark,
                Palette.think, "模型：" + (pickedModel[0].isEmpty()
                        ? "跟随父会话" : pickedModel[0]), null, () -> { });
        rebindRow(modelRow, () -> pickModel("子代理模型", pickedModel[0], id -> {
            pickedModel[0] = id;
            modelRow.setText("模型：" + (id.isEmpty() ? "跟随父会话" : id));
        }));

        final String[] pickedThink = {existing == null
                ? "" : existing.optString("think", "")};
        final TextView thinkRow = settingsRow(modelCard, R.drawable.ic_bolt,
                Palette.warn, "思考强度：" + thinkLabel(pickedThink[0]), null, () -> { });
        rebindRow(thinkRow, () -> {
            final String[] values = {"", "none", "low", "medium", "high", "max"};
            String[] labels = {"跟随父会话", "无 (none)", "低 (low)", "中 (medium)",
                    "高 (high)", "Max (max)"};
            int cur = 0;
            for (int i = 0; i < values.length; i++) {
                if (values[i].equals(pickedThink[0])) cur = i;
            }
            new AlertDialog.Builder(this)
                    .setTitle("思考强度")
                    .setSingleChoiceItems(labels, cur, (d, which) -> {
                        pickedThink[0] = values[which];
                        thinkRow.setText("思考强度：" + thinkLabel(pickedThink[0]));
                        d.dismiss();
                    })
                    .show();
        });

        final String[] pickedPerm = {existing == null
                ? "full" : existing.optString("perm", "full")};
        final TextView permRow = settingsRow(modelCard, R.drawable.ic_tool,
                Palette.toolIcon, "默认权限：" + permLabel(pickedPerm[0]),
                "子代理执行命令时的确认策略", () -> { });
        rebindRow(permRow, () -> {
            String[] labels = {"完全权限", "每次确认"};
            int cur = "confirm".equals(pickedPerm[0]) ? 1 : 0;
            new AlertDialog.Builder(this)
                    .setTitle("默认权限")
                    .setSingleChoiceItems(labels, cur, (d, which) -> {
                        pickedPerm[0] = which == 1 ? "confirm" : "full";
                        permRow.setText("默认权限：" + permLabel(pickedPerm[0]));
                        d.dismiss();
                    })
                    .show();
        });
        settingsRow(modelCard, R.drawable.ic_tool, Palette.sub2,
                "工具集：继承全量工具（不含 task）", null, null);

        // ---------------------------------------------- 注入的提示词
        LinearLayout injectCard = settingsSection(box, "注入的提示词");
        final android.widget.Switch baseline = switchOn(existing == null
                || existing.optBoolean("inject_baseline", true));
        settingsSwitchRow(injectCard, R.drawable.ic_file, Palette.sub2,
                "子代理基线", "工具用法与路径约定，轻量、节省 Token", baseline);
        final android.widget.Switch generic = switchOn(existing != null
                && existing.optBoolean("inject_generic", false));
        settingsSwitchRow(injectCard, R.drawable.ic_edit, Palette.sub2,
                "完整通用规则", "与「子代理基线」二选一即可；都开会重复", generic);
        final android.widget.Switch skills = switchOn(existing == null
                || existing.optBoolean("inject_skills", true));
        settingsSwitchRow(injectCard, R.drawable.ic_tool, Palette.toolIcon,
                "技能清单", "允许它加载并执行项目技能", skills);
        final android.widget.Switch memory = switchOn(existing == null
                || existing.optBoolean("inject_memory", true));
        settingsSwitchRow(injectCard, R.drawable.ic_memory, Palette.cCache,
                "记忆摘要", "注入全局与项目长期记忆", memory);
        final android.widget.Switch rules = switchOn(existing == null
                || existing.optBoolean("inject_rules", true));
        settingsSwitchRow(injectCard, R.drawable.ic_plan, Palette.cTools,
                "项目规则", "注入 AGENTS.md 或 CLAUDE.md", rules);

        // ---------------------------------------------- agent 提示词
        LinearLayout promptCard = settingsSection(box, "agent 提示词");
        final EditText prompt = styledInputMulti("写清它的角色、工作方式与产出要求",
                existing == null ? "" : existing.optString("prompt", ""), 6);
        settingsInput(promptCard, prompt);

        pageAction(page, "保存", () -> {
            String n = name.getText().toString().trim();
            if (n.isEmpty()) {
                Toast.makeText(this, "名称不能为空", Toast.LENGTH_SHORT).show();
                return;
            }
            boolean project = scope[0] == 0;
            try {
                JSONArray arr = new JSONArray(AppPrefs.subAgents(this));
                JSONArray out = new JSONArray();
                boolean replaced = false;
                String oldName = existing == null ? "" : existing.optString("name", "");
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject a = arr.optJSONObject(i);
                    if (a == null) continue;
                    if (!oldName.isEmpty() && oldName.equals(a.optString("name", ""))) {
                        out.put(agentJson(n, desc, prompt, pickedModel[0], pickedThink[0],
                                pickedPerm[0], project, baseline, generic, skills, memory, rules));
                        replaced = true;
                    } else {
                        out.put(a);
                    }
                }
                if (!replaced) {
                    out.put(agentJson(n, desc, prompt, pickedModel[0], pickedThink[0],
                            pickedPerm[0], project, baseline, generic, skills, memory, rules));
                }
                AppPrefs.setSubAgents(this, out.toString());
            } catch (JSONException ignored) {
            }
            page.dialog.dismiss();
            onChange.run();
        });

        if (existing != null) {
            TextView del = textButton("删除这个子代理", Palette.stop, v ->
                    new AlertDialog.Builder(this)
                            .setTitle("删除子代理")
                            .setMessage("确定删除「" + existing.optString("name", "") + "」？")
                            .setNegativeButton("取消", null)
                            .setPositiveButton("删除", (d, w) -> {
                                removeSubAgent(existing.optString("name", ""), onChange);
                                page.dialog.dismiss();
                            })
                            .show());
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(20);
            del.setGravity(Gravity.CENTER);
            page.body.addView(del, lp);
        }
    }

    private JSONObject agentJson(String name, EditText desc, EditText prompt,
                                 String model, String think, String perm,
                                 boolean project, android.widget.Switch baseline,
                                 android.widget.Switch generic, android.widget.Switch skills,
                                 android.widget.Switch memory, android.widget.Switch rules)
            throws JSONException {
        return new JSONObject()
                .put("name", name)
                .put("desc", desc.getText().toString().trim())
                .put("prompt", prompt.getText().toString().trim())
                .put("model", model)
                .put("think", think)
                .put("perm", perm)
                .put("scope", project ? "project" : "global")
                .put("proj", project ? Prompts.scopeKey(this) : "")
                .put("inject_baseline", baseline.isChecked())
                .put("inject_generic", generic.isChecked())
                .put("inject_skills", skills.isChecked())
                .put("inject_memory", memory.isChecked())
                .put("inject_rules", rules.isChecked());
    }

    private android.widget.Switch switchOn(boolean checked) {
        android.widget.Switch s = new android.widget.Switch(this);
        s.setChecked(checked);
        return s;
    }

    private String thinkLabel(String value) {
        if (value == null || value.isEmpty()) return "跟随父会话";
        for (int i = 0; i < ModelPrefs.EFFORTS.length; i++) {
            if (ModelPrefs.EFFORTS[i].equals(value)) {
                return ModelPrefs.EFFORT_LABELS[i] + " (" + value + ")";
            }
        }
        return value;
    }

    private String permLabel(String value) {
        return "confirm".equals(value) ? "每次确认" : "完全权限";
    }

    private void removeSubAgent(String name, Runnable onChange) {
        try {
            JSONArray arr = new JSONArray(AppPrefs.subAgents(this));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject a = arr.optJSONObject(i);
                if (a != null && a.optString("name", "").equals(name)) {
                    arr.remove(i);
                    break;
                }
            }
            AppPrefs.setSubAgents(this, arr.toString());
        } catch (JSONException ignored) {
        }
        Toast.makeText(this, "已删除 " + name, Toast.LENGTH_SHORT).show();
        onChange.run();
    }

    // -------------------------------------------------- 提示词片段

    /** 设置页「系统提示词」副标题。 */
    private String promptSummary() {
        Prompts.migrateLegacy(this);
        int custom = Prompts.customCount(this);
        String builtin = Prompts.builtinDisabled(this)
                ? "内置已禁用" : "内置 " + Prompts.builtin().size() + " 段";
        return builtin + " · 自定义 " + custom + " 段";
    }

    private void refreshSettingsPromptRow() {
        if (settingsSysPromptRow != null) {
            settingsSysPromptRow.setText(promptSummary());
        }
    }

    /** 多行文本压成一行预览。 */
    private static String oneLine(String s, int max) {
        if (s == null) return "";
        String t = s.replace('\n', ' ').replace('\r', ' ').trim();
        return t.length() > max ? t.substring(0, max) + "…" : t;
    }

    private TextView badge(String text, boolean highlight) {
        TextView b = new TextView(this);
        b.setText(text);
        b.setTextSize(10);
        b.setTextColor(highlight ? Palette.accent : Palette.sub);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(8));
        bg.setColor(highlight
                ? (Palette.light ? 0xFFE3EBFF : 0xFF1E2A45)
                : Palette.fieldBg);
        b.setBackground(bg);
        b.setPadding(dp(7), dp(2), dp(7), dp(2));
        return b;
    }

    /** 提示词页：内置开关 + 片段列表 + 新建。 */
    private void promptsPage() {
        Prompts.migrateLegacy(this);
        final Sheet page = newPage("提示词");
        final LinearLayout box = page.body;

        LinearLayout topCard = settingsSection(box, "内置提示词");
        final android.widget.Switch off = new android.widget.Switch(this);
        off.setChecked(Prompts.builtinDisabled(this));
        off.setOnCheckedChangeListener((b, c) -> {
            Prompts.setBuiltinDisabled(this, c);
            refreshSettingsPromptRow();
        });
        settingsSwitchRow(topCard, R.drawable.ic_tool, Palette.sub2,
                "完全禁用内置提示词",
                "只保留你的片段；需要自己补全全部规则，谨慎开启", off);

        final LinearLayout listCard = settingsSection(box, "提示词片段");
        final Runnable refresh = () -> renderPromptFragments(listCard);
        refresh.run();
        addFab(page, () -> promptEditPage(null, refresh));
    }

    /** 片段列表：编号 + 名称 + 摘要 + 本地/全局/项目标记。 */
    private void renderPromptFragments(LinearLayout card) {
        card.removeAllViews();
        java.util.List<Prompts.Fragment> items = Prompts.all(this);
        for (int i = 0; i < items.size(); i++) {
            final Prompts.Fragment f = items.get(i);
            if (i > 0) settingsDivider(card);
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(11), dp(12), dp(11));

            FrameLayout iconBox = new FrameLayout(this);
            GradientDrawable ib = new GradientDrawable();
            ib.setShape(GradientDrawable.OVAL);
            ib.setColor(Palette.fieldBg);
            iconBox.setBackground(ib);
            ImageView icon = new ImageView(this);
            icon.setImageResource(R.drawable.ic_file);
            icon.setColorFilter(Palette.sub2);
            iconBox.addView(icon, new FrameLayout.LayoutParams(dp(18), dp(18), Gravity.CENTER));
            row.addView(iconBox, new LinearLayout.LayoutParams(dp(34), dp(34)));

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView t = new TextView(this);
            String code = f.code == null ? "" : f.code.trim();
            t.setText(code.isEmpty() ? f.name : code + " · " + f.name);
            t.setTextSize(14);
            t.setTextColor(Palette.text);
            t.setSingleLine(true);
            t.setEllipsize(android.text.TextUtils.TruncateAt.END);
            col.addView(t);
            TextView s = new TextView(this);
            String sub = f.summary == null || f.summary.trim().isEmpty()
                    ? oneLine(f.content, 34) : f.summary;
            s.setText(sub);
            s.setTextSize(11);
            s.setTextColor(Palette.sub);
            s.setSingleLine(true);
            s.setEllipsize(android.text.TextUtils.TruncateAt.END);
            s.setPadding(0, dp(2), 0, 0);
            col.addView(s);
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            clp.leftMargin = dp(12);
            row.addView(col, clp);

            row.addView(badge(f.scopeLabel(), !f.builtin && !f.isProject()));
            TextView chev = new TextView(this);
            chev.setText("›");
            chev.setTextSize(16);
            chev.setTextColor(Palette.sub);
            chev.setPadding(dp(8), 0, 0, 0);
            row.addView(chev);

            final Runnable refresh = () -> {
                renderPromptFragments(card);
                refreshSettingsPromptRow();
            };
            row.setOnClickListener(v -> promptEditPage(f, refresh));
            if (!f.builtin) {
                row.setOnLongClickListener(v -> {
                    new AlertDialog.Builder(this)
                            .setTitle("删除提示词")
                            .setMessage("确定删除「" + f.name + "」？")
                            .setNegativeButton("取消", null)
                            .setPositiveButton("删除", (d, w) -> {
                                Prompts.remove(this, f.id);
                                refresh.run();
                            })
                            .show();
                    return true;
                });
            }
            card.addView(row);
        }
        if (items.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("还没有提示词片段，点右下角 + 新建");
            empty.setTextSize(12);
            empty.setTextColor(Palette.sub);
            empty.setPadding(dp(12), dp(14), dp(12), dp(14));
            card.addView(empty);
        }
    }

    /** 新建 / 编辑提示词片段（全屏页，左右切换全局与当前项目）。 */
    private void promptEditPage(Prompts.Fragment existing, Runnable onSaved) {
        final boolean builtin = existing != null && existing.builtin;
        final Sheet page = newPage(builtin ? "查看提示词"
                : (existing == null ? "新建提示词" : "编辑提示词"));
        LinearLayout box = page.body;

        LinearLayout basic = settingsSection(box, "基本信息");
        final EditText code = styledInput("编号（如 60，决定注入顺序）",
                existing == null ? "" : existing.code);
        code.setEnabled(!builtin);
        settingsInput(basic, code);
        final EditText name = styledInput("名称（如 项目约定）",
                existing == null ? "" : existing.name);
        name.setEnabled(!builtin);
        settingsInput(basic, name);

        final int[] scope = {existing != null && existing.isProject() ? 0 : 1};
        if (!builtin) {
            settingsControlRow(basic, "作用域",
                    segmentControl(new String[]{"当前项目", "全局"}, scope[0], true,
                            i -> scope[0] = i));
        } else {
            settingsControlRow(basic, "作用域", badge("本地 · 内置片段", true));
        }

        LinearLayout sumCard = settingsSection(box, "摘要（可选）");
        final EditText summary = styledInput("简述片段内容，不会注入提示词",
                existing == null ? "" : existing.summary);
        summary.setEnabled(!builtin);
        settingsInput(sumCard, summary);

        LinearLayout contentCard = settingsSection(box, "片段内容");
        final EditText content = styledInputMulti("写模型要遵守的内容",
                existing == null ? "" : existing.content, 8);
        content.setEnabled(!builtin);
        settingsInput(contentCard, content);

        if (builtin) {
            TextView note = new TextView(this);
            note.setText("内置片段由应用维护，不能修改；可在列表顶部整体禁用。");
            note.setTextSize(11);
            note.setTextColor(Palette.sub);
            note.setPadding(dp(4), dp(14), dp(4), dp(4));
            page.body.addView(note);
            return;
        }

        pageAction(page, "保存", () -> {
            String n = name.getText().toString().trim();
            String body = content.getText().toString().trim();
            if (n.isEmpty()) {
                Toast.makeText(this, "名称不能为空", Toast.LENGTH_SHORT).show();
                return;
            }
            if (body.isEmpty()) {
                Toast.makeText(this, "片段内容不能为空", Toast.LENGTH_SHORT).show();
                return;
            }
            Prompts.Fragment f = new Prompts.Fragment();
            f.id = existing == null ? "" : existing.id;
            f.code = code.getText().toString().trim();
            f.name = n;
            f.summary = summary.getText().toString().trim();
            f.content = body;
            f.scope = scope[0] == 0 ? "project" : "global";
            f.proj = f.isProject() ? Prompts.scopeKey(this) : "";
            Prompts.upsert(this, f);
            page.dialog.dismiss();
            if (onSaved != null) onSaved.run();
            refreshSettingsPromptRow();
        });

        if (existing != null) {
            TextView del = textButton("删除这个片段", Palette.stop, v ->
                    new AlertDialog.Builder(this)
                            .setTitle("删除提示词")
                            .setMessage("确定删除「" + existing.name + "」？")
                            .setNegativeButton("取消", null)
                            .setPositiveButton("删除", (d, w) -> {
                                Prompts.remove(this, existing.id);
                                page.dialog.dismiss();
                                if (onSaved != null) onSaved.run();
                                refreshSettingsPromptRow();
                            })
                            .show());
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(20);
            del.setGravity(Gravity.CENTER);
            page.body.addView(del, lp);
        }
    }

    /** 卡片里的一行控制项：左侧标签，右侧控件（作用域切换等）。 */
    private void settingsControlRow(LinearLayout card, String label, View control) {
        if (card.getChildCount() > 0) settingsDivider(card);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(12), dp(10), dp(12), dp(10));
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(14);
        t.setTextColor(Palette.text);
        row.addView(t, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        row.addView(control);
        card.addView(row);
    }

    /** 左右分段选择（当前项目 / 全局）。 */
    private LinearLayout segmentControl(String[] labels, int selected, boolean enabled,
                                        java.util.function.IntConsumer onChange) {
        LinearLayout seg = new LinearLayout(this);
        seg.setOrientation(LinearLayout.HORIZONTAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.fieldBg);
        bg.setCornerRadius(dp(12));
        seg.setBackground(bg);
        seg.setPadding(dp(3), dp(3), dp(3), dp(3));
        final int[] cur = {selected};
        final TextView[] tabs = new TextView[labels.length];
        for (int i = 0; i < labels.length; i++) {
            final int idx = i;
            TextView tab = new TextView(this);
            tab.setText(labels[i]);
            tab.setTextSize(12);
            tab.setGravity(Gravity.CENTER);
            tab.setPadding(dp(12), dp(6), dp(12), dp(6));
            tab.setEnabled(enabled);
            tabs[i] = tab;
            tab.setOnClickListener(v -> {
                if (!enabled) return;
                cur[0] = idx;
                styleSegment(tabs, cur[0]);
                onChange.accept(idx);
            });
            seg.addView(tab);
        }
        styleSegment(tabs, cur[0]);
        return seg;
    }

    private void styleSegment(TextView[] tabs, int selected) {
        for (int i = 0; i < tabs.length; i++) {
            TextView tab = tabs[i];
            GradientDrawable bg = new GradientDrawable();
            if (i == selected) {
                bg.setColor(Palette.light ? 0xFFE3EBFF : 0xFF1E2A45);
                tab.setTextColor(Palette.accent);
                tab.setTypeface(Typeface.DEFAULT_BOLD);
            } else {
                bg.setColor(0x00000000);
                tab.setTextColor(Palette.sub);
                tab.setTypeface(Typeface.DEFAULT);
            }
            bg.setCornerRadius(dp(9));
            tab.setBackground(bg);
        }
    }

    // -------------------------------------------------- 智能体团队

    /** 设置页里团队按钮的文案。 */
    private String teamLabel() {
        try {
            String raw = AppPrefs.agentTeam(this);
            if (raw != null && !raw.trim().isEmpty()) {
                JSONObject t = new JSONObject(raw);
                JSONArray ms = t.optJSONArray("members");
                int n = ms == null ? 0 : ms.length();
                String name = t.optString("name", "团队");
                return "智能体团队：" + name + "（" + n + " 人）"
                        + (AppPrefs.teamOn(this) ? "" : " · 协作已关");
            }
        } catch (JSONException ignored) {
        }
        return "智能体团队：未创建";
    }

    /** 团队入口：空白创建 / 从模板创建 / 编辑现有团队。 */
    private void teamSheet(Runnable onChange) {
        final Sheet sheet = newSheet("智能体团队");
        TextView desc = new TextView(this);
        desc.setText("把多个智能体组织成协作团队：团队负责人统一接收任务，"
                + "拆分后用 agent_<成员> 工具分派成员执行，并汇总进展。");
        desc.setTextSize(12);
        desc.setTextColor(Palette.sub);
        desc.setPadding(dp(4), dp(4), dp(4), dp(10));
        sheet.body.addView(desc);

        sheet.body.addView(optionCard("空白创建", "从零开始添加负责人和成员",
                false, () -> {
                    sheet.dialog.dismiss();
                    teamEditDialog(null, onChange);
                }));
        sheet.body.addView(optionCard("从模板创建", "产品 / 开发 / 测试 三人协作模板",
                false, () -> {
                    sheet.dialog.dismiss();
                    teamEditDialog(templateTeam(), onChange);
                }));
        if (GoAgent.team(this) != null || !AppPrefs.agentTeam(this).isEmpty()) {
            sheet.body.addView(optionCard("编辑现有团队", "修改成员或负责人提示词",
                    true, () -> {
                        sheet.dialog.dismiss();
                        try {
                            teamEditDialog(new JSONObject(AppPrefs.agentTeam(this)), onChange);
                        } catch (JSONException e) {
                            teamEditDialog(null, onChange);
                        }
                    }));
        }
    }

    /** 团队模板：三个成员。 */
    private JSONObject templateTeam() {
        try {
            return new JSONObject()
                    .put("name", "开发协作团队")
                    .put("prompt", "先明确需求与验收标准，再分派任务；每个成员完成后汇总并给出下一步。")
                    .put("members", new JSONArray()
                            .put(new JSONObject().put("name", "planner")
                                    .put("desc", "需求分析与方案设计")
                                    .put("prompt", "你是产品/方案负责人：把需求拆成可执行任务，给出验收标准与取舍理由。")
                                    .put("model", ""))
                            .put(new JSONObject().put("name", "coder")
                                    .put("desc", "编码实现与调试")
                                    .put("prompt", "你是开发工程师：按方案实现代码，主动用工具验证，报告改动与风险。")
                                    .put("model", ""))
                            .put(new JSONObject().put("name", "tester")
                                    .put("desc", "测试验证与回归")
                                    .put("prompt", "你是测试工程师：设计用例、执行验证、报告缺陷与复现步骤。")
                                    .put("model", "")));
        } catch (JSONException e) {
            return null;
        }
    }

    /** 团队编辑：团队名 + 负责人提示词 + 成员列表。 */
    private void teamEditDialog(JSONObject existing, Runnable onChange) {
        final Sheet sheet = newSheet(existing == null ? "创建智能体团队" : "编辑智能体团队");
        EditText name = styledInput("团队名称（如 开发协作团队）",
                existing == null ? "" : existing.optString("name", ""));
        sheet.body.addView(name);
        EditText prompt = styledInputMulti("负责人提示词（可选：协作方式 / 汇报要求）",
                existing == null ? "" : existing.optString("prompt", ""), 3);
        sheet.body.addView(prompt);

        TextView caption = new TextView(this);
        caption.setText("团队成员（点条目编辑，长按删除）");
        caption.setTextSize(12);
        caption.setTextColor(Palette.sub);
        caption.setPadding(dp(4), dp(12), dp(4), dp(4));
        sheet.body.addView(caption);

        LinearLayout memberList = new LinearLayout(this);
        memberList.setOrientation(LinearLayout.VERTICAL);
        sheet.body.addView(memberList);

        JSONArray members = new JSONArray();
        if (existing != null && existing.optJSONArray("members") != null) {
            members = existing.optJSONArray("members");
        }
        final JSONArray memberState = members;
        final Runnable[] refreshMembers = new Runnable[1];
        refreshMembers[0] = () -> renderTeamMembers(memberList, memberState,
                refreshMembers[0], sheet);
        refreshMembers[0].run();
        sheet.body.addView(smallButton("＋ 添加成员", v ->
                teamMemberEditDialog(memberState, null, refreshMembers[0])));
        sheet.body.addView(smallButton("💡 使用模板成员", v -> {
            JSONObject tpl = templateTeam();
            if (tpl == null) return;
            JSONArray ms = tpl.optJSONArray("members");
            for (int i = 0; i < ms.length(); i++) {
                memberState.put(ms.optJSONObject(i));
            }
            refreshMembers[0].run();
        }));

        sheetActions(sheet, existing == null ? null
                        : textButton("删除团队", Palette.stop, v -> {
                    AppPrefs.setAgentTeam(this, "");
                    AppPrefs.setTeamOn(this, false);
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "已删除团队", Toast.LENGTH_SHORT).show();
                    onChange.run();
                }),
                filledButton("保存", v -> {
                    if (memberState.length() == 0) {
                        Toast.makeText(this, "至少添加一个成员", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    try {
                        JSONObject team = new JSONObject()
                                .put("name", name.getText().toString().trim().isEmpty()
                                        ? "智能体团队" : name.getText().toString().trim())
                                .put("prompt", prompt.getText().toString().trim())
                                .put("members", memberState);
                        AppPrefs.setAgentTeam(this, team.toString());
                        if (!AppPrefs.teamOn(this)) {
                            AppPrefs.setTeamOn(this, true);
                        }
                    } catch (JSONException ignored) {
                    }
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "团队已保存，协作已开启", Toast.LENGTH_SHORT).show();
                    onChange.run();
                }));
    }

    /** 团队编辑里渲染成员列表；onChange 传 null 表示只展示。 */
    private void renderTeamMembers(LinearLayout list, JSONArray members,
                                   Runnable onChange, Sheet sheet) {
        list.removeAllViews();
        if (members.length() == 0) {
            TextView empty = new TextView(this);
            empty.setText("还没有成员；点下方「添加成员」或使用模板成员");
            empty.setTextSize(12);
            empty.setTextColor(Palette.sub);
            list.addView(empty);
            return;
        }
        for (int i = 0; i < members.length(); i++) {
            JSONObject m = members.optJSONObject(i);
            if (m == null) continue;
            TextView row = new TextView(this);
            String model = m.optString("model", "").trim();
            String desc = m.optString("desc", "").trim();
            row.setText("👥 " + m.optString("name", "(未命名)")
                    + (desc.isEmpty() ? "" : " · " + desc)
                    + (model.isEmpty() ? "" : "  [" + model + "]"));
            row.setTextSize(13);
            row.setTextColor(Palette.text2);
            row.setSingleLine(true);
            row.setEllipsize(android.text.TextUtils.TruncateAt.END);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.fieldBg);
            bg.setCornerRadius(dp(10));
            row.setBackground(bg);
            row.setPadding(dp(10), dp(7), dp(10), dp(7));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(4);
            row.setLayoutParams(lp);
            if (onChange != null) {
                row.setOnClickListener(v ->
                        teamMemberEditDialog(members, m, onChange));
                row.setOnLongClickListener(v -> {
                    for (int j = 0; j < members.length(); j++) {
                        if (members.optJSONObject(j) == m) {
                            members.remove(j);
                            break;
                        }
                    }
                    onChange.run();
                    return true;
                });
            }
            list.addView(row);
        }
    }

    /** 添加 / 编辑团队成员：名称 + 职责 + 提示词 + 模型。 */
    private void teamMemberEditDialog(JSONArray members, JSONObject existing, Runnable onChange) {
        final Sheet sheet = newSheet(existing == null ? "添加成员" : "编辑成员");
        EditText name = styledInput("成员名（英文/数字，如 coder）",
                existing == null ? "" : existing.optString("name", ""));
        sheet.body.addView(name);
        EditText desc = styledInput("职责（一句话，如 编码实现与调试）",
                existing == null ? "" : existing.optString("desc", ""));
        sheet.body.addView(desc);
        EditText prompt = styledInputMulti("成员系统提示词（可选）",
                existing == null ? "" : existing.optString("prompt", ""), 3);
        sheet.body.addView(prompt);
        TextView modelBtn = pseudoButton("模型：" + (existing == null
                || existing.optString("model", "").trim().isEmpty()
                ? "跟随当前" : existing.optString("model", "")) + "  ▾");
        final String[] picked = {existing == null ? "" : existing.optString("model", "")};
        modelBtn.setOnClickListener(v -> pickModel("成员模型", picked[0], id -> {
            picked[0] = id;
            modelBtn.setText("模型：" + (id.isEmpty() ? "跟随当前" : id) + "  ▾");
        }));
        sheet.body.addView(modelBtn);
        sheetActions(sheet, existing == null ? null
                        : textButton("删除", Palette.stop, v -> {
                    for (int j = 0; j < members.length(); j++) {
                        if (members.optJSONObject(j) == existing) {
                            members.remove(j);
                            break;
                        }
                    }
                    sheet.dialog.dismiss();
                    onChange.run();
                }),
                filledButton("保存", v -> {
                    String n = name.getText().toString().trim();
                    if (n.isEmpty()) {
                        Toast.makeText(this, "成员名不能为空", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    try {
                        JSONObject member = new JSONObject()
                                .put("name", n)
                                .put("desc", desc.getText().toString().trim())
                                .put("prompt", prompt.getText().toString().trim())
                                .put("model", picked[0]);
                        if (existing != null) {
                            for (int j = 0; j < members.length(); j++) {
                                if (members.optJSONObject(j) == existing) {
                                    members.put(j, member);
                                    break;
                                }
                            }
                        } else {
                            members.put(member);
                        }
                    } catch (JSONException ignored) {
                    }
                    sheet.dialog.dismiss();
                    onChange.run();
                }));
    }

    /** 系统权限入口行。 */
    /** 虚拟屏面板：开启 / 关闭独立虚拟显示器。 */
    private void virtualScreenDialog() {
        final Sheet sheet = newSheet("虚拟屏");
        TextView desc = new TextView(this);
        desc.setText("开启一块独立的 720x1280 虚拟显示器，可用于展示日志、进度等调试内容；"
                + "agent 也可通过 virtual_screen 工具推送文本。");
        desc.setTextSize(12);
        desc.setTextColor(Palette.sub);
        desc.setPadding(dp(4), dp(4), dp(4), dp(8));
        sheet.body.addView(desc);
        sheet.body.addView(optionCard("开启虚拟屏", "创建虚拟屏并显示默认内容",
                VirtualScreen.isRunning(), () -> {
                    VirtualScreen.show(this, "");
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "虚拟屏已开启", Toast.LENGTH_SHORT).show();
                }));
        sheet.body.addView(optionCard("关闭虚拟屏", "释放虚拟显示器",
                !VirtualScreen.isRunning(), () -> {
                    VirtualScreen.hide();
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "虚拟屏已关闭", Toast.LENGTH_SHORT).show();
                }));
    }

    private void permRow(LinearLayout box, String label, String desc, Runnable open) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.fieldBg);
        bg.setCornerRadius(dp(12));
        row.setBackground(bg);
        row.setPadding(dp(12), dp(8), dp(12), dp(8));
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(14);
        t.setTextColor(Palette.text);
        row.addView(t);
        TextView d = new TextView(this);
        d.setText(desc);
        d.setTextSize(11);
        d.setTextColor(Palette.sub);
        row.addView(d);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(4);
        row.setLayoutParams(lp);
        row.setOnClickListener(v -> open.run());
        box.addView(row);
    }

    private void tryStart(Intent i) {
        try {
            startActivity(i);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开系统设置页", Toast.LENGTH_SHORT).show();
        }
    }

    /** Android 11+「所有文件访问」设置页；老系统回退运行时权限。 */
    private void openAllFilesSettings() {
        if (android.os.Build.VERSION.SDK_INT < 30) {
            Toast.makeText(this, "旧系统已通过存储权限授权", Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            startActivity(new Intent(
                    android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    android.net.Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            try {
                startActivity(new Intent(
                        android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            } catch (Exception ignored) {
                Toast.makeText(this, "系统没有「所有文件访问」设置页",
                        Toast.LENGTH_LONG).show();
            }
        }
    }

    /** 是否已在系统里忽略电池优化。 */
    private boolean isIgnoringBatteryOpt() {
        try {
            android.os.PowerManager pm = (android.os.PowerManager)
                    getSystemService(android.content.Context.POWER_SERVICE);
            return pm != null && pm.isIgnoringBatteryOptimizations(getPackageName());
        } catch (Exception e) {
            return false;
        }
    }

    /** 打开「安装未知应用」授权页；部分 ROM 没有独立页时回退应用详情。 */
    private void openUnknownSourcesSettings() {
        try {
            startActivity(new Intent(
                    android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                    android.net.Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            try {
                startActivity(new Intent(
                        android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                        android.net.Uri.parse("package:" + getPackageName())));
            } catch (Exception ignored) {
                Toast.makeText(this, "系统没有「安装未知应用」设置页",
                        Toast.LENGTH_SHORT).show();
            }
        }
    }

    /** 请求忽略电池优化；被 ROM 拦截时回退到电池优化列表。 */
    private void openBatteryOptSettings() {
        if (!isIgnoringBatteryOpt()) {
            try {
                startActivity(new Intent(
                        android.provider.Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                        android.net.Uri.parse("package:" + getPackageName())));
                return;
            } catch (Exception ignored) {
            }
        }
        try {
            startActivity(new Intent(
                    android.provider.Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS));
        } catch (Exception e) {
            Toast.makeText(this, "系统没有电池优化设置页", Toast.LENGTH_SHORT).show();
        }
    }

    private String modelRow(String label, String id) {
        return label + "：" + (id == null || id.isEmpty() ? "跟随当前" : id) + "  ▸";
    }

    /** 模型选择：底部弹层（跟随当前 / 已启用模型 / 模型设置）。 */
    private void pickModel(String title, String current, java.util.function.Consumer<String> cb) {
        ModelPrefs.Profile p = ModelPrefs.load(this);
        List<ModelPrefs.ModelInfo> en = ModelPrefs.enabled(p);
        final Sheet sheet = newSheet(title);
        final String cur = current == null ? "" : current.trim();

        LinearLayout follow = modelPickRow(null, cur.isEmpty(),
                () -> {
                    sheet.dialog.dismiss();
                    cb.accept("");
                });
        sheet.body.addView(follow);
        for (ModelPrefs.ModelInfo m : en) {
            sheet.body.addView(modelPickRow(m.id, m.id.equals(cur), () -> {
                sheet.dialog.dismiss();
                cb.accept(m.id);
            }));
        }
        View div = new View(this);
        div.setBackgroundColor(Palette.divider);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        dlp.topMargin = dp(6);
        dlp.bottomMargin = dp(6);
        sheet.body.addView(div, dlp);
        TextView settings = modelMenuItem("模型设置…");
        settings.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            providerListDialog();
        });
        sheet.body.addView(settings);
    }

    /** 选择行：彩色徽标 + 模型名 + 当前勾选。 */
    private LinearLayout modelPickRow(String id, boolean current, Runnable onPick) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(10), dp(10), dp(10), dp(10));
        row.addView(modelBadge(id == null ? "→" : id), new LinearLayout.LayoutParams(dp(24), dp(24)));
        TextView name = new TextView(this);
        name.setText(id == null ? "跟随当前模型" : id);
        name.setTextSize(14);
        name.setTextColor(current ? Palette.accent : Palette.text);
        name.setSingleLine(true);
        name.setEllipsize(android.text.TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams nlp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        nlp.leftMargin = dp(10);
        row.addView(name, nlp);
        if (current) {
            TextView check = new TextView(this);
            check.setText("✓");
            check.setTextColor(Palette.accent);
            check.setTextSize(14);
            row.addView(check);
        }
        row.setOnClickListener(v -> onPick.run());
        return row;
    }

    private void workspaceDialog() {
        workspaceSheet();
    }

    /** 工作区列表（确保当前工作区一定在列表里）。 */
    private List<JSONObject> workspaceList() {
        List<JSONObject> out = new ArrayList<>();
        String cur = AppPrefs.workspace(this);
        boolean hasCur = false;
        try {
            JSONArray arr = new JSONArray(AppPrefs.workspaces(this));
            for (int i = 0; i < arr.length(); i++) {
                JSONObject o = arr.optJSONObject(i);
                if (o == null) continue;
                if (o.optString("path", "").equals(cur)) hasCur = true;
                out.add(o);
            }
        } catch (JSONException ignored) {
        }
        if (!hasCur) {
            try {
                String name = new File(cur).getName();
                out.add(new JSONObject().put("name",
                        name == null || name.isEmpty() ? "default" : name)
                        .put("path", cur).put("internal", false));
            } catch (JSONException ignored) {
            }
        }
        return out;
    }

    private void saveWorkspaceList(List<JSONObject> list) {
        JSONArray arr = new JSONArray();
        for (JSONObject o : list) arr.put(o);
        AppPrefs.setWorkspaces(this, arr.toString());
    }

    private void activateWorkspace(String path) {
        Workspace.set(this, path);
        if (filesPathCaption != null) filesPathCaption.setText(path);
        refreshFileTree();
        refreshModeLabel();
        Toast.makeText(this, "工作区：" + path, Toast.LENGTH_SHORT).show();
    }

    /** 工作区面板：内部 / 外部工作区，选择与删除。 */
    private void workspaceSheet() {
        final Sheet sheet = newSheet("工作区");
        final List<JSONObject> list = workspaceList();
        final LinearLayout container = new LinearLayout(this);
        container.setOrientation(LinearLayout.VERTICAL);

        // 操作行：添加外部工作区 / 新建内部工作区
        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        actions.setGravity(Gravity.CENTER_VERTICAL);
        TextView ext = new TextView(this);
        ext.setText("📁 添加外部工作区");
        ext.setTextSize(13);
        ext.setTextColor(Palette.accent);
        ext.setPadding(dp(4), dp(6), dp(12), dp(6));
        ext.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            if (android.os.Build.VERSION.SDK_INT >= 26) {
                i.putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI,
                        android.net.Uri.parse(
                                "content://com.android.externalstorage.documents/root/primary"));
            }
            startActivityForResult(i, REQ_WORKSPACE_DIR);
        });
        actions.addView(ext);
        TextView addInt = new TextView(this);
        addInt.setText("＋ 新建内部工作区");
        addInt.setTextSize(13);
        addInt.setTextColor(Palette.accent);
        addInt.setPadding(dp(4), dp(6), dp(4), dp(6));
        addInt.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            newInternalWorkspace();
        });
        actions.addView(addInt);
        sheet.body.addView(actions);
        sheet.body.addView(container);

        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            container.removeAllViews();
            String cur = AppPrefs.workspace(this);
            for (final JSONObject w : list) {
                final String name = w.optString("name", "");
                final String path = w.optString("path", "");
                final boolean internal = w.optBoolean("internal", false);
                final String sshName = w.optString("ssh", "");
                final boolean isSsh = !sshName.isEmpty();
                final boolean active = isSsh
                        ? sshName.equals(AppPrefs.sshWorkspace(this))
                        : path.equals(cur);

                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(6), dp(10), dp(6), dp(10));

                android.widget.ImageView icon = new android.widget.ImageView(this);
                icon.setImageResource(isSsh ? R.drawable.ic_terminal : R.drawable.ic_folder);
                icon.setColorFilter(isSsh ? Palette.run
                        : (active ? Palette.accent : Palette.sub2));
                row.addView(icon, new LinearLayout.LayoutParams(dp(22), dp(22)));

                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                TextView title = new TextView(this);
                title.setText(name);
                title.setTextSize(15);
                title.setTextColor(active ? Palette.accent : Palette.text);
                if (active) title.setTypeface(Typeface.DEFAULT_BOLD);
                col.addView(title);
                TextView sub = new TextView(this);
                sub.setText(isSsh ? "SSH " + sshName + " · "
                        + (path.isEmpty() ? "~" : path)
                        : (internal ? "projects/" + name : path));
                sub.setTextSize(11);
                sub.setTextColor(Palette.sub);
                sub.setSingleLine(true);
                sub.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
                col.addView(sub);
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                clp.leftMargin = dp(10);
                row.addView(col, clp);

                ImageButton del = iconButton(R.drawable.ic_delete, Palette.stop);
                del.setOnClickListener(v -> {
                    list.remove(w);
                    if (isSsh && active) {
                        AppPrefs.setSshWorkspace(this, "");
                        AppPrefs.setSshWorkspacePath(this, "");
                    } else if (active && !list.isEmpty()) {
                        activateWorkspace(list.get(0).optString("path", ""));
                    }
                    saveWorkspaceList(list);
                    render[0].run();
                    refreshFileTree();
                });
                row.addView(del, new LinearLayout.LayoutParams(dp(32), dp(32)));

                row.setOnClickListener(v -> {
                    if (isSsh) {
                        AppPrefs.setSshWorkspace(this, sshName);
                        AppPrefs.setSshWorkspacePath(this, path);
                        sheet.dialog.dismiss();
                        refreshFileTree();
                        Toast.makeText(this, "已切换到 SSH 工作区：" + name,
                                Toast.LENGTH_SHORT).show();
                    } else {
                        AppPrefs.setSshWorkspace(this, "");
                        AppPrefs.setSshWorkspacePath(this, "");
                        activateWorkspace(path);
                        render[0].run();
                    }
                });
                container.addView(row);
            }
        };
        render[0].run();

        // SSH 工作区：列出已配置连接，点开即用终端连过去浏览文件
        java.util.List<Ssh.Conn> sshConns = Ssh.list(this);
        if (!sshConns.isEmpty()) {
            TextView sshTitle = new TextView(this);
            sshTitle.setText("SSH 工作区");
            sshTitle.setTextSize(12);
            sshTitle.setTextColor(Palette.sub);
            sshTitle.setPadding(dp(4), dp(14), dp(4), dp(4));
            sheet.body.addView(sshTitle);
            for (final Ssh.Conn c : sshConns) {
                LinearLayout srow = new LinearLayout(this);
                srow.setOrientation(LinearLayout.HORIZONTAL);
                srow.setGravity(Gravity.CENTER_VERTICAL);
                srow.setPadding(dp(6), dp(10), dp(6), dp(10));
                android.widget.ImageView icon = new android.widget.ImageView(this);
                icon.setImageResource(R.drawable.ic_terminal);
                icon.setColorFilter(Palette.run);
                srow.addView(icon, new LinearLayout.LayoutParams(dp(22), dp(22)));
                LinearLayout sc = new LinearLayout(this);
                sc.setOrientation(LinearLayout.VERTICAL);
                TextView n = new TextView(this);
                n.setText(c.name);
                n.setTextSize(15);
                n.setTextColor(Palette.text);
                sc.addView(n);
                TextView sub = new TextView(this);
                sub.setText("SSH · " + c.user + "@" + c.host + ":" + c.port);
                sub.setTextSize(11);
                sub.setTextColor(Palette.sub);
                sc.addView(sub);
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                clp.leftMargin = dp(10);
                srow.addView(sc, clp);
                final boolean selected = c.name.equals(AppPrefs.sshWorkspace(this));
                if (selected) {
                    n.setTextColor(Palette.accent);
                    n.setTypeface(Typeface.DEFAULT_BOLD);
                    TextView check = new TextView(this);
                    check.setText("✓");
                    check.setTextColor(Palette.accent);
                    check.setTextSize(14);
                    srow.addView(check);
                }
                srow.setOnClickListener(v -> {
                    AppPrefs.setSshWorkspace(this, c.name);
                    sheet.dialog.dismiss();
                    refreshFileTree();
                    Toast.makeText(this, "已选择 SSH 工作区：" + c.name,
                            Toast.LENGTH_SHORT).show();
                });
                srow.setOnLongClickListener(v -> {
                    new AlertDialog.Builder(this)
                            .setTitle(c.name)
                            .setItems(new String[]{"测试连接", "打开终端", "编辑",
                                    "取消选择", "删除"}, (dd, w) -> {
                                if (w == 0) {
                                    sshTest(c);
                                } else if (w == 1) {
                                    sheet.dialog.dismiss();
                                    openSshTerminal(c);
                                } else if (w == 2) {
                                    sheet.dialog.dismiss();
                                    sshEditDialog(c, () -> refreshFileTree());
                                } else if (w == 3) {
                                    AppPrefs.setSshWorkspace(this, "");
                                    sheet.dialog.dismiss();
                                    refreshFileTree();
                                } else {
                                    java.util.List<Ssh.Conn> sshAll = Ssh.list(this);
                                    for (int si = sshAll.size() - 1; si >= 0; si--) {
                                        if (sshAll.get(si).name.equals(c.name)) {
                                            sshAll.remove(si);
                                        }
                                    }
                                    Ssh.save(this, sshAll);
                                    if (c.name.equals(AppPrefs.sshWorkspace(this))) {
                                        AppPrefs.setSshWorkspace(this, "");
                                    }
                                    sheet.dialog.dismiss();
                                    refreshFileTree();
                                    Toast.makeText(this, "已删除 " + c.name,
                                            Toast.LENGTH_SHORT).show();
                                }
                            })
                            .show();
                    return true;
                });
                sheet.body.addView(srow);
            }
        }

        sheetActions(sheet, textButton("关闭", Palette.sub, v -> sheet.dialog.dismiss()), null);
    }

    /** 新建内部工作区：只输入名称，目录建在应用 files/projects/<名称>。 */
    private void newInternalWorkspace() {
        final Sheet sheet = newSheet("新建内部工作区");
        EditText name = styledInput("名称", "");
        sheet.body.addView(name);
        sheetActions(sheet, textButton("取消", Palette.sub, v -> sheet.dialog.dismiss()),
                filledButton("创建", v -> {
                    String n = name.getText().toString().trim();
                    if (n.isEmpty()) {
                        Toast.makeText(this, "请输入名称", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    if (n.contains("..")) {
                        Toast.makeText(this, "名称不能包含路径符号", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    for (char c : n.toCharArray()) {
                        if (c == '/' || c == '\\') {
                            Toast.makeText(this, "名称不能包含路径符号", Toast.LENGTH_SHORT).show();
                            return;
                        }
                    }
                    File dir = new File(getFilesDir(), "projects/" + n);
                    dir.mkdirs();
                    List<JSONObject> list = workspaceList();
                    try {
                        list.add(new JSONObject().put("name", n)
                                .put("path", dir.getAbsolutePath()).put("internal", true));
                    } catch (JSONException ignored) {
                    }
                    saveWorkspaceList(list);
                    activateWorkspace(dir.getAbsolutePath());
                    sheet.dialog.dismiss();
                    workspaceSheet();
                }));
    }

    // ------------------------------------------------------------ SSH / 技能 / MCP

    private void sshDialog() {
        final Sheet page = newPage("SSH 连接");
        final java.util.List<Ssh.Conn> conns = Ssh.list(this);
        final LinearLayout card = settingsSection(page.body, "已连接 SSH");
        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            card.removeAllViews();
            conns.clear();
            conns.addAll(Ssh.list(this));
            if (conns.isEmpty()) {
                settingsRow(card, R.drawable.ic_terminal, Palette.run,
                        "还没有 SSH 连接", "点右下角 + 新建", null);
            }
            for (final Ssh.Conn c : conns) {
                TextView t = settingsRow(card, R.drawable.ic_terminal, Palette.run,
                        c.name, c.user + "@" + c.host + ":" + c.port, () -> { });
                rebindRow(t, () -> new AlertDialog.Builder(this)
                        .setTitle(c.name)
                        .setItems(new String[]{"测试连接（uname -a）", "打开终端", "编辑", "删除"},
                                (dd, w) -> {
                            if (w == 0) {
                                sshTest(c);
                            } else if (w == 1) {
                                openSshTerminal(c);
                            } else if (w == 2) {
                                sshEditDialog(c, render[0]);
                            } else {
                                conns.remove(c);
                                Ssh.save(this, conns);
                                render[0].run();
                                Toast.makeText(this, "已删除", Toast.LENGTH_SHORT).show();
                            }
                        })
                        .show());
            }
        };
        render[0].run();
        addFab(page, () -> sshEditDialog(null, render[0]));
    }

    private void sshEditDialog(Ssh.Conn existing) {
        sshEditDialog(existing, null);
    }

    private void sshEditDialog(Ssh.Conn existing, final Runnable onChange) {
        final Ssh.Conn edit = existing != null ? existing : new Ssh.Conn();
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        box.setPadding(pad, dp(8), pad, dp(4));
        EditText name = styledInput("名称（如 ecs）", edit.name);
        box.addView(name);
        EditText host = styledInput("主机 / IP", edit.host);
        box.addView(host);
        EditText port = styledInput("端口", String.valueOf(edit.port));
        port.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
        box.addView(port);
        EditText user = styledInput("用户名", edit.user);
        box.addView(user);
        final EditText pass = styledInput("密码", edit.password);
        pass.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
        LinearLayout passRow = new LinearLayout(this);
        passRow.setOrientation(LinearLayout.HORIZONTAL);
        passRow.setGravity(Gravity.CENTER_VERTICAL);
        passRow.addView(pass, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        final ImageButton passEye = iconButton(R.drawable.ic_eye_off, Palette.icon);
        passEye.setBackgroundColor(Color.TRANSPARENT);
        passEye.setPadding(dp(6), dp(6), dp(2), dp(6));
        passEye.setOnClickListener(v -> {
            boolean hidden = (pass.getInputType()
                    & android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD) != 0;
            pass.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                    | (hidden ? 0 : android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD));
            passEye.setImageResource(hidden ? R.drawable.ic_eye : R.drawable.ic_eye_off);
            pass.setSelection(pass.getText().length());
        });
        passRow.addView(passEye, new LinearLayout.LayoutParams(dp(34), dp(34)));
        box.addView(passRow);

        final android.widget.Switch useKey = new android.widget.Switch(this);
        useKey.setText("使用密钥登录");
        useKey.setTextSize(14);
        useKey.setChecked(!edit.privateKey.trim().isEmpty());
        box.addView(useKey);

        final LinearLayout keyWrap = new LinearLayout(this);
        keyWrap.setOrientation(LinearLayout.VERTICAL);
        LinearLayout keyBtns = new LinearLayout(this);
        keyBtns.setOrientation(LinearLayout.HORIZONTAL);
        TextView pickKey = new TextView(this);
        pickKey.setText("选择私钥文件…");
        pickKey.setTextSize(12);
        pickKey.setTextColor(Palette.accent);
        pickKey.setPadding(0, dp(4), dp(16), dp(4));
        keyBtns.addView(pickKey);
        TextView pasteKey = new TextView(this);
        pasteKey.setText("从剪贴板粘贴");
        pasteKey.setTextSize(12);
        pasteKey.setTextColor(Palette.accent);
        pasteKey.setPadding(0, dp(4), 0, dp(4));
        keyBtns.addView(pasteKey);
        keyWrap.addView(keyBtns);
        final EditText privateKey = styledInputMulti(
                "私钥内容（BEGIN OPENSSH/RSA PRIVATE KEY…）", edit.privateKey, 4);
        keyWrap.addView(privateKey);
        EditText passphrase = styledInput("私钥口令（可选）", edit.passphrase);
        keyWrap.addView(passphrase);
        box.addView(keyWrap);

        pickKey.setOnClickListener(v -> {
            pendingKeyField = privateKey;
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            try {
                startActivityForResult(i, REQ_SSH_KEY);
            } catch (Exception e) {
                Toast.makeText(this, "无法打开文件选择器", Toast.LENGTH_SHORT).show();
            }
        });
        pasteKey.setOnClickListener(v -> {
            try {
                android.content.ClipboardManager cm = (android.content.ClipboardManager)
                        getSystemService(CLIPBOARD_SERVICE);
                if (cm != null && cm.hasPrimaryClip()
                        && cm.getPrimaryClip() != null) {
                    CharSequence t = cm.getPrimaryClip().getItemAt(0).coerceToText(this);
                    if (t != null) privateKey.setText(t);
                }
            } catch (Exception ignored) {
            }
        });

        final android.widget.Switch multiThread = new android.widget.Switch(this);
        multiThread.setText("启用多线程传输");
        multiThread.setTextSize(14);
        multiThread.setChecked(edit.multiThread);
        box.addView(multiThread);
        final android.widget.Switch syncPerm = new android.widget.Switch(this);
        syncPerm.setText("传输时同步文件权限（左侧文件树可见）");
        syncPerm.setTextSize(14);
        syncPerm.setChecked(edit.syncPerm);
        box.addView(syncPerm);

        Runnable applyKeyMode = () -> {
            pass.setVisibility(useKey.isChecked() ? View.GONE : View.VISIBLE);
            keyWrap.setVisibility(useKey.isChecked() ? View.VISIBLE : View.GONE);
        };
        useKey.setOnCheckedChangeListener((b, c) -> applyKeyMode.run());
        applyKeyMode.run();

        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        AlertDialog sshDlg = new AlertDialog.Builder(this)
                .setTitle(existing == null ? "新增 SSH 连接" : "编辑 SSH 连接")
                .setView(scroll)
                .setNegativeButton("取消", null)
                .setNeutralButton("测试连接", null)
                .setPositiveButton("保存", (d, w) -> {
                    edit.host = host.getText().toString().trim();
                    edit.name = name.getText().toString().trim();
                    if (edit.name.isEmpty()) edit.name = edit.host;
                    try {
                        edit.port = Integer.parseInt(port.getText().toString().trim());
                    } catch (Exception e) {
                        edit.port = 22;
                    }
                    edit.user = user.getText().toString().trim();
                    if (edit.user.isEmpty()) edit.user = "root";
                    edit.password = useKey.isChecked() ? "" : pass.getText().toString();
                    edit.privateKey = useKey.isChecked()
                            ? privateKey.getText().toString() : "";
                    edit.passphrase = useKey.isChecked()
                            ? passphrase.getText().toString() : "";
                    edit.multiThread = multiThread.isChecked();
                    edit.syncPerm = syncPerm.isChecked();
                    List<Ssh.Conn> list = Ssh.list(this);
                    if (existing == null) list.add(edit);
                    Ssh.save(this, list);
                    Toast.makeText(this, "已保存", Toast.LENGTH_SHORT).show();
                    if (onChange != null) onChange.run();
                })
                .create();
        sshDlg.show();
        // 「测试连接」不关闭表单：失败后可直接改密码/密钥重试
        sshDlg.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> {
            Ssh.Conn tmp = new Ssh.Conn();
            tmp.host = host.getText().toString().trim();
            tmp.name = name.getText().toString().trim();
            try {
                tmp.port = Integer.parseInt(port.getText().toString().trim());
            } catch (Exception e) {
                tmp.port = 22;
            }
            tmp.user = user.getText().toString().trim();
            tmp.password = useKey.isChecked() ? "" : pass.getText().toString();
            tmp.privateKey = useKey.isChecked()
                    ? privateKey.getText().toString() : "";
            tmp.passphrase = useKey.isChecked()
                    ? passphrase.getText().toString() : "";
            tmp.multiThread = multiThread.isChecked();
            tmp.syncPerm = syncPerm.isChecked();
            sshTest(tmp);
        });
    }

    private EditText field(LinearLayout box, String hint, String value) {
        EditText e = styledInput(hint, value);
        box.addView(e);
        return e;
    }

    /** 用内置终端连到该 SSH（终端里执行 ssh 客户端命令）。 */
    private void openSshTerminal(Ssh.Conn c) {
        StringBuilder cmd = new StringBuilder("ssh -o StrictHostKeyChecking=no -p ")
                .append(c.port).append(' ').append(c.user).append('@').append(c.host);
        if (c.privateKey != null && !c.privateKey.trim().isEmpty()) {
            try {
                File dir = new File(getFilesDir(), "ssh");
                //noinspection ResultOfMethodCallIgnored
                dir.mkdirs();
                File keyFile = new File(dir, "key_" + (c.name == null ? "conn" : c.name)
                        .replaceAll("[^A-Za-z0-9_.-]", "_"));
                FileOutputStream out = new FileOutputStream(keyFile);
                try {
                    out.write(c.privateKey.trim().getBytes(StandardCharsets.UTF_8));
                    out.write('\n');
                } finally {
                    out.close();
                }
                keyFile.setReadable(true, true);
                keyFile.setWritable(true, true);
                keyFile.setExecutable(false, false);
                cmd.insert("ssh".length(), " -i '" + keyFile.getAbsolutePath() + "'");
            } catch (Exception ignored) {
            }
        }
        Intent i = new Intent(this, TerminalActivity.class);
        i.putExtra("run", cmd.toString());
        startActivity(i);
    }

    private void sshTest(Ssh.Conn c) {
        Toast.makeText(this, "连接 " + c.host + " …", Toast.LENGTH_SHORT).show();
        worker.execute(() -> {
            String out = Ssh.exec(c, "uname -a", 20);
            boolean failed = out == null || out.startsWith("(SSH 失败")
                    || out.contains("Auth fail") || out.contains("timeout");
            String message = failed
                    ? (out == null ? "连接失败" : out.replaceAll("^\\(|\\)$", ""))
                    : out;
            ui.post(() -> new AlertDialog.Builder(this)
                    .setTitle(failed ? "测试失败" : "测试成功")
                    .setMessage(message)
                    .setPositiveButton("关闭", null)
                    .show());
        });
    }

    private interface LocationCb {
        void run(boolean global);
    }

    private void chooseSkillLocation(LocationCb cb) {
        new AlertDialog.Builder(this)
                .setTitle("安装位置")
                .setItems(new String[]{"全局（所有项目）", "项目（当前工作区）"}, (d, w) -> cb.run(w == 0))
                .setNegativeButton("取消", null)
                .show();
    }

    private void skillsDialog() {
        final Sheet page = newPage("技能");
        final EditText search = styledInput("搜索技能", "");
        page.body.addView(search);

        // -------------------------------------------------- 推荐技能（远程一键安装）
        final LinearLayout recCard = settingsSection(page.body, "推荐技能");
        final Runnable[] renderRec = new Runnable[1];
        renderRec[0] = () -> {
            recCard.removeAllViews();
            java.util.List<Skills.Skill> installed = Skills.list(this);
            for (final String[] item : RECOMMENDED_SKILLS) {
                final String url = item[0];
                final String title = item[1];
                final String desc = item[2];
                final String repoName = item[3];
                boolean has = false;
                for (Skills.Skill s : installed) {
                    if (s.name.equalsIgnoreCase(repoName)) {
                        has = true;
                        break;
                    }
                }
                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(12), dp(12), dp(12), dp(12));
                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                TextView name = new TextView(this);
                name.setText(title);
                name.setTextSize(15);
                name.setTypeface(Typeface.DEFAULT_BOLD);
                name.setTextColor(Palette.text);
                col.addView(name);
                TextView d = new TextView(this);
                d.setText(desc);
                d.setTextSize(12);
                d.setTextColor(Palette.sub);
                d.setMaxLines(2);
                col.addView(d);
                TextView st = new TextView(this);
                st.setText(has ? "已安装" : "未安装 · 远程仓库");
                st.setTextSize(11);
                st.setTextColor(has ? Palette.run : Palette.sub);
                st.setPadding(0, dp(2), 0, 0);
                col.addView(st);
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                clp.leftMargin = dp(12);
                row.addView(col, clp);
                TextView action = new TextView(this);
                action.setText(has ? "已安装" : "安装");
                action.setTextSize(14);
                action.setTextColor(has ? Palette.sub : Palette.accent);
                action.setPadding(dp(8), dp(6), dp(4), dp(6));
                if (!has) {
                    action.setOnClickListener(v -> {
                        // 安装位置 + 自动进化开关
                        LinearLayout box = new LinearLayout(this);
                        box.setOrientation(LinearLayout.VERTICAL);
                        int pad = dp(20);
                        box.setPadding(pad, dp(10), pad, dp(4));
                        TextView scopeLabel = new TextView(this);
                        scopeLabel.setText("安装位置");
                        scopeLabel.setTextSize(12);
                        scopeLabel.setTextColor(Palette.sub);
                        box.addView(scopeLabel);
                        final android.widget.RadioGroup group = new android.widget.RadioGroup(this);
                        android.widget.RadioButton rGlobal = new android.widget.RadioButton(this);
                        rGlobal.setText("全局（所有项目）");
                        rGlobal.setId(1001);
                        rGlobal.setChecked(true);
                        android.widget.RadioButton rProject = new android.widget.RadioButton(this);
                        rProject.setText("当前项目");
                        rProject.setId(1002);
                        group.addView(rGlobal);
                        group.addView(rProject);
                        box.addView(group);
                        final android.widget.CheckBox evolve = new android.widget.CheckBox(this);
                        evolve.setText("自动进化（对话中自动发现问题并完善该技能）");
                        evolve.setTextSize(14);
                        evolve.setChecked(true);
                        box.addView(evolve);
                        new AlertDialog.Builder(this)
                                .setTitle("安装 " + title)
                                .setView(box)
                                .setNegativeButton("取消", null)
                                .setPositiveButton("安装", (dd, w) -> {
                                    boolean globalScope = group.getCheckedRadioButtonId() == 1001;
                                    boolean evolveOn = evolve.isChecked();
                                    final java.util.Set<String> before = new java.util.HashSet<>();
                                    for (Skills.Skill s : Skills.list(this)) before.add(s.name);
                                    action.setText("安装中…");
                                    worker.execute(() -> {
                                        String out = Skills.importUrl(this, url, globalScope);
                                        ui.post(() -> {
                                            if (out == null) {
                                                action.setText("安装");
                                                Toast.makeText(this,
                                                        "安装失败（检查网络/仓库 SKILL.md）",
                                                        Toast.LENGTH_LONG).show();
                                            } else {
                                                if (evolveOn) {
                                                    for (Skills.Skill s : Skills.list(this)) {
                                                        if (!before.contains(s.name)) {
                                                            Skills.setEvolve(this, s, true);
                                                        }
                                                    }
                                                }
                                                Toast.makeText(this, "已安装技能 " + out,
                                                        Toast.LENGTH_SHORT).show();
                                                page.dialog.dismiss();
                                                skillsDialog();
                                            }
                                        });
                                    });
                                })
                                .show();
                    });
                }
                row.addView(action);
                if (recCard.getChildCount() > 0) settingsDivider(recCard);
                recCard.addView(row);
            }
        };
        renderRec[0].run();

        LinearLayout storeCard = settingsSection(page.body, "发现");
        settingsRow(storeCard, R.drawable.ic_web, Palette.accent, "技能市场",
                "在线搜索、浏览并安装社区 Skill", this::skillStorePage);
        final LinearLayout card = settingsSection(page.body, "已安装技能");
        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            card.removeAllViews();
            String q = search.getText().toString().trim().toLowerCase();
            java.util.List<Skills.Skill> list = Skills.list(this);
            int shown = 0;
            for (final Skills.Skill s : list) {
                if (!q.isEmpty() && !(s.name + " " + (s.desc == null ? "" : s.desc))
                        .toLowerCase().contains(q)) continue;
                shown++;
                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(dp(12), dp(10), dp(12), dp(10));
                android.widget.ImageView icon = new android.widget.ImageView(this);
                icon.setImageResource(R.drawable.ic_spark);
                icon.setColorFilter(Palette.think);
                GradientDrawable ib = new GradientDrawable();
                ib.setShape(GradientDrawable.OVAL);
                ib.setColor(Palette.fieldBg);
                icon.setBackground(ib);
                icon.setPadding(dp(9), dp(9), dp(9), dp(9));
                row.addView(icon, new LinearLayout.LayoutParams(dp(36), dp(36)));
                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                String[] recInfo = recFor(s.name);
                TextView name = new TextView(this);
                name.setText((recInfo != null ? recInfo[1] : s.name)
                        + (s.global ? "  [全局]" : "  [项目]"));
                name.setTextSize(14);
                name.setTextColor(Palette.text);
                col.addView(name);
                TextView desc = new TextView(this);
                desc.setText(recInfo != null ? recInfo[2]
                        : (s.desc == null || s.desc.isEmpty()
                        ? s.file.getName() : s.desc));
                desc.setTextSize(11);
                desc.setTextColor(Palette.sub);
                desc.setSingleLine(true);
                desc.setEllipsize(android.text.TextUtils.TruncateAt.END);
                col.addView(desc);
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                clp.leftMargin = dp(12);
                row.addView(col, clp);
                android.widget.Switch sw = new android.widget.Switch(this);
                sw.setChecked(s.enabled);
                sw.setOnCheckedChangeListener((b, c) -> Skills.setEnabled(this, s, c));
                row.addView(sw);
                row.setOnClickListener(v -> viewSkill(s));
                row.setOnLongClickListener(v -> {
                    final boolean evolveOn = Skills.isEvolveOn(this, s);
                    new AlertDialog.Builder(this)
                            .setTitle(s.name)
                            .setItems(new String[]{"查看",
                                    evolveOn ? "关闭自动进化" : "开启自动进化", "删除"}, (d, w) -> {
                                if (w == 0) {
                                    viewSkill(s);
                                } else if (w == 1) {
                                    Skills.setEvolve(this, s, !evolveOn);
                                    Toast.makeText(this, (evolveOn ? "已关闭" : "已开启")
                                            + "自动进化：" + s.name, Toast.LENGTH_SHORT).show();
                                } else {
                                    Skills.delete(s);
                                    render[0].run();
                                    Toast.makeText(this, "已删除 " + s.name,
                                            Toast.LENGTH_SHORT).show();
                                }
                            })
                            .show();
                    return true;
                });
                settingsDivider(card);
                card.addView(row);
            }
            if (shown == 0) {
                TextView empty = new TextView(this);
                empty.setText(q.isEmpty() ? "还没有技能，点右下角 + 添加"
                        : "没有匹配的技能");
                empty.setTextSize(12);
                empty.setTextColor(Palette.sub);
                empty.setPadding(dp(12), dp(12), dp(12), dp(12));
                card.addView(empty);
            }
        };
        search.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                render[0].run();
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });
        render[0].run();
        addFab(page, this::addSkillSheet);
    }

    /** 添加技能弹层：手动 / 本地文件 / GitHub。 */
    private void addSkillSheet() {
        final Sheet sheet = newSheet("添加技能");
        final boolean[] global = {true};

        // 作用域：全局 / 当前项目（左右点选）
        LinearLayout seg = new LinearLayout(this);
        seg.setOrientation(LinearLayout.HORIZONTAL);
        GradientDrawable segBg = new GradientDrawable();
        segBg.setColor(Palette.fieldBg);
        segBg.setCornerRadius(dp(12));
        seg.setBackground(segBg);
        seg.setPadding(dp(3), dp(3), dp(3), dp(3));
        final TextView tabGlobal = new TextView(this);
        final TextView tabProject = new TextView(this);
        Runnable style = () -> {
            tabGlobal.setBackground(roundBg(global[0] ? Palette.card : 0x00000000, dp(10)));
            tabProject.setBackground(roundBg(!global[0] ? Palette.card : 0x00000000, dp(10)));
            tabGlobal.setTextColor(global[0] ? Palette.text : Palette.sub);
            tabProject.setTextColor(!global[0] ? Palette.text : Palette.sub);
            tabGlobal.setTypeface(global[0] ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            tabProject.setTypeface(!global[0] ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
        };
        for (TextView t : new TextView[]{tabGlobal, tabProject}) {
            t.setTextSize(14);
            t.setGravity(Gravity.CENTER);
            t.setPadding(0, dp(8), 0, dp(8));
            seg.addView(t, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        tabGlobal.setText("全局");
        tabProject.setText("当前项目");
        tabGlobal.setOnClickListener(v -> {
            global[0] = true;
            style.run();
        });
        tabProject.setOnClickListener(v -> {
            global[0] = false;
            style.run();
        });
        style.run();
        sheet.body.addView(seg);

        sheetRow(sheet, R.drawable.ic_edit, Palette.accent, "手动新建",
                "填写名称与正文，从头新建一个技能", () -> {
                    sheet.dialog.dismiss();
                    createSkillDialog(global[0]);
                });
        sheetRow(sheet, R.drawable.ic_attach, Palette.run, "从文件导入",
                "选择含指令正文的 .md 文件", () -> {
                    sheet.dialog.dismiss();
                    pickSkillFile(global[0]);
                });
        sheetRow(sheet, R.drawable.ic_file, Palette.sub2, "从压缩包导入",
                "选择 .zip，可含多个技能", () -> {
                    sheet.dialog.dismiss();
                    pickSkillFile(global[0]);
                });
        sheetRow(sheet, R.drawable.ic_branch, Palette.think, "从 GitHub 导入",
                "仓库链接或 SKILL.md 直链", () -> {
                    sheet.dialog.dismiss();
                    githubSkillDialog(global[0]);
                });
    }

    /** 手动新建技能（指定作用域，圆角输入框）。 */
    private void createSkillDialog(final boolean global) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        box.setPadding(pad, dp(8), pad, dp(4));
        final EditText name = styledInput("技能名，如 my-skill", "");
        box.addView(name);
        final EditText content = styledInputMulti("技能正文（Markdown）",
                "# 技能说明\n1. 第一步…", 6);
        box.addView(content);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        new AlertDialog.Builder(this)
                .setTitle("新建技能")
                .setView(scroll)
                .setNegativeButton("取消", null)
                .setPositiveButton("创建", (d, w) -> {
                    String n = name.getText().toString().trim();
                    String c = content.getText().toString();
                    if (n.isEmpty() || c.trim().isEmpty()) {
                        Toast.makeText(this, "名称和内容不能为空", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    String out = Skills.create(this, n, c, global);
                    Toast.makeText(this, out == null ? "创建失败" : "已创建技能 " + out,
                            Toast.LENGTH_SHORT).show();
                })
                .show();
    }

    /** GitHub 导入（指定作用域）。 */
    private void githubSkillDialog(final boolean global) {
        FrameLayout wrap = new FrameLayout(this);
        int pad = dp(20);
        wrap.setPadding(pad, dp(8), pad, dp(4));
        final EditText input = styledInput("https://github.com/user/repo 或 SKILL.md 直链", "");
        wrap.addView(input, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        new AlertDialog.Builder(this)
                .setTitle("从 GitHub 导入")
                .setView(wrap)
                .setNegativeButton("取消", null)
                .setPositiveButton("导入", (d, w) -> {
                    String url = input.getText().toString().trim();
                    if (url.isEmpty()) return;
                    importSkillUrl(url, global);
                })
                .show();
    }

    /** 技能市场：搜索/浏览 GitHub 社区技能并安装。 */
    private void skillStorePage() {
        final Sheet page = newPage("技能市场");
        final EditText search = styledInput("搜索名称、描述或作者", "");
        page.body.addView(search);

        final LinearLayout tabs = new LinearLayout(this);
        tabs.setOrientation(LinearLayout.HORIZONTAL);
        tabs.setPadding(0, dp(6), 0, dp(6));
        final String[] sort = {"stars"};
        final TextView tabStars = modelChip("热门下载");
        final TextView tabForks = modelChip("最多收藏");
        final TextView tabUpdated = modelChip("最近更新");
        Runnable styleTabs = () -> {
            TextView[] all = {tabStars, tabForks, tabUpdated};
            String[] keys = {"stars", "forks", "updated"};
            for (int i = 0; i < all.length; i++) {
                all[i].setTextColor(keys[i].equals(sort[0]) ? Palette.accent : Palette.sub);
                all[i].setTypeface(keys[i].equals(sort[0])
                        ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            }
        };
        tabStars.setOnClickListener(v -> {
            sort[0] = "stars";
            styleTabs.run();
            page.dialog.dismiss();
            skillStorePage();
        });
        tabForks.setOnClickListener(v -> {
            sort[0] = "forks";
            styleTabs.run();
            page.dialog.dismiss();
            skillStorePage();
        });
        tabUpdated.setOnClickListener(v -> {
            sort[0] = "updated";
            styleTabs.run();
            page.dialog.dismiss();
            skillStorePage();
        });
        styleTabs.run();
        for (TextView t : new TextView[]{tabStars, tabForks, tabUpdated}) {
            t.setTextSize(12);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.rightMargin = dp(8);
            tabs.addView(t, lp);
        }
        page.body.addView(tabs);

        final TextView status = new TextView(this);
        status.setTextSize(11);
        status.setTextColor(Palette.sub);
        status.setPadding(dp(4), dp(4), dp(4), dp(6));
        page.body.addView(status);
        final LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        page.body.addView(list);

        final Runnable[] run = new Runnable[1];
        run[0] = () -> {
            list.removeAllViews();
            String q = search.getText().toString().trim();
            status.setText("搜索中…");
            final String query = q.isEmpty() ? "skill" : q;
            final String order = sort[0];
            worker.execute(() -> {
                JSONArray items = null;
                String err = null;
                try {
                    items = searchGithubRepos(query, order);
                } catch (Exception e) {
                    err = e.getMessage();
                }
                final JSONArray found = items;
                final String error = err;
                ui.post(() -> {
                    list.removeAllViews();
                    if (found == null) {
                        status.setText("搜索失败" + (error == null ? "" : "：" + error));
                        return;
                    }
                    status.setText("共 " + found.length() + " 个社区 Skill（点击安装）");
                    for (int i = 0; i < found.length(); i++) {
                        JSONObject item = found.optJSONObject(i);
                        if (item == null) continue;
                        final String repo = item.optString("full_name", "");
                        final String url = item.optString("html_url", "");
                        LinearLayout card = new LinearLayout(this);
                        card.setOrientation(LinearLayout.HORIZONTAL);
                        card.setGravity(Gravity.CENTER_VERTICAL);
                        GradientDrawable bg = new GradientDrawable();
                        bg.setColor(Palette.card);
                        bg.setCornerRadius(dp(14));
                        bg.setStroke(dp(1), Palette.divider);
                        card.setBackground(bg);
                        card.setPadding(dp(12), dp(10), dp(12), dp(10));
                        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT,
                                ViewGroup.LayoutParams.WRAP_CONTENT);
                        lp.bottomMargin = dp(8);
                        card.setLayoutParams(lp);
                        JSONObject owner = item.optJSONObject("owner");
                        String ownerLogin = owner == null ? "" : owner.optString("login", "");
                        String avatarUrl = owner == null ? "" : owner.optString("avatar_url", "");
                        FrameLayout avatarBox = new FrameLayout(this);
                        TextView letter = new TextView(this);
                        letter.setText(ownerLogin.isEmpty() ? "?"
                                : ownerLogin.substring(0, 1).toUpperCase(java.util.Locale.ROOT));
                        letter.setTextSize(14);
                        letter.setTypeface(Typeface.DEFAULT_BOLD);
                        letter.setTextColor(0xFFFFFFFF);
                        letter.setGravity(Gravity.CENTER);
                        GradientDrawable ab = new GradientDrawable();
                        ab.setShape(GradientDrawable.OVAL);
                        ab.setColor(Palette.accent);
                        letter.setBackground(ab);
                        avatarBox.addView(letter, new FrameLayout.LayoutParams(
                                dp(42), dp(42), Gravity.CENTER));
                        android.widget.ImageView avatar = new android.widget.ImageView(this);
                        avatar.setScaleType(android.widget.ImageView.ScaleType.CENTER_CROP);
                        avatar.setClipToOutline(true);
                        GradientDrawable clip = new GradientDrawable();
                        clip.setShape(GradientDrawable.OVAL);
                        clip.setColor(Palette.fieldBg);
                        avatar.setBackground(clip);
                        avatarBox.addView(avatar, new FrameLayout.LayoutParams(
                                dp(42), dp(42), Gravity.CENTER));
                        loadRepoAvatar(avatar, letter, avatarUrl);
                        card.addView(avatarBox, new LinearLayout.LayoutParams(dp(42), dp(42)));
                        LinearLayout col = new LinearLayout(this);
                        col.setOrientation(LinearLayout.VERTICAL);
                        TextView name = new TextView(this);
                        name.setText(repo);
                        name.setTextSize(14);
                        name.setTypeface(Typeface.DEFAULT_BOLD);
                        name.setTextColor(Palette.text);
                        col.addView(name);
                        TextView ownerView = new TextView(this);
                        ownerView.setText(ownerLogin.isEmpty() ? "GitHub" : ownerLogin);
                        ownerView.setTextSize(10);
                        ownerView.setTextColor(Palette.sub);
                        col.addView(ownerView);
                        TextView desc = new TextView(this);
                        String d = item.optString("description", "");
                        desc.setText(d.isEmpty() ? "（无描述）" : d);
                        desc.setTextSize(11);
                        desc.setTextColor(Palette.sub);
                        desc.setMaxLines(2);
                        col.addView(desc);
                        TextView meta = new TextView(this);
                        meta.setText("★ " + item.optInt("stargazers_count", 0)
                                + " · " + item.optString("language", "Skill")
                                + " · " + item.optString("updated_at", "").replace("T", " ")
                                .replace("Z", ""));
                        meta.setTextSize(10);
                        meta.setTextColor(Palette.sub);
                        col.addView(meta);
                        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                        clp.leftMargin = dp(12);
                        card.addView(col, clp);
                        card.setOnClickListener(v -> new AlertDialog.Builder(this)
                                .setTitle(repo)
                                .setMessage("安装这个社区 Skill？\n从仓库读取 SKILL.md 并安装到全局")
                                .setPositiveButton("安装", (dd, w) -> {
                                    Toast.makeText(this, "安装中…", Toast.LENGTH_SHORT).show();
                                    worker.execute(() -> {
                                        String installed = Skills.importUrl(this, url, true);
                                        ui.post(() -> Toast.makeText(this, installed == null
                                                        ? "安装失败（仓库没有 SKILL.md？）"
                                                        : "已安装 " + installed,
                                                Toast.LENGTH_SHORT).show());
                                    });
                                })
                                .setNegativeButton("取消", null)
                                .show());
                        list.addView(card);
                    }
                });
            });
        };
        search.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                ui.removeCallbacks(run[0]);
                ui.postDelayed(run[0], 650);
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });
        run[0].run();
    }

    /** GitHub 仓库搜索（社区 skills），返回 items 数组。 */
    private JSONArray searchGithubRepos(String query, String sort) throws Exception {
        String q = java.net.URLEncoder.encode(query + " skill", "UTF-8");
        String order = sort == null ? "stars" : sort;
        String url = "https://api.github.com/search/repositories?q=" + q
                + "&sort=" + order + "&order=desc&per_page=50";
        HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
        conn.setConnectTimeout(15000);
        conn.setReadTimeout(20000);
        conn.setRequestProperty("Accept", "application/vnd.github+json");
        conn.setRequestProperty("User-Agent", "bocode-app");
        if (conn.getResponseCode() != 200) {
            conn.disconnect();
            throw new Exception("HTTP " + conn.getResponseCode());
        }
        String body = readAllStr(conn.getInputStream());
        conn.disconnect();
        JSONArray items = new JSONObject(body).optJSONArray("items");
        return items == null ? new JSONArray() : items;
    }

    /** 技能市场仓库头像（异步下载并缓存，失败保留首字母）。 */
    private void loadRepoAvatar(final android.widget.ImageView iv, final TextView fallback,
                                final String url) {
        if (url == null || url.isEmpty()) return;
        synchronized (thumbCache) {
            android.graphics.Bitmap cached = thumbCache.get(url);
            if (cached != null) {
                iv.setImageBitmap(cached);
                fallback.setVisibility(View.GONE);
                return;
            }
        }
        thumbWorker.execute(() -> {
            android.graphics.Bitmap bmp = null;
            try {
                java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                        new URL(url).openConnection();
                c.setConnectTimeout(10000);
                c.setReadTimeout(15000);
                c.setRequestProperty("User-Agent", "bocode-app");
                java.io.InputStream in = c.getInputStream();
                bmp = android.graphics.BitmapFactory.decodeStream(in);
                in.close();
                c.disconnect();
            } catch (Exception ignored) {
            }
            if (bmp == null) return;
            final android.graphics.Bitmap b = bmp;
            synchronized (thumbCache) {
                thumbCache.put(url, b);
            }
            ui.post(() -> {
                iv.setImageBitmap(b);
                fallback.setVisibility(View.GONE);
            });
        });
    }

    /** 已安装技能若是推荐仓库，返回 {url, 显示名, 简介, 安装名, 图标字符, 图标底色}。 */
    private static String[] recFor(String skillName) {
        if (skillName == null) return null;
        for (String[] r : RECOMMENDED_SKILLS) {
            if (r[3].equalsIgnoreCase(skillName.trim())) return r;
        }
        return null;
    }

    /** 引用技能到输入框（附件菜单用）。 */
    private void pickSkillToQuote() {
        final java.util.List<Skills.Skill> list = Skills.list(this);
        if (list.isEmpty()) {
            Toast.makeText(this, "还没有技能，可在设置 → 技能里添加",
                    Toast.LENGTH_SHORT).show();
            return;
        }
        final Sheet sheet = newSheet("引用技能");
        for (final Skills.Skill s : list) {
            sheetRow(sheet, R.drawable.ic_spark, Palette.think, s.name,
                    s.desc == null || s.desc.isEmpty() ? "技能" : s.desc, () -> {
                        insertAtCursor("请使用技能：" + s.name + "\n");
                        sheet.dialog.dismiss();
                    });
        }
    }

    private void pickSkillFile(boolean global) {
        pendingSkillGlobal = global;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            i.putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI,
                    android.net.Uri.parse(
                            "content://com.android.externalstorage.documents/root/primary"));
        }
        try {
            startActivityForResult(i, REQ_SKILL_FILE);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开文件选择器", Toast.LENGTH_SHORT).show();
        }
    }

    private void githubSkillDialog() {
        EditText input = new EditText(this);
        input.setHint("https://github.com/user/repo 或 SKILL.md 直链");
        input.setSingleLine(true);
        input.setTextSize(14);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), 0);
        box.addView(input);
        new AlertDialog.Builder(this)
                .setTitle("从 GitHub 安装")
                .setView(box)
                .setPositiveButton("下一步", (d, w) -> {
                    String url = input.getText().toString().trim();
                    if (url.isEmpty()) return;
                    chooseSkillLocation(global -> importSkillUrl(url, global));
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void importSkillUrl(String url, boolean global) {
        Toast.makeText(this, "下载中…", Toast.LENGTH_SHORT).show();
        worker.execute(() -> {
            String name = Skills.importUrl(this, url, global);
            ui.post(() -> Toast.makeText(this, name == null
                            ? "导入失败（检查地址或网络）" : "已安装技能 " + name,
                    Toast.LENGTH_SHORT).show());
        });
    }

    private void createSkillDialog() {
        EditText name = new EditText(this);
        name.setHint("技能名，如 my-skill");
        name.setSingleLine(true);
        EditText content = new EditText(this);
        content.setHint("# 技能说明\n1. 第一步…");
        content.setMinLines(5);
        content.setMaxLines(10);
        content.setTextSize(13);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), 0);
        box.addView(name);
        box.addView(content);
        new AlertDialog.Builder(this)
                .setTitle("创建 SKILL")
                .setView(box)
                .setPositiveButton("下一步", (d, w) -> {
                    String n = name.getText().toString().trim();
                    String c = content.getText().toString();
                    if (n.isEmpty() || c.trim().isEmpty()) {
                        Toast.makeText(this, "名称和内容不能为空", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    chooseSkillLocation(global -> {
                        String out = Skills.create(this, n, c, global);
                        Toast.makeText(this, out == null ? "创建失败" : "已创建技能 " + out,
                                Toast.LENGTH_SHORT).show();
                    });
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void localSkillPathDialog() {
        EditText input = new EditText(this);
        input.setText(Workspace.path(this));
        input.setSingleLine(true);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), 0);
        box.addView(input);
        new AlertDialog.Builder(this)
                .setTitle("从本地路径安装")
                .setView(box)
                .setPositiveButton("下一步", (d, w) -> {
                    String p = input.getText().toString().trim();
                    if (p.isEmpty()) return;
                    chooseSkillLocation(global -> {
                        Toast.makeText(this, "导入中…", Toast.LENGTH_SHORT).show();
                        worker.execute(() -> {
                            String n = Skills.importFile(this, new File(p), global);
                            ui.post(() -> Toast.makeText(this, n == null
                                            ? "导入失败（需要目录/zip/SKILL.md）" : "已安装技能 " + n,
                                    Toast.LENGTH_SHORT).show());
                        });
                    });
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void manageSkillsDialog() {
        final List<Skills.Skill> list = Skills.list(this);
        if (list.isEmpty()) {
            Toast.makeText(this, "还没有安装技能", Toast.LENGTH_SHORT).show();
            return;
        }
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(12);
        box.setPadding(pad, pad, pad, pad);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        final java.util.Map<Skills.Skill, android.widget.CheckBox> checks =
                new java.util.HashMap<>();
        for (final Skills.Skill s : list) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            android.widget.CheckBox cb = new android.widget.CheckBox(this);
            checks.put(s, cb);
            row.addView(cb, new LinearLayout.LayoutParams(dp(36), dp(36)));
            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView name = new TextView(this);
            name.setText(s.name + (s.global ? "  [全局]" : "  [项目]"));
            name.setTextSize(13);
            name.setTextColor(Palette.text);
            name.setOnClickListener(v -> viewSkill(s));
            TextView desc = new TextView(this);
            desc.setText(s.file.getAbsolutePath());
            desc.setTextSize(10);
            desc.setTextColor(Palette.sub);
            desc.setSingleLine(true);
            desc.setEllipsize(android.text.TextUtils.TruncateAt.START);
            col.addView(name);
            col.addView(desc);
            row.addView(col, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            android.widget.Switch sw = new android.widget.Switch(this);
            sw.setChecked(s.enabled);
            sw.setOnCheckedChangeListener((b, c) -> Skills.setEnabled(this, s, c));
            row.addView(sw);
            box.addView(row);
        }
        new AlertDialog.Builder(this)
                .setTitle("已安装技能")
                .setView(scroll)
                .setPositiveButton("删除所选", (d, w) -> {
                    int n = 0;
                    for (Skills.Skill s : list) {
                        android.widget.CheckBox cb = checks.get(s);
                        if (cb != null && cb.isChecked()) {
                            Skills.delete(s);
                            n++;
                        }
                    }
                    Toast.makeText(this, n == 0 ? "未选择" : "已删除 " + n + " 个",
                            Toast.LENGTH_SHORT).show();
                })
                .setNegativeButton("关闭", null)
                .show();
    }

    private void viewSkill(Skills.Skill s) {
        worker.execute(() -> {
            String text;
            try {
                byte[] b = new byte[(int) Math.min(s.file.length(), 32768)];
                FileInputStream in = new FileInputStream(s.file);
                try {
                    int off = 0;
                    while (off < b.length) {
                        int n = in.read(b, off, b.length - off);
                        if (n < 0) break;
                        off += n;
                    }
                } finally {
                    in.close();
                }
                text = new String(b, StandardCharsets.UTF_8);
            } catch (Exception e) {
                text = "（读取失败: " + e + "）";
            }
            String finalText = text;
            ui.post(() -> {
                TextView tv = new TextView(this);
                tv.setText(finalText);
                tv.setTextSize(12);
                tv.setTypeface(Typeface.MONOSPACE);
                tv.setTextIsSelectable(true);
                tv.setPadding(dp(16), dp(12), dp(16), dp(12));
                ScrollView scroll = new ScrollView(this);
                scroll.addView(tv);
                new AlertDialog.Builder(this)
                        .setTitle(s.name)
                        .setView(scroll)
                        .setPositiveButton("关闭", null)
                        .show();
            });
        });
    }

    private void mcpDialog() {
        final Sheet page = newPage("MCP 扩展");
        final java.util.List<Mcp.Server> servers = Mcp.list(this);
        final Runnable[] render = new Runnable[1];
        LinearLayout addCard = settingsSection(page.body, "添加");
        settingsRow(addCard, R.drawable.ic_web, Palette.accent, "添加 HTTP/S MCP",
                "自定义 MCP 可查询 tools/list，保存后作为扩展工具暴露给 AI", () -> {
                    mcpEditDialog(null, render[0]);
                });
        final LinearLayout card = settingsSection(page.body, "已安装");
        render[0] = () -> {
            card.removeAllViews();
            if (servers.isEmpty()) {
            servers.clear();
            servers.addAll(Mcp.list(this));
                TextView empty = new TextView(this);
                empty.setText("还没有添加 MCP。");
                empty.setTextSize(12);
                empty.setTextColor(Palette.sub);
                empty.setPadding(dp(12), dp(12), dp(12), dp(12));
                card.addView(empty);
            }
            for (final Mcp.Server s : servers) {
                TextView t = settingsRow(card, R.drawable.ic_tool, Palette.toolIcon,
                        s.name, s.url, () -> { });
                rebindRow(t, () -> new AlertDialog.Builder(this)
                        .setTitle(s.name)
                        .setItems(new String[]{"测试连接（tools/list）", "编辑", "删除"}, (dd, w) -> {
                            if (w == 0) {
                                mcpTest(s);
                            } else if (w == 1) {
                                mcpEditDialog(s, render[0]);
                            } else {
                                servers.remove(s);
                                Mcp.save(this, servers);
                                Mcp.invalidateCache();
                                render[0].run();
                                Toast.makeText(this, "已删除", Toast.LENGTH_SHORT).show();
                            }
                        })
                        .show());
            }
        };
        render[0].run();
        addFab(page, () -> mcpEditDialog(null, render[0]));
    }

    private void mcpEditDialog(Mcp.Server existing) {
        mcpEditDialog(existing, null);
    }

    private void mcpEditDialog(Mcp.Server existing, final Runnable onChange) {
        final Mcp.Server edit = existing != null ? existing : new Mcp.Server();
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        box.setPadding(pad, dp(8), pad, dp(4));
        EditText name = styledInput("名称（如 files）", edit.name);
        box.addView(name);
        EditText url = styledInput("URL（https://…/mcp）", edit.url);
        box.addView(url);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        new AlertDialog.Builder(this)
                .setTitle(existing == null ? "新增 MCP 服务器" : "编辑 MCP 服务器")
                .setView(scroll)
                .setNegativeButton("取消", null)
                .setPositiveButton("保存", (d, w) -> {
                    edit.name = name.getText().toString().trim();
                    edit.url = url.getText().toString().trim();
                    if (edit.url.isEmpty()) {
                        Toast.makeText(this, "URL 为空", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    if (edit.name.isEmpty()) edit.name = "mcp";
                    List<Mcp.Server> list = Mcp.list(this);
                    if (existing == null) list.add(edit);
                    Mcp.save(this, list);
                    Mcp.invalidateCache();
                    Toast.makeText(this, "已保存", Toast.LENGTH_SHORT).show();
                    if (onChange != null) onChange.run();
                })
                .show();
    }

    private void mcpTest(Mcp.Server s) {
        Toast.makeText(this, "连接 MCP…", Toast.LENGTH_SHORT).show();
        worker.execute(() -> {
            String msg;
            try {
                msg = Mcp.test(s);
            } catch (Exception e) {
                msg = "连接失败: " + e.getMessage();
            }
            String finalMsg = msg;
            ui.post(() -> new AlertDialog.Builder(this)
                    .setTitle("MCP 测试：" + s.name)
                    .setMessage(finalMsg)
                    .setPositiveButton("关闭", null)
                    .show());
        });
    }

    // ------------------------------------------------------------ 消息渲染

    /** 合帧渲染：多次触发只重建一次，避免主线程被大量气泡/步骤卡住。 */
    private void renderMessages() {
        if (renderScheduled) return;
        renderScheduled = true;
        ui.post(() -> {
            renderScheduled = false;
            renderMessagesNow();
        });
    }

    private void renderMessagesNow() {
        if (messageList == null) return;
        messageList.removeAllViews();
        pendingBubble = null;
        timingRow = null;
        timingText = null;
        liveText = null;
        liveRow = null;
        livePartial = null;
        liveThinkRow = null;
        liveThinkTitle = null;
        if (currentChat == null) return;
        // 空会话保持空白消息区，不放引导卡片
        if (!currentChat.messages.isEmpty()) {
            List<ChatSession.Msg> msgs = currentChat.messages;
            int i = Math.max(0, msgs.size() - MAX_RENDER_MSGS);
            if (i > 0) {
                messageList.addView(bubble(new ChatSession.Msg("info",
                        "仅显示最近 " + MAX_RENDER_MSGS + " 条消息")));
            }
            while (i < msgs.size()) {
                ChatSession.Msg m = msgs.get(i);
                if ("step".equals(m.role)) {
                    int j = i;
                    while (j < msgs.size() && "step".equals(msgs.get(j).role)) j++;
                    int n = j - i;
                    // 单次工具也放进「执行工具 N 次」分组
                    messageList.addView(toolGroup(msgs.subList(i, j), n));
                    i = j;
                } else {
                    messageList.addView(bubble(m));
                    i++;
                }
            }
        }
        if (busy) addTimingRow();
        refreshMetrics();
        updateBarTitle();
        renderQueueBar();
        scrollBottom();
    }

    /** 运行中的状态行：小图标 + 「分析中/执行中，用时 X分Y秒 …」，每秒刷新。 */
    private void addTimingRow() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(4), dp(10), dp(4), dp(2));
        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(R.drawable.ic_bolt);
        icon.setColorFilter(Palette.accent);
        row.addView(icon, new LinearLayout.LayoutParams(dp(14), dp(14)));
        timingText = new TextView(this);
        timingText.setTextSize(12);
        timingText.setTextColor(Palette.accent);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = dp(6);
        row.addView(timingText, lp);
        timingRow = row;
        messageList.addView(row);
        updateTimingText();
        ui.removeCallbacks(ticker);
        ui.postDelayed(ticker, 1000);
    }

    private final Runnable ticker = new Runnable() {
        @Override
        public void run() {
            if (!busy || timingText == null) return;
            updateTimingText();
            ui.postDelayed(this, 1000);
        }
    };

    private void updateTimingText() {
        if (timingText == null) return;
        long dt = Math.max(0, System.currentTimeMillis() - turnStartMs);
        timingText.setText("任务进行中，用时 " + fmtDuration(dt) + " …");
    }

    /** 43分24秒 / 1小时02分 / 12秒。 */
    private static String fmtDuration(long ms) {
        long s = Math.max(1, ms / 1000);
        if (s < 60) return s + "秒";
        long m = s / 60;
        long h = m / 60;
        if (h > 0) return h + "小时" + String.format("%02d", m % 60) + "分";
        return m + "分" + String.format("%02d", s % 60) + "秒";
    }

    private void updateBarTitle() {
        if (barTitle == null) return;
        String name = currentChat == null ? "" : currentChat.name;
        barTitle.setText(name == null || name.isEmpty()
                ? "bocode" : "bocode · " + name);
    }

    private void searchMessages() {
        if (currentChat == null) return;
        final Sheet sheet = newSheet("搜索本会话");
        EditText query = styledInput("输入关键词", "");
        sheet.body.addView(query);
        ScrollView scroll = new ScrollView(this);
        LinearLayout results = new LinearLayout(this);
        results.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(results);
        LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(360));
        scrollLp.topMargin = dp(8);
        sheet.body.addView(scroll, scrollLp);
        query.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                results.removeAllViews();
                String q = s.toString().trim().toLowerCase(java.util.Locale.ROOT);
                if (q.isEmpty()) return;
                int matches = 0;
                for (int i = currentChat.messages.size() - 1; i >= 0 && matches < 100; i--) {
                    ChatSession.Msg msg = currentChat.messages.get(i);
                    int at = msg.text.toLowerCase(java.util.Locale.ROOT).indexOf(q);
                    if (at < 0) continue;
                    final int index = i;
                    String excerpt = msg.text.substring(Math.max(0, at - 30),
                            Math.min(msg.text.length(), at + q.length() + 60)).replace('\n', ' ');
                    TextView result = new TextView(MainActivity.this);
                    result.setText(("user".equals(msg.role) ? "你" : "助手") + " · " + excerpt);
                    result.setTextColor(Palette.text2);
                    result.setTextSize(13);
                    result.setPadding(dp(10), dp(10), dp(10), dp(10));
                    result.setOnClickListener(v -> {
                        sheet.dialog.dismiss();
                        scrollToMessage(index);
                    });
                    results.addView(result);
                    matches++;
                }
                if (matches == 0) {
                    TextView empty = new TextView(MainActivity.this);
                    empty.setText("没有匹配的消息");
                    empty.setTextColor(Palette.sub);
                    empty.setPadding(dp(10), dp(12), dp(10), dp(12));
                    results.addView(empty);
                }
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });
        query.requestFocus();
    }

    /** 跳到指定消息并闪烁高亮。 */
    private void scrollToMessage(int index) {
        if (currentChat == null || messageList == null) return;
        // 消息列表 child 与消息的映射：连续 step 折叠成组
        int childIndex = 0;
        for (int i = 0; i < index && i < currentChat.messages.size(); i++) {
            if (!"step".equals(currentChat.messages.get(i).role)
                    || i == 0 || !"step".equals(currentChat.messages.get(i - 1).role)) {
                childIndex++;
            }
        }
        final int target = childIndex;
        messageList.post(() -> {
            if (target >= messageList.getChildCount()) return;
            View child = messageList.getChildAt(target);
            chatScroll.smoothScrollTo(0, Math.max(0, child.getTop() - dp(60)));
            GradientDrawable flash = new GradientDrawable();
            flash.setColor(Palette.light ? 0x662F6BFF : 0x553B82F6);
            flash.setCornerRadius(dp(10));
            child.setBackground(flash);
            child.postDelayed(() -> child.setBackground(null), 1200);
        });
    }

    /** 用户消息带图片：缩略图在上，文字气泡在下（不显示「你」标签）。 */
    private View userImageBubble(ChatSession.Msg m) {
        LinearLayout block = new LinearLayout(this);
        block.setOrientation(LinearLayout.VERTICAL);
        block.setGravity(Gravity.END);

        android.widget.HorizontalScrollView hs = new android.widget.HorizontalScrollView(this);
        hs.setHorizontalScrollBarEnabled(false);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        for (String p : m.images) {
            final File f = new File(p);
            FrameLayout cell = new FrameLayout(this);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.fieldBg);
            bg.setCornerRadius(dp(12));
            cell.setBackground(bg);
            cell.setClipToOutline(true);
            ImageView iv = new ImageView(this);
            iv.setScaleType(ImageView.ScaleType.CENTER_CROP);
            android.graphics.Bitmap bmp = thumbBitmap(f, dp(96));
            if (bmp != null) iv.setImageBitmap(bmp);
            cell.addView(iv, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(92), dp(92));
            lp.rightMargin = dp(6);
            cell.setLayoutParams(lp);
            cell.setOnClickListener(v -> previewImage(f));
            cell.setOnLongClickListener(v -> {
                showMessageActions(m);
                return true;
            });
            row.addView(cell);
        }
        hs.addView(row);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.topMargin = dp(2);
        hlp.gravity = Gravity.END;
        block.addView(hs, hlp);

        if (!m.text.isEmpty()) {
            TextView tv = new TextView(this);
            tv.setText(m.text);
            tv.setTextSize(14);
            tv.setTextIsSelectable(true);
            int pad = dp(12);
            tv.setPadding(pad, pad, pad, pad);
            tv.setMaxWidth((int) (getResources().getDisplayMetrics().widthPixels * 0.86f));
            GradientDrawable bg = new GradientDrawable();
            bg.setCornerRadii(new float[]{dp(16), dp(16), dp(16), dp(16),
                    dp(4), dp(16), dp(16), dp(16)});
            bg.setColor(Palette.accent);
            tv.setBackground(bg);
            tv.setTextColor(0xFFFFFFFF);
            tv.setOnLongClickListener(v -> {
                showMessageActions(m);
                return true;
            });
            LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            tlp.topMargin = dp(4);
            tlp.gravity = Gravity.END;
            block.addView(tv, tlp);
        }
        return block;
    }

    /** 点开查看大图。 */
    private void previewImage(File f) {
        android.graphics.BitmapFactory.Options o = new android.graphics.BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        android.graphics.BitmapFactory.decodeFile(f.getAbsolutePath(), o);
        int sample = 1;
        int max = Math.max(o.outWidth, o.outHeight);
        while (max / sample > 2048) sample *= 2;
        android.graphics.BitmapFactory.Options d = new android.graphics.BitmapFactory.Options();
        d.inSampleSize = sample;
        android.graphics.Bitmap bmp = android.graphics.BitmapFactory.decodeFile(
                f.getAbsolutePath(), d);
        if (bmp == null) {
            Toast.makeText(this, "无法打开图片", Toast.LENGTH_SHORT).show();
            return;
        }
        ImageView iv = new ImageView(this);
        iv.setImageBitmap(bmp);
        iv.setAdjustViewBounds(true);
        iv.setScaleType(ImageView.ScaleType.FIT_CENTER);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(iv);
        new AlertDialog.Builder(this)
                .setTitle(f.getName())
                .setView(scroll)
                .setPositiveButton("关闭", null)
                .show();
    }

    /** 压缩分隔线：两侧细线 + 图标 + 「已压缩上下文」。 */
    private View compactDivider(String text) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(6), dp(10), dp(6), dp(10));
        row.addView(dividerLine(), new LinearLayout.LayoutParams(
                0, dp(1), 1f));

        ImageView icon = new ImageView(this);
        icon.setImageResource(R.drawable.ic_compact);
        icon.setColorFilter(Palette.sub);
        LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(dp(15), dp(15));
        ilp.leftMargin = dp(10);
        row.addView(icon, ilp);

        TextView label = new TextView(this);
        label.setText(text == null || text.trim().isEmpty() ? "已压缩上下文" : text);
        label.setTextSize(11);
        label.setTextColor(Palette.sub);
        label.setPadding(dp(6), 0, dp(10), 0);
        row.addView(label);
        row.addView(dividerLine(), new LinearLayout.LayoutParams(
                0, dp(1), 1f));
        return row;
    }

    private View dividerLine() {
        View v = new View(this);
        v.setBackgroundColor(Palette.divider);
        return v;
    }

    private View bubble(ChatSession.Msg m) {
        if ("think".equals(m.role) || "step".equals(m.role)) {
            return stepRow(m);
        }
        if ("tasks".equals(m.role)) {
            return tasksCard(m);
        }
        if ("ask".equals(m.role)) {
            return askCard(m);
        }
        if ("compact".equals(m.role)) {
            return compactDivider(m.text);
        }
        if ("output".equals(m.role)) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setPadding(0, dp(3), 0, dp(3));
            row.addView(codePanel("输出", m.text), new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            return row;
        }
        if ("assistant".equals(m.role) && m.text.contains("```")) {
            return formattedAssistant(m.text);
        }
        if ("user".equals(m.role) && !m.images.isEmpty()) {
            return userImageBubble(m);
        }
        TextView tv = new TextView(this);
        tv.setText(m.text);
        tv.setTextSize(14);
        tv.setTextIsSelectable(true);
        int pad = dp(12);
        tv.setPadding(pad, pad, pad, pad);
        tv.setMaxWidth((int) (getResources().getDisplayMetrics().widthPixels * 0.86f));
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(14));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(3), 0, dp(3));
        switch (m.role) {
            case "user":
                bg.setCornerRadii(new float[]{dp(16), dp(16), dp(16), dp(16),
                        dp(4), dp(16), dp(16), dp(16)});
                bg.setColor(Palette.accent);
                tv.setTextColor(0xFFFFFFFF);
                row.setGravity(Gravity.END);
                break;
            case "command":
                bg.setCornerRadius(dp(14));
                bg.setColor(Palette.card);
                tv.setTextColor(Palette.accent);
                tv.setTypeface(Typeface.MONOSPACE);
                tv.setTextSize(12);
                break;
            case "output":
                bg.setCornerRadius(dp(14));
                bg.setColor(Palette.codeBg);
                tv.setTextColor(Palette.codeText);
                tv.setTypeface(Typeface.MONOSPACE);
                tv.setTextSize(12);
                break;
            case "error":
                bg.setCornerRadius(dp(14));
                bg.setColor(Palette.errorBg);
                tv.setTextColor(Palette.errorText);
                break;
            case "info":
                tv.setTextColor(Palette.sub);
                tv.setTextSize(12);
                tv.setGravity(Gravity.CENTER);
                row.setGravity(Gravity.CENTER);
                break;
            default: // assistant
                bg.setCornerRadii(new float[]{dp(16), dp(16), dp(16), dp(16),
                        dp(16), dp(16), dp(4), dp(16)});
                bg.setColor(Palette.bubbleAi);
                tv.setTextColor(Palette.text);
                tv.setText(mdRich(m.text));
                break;
        }
        if (!"info".equals(m.role)) {
            if (!"user".equals(m.role)) bg.setStroke(dp(1), Palette.divider);
            tv.setBackground(bg);
        }
        if ("user".equals(m.role) || "assistant".equals(m.role)) {
            tv.setOnLongClickListener(v -> {
                showMessageActions(m);
                return true;
            });
        }
        row.addView(tv, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        // 消息层次：助手气泡上方加「助手」小标签（用户消息不显示「你」）
        if ("assistant".equals(m.role)) {
            LinearLayout messageBlock = new LinearLayout(this);
            messageBlock.setOrientation(LinearLayout.VERTICAL);
            messageBlock.setGravity(Gravity.START);
            TextView role = new TextView(this);
            role.setText("助手");
            role.setTextColor(Palette.sub);
            role.setTextSize(10);
            role.setTypeface(Typeface.DEFAULT_BOLD);
            role.setPadding(dp(4), 0, dp(4), dp(2));
            messageBlock.addView(role, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            messageBlock.addView(row, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
            messageBlock.addView(messageActionBar(m));
            return messageBlock;
        }
        return row;
    }

    /** 消息操作栏：复制（左）、编辑并重新发送、从此处创建分支、添加回复到任务。 */
    private LinearLayout messageActionBar(ChatSession.Msg m) {
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(0, dp(2), 0, 0);
        bar.setAlpha(0.8f);
        int tin = Palette.sub;
        ImageButton copy = iconButton(R.drawable.ic_copy, tin);
        copy.setContentDescription("复制");
        copy.setPadding(dp(4), dp(4), dp(4), dp(4));
        copy.setOnClickListener(v -> copyToClipboard(m.text, "复制"));
        bar.addView(copy, new LinearLayout.LayoutParams(dp(26), dp(26)));

        ImageButton edit = iconButton(R.drawable.ic_edit, tin);
        edit.setContentDescription("编辑并重新发送");
        edit.setPadding(dp(4), dp(4), dp(4), dp(4));
        edit.setOnClickListener(v -> editAndResend(m));
        bar.addView(edit, new LinearLayout.LayoutParams(dp(26), dp(26)));

        ImageButton branch = iconButton(R.drawable.ic_branch, tin);
        branch.setContentDescription("从此处创建新的分支任务");
        branch.setPadding(dp(4), dp(4), dp(4), dp(4));
        branch.setOnClickListener(v -> branchFrom(m));
        bar.addView(branch, new LinearLayout.LayoutParams(dp(26), dp(26)));

        ImageButton task = iconButton(R.drawable.ic_plan, tin);
        task.setContentDescription("添加回复到任务");
        task.setPadding(dp(4), dp(4), dp(4), dp(4));
        task.setOnClickListener(v -> addReplyToTask(m));
        bar.addView(task, new LinearLayout.LayoutParams(dp(26), dp(26)));
        return bar;
    }

    /** 编辑并重新发送：把这条回复之前的用户消息放回输入框，截断后续内容后重新发起。 */
    private void editAndResend(ChatSession.Msg m) {
        if (currentChat == null) return;
        int idx = currentChat.messages.lastIndexOf(m);
        int userIdx = -1;
        for (int i = idx; i >= 0; i--) {
            if ("user".equals(currentChat.messages.get(i).role)) {
                userIdx = i;
                break;
            }
        }
        if (userIdx < 0) {
            // 回复之前没有用户消息：只把文字放回输入框
            input.setText(m.text);
            input.requestFocus();
            return;
        }
        ChatSession.Msg userMsg = currentChat.messages.get(userIdx);
        if (busy) {
            Toast.makeText(this, "任务运行中，先停止再编辑重发", Toast.LENGTH_SHORT).show();
            return;
        }
        String text = userMsg.text;
        while (currentChat.messages.size() > userIdx) {
            currentChat.messages.remove(currentChat.messages.size() - 1);
        }
        // 协议历史截断到最后一条 user 之前
        synchronized (ChatStore.LOCK) {
            JSONArray kept = new JSONArray();
            int histUser = -1;
            for (int i = currentChat.history.length() - 1; i >= 0; i--) {
                JSONObject o = currentChat.history.optJSONObject(i);
                if (o != null && "user".equals(o.optString("role"))) {
                    histUser = i;
                    break;
                }
            }
            for (int i = 0; i < histUser; i++) kept.put(currentChat.history.opt(i));
            currentChat.clearHistory();
            for (int i = 0; i < kept.length(); i++) currentChat.history.put(kept.opt(i));
        }
        input.setText(text);
        input.requestFocus();
        if (!text.trim().isEmpty()) onSend();
        saveSessions();
    }

    /** 从此处创建分支：复制当前会话到该消息为止，切到新会话继续。 */
    private void branchFrom(ChatSession.Msg m) {
        if (currentChat == null) return;
        int idx = currentChat.messages.indexOf(m);
        if (idx < 0) return;
        ChatSession branch = new ChatSession((currentChat.name == null ? "会话" : currentChat.name)
                + "·分支");
        JSONArray hist = new JSONArray();
        for (int i = 0; i <= idx; i++) {
            ChatSession.Msg src = currentChat.messages.get(i);
            ChatSession.Msg cp = new ChatSession.Msg(src.role, src.text, src.detail, src.kind);
            cp.completed = src.completed;
            cp.images.addAll(src.images);
            branch.messages.add(cp);
            if ("user".equals(src.role) || "assistant".equals(src.role)) {
                try {
                    hist.put(new JSONObject().put("role", src.role).put("content", src.text));
                } catch (JSONException ignored) {
                }
            }
        }
        for (int i = 0; i < hist.length(); i++) branch.history.put(hist.opt(i));
        chatSessions.add(branch);
        currentChat = branch;
        chatCounter = Math.max(chatCounter, chatSessions.size());
        renderMessages();
        refreshSessionList();
        saveSessions();
        Toast.makeText(this, "已创建分支会话", Toast.LENGTH_SHORT).show();
    }

    /** 添加回复到任务：把这条回复追加到最近的任务卡片（没有则新建）。 */
    private void addReplyToTask(ChatSession.Msg m) {
        if (currentChat == null) return;
        ChatSession.Msg card = null;
        for (int i = currentChat.messages.size() - 1; i >= 0; i--) {
            if ("tasks".equals(currentChat.messages.get(i).role)) {
                card = currentChat.messages.get(i);
                break;
            }
        }
        if (card == null) {
            card = new ChatSession.Msg("tasks", "");
            currentChat.add(card);
        }
        String line = previewLine(m.text);
        card.tasks.add(new ChatSession.Msg.TaskItem("回复：" + line, "done"));
        renderMessages();
        saveSessions();
        Toast.makeText(this, "已添加到任务", Toast.LENGTH_SHORT).show();
    }

    /** 圆角纯色底（工具按钮 / 胶囊标签用）。 */
    private GradientDrawable roundBg(int color, float radius) {
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(color);
        bg.setCornerRadius(radius);
        return bg;
    }

    /** 消息长按：复制 / 引用 / （最后一条助手回复）重新生成。 */
    private void showMessageActions(ChatSession.Msg m) {
        List<String> items = new ArrayList<>();
        items.add("复制全文");
        items.add("引用到输入框");
        boolean canRegen = "assistant".equals(m.role)
                && currentChat != null && !busy
                && currentChat.messages.lastIndexOf(m) >= 0
                && currentChat.messages.lastIndexOf(m) == lastAssistantIndex();
        if (canRegen) items.add("↻ 重新生成");
        new AlertDialog.Builder(this)
                .setTitle(previewLine(m.text))
                .setItems(items.toArray(new String[0]), (d, which) -> {
                    String it = items.get(which);
                    if (it.startsWith("复制")) {
                        copyToClipboard(m.text, null);
                    } else if (it.startsWith("引用")) {
                        insertAtCursor("> " + cap(m.text.replace("\n", "\n> "), 600) + "\n\n");
                        input.requestFocus();
                    } else if (it.startsWith("↻")) {
                        regenerateLast();
                    }
                })
                .show();
    }

    private int lastAssistantIndex() {
        if (currentChat == null) return -1;
        for (int i = currentChat.messages.size() - 1; i >= 0; i--) {
            if ("assistant".equals(currentChat.messages.get(i).role)) return i;
        }
        return -1;
    }

    /** ``` 代码围栏按等宽块渲染，其余按普通文本。 */
    private View formattedAssistant(String text) {
        int pad = dp(10);
        int screen = getResources().getDisplayMetrics().widthPixels;
        int maxBubble = (int) (screen * 0.86f);

        List<String[]> segs = new ArrayList<>();
        StringBuilder buf = new StringBuilder();
        boolean inCode = false;
        for (String line : text.split("\n", -1)) {
            if (line.startsWith("```")) {
                segs.add(new String[]{inCode ? "code" : "text", buf.toString().trim()});
                buf.setLength(0);
                inCode = !inCode;
            } else {
                buf.append(line).append('\n');
            }
        }
        segs.add(new String[]{inCode ? "code" : "text", buf.toString().trim()});

        // wrap_content + setMaxWidth 的 TextView 在多行测量上会算错高度，
        // 这里先量出最宽一行，给气泡一个确定宽度，子 TextView 再用 MATCH_PARENT。
        float desired = 0;
        for (String[] seg : segs) {
            if (seg[1].isEmpty()) continue;
            float w = measureWidestLine(seg[1], "code".equals(seg[0]));
            if ("code".equals(seg[0])) w += dp(16);
            desired = Math.max(desired, w);
        }
        int width = (int) Math.min(maxBubble, Math.max(dp(140), desired + pad * 2));

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.bubbleAi);
        bg.setCornerRadii(new float[]{dp(16), dp(16), dp(16), dp(16),
                dp(16), dp(16), dp(4), dp(16)});
        col.setBackground(bg);
        col.setPadding(pad, pad, pad, pad);

        for (String[] seg : segs) {
            if (seg[1].isEmpty()) continue;
            boolean code = "code".equals(seg[0]);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = col.getChildCount() > 0 ? dp(6) : 0;
            if (code) {
                col.addView(codePanel("代码块", seg[1]), lp);
            } else {
                TextView tv = new TextView(this);
                tv.setText(mdRich(seg[1]));
                tv.setTextSize(14);
                tv.setTextColor(Palette.text);
                tv.setTextIsSelectable(true);
                col.addView(tv, lp);
            }
        }

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(3), 0, dp(3));
        row.addView(col, new LinearLayout.LayoutParams(
                width, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    /**
     * 轻量 Markdown 渲染：标题、无序/有序列表、引用、分隔线，
     * 行内 **加粗** 与 `行内代码`。不追求完整 md，够聊天场景用。
     */
    private CharSequence mdRich(String text) {
        android.text.SpannableStringBuilder out = new android.text.SpannableStringBuilder();
        String[] lines = text.split("\n", -1);
        for (int li = 0; li < lines.length; li++) {
            String trimmed = lines[li].trim();
            if (trimmed.isEmpty()) {
                out.append('\n');
                continue;
            }
            int start = out.length();
            if (trimmed.matches("^#{1,6}\\s+.+$")) {
                out.append(trimmed.replaceFirst("^#{1,6}\\s+", ""));
                out.setSpan(new android.text.style.StyleSpan(Typeface.BOLD),
                        start, out.length(), 0);
                out.setSpan(new android.text.style.RelativeSizeSpan(1.14f),
                        start, out.length(), 0);
            } else if (trimmed.matches("^[-*+]\\s+.+$")) {
                out.append("•  ");
                out.append(mdInline(trimmed.substring(2)));
            } else if (trimmed.startsWith(">") && trimmed.length() > 1) {
                out.append("▎ ");
                out.append(mdInline(trimmed.replaceFirst("^>\\s?", "")));
                out.setSpan(new android.text.style.ForegroundColorSpan(Palette.sub2),
                        start, out.length(), 0);
            } else if (trimmed.matches("^(-{3,}|[*]{3,})\\s*$")) {
                out.append("─────────");
                out.setSpan(new android.text.style.ForegroundColorSpan(Palette.sub),
                        start, out.length(), 0);
            } else {
                out.append(mdInline(lines[li]));
            }
            if (li < lines.length - 1) out.append('\n');
        }
        return out;
    }

    private static final java.util.regex.Pattern MD_INLINE =
            java.util.regex.Pattern.compile("\\*\\*(.+?)\\*\\*|`([^`\\n]+)`");

    private CharSequence mdInline(String line) {
        android.text.SpannableStringBuilder sb = new android.text.SpannableStringBuilder();
        java.util.regex.Matcher m = MD_INLINE.matcher(line);
        int pos = 0;
        while (m.find()) {
            sb.append(line, pos, m.start());
            int s = sb.length();
            if (m.group(1) != null) {
                sb.append(m.group(1));
                sb.setSpan(new android.text.style.StyleSpan(Typeface.BOLD),
                        s, sb.length(), 0);
            } else {
                sb.append(m.group(2));
                sb.setSpan(new android.text.style.TypefaceSpan("monospace"),
                        s, sb.length(), 0);
                sb.setSpan(new android.text.style.BackgroundColorSpan(Palette.codeBg),
                        s, sb.length(), 0);
            }
            pos = m.end();
        }
        if (pos < line.length()) sb.append(line, pos, line.length());
        return sb;
    }

    private float measureWidestLine(String text, boolean code) {
        android.graphics.Paint p = new android.graphics.Paint();
        if (code) {
            p.setTypeface(Typeface.MONOSPACE);
            p.setTextSize(getResources().getDisplayMetrics().scaledDensity * 12f);
        } else {
            p.setTextSize(getResources().getDisplayMetrics().scaledDensity * 14f);
        }
        float w = 0;
        for (String line : text.split("\n")) {
            w = Math.max(w, p.measureText(line));
        }
        return w;
    }

    /** 流式输出就地更新的气泡；首次增量时创建。 */
    private void updateLiveBubble(String partial) {
        if (partial == null || partial.isEmpty()) return;
        livePartial = partial;
        removePending();
        if (liveText == null) {
            liveText = new TextView(this);
            liveText.setTextSize(14);
            liveText.setTextColor(Palette.text);
            liveText.setTextIsSelectable(true);
            int pad = dp(10);
            liveText.setPadding(pad, pad, pad, pad);
            liveText.setMaxWidth((int) (getResources().getDisplayMetrics().widthPixels * 0.86f));
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.bubbleAi);
            bg.setCornerRadii(new float[]{dp(16), dp(16), dp(16), dp(16),
                    dp(16), dp(16), dp(4), dp(16)});
            liveText.setBackground(bg);
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setPadding(0, dp(3), 0, dp(3));
            row.addView(liveText);
            liveRow = row;
            messageList.addView(liveRow);
        }
        liveText.setText(partial + " ▌");
        scrollBottom();
    }

    private void clearLive() {
        if (liveRow != null) {
            messageList.removeView(liveRow);
            liveRow = null;
            liveText = null;
        }
    }

    /** 可折叠的思考 / 工具步骤行：step 带任务状态（○ 进行中 / ✓ 完成+划线）。 */
    private View stepRow(ChatSession.Msg m) {
        return stepRow(m, false);
    }

    private View stepRow(ChatSession.Msg m, boolean openDetail) {
        boolean isThink = "think".equals(m.role);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadius(dp(10));
        bg.setStroke(dp(1), Palette.divider);
        col.setBackground(bg);
        int pad = dp(8);
        col.setPadding(pad, pad, pad, pad);

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        boolean isMcp = "mcp".equals(m.kind);
        boolean isStep = "step".equals(m.role);
        // 老会话里存的是原始命令：渲染时按动作归类（读取文件/编辑文件/执行命令…）
        String effKind = m.kind == null ? "" : m.kind;
        String stepTitle = m.text;
        boolean shellStep = isStep && ("run".equals(effKind) || effKind.isEmpty()
                || "read".equals(effKind) || "edit".equals(effKind)
                || "list".equals(effKind) || "search".equals(effKind)
                || "command".equals(effKind));
        if (shellStep) {
            String raw = m.text == null ? "" : m.text.trim();
            String[] d = GoAgent.displayForCommand(raw);
            stepTitle = d[0];
            effKind = d[1];
        } else if ("mcp".equals(effKind) && m.text != null && m.text.startsWith("mcp__")) {
            String[] p = m.text.trim().split("__");
            stepTitle = "MCP " + (p.length >= 3 ? p[p.length - 1] : m.text.substring(5));
            effKind = "mcp";
        }
        // 动作图标：每个动作一类图标；完成时右下角加小绿勾
        if (isThink) {
            android.widget.ImageView icon = new android.widget.ImageView(this);
            icon.setImageResource(R.drawable.ic_spark);
            icon.setColorFilter(Palette.think);
            header.addView(icon, new LinearLayout.LayoutParams(dp(16), dp(16)));
        } else if (isStep) {
            int res = R.drawable.ic_terminal;
            int tint = Palette.run;
            switch (effKind) {
                case "read":   res = R.drawable.ic_file; tint = Palette.accent; break;
                case "list":   res = R.drawable.ic_folder; tint = Palette.sub2; break;
                case "edit":   res = R.drawable.ic_edit; tint = Palette.toolIcon; break;
                case "search": res = R.drawable.ic_search; tint = Palette.accent; break;
                case "web":    res = R.drawable.ic_web; tint = Palette.think; break;
                case "device": res = R.drawable.ic_phone; tint = Palette.accent; break;
                case "image":  res = R.drawable.ic_image; tint = Palette.think; break;
                case "memory": res = R.drawable.ic_memory; tint = Palette.sub2; break;
                case "agent":  res = R.drawable.ic_chat; tint = Palette.accent; break;
                case "task":   res = R.drawable.ic_plan; tint = Palette.cMsgs; break;
                case "taskout": res = R.drawable.ic_file; tint = Palette.run; break;
                case "skill":  res = R.drawable.ic_spark; tint = Palette.think; break;
                case "mcp":    res = R.drawable.ic_tool; tint = Palette.toolIcon; break;
                default:       res = R.drawable.ic_terminal; tint = Palette.run; break;
            }
            FrameLayout iconBox = new FrameLayout(this);
            android.widget.ImageView icon = new android.widget.ImageView(this);
            icon.setImageResource(res);
            icon.setColorFilter(tint);
            iconBox.addView(icon, new FrameLayout.LayoutParams(dp(16), dp(16)));
            if (m.completed) {
                TextView check = new TextView(this);
                check.setText("✓");
                check.setTextSize(7);
                check.setTextColor(0xFFFFFFFF);
                check.setGravity(Gravity.CENTER);
                check.setTypeface(Typeface.DEFAULT_BOLD);
                GradientDrawable doneBg = new GradientDrawable();
                doneBg.setShape(GradientDrawable.OVAL);
                doneBg.setColor(Palette.run);
                check.setBackground(doneBg);
                FrameLayout.LayoutParams clp = new FrameLayout.LayoutParams(dp(10), dp(10),
                        Gravity.BOTTOM | Gravity.END);
                iconBox.addView(check, clp);
            }
            header.addView(iconBox, new LinearLayout.LayoutParams(dp(20), dp(20)));
        } else {
            android.widget.ImageView icon = new android.widget.ImageView(this);
            icon.setImageResource(isMcp ? R.drawable.ic_tool : R.drawable.ic_terminal);
            icon.setColorFilter(isMcp ? Palette.toolIcon : Palette.run);
            header.addView(icon, new LinearLayout.LayoutParams(dp(16), dp(16)));
        }

        // 标题：think 开启翻译且有译文时显示译文；step 完成后划线变灰
        ModelPrefs.Profile prof = ModelPrefs.load(this);
        boolean showTranslated = isThink && prof.translateThinking
                && m.detail != null && !m.detail.trim().isEmpty()
                && !m.detail.trim().equals(m.text.trim());
        String titleText = previewLine(showTranslated ? m.detail
                : (isStep ? stepTitle : m.text))
                + (isStep && !m.completed ? "  · 执行中…" : "");
        TextView title = new TextView(this);
        title.setText(titleText);
        title.setTextSize(12);
        if (isStep && m.completed) {
            title.setTextColor(Palette.sub);
        } else {
            title.setTextColor(isStep && !m.completed ? Palette.accent : Palette.icon);
            if (isStep && !m.completed) {
                title.setTypeface(Typeface.DEFAULT_BOLD);
            }
        }
        title.setSingleLine(true);
        title.setEllipsize(android.text.TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        tlp.leftMargin = dp(8);
        header.addView(title, tlp);

        TextView chev = new TextView(this);
        chev.setText("▸");
        chev.setTextSize(11);
        chev.setTextColor(Palette.sub);
        chev.setPadding(dp(6), 0, 0, 0);
        header.addView(chev);

        String detailText = m.detail != null && !m.detail.isEmpty()
                ? m.detail : (isThink ? m.text : "（执行中…）");
        col.addView(header);

        // 展开内容懒构建：折叠时不创建长文本视图，避免运行中每次都把大段输出塞进主线程
        View cmdPanel = null;
        boolean fileKind = isStep && ("read".equals(effKind) || "edit".equals(effKind));
        // 读取/编辑文件不显示「命令」面板（只显示文件内容卡片）
        if (isStep && shellStep && !fileKind && m.text != null && !m.text.trim().isEmpty()) {
            cmdPanel = codePanel("命令", m.text);
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.topMargin = dp(6);
            col.addView(cmdPanel, clp);
        }
        // 读取/编辑文件：内容卡片直接作为动作正文（与 Qoder 一致），不显示命令面板
        View fileCard = null;
        if (fileKind && m.detail != null && !m.detail.isEmpty()
                && !m.detail.startsWith("（执行中")) {
            String path = GoAgent.pathForCommand(m.text);
            fileCard = filePanel(path.isEmpty() ? stepTitle : path, m.detail);
            LinearLayout.LayoutParams flp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            flp.topMargin = dp(6);
            col.addView(fileCard, flp);
        }
        FrameLayout detailSlot = new FrameLayout(this);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(6);
        col.addView(detailSlot, dlp);
        detailSlot.setVisibility(View.GONE);

        final boolean detailed = AppPrefs.stepDetail(this);
        final boolean hasBody = isThink || detailed || cmdPanel != null || fileCard != null;
        final View cmdFinal = cmdPanel;
        final View fileFinal = fileCard;
        final boolean[] expanded = {openDetail};
        final boolean[] detailBuilt = {false};
        final Runnable apply = () -> {
            if (cmdFinal != null) {
                cmdFinal.setVisibility(expanded[0] ? View.VISIBLE : View.GONE);
            }
            if (fileFinal != null) {
                fileFinal.setVisibility(expanded[0] ? View.VISIBLE : View.GONE);
            }
            // 读取/编辑文件卡片本身就是正文，不再重复显示「输出」面板
            boolean showOut = expanded[0] && (isThink || detailed) && fileFinal == null;
            if (showOut && !detailBuilt[0]) {
                detailBuilt[0] = true;
                detailSlot.addView(codePanel(isThink ? "思考" : "输出", detailText),
                        new FrameLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT,
                                ViewGroup.LayoutParams.WRAP_CONTENT));
            }
            detailSlot.setVisibility(showOut ? View.VISIBLE : View.GONE);
            chev.setText(expanded[0] ? "▾" : "▸");
        };
        if (hasBody) {
            apply.run();
            header.setOnClickListener(v -> {
                expanded[0] = !expanded[0];
                apply.run();
            });
        } else {
            chev.setVisibility(View.GONE);
            detailSlot.setVisibility(View.GONE);
        }

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(3), 0, dp(3));
        row.addView(col, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    /** 思考链流式行：先显示预览，回合结束后固化为可展开的 think 消息。 */
    private void updateThinkBubble(String partial) {
        reasoningBuf = partial;
        removePending();
        if (liveThinkRow == null) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(8), dp(7), dp(8), dp(7));
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.card);
            bg.setCornerRadius(dp(8));
            row.setBackground(bg);

            android.widget.ImageView thinkIcon = new android.widget.ImageView(this);
            thinkIcon.setImageResource(R.drawable.ic_spark);
            thinkIcon.setColorFilter(Palette.think);
            row.addView(thinkIcon, new LinearLayout.LayoutParams(dp(16), dp(16)));

            liveThinkTitle = new TextView(this);
            liveThinkTitle.setTextSize(12);
            liveThinkTitle.setTextColor(Palette.icon);
            liveThinkTitle.setSingleLine(true);
            liveThinkTitle.setEllipsize(android.text.TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            tlp.leftMargin = dp(8);
            row.addView(liveThinkTitle, tlp);

            liveThinkRow = row;
            messageList.addView(row, new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        }
        liveThinkTitle.setText(previewLine(partial) + " …");
        scrollBottom();
    }

    private void clearThinkLive() {
        if (liveThinkRow != null) {
            messageList.removeView(liveThinkRow);
            liveThinkRow = null;
            liveThinkTitle = null;
        }
    }

    /** 把累计的思考链落到会话里（一条可展开的 think 消息，可选异步翻译）。 */
    private void finalizeThink(ChatSession s) {
        String text = reasoningBuf;
        reasoningBuf = null;
        clearThinkLive();
        if (text != null && !text.trim().isEmpty()) {
            ChatSession.Msg msg = new ChatSession.Msg("think", text.trim(), text.trim(), "think");
            s.add(msg);
            ModelPrefs.Profile profile = ModelPrefs.load(this);
            if (profile.translateThinking) {
                worker.execute(() -> {
                    String translated = translateThinking(profile, text.trim());
                    if (translated != null && !translated.trim().isEmpty()) {
                        ui.post(() -> {
                            msg.detail = translated.trim();
                            saveSessions();
                            if (s == currentChat) renderMessages();
                        });
                    }
                });
            }
        }
    }

    /** 用翻译模型把思考链翻成中文；失败返回 null（保留原文）。 */
    private String translateThinking(ModelPrefs.Profile profile, String source) {
        try {
            String base = profile.baseUrl.replaceAll("/+$", "");
            if (base.endsWith("/chat/completions")) {
                base = base.substring(0, base.length() - "/chat/completions".length());
            }
            HttpURLConnection c = (HttpURLConnection)
                    new URL(base + "/chat/completions").openConnection();
            c.setConnectTimeout(12000);
            c.setReadTimeout(30000);
            c.setDoOutput(true);
            c.setRequestMethod("POST");
            c.setRequestProperty("Content-Type", "application/json");
            List<String> keys = profile.keyList();
            if (!keys.isEmpty()) {
                int idx = Math.max(0, Math.min(AppPrefs.keyIndex(this), keys.size() - 1));
                c.setRequestProperty("Authorization", "Bearer " + keys.get(idx));
            }
            String model = profile.thinkingModel.trim();
            if (model.isEmpty()) model = ModelPrefs.currentId(profile);
            JSONArray messages = new JSONArray()
                    .put(new JSONObject().put("role", "system").put("content",
                            "将下面的 AI 思考过程准确翻译成简体中文。只输出译文,不要解释,不要添加内容。"))
                    .put(new JSONObject().put("role", "user").put("content", source));
            JSONObject body = new JSONObject()
                    .put("model", model)
                    .put("messages", messages)
                    .put("stream", false);
            c.getOutputStream().write(body.toString().getBytes(StandardCharsets.UTF_8));
            c.getOutputStream().close();
            int code = c.getResponseCode();
            if (code != 200) {
                c.disconnect();
                return null;
            }
            BufferedReader r = new BufferedReader(
                    new InputStreamReader(c.getInputStream(), StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder();
            char[] buf = new char[4096];
            int n;
            while ((n = r.read(buf)) >= 0) sb.append(buf, 0, n);
            r.close();
            c.disconnect();
            JSONObject root = new JSONObject(sb.toString());
            JSONArray choices = root.optJSONArray("choices");
            if (choices == null || choices.length() == 0) return null;
            JSONObject message = choices.optJSONObject(0).optJSONObject("message");
            if (message == null) return null;
            return GoAgent.firstText(message);
        } catch (Exception e) {
            return null;
        }
    }

    private static String previewLine(String text) {
        String s = text.replaceAll("\\s+", " ").trim();
        return s.length() > 90 ? s.substring(0, 90) + "…" : s;
    }

    /** 可复制 / 可插入输入框的代码组件（仿 md 代码块）。 */
    private View codePanel(String title, String code) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.codeBg);
        bg.setCornerRadius(dp(10));
        col.setBackground(bg);
        int pad = dp(8);
        col.setPadding(pad, dp(6), pad, pad);

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView label = new TextView(this);
        label.setText(title);
        label.setTextSize(11);
        label.setTextColor(Palette.sub);
        head.addView(label, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        ImageButton ins = iconButton(R.drawable.ic_insert, Palette.sub2);
        ins.setOnClickListener(v -> {
            insertAtCursor(cap(code, 20000) + "\n");
            input.requestFocus();
        });
        head.addView(ins, new LinearLayout.LayoutParams(dp(30), dp(30)));
        ImageButton cp = iconButton(R.drawable.ic_copy, Palette.sub2);
        cp.setOnClickListener(v -> copyToClipboard(code, title));
        head.addView(cp, new LinearLayout.LayoutParams(dp(30), dp(30)));
        col.addView(head);

        TextView body = new TextView(this);
        body.setText(cap(code, 6000));
        body.setTextSize(11);
        body.setTypeface(Typeface.MONOSPACE);
        body.setTextColor(Palette.codeText);
        body.setTextIsSelectable(true);
        body.setPadding(0, dp(4), 0, 0);
        col.addView(body);
        return col;
    }

    /** 文件内容卡片（读取/编辑）：行号 + 「显示 a / b 行」，中间折叠，点击展开。 */
    private View filePanel(String path, String code) {
        final String[] lines = (code == null ? "" : code).split("\n", -1);
        final int total = lines.length;
        final int headN = Math.min(40, total);
        final int tailN = total > headN + 20 ? 8 : 0;

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.codeBg);
        bg.setCornerRadius(dp(10));
        col.setBackground(bg);
        int pad = dp(8);
        col.setPadding(pad, dp(6), pad, pad);

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView label = new TextView(this);
        label.setText(langOf(path) + "  " + path);
        label.setTextSize(11);
        label.setTextColor(Palette.accent);
        label.setSingleLine(true);
        label.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
        head.addView(label, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        TextView shown = new TextView(this);
        shown.setTextSize(10);
        shown.setTextColor(Palette.sub);
        shown.setPadding(dp(6), 0, dp(6), 0);
        final ImageButton expand = iconButton(R.drawable.ic_arrow_down, Palette.sub2);
        head.addView(shown);
        head.addView(expand, new LinearLayout.LayoutParams(dp(26), dp(26)));
        col.addView(head);

        final TextView body = new TextView(this);
        body.setTextSize(11);
        body.setTypeface(Typeface.MONOSPACE);
        body.setTextColor(Palette.codeText);
        body.setTextIsSelectable(true);
        body.setPadding(0, dp(4), 0, 0);
        col.addView(body);

        final TextView fold = new TextView(this);
        fold.setTextSize(11);
        fold.setTextColor(Palette.accent);
        fold.setGravity(Gravity.CENTER);
        fold.setPadding(dp(8), dp(5), dp(8), dp(5));
        GradientDrawable foldBg = new GradientDrawable();
        foldBg.setColor(Palette.light ? 0x142F6BFF : 0x223B82F6);
        foldBg.setCornerRadius(dp(8));
        fold.setBackground(foldBg);
        fold.setVisibility(View.GONE);
        LinearLayout.LayoutParams foldLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        foldLp.topMargin = dp(4);
        col.addView(fold, foldLp);

        final int[] state = {0};  // 0=折叠 1=展开
        final Runnable apply = () -> {
            boolean full = state[0] == 1;
            int shownN = full ? Math.min(total, 800) : headN + tailN;
            StringBuilder sb = new StringBuilder();
            int shownLines = 0;
            if (full) {
                int limit = Math.min(total, 800);
                for (int i = 0; i < limit; i++) {
                    sb.append(String.format("%6d  ", i + 1)).append(lines[i]).append('\n');
                }
                shownLines = limit;
                fold.setVisibility(View.VISIBLE);
                fold.setText(total > 800
                        ? "… 其余 " + (total - 800) + " 行未显示 · 点击收起"
                        : "点击收起");
            } else {
                for (int i = 0; i < headN; i++) {
                    sb.append(String.format("%6d  ", i + 1)).append(lines[i]).append('\n');
                }
                shownLines = headN;
                if (tailN > 0) {
                    fold.setVisibility(View.VISIBLE);
                    fold.setText("… 其余 " + (total - headN - tailN) + " 行（点击展开）");
                    for (int i = total - tailN; i < total; i++) {
                        sb.append(String.format("%6d  ", i + 1)).append(lines[i]).append('\n');
                    }
                    shownLines += tailN;
                } else {
                    fold.setVisibility(View.GONE);
                }
            }
            body.setText(cap(sb.toString(), 60000));
            shown.setText("显示 " + shownLines + " / " + total + " 行");
            expand.setImageResource(full ? R.drawable.ic_arrow_up : R.drawable.ic_arrow_down);
        };
        apply.run();
        View.OnClickListener toggle = v -> {
            state[0] = state[0] == 1 ? 0 : 1;
            apply.run();
        };
        body.setOnClickListener(toggle);
        fold.setOnClickListener(toggle);
        expand.setOnClickListener(toggle);
        return col;
    }

    /** 文件名 → 语言标签（卡片标题用）。 */
    private static String langOf(String path) {
        String p = path == null ? "" : path.toLowerCase(java.util.Locale.ROOT);
        int dot = p.lastIndexOf('.');
        String ext = dot >= 0 ? p.substring(dot + 1) : "";
        switch (ext) {
            case "java": return "java";
            case "kt": case "kts": return "kotlin";
            case "gradle": return "groovy";
            case "xml": return "xml";
            case "json": return "json";
            case "sh": case "bash": return "bash";
            case "py": return "python";
            case "go": return "go";
            case "js": case "mjs": return "javascript";
            case "ts": case "tsx": return "typescript";
            case "c": case "h": return "c";
            case "cpp": case "cc": case "hpp": return "c++";
            case "md": return "markdown";
            case "txt": case "log": return "text";
            case "t": return "tiecode";
            default: return ext.isEmpty() ? "文件" : ext;
        }
    }

    private void copyToClipboard(String text, String label) {
        try {
            android.content.ClipboardManager cm = (android.content.ClipboardManager)
                    getSystemService(CLIPBOARD_SERVICE);
            if (cm != null) {
                cm.setPrimaryClip(android.content.ClipData.newPlainText("bocode", text));
            }
            Toast.makeText(this, "已复制" + (label == null || label.isEmpty()
                    ? "" : "（" + label + "）"), Toast.LENGTH_SHORT).show();
        } catch (Throwable t) {
            Toast.makeText(this, "复制失败", Toast.LENGTH_SHORT).show();
        }
    }

    /** 连续多次工具调用折叠成「执行工具 N 次」分组。 */
    private View toolGroup(List<ChatSession.Msg> steps, int n) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.group);
        bg.setCornerRadius(dp(10));
        bg.setStroke(dp(1), Palette.divider);
        col.setBackground(bg);
        int pad = dp(8);
        col.setPadding(pad, pad, pad, pad);

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(R.drawable.ic_tool);
        icon.setColorFilter(Palette.toolIcon);
        head.addView(icon, new LinearLayout.LayoutParams(dp(16), dp(16)));
        TextView label = new TextView(this);
        label.setText("执行工具 " + n + " 次");
        label.setTextSize(12);
        label.setTextColor(Palette.icon);
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        llp.leftMargin = dp(8);
        head.addView(label, llp);
        TextView chev = new TextView(this);
        chev.setText("▸");
        chev.setTextSize(11);
        chev.setTextColor(Palette.sub);
        head.addView(chev);

        LinearLayout children = new LinearLayout(this);
        children.setOrientation(LinearLayout.VERTICAL);
        boolean autoExpand = AppPrefs.autoExpandSteps(this);
        boolean detailed = AppPrefs.stepDetail(this);
        for (ChatSession.Msg s : steps) {
            children.addView(stepRow(s, detailed));
        }
        children.setVisibility(autoExpand ? View.VISIBLE : View.GONE);
        chev.setText(autoExpand ? "▾" : "▸");
        head.setOnClickListener(v -> {
            boolean show = children.getVisibility() != View.VISIBLE;
            children.setVisibility(show ? View.VISIBLE : View.GONE);
            chev.setText(show ? "▾" : "▸");
        });
        col.addView(head);
        col.addView(children);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(3), 0, dp(3));
        row.addView(col, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    /** 任务卡片：标题统计 + 逐项状态（✓已完成 / ●进行中 / ○待处理）。 */
    private View tasksCard(ChatSession.Msg m) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), Palette.divider);
        col.setBackground(bg);
        col.setPadding(dp(12), dp(10), dp(12), dp(10));

        int done = 0, doing = 0, pending = 0;
        for (ChatSession.Msg.TaskItem t : m.tasks) {
            if ("done".equals(t.status)) done++;
            else if ("doing".equals(t.status)) doing++;
            else pending++;
        }

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(R.drawable.ic_plan);
        icon.setColorFilter(Palette.accent);
        head.addView(icon, new LinearLayout.LayoutParams(dp(15), dp(15)));
        TextView label = new TextView(this);
        label.setText("任务");
        label.setTextSize(13);
        label.setTypeface(Typeface.DEFAULT_BOLD);
        label.setTextColor(Palette.text);
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        llp.leftMargin = dp(7);
        head.addView(label, llp);
        TextView counts = new TextView(this);
        counts.setTextSize(11);
        counts.setTextColor(Palette.sub);
        StringBuilder cb = new StringBuilder();
        if (done > 0) cb.append(done).append(" 已完成");
        if (doing > 0) cb.append(cb.length() > 0 ? " · " : "").append(doing).append(" 进行中");
        if (pending > 0) cb.append(cb.length() > 0 ? " · " : "").append(pending).append(" 待处理");
        counts.setText(cb.toString());
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.leftMargin = dp(8);
        head.addView(counts, clp);
        col.addView(head);

        for (ChatSession.Msg.TaskItem t : m.tasks) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            rlp.topMargin = dp(7);
            row.setPadding(dp(2), 0, 0, 0);

            TextView mark = new TextView(this);
            mark.setTextSize(10);
            mark.setGravity(Gravity.CENTER);
            mark.setTypeface(Typeface.DEFAULT_BOLD);
            GradientDrawable mb = new GradientDrawable();
            mb.setShape(GradientDrawable.OVAL);
            if ("done".equals(t.status)) {
                mb.setColor(Palette.run);
                mark.setText("✓");
                mark.setTextColor(0xFFFFFFFF);
            } else if ("doing".equals(t.status)) {
                mb.setColor(0x00000000);
                mb.setStroke(dp(2), Palette.accent);
                mark.setText("●");
                mark.setTextColor(Palette.accent);
                mark.setTextSize(8);
            } else {
                mb.setColor(0x00000000);
                mb.setStroke(dp(1), Palette.dotOff);
                mark.setText("");
            }
            mark.setBackground(mb);
            row.addView(mark, new LinearLayout.LayoutParams(dp(15), dp(15)));

            TextView title = new TextView(this);
            title.setText(t.title == null ? "" : t.title);
            title.setTextSize(13);
            title.setTextColor("done".equals(t.status) ? Palette.sub
                    : ("doing".equals(t.status) ? Palette.text : Palette.text2));
            LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            tlp.leftMargin = dp(8);
            title.setPadding(0, dp(2), 0, dp(2));
            row.addView(title, tlp);
            col.addView(row, rlp);
        }
        if (m.tasks.isEmpty()) {
            TextView empty = txt("（空任务清单）", 12, Palette.sub, false);
            empty.setPadding(0, dp(6), 0, 0);
            col.addView(empty);
        }

        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.HORIZONTAL);
        wrap.setPadding(0, dp(4), 0, dp(4));
        wrap.addView(col, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return wrap;
    }

    /** 询问卡片：编号方案 + 推荐徽标；点选后回填答案并高亮，模型继续执行。 */
    private View askCard(ChatSession.Msg m) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), m.askAnswer == null ? Palette.accent : Palette.divider);
        col.setBackground(bg);
        col.setPadding(dp(12), dp(10), dp(12), dp(10));

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(R.drawable.ic_help);
        icon.setColorFilter(Palette.accent);
        head.addView(icon, new LinearLayout.LayoutParams(dp(15), dp(15)));
        TextView q = new TextView(this);
        q.setText(m.question == null ? "" : m.question);
        q.setTextSize(14);
        q.setTypeface(Typeface.DEFAULT_BOLD);
        q.setTextColor(Palette.text);
        LinearLayout.LayoutParams qlp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        qlp.leftMargin = dp(7);
        head.addView(q, qlp);
        col.addView(head);

        final boolean answerable = m.askAnswer == null
                && pendingAsk == m && m == lastAskMsg();
        for (int i = 0; i < m.askOptions.size(); i++) {
            final ChatSession.Msg.AskOption o = m.askOptions.get(i);
            final boolean chosen = m.askAnswer != null && m.askAnswer.startsWith(o.label);
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.VERTICAL);
            GradientDrawable rb = new GradientDrawable();
            rb.setColor(chosen ? (Palette.light ? 0x122F6BFF : 0x223B82F6) : Palette.group);
            rb.setCornerRadius(dp(10));
            rb.setStroke(dp(chosen ? 2 : 1), chosen ? Palette.accent : Palette.divider);
            row.setBackground(rb);
            row.setPadding(dp(10), dp(8), dp(10), dp(8));
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            rlp.topMargin = dp(8);
            row.setAlpha(m.askAnswer != null && !chosen ? 0.45f : 1f);

            LinearLayout top = new LinearLayout(this);
            top.setOrientation(LinearLayout.HORIZONTAL);
            top.setGravity(Gravity.CENTER_VERTICAL);
            TextView num = new TextView(this);
            num.setText(String.valueOf(i + 1));
            num.setTextSize(11);
            num.setGravity(Gravity.CENTER);
            num.setTextColor(Palette.accent);
            num.setTypeface(Typeface.DEFAULT_BOLD);
            GradientDrawable nb = new GradientDrawable();
            nb.setShape(GradientDrawable.OVAL);
            nb.setStroke(dp(1), Palette.accent);
            nb.setColor(0x00000000);
            num.setBackground(nb);
            top.addView(num, new LinearLayout.LayoutParams(dp(20), dp(20)));

            TextView lab = new TextView(this);
            lab.setText(o.label == null ? "" : o.label);
            lab.setTextSize(13);
            lab.setTypeface(Typeface.DEFAULT_BOLD);
            lab.setTextColor(Palette.text);
            LinearLayout.LayoutParams nlp = new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            nlp.leftMargin = dp(8);
            top.addView(lab, nlp);

            if (o.recommended) {
                TextView rec = new TextView(this);
                rec.setText("推荐");
                rec.setTextSize(10);
                rec.setTextColor(Palette.accent);
                GradientDrawable recBg = new GradientDrawable();
                recBg.setColor(Palette.light ? 0x1A2F6BFF : 0x333B82F6);
                recBg.setCornerRadius(dp(6));
                rec.setBackground(recBg);
                rec.setPadding(dp(6), dp(1), dp(6), dp(1));
                top.addView(rec);
            }
            row.addView(top);

            if (o.desc != null && !o.desc.trim().isEmpty()) {
                TextView desc = new TextView(this);
                desc.setText(o.desc);
                desc.setTextSize(12);
                desc.setTextColor(Palette.text2);
                LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                dlp.leftMargin = dp(28);
                dlp.topMargin = dp(3);
                row.addView(desc, dlp);
            }
            if (answerable) {
                row.setOnClickListener(v -> resolveAsk(m, o.label));
                row.setOnLongClickListener(null);
            }
            col.addView(row, rlp);
        }

        TextView foot = new TextView(this);
        if (m.askAnswer != null) {
            foot.setText("已选择：" + m.askAnswer);
            foot.setTextColor(Palette.run);
        } else {
            foot.setText(answerable ? "点选一个方案继续；也可以在输入框直接回复。" : "等待选择…");
            foot.setTextColor(Palette.sub);
        }
        foot.setTextSize(11);
        foot.setPadding(0, dp(8), 0, 0);
        col.addView(foot);

        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.HORIZONTAL);
        wrap.setPadding(0, dp(4), 0, dp(4));
        wrap.addView(col, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return wrap;
    }

    /** 会话里最后一条询问卡片（重渲染后只有它可作答）。 */
    private ChatSession.Msg lastAskMsg() {
        if (currentChat == null) return null;
        for (int i = currentChat.messages.size() - 1; i >= 0; i--) {
            ChatSession.Msg m = currentChat.messages.get(i);
            if ("ask".equals(m.role)) return m;
        }
        return null;
    }

    /** 用户点选方案：记录答案、唤醒等待中的模型。 */
    private void resolveAsk(ChatSession.Msg m, String label) {
        if (m == null || m.askAnswer != null) return;
        m.askAnswer = label == null || label.trim().isEmpty() ? "（未选择）" : label;
        saveSessions();
        if (m == pendingAsk) {
            pendingAsk = null;
            if (askLatch != null) askLatch.countDown();
        }
        if (m == lastAskMsg() || m.askAnswer != null) renderMessages();
    }

    /** 模型提问：渲染询问卡片并阻塞等待用户点选（取消/停止时返回提示）。 */
    private String askOnUi(ChatSession s, String question, JSONArray options) {
        ChatSession.Msg msg = new ChatSession.Msg("ask", question == null ? "" : question);
        msg.question = question == null ? "" : question;
        if (options != null) {
            for (int i = 0; i < options.length(); i++) {
                JSONObject o = options.optJSONObject(i);
                if (o == null) continue;
                msg.askOptions.add(new ChatSession.Msg.AskOption(
                        o.optString("label", "选项 " + (i + 1)),
                        o.optString("desc", ""), o.optBoolean("recommended", false)));
            }
        }
        if (msg.askOptions.isEmpty()) {
            msg.askOptions.add(new ChatSession.Msg.AskOption("继续", "", false));
        }
        s.add(msg);
        final CountDownLatch latch = new CountDownLatch(1);
        askLatch = latch;
        runOnUiThread(() -> {
            pendingAsk = msg;
            if (s == currentChat) {
                removePending();
                clearLive();
                renderMessages();
            }
        });
        try {
            while (!latch.await(500, TimeUnit.MILLISECONDS)) {
                if (token != null && token.isCancelled()) {
                    runOnUiThread(() -> {
                        msg.askAnswer = "（用户取消）";
                        pendingAsk = null;
                        renderMessages();
                    });
                    return "（用户取消）";
                }
                if (isFinishing() || isDestroyed()) {
                    return "（界面已关闭，用户没有作答）";
                }
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return "（用户没有作答）";
        } finally {
            if (askLatch == latch) askLatch = null;
        }
        String ans = msg.askAnswer;
        return ans == null || ans.trim().isEmpty() ? "（用户没有作答，请自行决定）" : ans;
    }

    /** 任务清单工具：替换会话里最后一张任务卡片（没有则新建）。 */
    private void applyTaskList(ChatSession s, JSONArray tasks) {
        ChatSession.Msg card = null;
        for (int i = s.messages.size() - 1; i >= 0; i--) {
            if ("tasks".equals(s.messages.get(i).role)) {
                card = s.messages.get(i);
                break;
            }
        }
        if (card == null) {
            card = new ChatSession.Msg("tasks", "");
            s.add(card);
        }
        card.tasks.clear();
        if (tasks != null) {
            for (int i = 0; i < tasks.length(); i++) {
                JSONObject t = tasks.optJSONObject(i);
                if (t == null) continue;
                String title = t.optString("title", "").trim();
                if (title.isEmpty()) continue;
                card.tasks.add(new ChatSession.Msg.TaskItem(
                        title, t.optString("status", "pending")));
            }
        }
        saveSessions();
        if (s == currentChat) renderMessages();
    }

    private void addPending(String text) {
        removePending();
        pendingBubble = bubble(new ChatSession.Msg("info", text));
        messageList.addView(pendingBubble);
        scrollBottom();
    }

    private void removePending() {
        if (pendingBubble != null) {
            messageList.removeView(pendingBubble);
            pendingBubble = null;
        }
    }

    private void scrollBottom() {
        chatScroll.post(() -> {
            chatScroll.fullScroll(View.FOCUS_DOWN);
            updateScrollFab();
        });
    }

    /** 右侧滚动条位置与长度（内容高于视口时才显示）。 */
    private void updateScrollThumb() {
        if (chatThumb == null || chatScroll == null) return;
        View content = chatScroll.getChildAt(0);
        int viewport = chatScroll.getHeight();
        if (content == null || viewport <= 0) {
            chatThumb.setVisibility(View.GONE);
            return;
        }
        int contentH = content.getHeight();
        if (contentH <= viewport + dp(8)) {
            chatThumb.setVisibility(View.GONE);
            return;
        }
        chatThumb.setVisibility(View.VISIBLE);
        int thumbH = Math.max(dp(44), (int) (viewport * (float) viewport / contentH));
        int maxTop = Math.max(0, viewport - thumbH);
        int maxScroll = Math.max(1, contentH - viewport);
        int top = (int) (maxTop * Math.min(1f,
                chatScroll.getScrollY() / (float) maxScroll));
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) chatThumb.getLayoutParams();
        lp.height = thumbH;
        lp.topMargin = top;
        chatThumb.setLayoutParams(lp);
    }

    private void updateScrollFab() {
        if (scrollDownBtn == null || chatScroll == null) return;
        View child = chatScroll.getChildAt(0);
        if (child == null) {
            scrollDownBtn.setVisibility(View.GONE);
            return;
        }
        int diff = child.getHeight() - (chatScroll.getScrollY() + chatScroll.getHeight());
        scrollDownBtn.setVisibility(diff > dp(96) ? View.VISIBLE : View.GONE);
    }

    // ------------------------------------------------------------ 发送与执行

    private void onSend() {
        String text = input.getText().toString().trim();
        if (text.isEmpty() && pendingImages.isEmpty()) return;
        if (busy) {
            if (text.startsWith("/")) {
                Toast.makeText(this, "任务运行中，先停止再执行指令", Toast.LENGTH_SHORT).show();
                return;
            }
            enqueueWhileBusy(text);
            return;
        }
        if (text.startsWith("/")) {
            input.setText("");
            handleSlash(text);
            return;
        }
        input.setText("");
        if (!GoAgent.isEnabled(this)) {
            Toast.makeText(this, "还没有配置模型，请先完成 API 设置", Toast.LENGTH_SHORT).show();
            providerListDialog();
            return;
        }
        ChatSession s = currentChat;
        ChatSession.Msg um = new ChatSession.Msg("user", text);
        StringBuilder refs = new StringBuilder();
        for (File f : pendingImages) {
            String p = f.getAbsolutePath().replace('\\', '/');
            um.images.add(p);
            refs.append('@').append(p).append(' ');
        }
        s.add(um);
        if (s.name.startsWith("会话") && countUser(s) == 1) {
            String title = text.isEmpty() ? "图片" : text;
            s.name = title.length() > 14 ? title.substring(0, 14) + "…" : title;
        }
        String histText = text;
        if (refs.length() > 0) {
            histText = (text.isEmpty() ? "" : text + "\n") + refs.toString().trim();
        }
        try {
            s.history.put(new JSONObject().put("role", "user").put("content", histText));
        } catch (JSONException ignored) {
        }
        pendingImages.clear();
        refreshImageStrip();
        renderMessages();
        refreshSessionList();
        saveSessions();
        beginTurn(s);
    }

    /** 运行中发送：插话（立即打断）或排队（本轮结束后发送）。 */
    private void enqueueWhileBusy(String text) {
        ChatSession s = currentChat;
        if (s == null) return;
        input.setText("");
        List<String> imgs = new ArrayList<>();
        StringBuilder refs = new StringBuilder();
        for (File f : pendingImages) {
            String p = f.getAbsolutePath().replace('\\', '/');
            imgs.add(p);
            refs.append('@').append(p).append(' ');
        }
        String histText = text;
        if (refs.length() > 0) {
            histText = (text.isEmpty() ? "" : text + "\n") + refs.toString().trim();
        }
        pendingImages.clear();
        refreshImageStrip();
        // 先入队，不写会话与协议历史：当前轮还在跑，插进去会打断 tool_calls 的配对
        sendQueue.add(new QueuedMsg(s, text, imgs, histText));
        queuedSendPending = true;
        renderQueueBar();
        if (AppPrefs.steerWhileBusy(this)) {
            if (token != null) token.cancel();
            Toast.makeText(this, "已插话：停止当前任务并发送", Toast.LENGTH_SHORT).show();
            // 兜底：内核没回调 cancelled 时，停止后也能接上
            ui.postDelayed(() -> maybeSendQueued(s), 1500);
        } else {
            Toast.makeText(this, "已加入待发送队列（" + queueCount(s) + " 条）",
                    Toast.LENGTH_SHORT).show();
        }
    }

    /** 当前会话在队列里的条数。 */
    private int queueCount(ChatSession s) {
        int n = 0;
        for (QueuedMsg q : sendQueue) {
            if (q.session == s) n++;
        }
        return n;
    }

    /** 输入框上方的待发送队列卡片：标题（N）+ 折叠，逐条 ⚡立即 / ✎编辑 / ✕删除。 */
    private void renderQueueBar() {
        if (queueBar == null) return;
        queueBar.removeAllViews();
        List<QueuedMsg> mine = new ArrayList<>();
        for (QueuedMsg q : sendQueue) {
            if (q.session == currentChat) mine.add(q);
        }
        if (mine.isEmpty()) {
            queueBar.setVisibility(View.GONE);
            return;
        }
        queueBar.setVisibility(View.VISIBLE);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), Palette.divider);
        card.setBackground(bg);
        card.setPadding(dp(12), dp(8), dp(8), dp(8));
        queueBar.addView(card, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView title = new TextView(this);
        title.setText("待发送队列（" + mine.size() + "）");
        title.setTextSize(13);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setTextColor(Palette.text2);
        head.addView(title, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        TextView chev = new TextView(this);
        chev.setText(queueCollapsed ? "⌄" : "⌃");
        chev.setTextSize(14);
        chev.setTextColor(Palette.sub);
        chev.setPadding(dp(8), 0, dp(6), 0);
        head.addView(chev);
        head.setOnClickListener(v -> {
            queueCollapsed = !queueCollapsed;
            renderQueueBar();
        });
        card.addView(head);

        if (queueCollapsed) return;
        for (int i = 0; i < mine.size(); i++) {
            final QueuedMsg q = mine.get(i);
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(0, dp(6), 0, dp(2));

            TextView grip = new TextView(this);
            grip.setText("≡");
            grip.setTextSize(14);
            grip.setTextColor(Palette.sub);
            grip.setPadding(dp(2), 0, dp(8), 0);
            row.addView(grip);

            TextView idx = new TextView(this);
            idx.setText(String.valueOf(i + 1));
            idx.setTextSize(13);
            idx.setTypeface(Typeface.DEFAULT_BOLD);
            idx.setTextColor(Palette.accent);
            idx.setPadding(0, 0, dp(8), 0);
            row.addView(idx);

            TextView text = new TextView(this);
            String preview = q.text == null ? "" : q.text.trim().replace('\n', ' ');
            if (preview.isEmpty() && !q.images.isEmpty()) {
                preview = "[图片 × " + q.images.size() + "]";
            }
            text.setText(preview);
            text.setTextSize(13);
            text.setTextColor(Palette.text2);
            text.setSingleLine(true);
            text.setEllipsize(android.text.TextUtils.TruncateAt.END);
            row.addView(text, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            TextView now = new TextView(this);
            now.setText("⚡");
            now.setTextSize(15);
            now.setTextColor(Palette.accent);
            now.setPadding(dp(8), dp(2), dp(8), dp(2));
            now.setOnClickListener(v -> sendQueuedNow(q));
            row.addView(now);

            TextView edit = new TextView(this);
            edit.setText("✎");
            edit.setTextSize(14);
            edit.setTextColor(Palette.icon);
            edit.setPadding(dp(6), dp(2), dp(6), dp(2));
            edit.setOnClickListener(v -> {
                sendQueue.remove(q);
                input.setText(q.text);
                pendingImages.clear();
                for (String p : q.images) pendingImages.add(new File(p));
                refreshImageStrip();
                updateSendButton();
                input.requestFocus();
                if (sendQueue.isEmpty()) queuedSendPending = false;
                renderQueueBar();
            });
            row.addView(edit);

            TextView del = new TextView(this);
            del.setText("✕");
            del.setTextSize(14);
            del.setTextColor(Palette.sub);
            del.setPadding(dp(6), dp(2), dp(4), dp(2));
            del.setOnClickListener(v -> {
                sendQueue.remove(q);
                if (sendQueue.isEmpty()) queuedSendPending = false;
                renderQueueBar();
            });
            row.addView(del);
            card.addView(row);
        }
    }

    /** ⚡ 立即发送这条：插到队首；正在跑就打断当前任务，停止后优先发出。 */
    private void sendQueuedNow(QueuedMsg q) {
        sendQueue.remove(q);
        sendQueue.add(0, q);
        queuedSendPending = true;
        renderQueueBar();
        if (busy) {
            if (token != null) token.cancel();
            Toast.makeText(this, "已插话：停止当前任务后优先发送", Toast.LENGTH_SHORT).show();
            final ChatSession s = q.session;
            ui.postDelayed(() -> maybeSendQueued(s), 1500);
        } else {
            maybeSendQueued(q.session);
        }
    }

    /** 一轮结束后，把本会话的排队消息自动发出去（新起一轮）。 */
    private void maybeSendQueued(ChatSession s) {
        if (busy || s != currentChat) return;
        final List<QueuedMsg> mine = new ArrayList<>();
        for (QueuedMsg q : sendQueue) {
            if (q.session == s) mine.add(q);
        }
        if (mine.isEmpty()) {
            if (sendQueue.isEmpty()) queuedSendPending = false;
            return;
        }
        queuedSendPending = false;
        ui.postDelayed(() -> {
            if (busy || currentChat != s) return;
            for (QueuedMsg q : mine) {
                ChatSession.Msg um = new ChatSession.Msg("user", q.text);
                um.images.addAll(q.images);
                s.add(um);
                if (s.name.startsWith("会话") && countUser(s) == 1) {
                    String title = q.text.isEmpty() ? "图片" : q.text;
                    s.name = title.length() > 14 ? title.substring(0, 14) + "…" : title;
                }
                try {
                    s.history.put(new JSONObject()
                            .put("role", "user").put("content", q.histText));
                } catch (JSONException ignored) {
                }
                sendQueue.remove(q);
            }
            renderQueueBar();
            saveSessions();
            renderMessages();
            beginTurn(s);
        }, 250);
    }

    /** 回合结束后（有工具调用）分析可复用经验，创建/更新 Skill。 */
    private void maybeEvolveSkills(ChatSession s) {
        if (!usedToolsThisTurn || queuedSendPending) return;
        if (s != currentChat) return;
        final List<Skills.Skill> evolveTargets = new ArrayList<>();
        for (Skills.Skill sk : Skills.list(this)) {
            if (Skills.isEvolveOn(this, sk)) evolveTargets.add(sk);
        }
        if (!AppPrefs.skillEvolveOn(this) && evolveTargets.isEmpty()) return;
        usedToolsThisTurn = false;
        final StringBuilder sb = new StringBuilder();
        int start = Math.max(0, s.messages.size() - 20);
        for (int i = start; i < s.messages.size(); i++) {
            ChatSession.Msg m = s.messages.get(i);
            String role;
            if ("user".equals(m.role)) role = "用户";
            else if ("assistant".equals(m.role)) role = "助手";
            else if ("step".equals(m.role)) role = "工具";
            else continue;
            String text = m.text == null ? "" : m.text;
            if (m.detail != null && !m.detail.isEmpty() && !"assistant".equals(m.role)) {
                text += "\n" + m.detail;
            }
            if (text.length() > 1500) text = text.substring(0, 1500) + "…";
            sb.append(role).append("：").append(text).append("\n\n");
            if (sb.length() > 14000) break;
        }
        if (sb.length() < 200) return;
        final String transcript = sb.toString();

        // 开启了「自动进化」的技能：用技能进化模型开子代理，直接完善技能包
        if (!evolveTargets.isEmpty()) {
            final List<Skills.Skill> targets = evolveTargets.size() > 2
                    ? evolveTargets.subList(0, 2) : evolveTargets;
            for (final Skills.Skill sk : targets) {
                evolveWorker.execute(() -> {
                    try {
                        String content = Skills.readContent(this, sk.name);
                        if (content == null) content = "";
                        String task = "【技能当前全文】\n" + content
                                + "\n\n【最近对话】\n" + transcript
                                + "\n\n请发现对话中遇到的问题与有效解决方案，"
                                + "输出更新后的完整 SKILL.md 内容（保持原有结构，必要时补充/修订章节）。";
                        String sys = "你是技能进化子代理：把对话里的问题、排查过程与解决方案沉淀进技能，"
                                + "只输出完整 SKILL.md 文本，不要解释。";
                        String out = GoAgent.runNestedWith(this, task, sys,
                                AppPrefs.skillEvolveModel(this), 1,
                                new GoAgent.CancelToken(), cmd -> true);
                        if (out == null || out.trim().length() < 40
                                || out.startsWith("(子任务")) return;
                        String text = out.trim();
                        int a = text.indexOf("---");
                        if (a > 0 && a < 200) text = text.substring(a);
                        if (Skills.updateContent(this, sk.name, text)) {
                            ui.post(() -> {
                                s.add("info", "技能已自动进化：" + sk.name);
                                if (s == currentChat) renderMessages();
                                saveSessions();
                                Toast.makeText(this, "技能已自动进化：" + sk.name,
                                        Toast.LENGTH_SHORT).show();
                            });
                        }
                    } catch (Throwable ignored) {
                    }
                });
            }
            return;
        }

        final List<String> existing = new ArrayList<>();
        for (Skills.Skill sk : Skills.list(this)) existing.add(sk.name);
        evolveWorker.execute(() -> {
            List<String> upd = GoAgent.evolveSkills(this, transcript, existing);
            if (!upd.isEmpty()) {
                StringBuilder names = new StringBuilder();
                for (String n : upd) {
                    if (names.length() > 0) names.append("、");
                    names.append(n);
                }
                final String label = names.toString();
                ui.post(() -> Toast.makeText(this, "Skill 已更新：" + label,
                        Toast.LENGTH_SHORT).show());
            }
        });
    }

    /** 重新生成最后一条助手回复：截掉尾部回答（含工具步骤），重新请求。 */
    private void regenerateLast() {
        if (busy) return;
        ChatSession s = currentChat;
        int lastUser = -1;
        for (int i = s.messages.size() - 1; i >= 0; i--) {
            if ("user".equals(s.messages.get(i).role)) {
                lastUser = i;
                break;
            }
        }
        if (lastUser < 0) {
            Toast.makeText(this, "没有可重新生成的回复", Toast.LENGTH_SHORT).show();
            return;
        }
        boolean hasReply = s.messages.size() > lastUser + 1;
        while (s.messages.size() > lastUser + 1) {
            s.messages.remove(s.messages.size() - 1);
        }
        // 协议历史：保留到最后一条 user 消息为止
        JSONArray kept = new JSONArray();
        int histUser = -1;
        for (int i = s.history.length() - 1; i >= 0; i--) {
            JSONObject m = s.history.optJSONObject(i);
            if (m != null && "user".equals(m.optString("role"))) {
                histUser = i;
                break;
            }
        }
        if (histUser >= 0) {
            for (int i = 0; i <= histUser; i++) kept.put(s.history.opt(i));
        }
        s.clearHistory();
        for (int i = 0; i < kept.length(); i++) s.history.put(kept.opt(i));
        renderMessages();
        refreshMetrics();
        saveSessions();
        if (hasReply) {
            beginTurn(s);
        } else {
            Toast.makeText(this, "没有已生成的回复", Toast.LENGTH_SHORT).show();
        }
    }

    /** 发起一轮对话：worker 线程跑引擎，listener 挂回调。 */
    private void beginTurn(ChatSession s) {
        turnStartMs = System.currentTimeMillis();
        lastTokPerSec = 0;
        usedToolsThisTurn = false;
        busy = true;
        updateSendButton();
        token = new GoAgent.CancelToken();
        GoAgent.CancelToken myToken = token;
        GoAgent.Confirmer confirmer = command ->
                !"confirm".equals(GoAgent.prefs(this).getString("perm", "full"))
                        || confirmOnUi(command, myToken);
        renderMessages();
        worker.execute(() -> GoAgent.send(this, s, createTurnListener(s), myToken, confirmer));
    }

    private GoAgent.Listener createTurnListener(ChatSession s) {
        return new GoAgent.Listener() {
                @Override
                public void onReasoningDelta(String partial) {
                    if (s == currentChat) {
                        updateThinkBubble(partial);
                        refreshMetrics();
                    } else {
                        reasoningBuf = partial;
                    }
                }

                @Override
                public void onAssistantDelta(String partial) {
                    boolean hadThink = reasoningBuf != null;
                    finalizeThink(s);
                    if (s == currentChat) {
                        if (hadThink) renderMessages();
                        updateLiveBubble(partial);
                        long elapsed = Math.max(1, System.currentTimeMillis() - turnStartMs);
                        lastTokPerSec = (int) Math.max(1, (partial.length() / 4) * 1000 / elapsed);
                        refreshMetrics();
                    }
                }

                @Override
                public void onToolCall(String command) {
                    onToolCall(command, command.startsWith("mcp__") ? "mcp" : "run");
                }

                @Override
                public void onToolCall(String command, String kind) {
                    usedToolsThisTurn = true;
                    finalizeThink(s);
                    // 工具调用前模型说的话：先固化成回复气泡，别被 clearLive 丢掉
                    if (livePartial != null) {
                        String said = livePartial.trim();
                        livePartial = null;
                        if (!said.isEmpty()) s.add("assistant", said);
                    }
                    ChatSession.Msg step = new ChatSession.Msg("step", command, "", kind);
                    s.add(step);
                    lastStep = step;
                    toolStartMs = System.currentTimeMillis();
                    saveSessions();
                    if (s == currentChat) {
                        removePending();
                        clearLive();
                        renderMessages();
                    }
                }

                @Override
                public void onToolResult(String output) {
                    if (toolStartMs > 0) {
                        s.toolMs += System.currentTimeMillis() - toolStartMs;
                        toolStartMs = 0;
                    }
                    if (lastStep != null) {
                        boolean isAgent = "agent".equals(lastStep.kind);
                        lastStep.detail = isAgent ? "" : cap(output, 8000);
                        lastStep.completed = true;
                        if (isAgent) {
                            // 与 Qoder 一致：创建子智能体 → 读取任务输出 两个节点
                            ChatSession.Msg read = new ChatSession.Msg("step",
                                    "读取任务输出", "", "taskout");
                            read.detail = cap(output, 8000);
                            read.completed = true;
                            s.add(read);
                        }
                        lastStep = null;
                    }
                    saveSessions();
                    if (s == currentChat) renderMessages();
                }

                @Override
                public void onFirstToken(long elapsedMs) {
                    s.ttftSum += Math.max(0, elapsedMs);
                    s.ttftCount++;
                }

                @Override
                public void onNotice(String text) {
                    if (text != null && text.contains("已自动压缩")) {
                        addCompactMarker(s, 6);
                    } else {
                        s.add("info", text);
                    }
                    saveSessions();
                    if (s == currentChat) renderMessages();
                }

                @Override
                public void onTasks(JSONArray tasks) {
                    applyTaskList(s, tasks);
                }

                @Override
                public String onAsk(String question, JSONArray options) {
                    return askOnUi(s, question, options);
                }

                @Override
                public void onAssistant(String t) {
                    finalizeThink(s);
                    finishTurn(s);
                    s.add("assistant", t);
                    appendTurnTiming(s);
                    if (s == currentChat) renderMessages();
                    saveSessions();
                    Notify.done(MainActivity.this, s.name, t);
                    maybeEvolveSkills(s);
                    maybeSendQueued(s);
                }

                @Override
                public void onCancelled() {
                    String partial = livePartial;
                    finalizeThink(s);
                    finishTurn(s);
                    if (partial != null && !partial.trim().isEmpty()) {
                        s.add("assistant", partial.trim());
                    }
                    s.add("info", "已停止");
                    appendTurnTiming(s);
                    if (s == currentChat) renderMessages();
                    saveSessions();
                    maybeSendQueued(s);
                }

                @Override
                public void onError(String message) {
                    finalizeThink(s);
                    finishTurn(s);
                    s.add("error", message);
                    appendTurnTiming(s);
                    if (s == currentChat) renderMessages();
                    saveSessions();
                    Notify.done(MainActivity.this, s.name + "（出错）", message);
                    maybeSendQueued(s);
                }

                @Override
                public void onUsage(JSONObject usage, long elapsedMs) {
                    s.modelMs += Math.max(0, elapsedMs);
                    if (usage != null) {
                        long prompt = usage.optLong("prompt_tokens", -1);
                        long completion = usage.optLong("completion_tokens", -1);
                        long cached = -1;
                        if (prompt >= 0) {
                            lastCtxTokens = prompt + Math.max(0, completion);
                            s.tokPrompt += prompt;
                            JSONObject details = usage.optJSONObject("prompt_tokens_details");
                            cached = details != null ? details.optLong("cached_tokens", -1) : -1;
                            if (cached < 0) cached = usage.optLong("prompt_cache_hit_tokens", -1);
                            if (cached >= 0) {
                                s.tokCached += cached;
                                if (prompt > 0) lastCachePct = (int) (cached * 100 / prompt);
                            }
                        }
                        if (completion > 0) {
                            s.tokCompletion += completion;
                            if (elapsedMs > 0) {
                                lastTokPerSec = (int) Math.max(1, completion * 1000 / elapsedMs);
                            }
                        }
                    }
                    saveSessions();
                    refreshMetrics();
                }
            };
    }

    private void onSendOrStop() {
        if (busy) {
            if (token != null) token.cancel();
            Toast.makeText(this, "正在停止…", Toast.LENGTH_SHORT).show();
            return;
        }
        onSend();
    }

    private void finishTurn(ChatSession s) {
        clearLive();
        clearThinkLive();
        reasoningBuf = null;
        lastStep = null;
        livePartial = null;
        removePending();
        lastTurnMs = turnStartMs > 0 ? System.currentTimeMillis() - turnStartMs : 0;
        busy = false;
        token = null;
        ui.removeCallbacks(ticker);
        updateSendButton();
        refreshMetrics();
    }

    /** 回合结束时在末尾补一行「本轮用时」。 */
    private void appendTurnTiming(ChatSession s) {
        if (lastTurnMs > 0) {
            s.add("info", "本轮用时 " + fmtDuration(lastTurnMs));
        }
    }

    private void updateSendButton() {
        if (sendBtn == null) return;
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(busy ? Palette.stop : Palette.accent);
        sendBtn.setBackground(bg);
        sendBtn.setImageResource(busy ? R.drawable.ic_stop : R.drawable.ic_arrow_up);
        sendBtn.setColorFilter(0xFFFFFFFF);
        if (interjectBtn != null) {
            boolean hasText = input != null && !input.getText().toString().trim().isEmpty();
            interjectBtn.setVisibility(busy && hasText ? View.VISIBLE : View.GONE);
        }
    }

    // ------------------------------------------------------------ 输入区工具

    /** 相机拍照：写入 MediaStore 后复制到附件目录。 */
    private android.net.Uri pendingCameraUri;
    /** SSH 私钥文件选择的目标输入框。 */
    private EditText pendingKeyField;

    private void takePhoto() {
        try {
            android.content.ContentValues v = new android.content.ContentValues();
            v.put(android.provider.MediaStore.Images.Media.DISPLAY_NAME,
                    "bocode_" + System.currentTimeMillis() + ".jpg");
            v.put(android.provider.MediaStore.Images.Media.MIME_TYPE, "image/jpeg");
            pendingCameraUri = getContentResolver().insert(
                    android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI, v);
            if (pendingCameraUri == null) {
                Toast.makeText(this, "无法创建照片文件", Toast.LENGTH_SHORT).show();
                return;
            }
            Intent i = new Intent(android.provider.MediaStore.ACTION_IMAGE_CAPTURE);
            i.putExtra(android.provider.MediaStore.EXTRA_OUTPUT, pendingCameraUri);
            startActivityForResult(i, REQ_CAMERA);
        } catch (Exception e) {
            Toast.makeText(this, "没有可用的相机", Toast.LENGTH_SHORT).show();
        }
    }

    private void pickVideo() {
        try {
            if (android.os.Build.VERSION.SDK_INT >= 33) {
                // 系统照片选择器（与选图片同一套 UI，但只显示视频）
                Intent i = new Intent("android.provider.action.PICK_IMAGES");
                i.setType("video/*");
                startActivityForResult(i, REQ_VIDEO);
                return;
            }
            Intent i = new Intent(Intent.ACTION_GET_CONTENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("video/*");
            startActivityForResult(i, REQ_VIDEO);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开视频选择器", Toast.LENGTH_SHORT).show();
        }
    }

    /** 引用记忆到输入框（只选择，不编辑/导入）。 */
    private void pickMemoryToQuote() {
        final java.util.List<String> lines = new ArrayList<>();
        for (String scope : new String[]{MemoryStore.SCOPE_GLOBAL, MemoryStore.SCOPE_PROJECT}) {
            String text = MemoryStore.read(this, scope);
            if (text == null) continue;
            for (String line : text.split("\n")) {
                String t = line.trim();
                if (t.isEmpty() || t.startsWith("#")) continue;
                lines.add((MemoryStore.SCOPE_GLOBAL.equals(scope) ? "[全局] " : "[项目] ") + t);
            }
        }
        if (lines.isEmpty()) {
            Toast.makeText(this, "还没有记忆，可在设置 → 记忆里添加", Toast.LENGTH_SHORT).show();
            return;
        }
        final Sheet sheet = newSheet("引用记忆");
        int n = 0;
        for (final String line : lines) {
            if (n++ >= 30) break;
            sheetRow(sheet, R.drawable.ic_memory, Palette.cCache,
                    line.length() > 40 ? line.substring(0, 40) + "…" : line,
                    "点击引用到输入框", () -> {
                        insertAtCursor(line + "\n");
                        sheet.dialog.dismiss();
                    });
        }
    }

    /** 添加到对话：图片/相机/视频/文件 + 技能/对话/计划/记忆（后四者为引用已有内容）。 */
    private void showAttachMenu() {
        final Sheet sheet = newSheet("添加到对话");
        LinearLayout rows = new LinearLayout(this);
        rows.setOrientation(LinearLayout.VERTICAL);
        rows.setPadding(0, dp(2), 0, 0);
        LinearLayout r1 = tileRow();
        addTile(r1, sheet, "图片", R.drawable.ic_image, this::pickImage);
        addTile(r1, sheet, "相机", R.drawable.ic_camera, this::takePhoto);
        addTile(r1, sheet, "视频", R.drawable.ic_video, this::pickVideo);
        addTile(r1, sheet, "文件", R.drawable.ic_attach, this::attachFileDialog);
        rows.addView(r1);
        LinearLayout r2 = tileRow();
        addTile(r2, sheet, "技能", R.drawable.ic_tool, this::pickSkillToQuote);
        addTile(r2, sheet, "对话", R.drawable.ic_chat, this::insertConversationDialog);
        addTile(r2, sheet, "计划", R.drawable.ic_plan, this::insertPlanDialog);
        addTile(r2, sheet, "记忆", R.drawable.ic_memory, this::pickMemoryToQuote);
        rows.addView(r2);
        sheet.body.addView(rows);
    }

    private static final class Sheet {
        Dialog dialog;
        LinearLayout body;
        /** 全屏页的根容器（可叠加浮动按钮）。 */
        FrameLayout fabHost;
        /** 全屏页的标题栏（右侧可放保存等文字按钮）。 */
        LinearLayout topBar;
    }

    /** 底部弹层：圆角、拖拽把手、滑入动画。 */
    private Sheet newSheet(String title) {
        final Sheet sheet = new Sheet();
        final Dialog d = new Dialog(this, AppPrefs.light(this)
                ? R.style.SheetDialog : R.style.SheetDialogDark);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.card);
        bg.setCornerRadii(new float[]{dp(22), dp(22), dp(22), dp(22), 0, 0, 0, 0});
        box.setBackground(bg);
        box.setPadding(dp(16), dp(6), dp(16), dp(18));

        View handle = new View(this);
        GradientDrawable hb = new GradientDrawable();
        hb.setColor(Palette.light ? 0x33000000 : 0x44FFFFFF);
        hb.setCornerRadius(dp(2));
        handle.setBackground(hb);
        LinearLayout.LayoutParams hp = new LinearLayout.LayoutParams(dp(36), dp(4));
        hp.gravity = Gravity.CENTER_HORIZONTAL;
        hp.topMargin = dp(2);
        box.addView(handle, hp);

        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(16);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(Palette.text);
        t.setPadding(dp(4), dp(12), dp(4), dp(4));
        box.addView(t);

        d.setContentView(box);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(0));
            w.getAttributes().windowAnimations = R.style.SheetDialogAnim;
            w.setGravity(Gravity.BOTTOM);
        }
        d.setOnShowListener(x -> {
            Window ww = d.getWindow();
            if (ww != null) {
                ww.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
            }
        });
        d.show();
        sheet.dialog = d;
        sheet.body = box;
        return sheet;
    }

    /** 全屏页面（标题栏 + 返回 + 可滚动正文），用于供应商列表/配置。 */
    private Sheet newPage(String title) {
        final Sheet sheet = new Sheet();
        final Dialog d = new Dialog(this, AppPrefs.light(this)
                ? R.style.SheetDialog : R.style.SheetDialogDark);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackgroundColor(Palette.bg);

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setBackgroundColor(Palette.bar);
        bar.setPadding(dp(6), dp(6), dp(10), dp(6));
        ImageButton back = iconButton(R.drawable.ic_back, Palette.icon);
        back.setOnClickListener(v -> d.dismiss());
        bar.addView(back, new LinearLayout.LayoutParams(dp(40), dp(40)));
        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(18);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(Palette.text);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        tlp.leftMargin = dp(4);
        bar.addView(t, tlp);
        box.addView(bar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        ScrollView scroll = new ScrollView(this);
        LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(dp(16), dp(10), dp(16), dp(24));
        scroll.addView(body);
        box.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        FrameLayout root = new FrameLayout(this);
        root.addView(box, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        d.setContentView(root);
        Window w = d.getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(Palette.bg));
            w.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT);
        }
        d.show();
        Window ww = d.getWindow();
        if (ww != null) {
            ww.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT);
            ww.setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        }
        sheet.dialog = d;
        sheet.body = body;
        sheet.fabHost = root;
        sheet.topBar = bar;
        return sheet;
    }

    /** 全屏页标题栏右侧文字操作（如「保存」）。 */
    private void pageAction(Sheet page, String text, Runnable onClick) {
        if (page == null || page.topBar == null) return;
        TextView action = new TextView(this);
        action.setText(text);
        action.setTextSize(15);
        action.setTypeface(Typeface.DEFAULT_BOLD);
        action.setTextColor(Palette.accent);
        action.setPadding(dp(14), dp(8), dp(14), dp(8));
        action.setOnClickListener(v -> onClick.run());
        page.topBar.addView(action);
    }

    /** 全屏页右下角圆形浮动按钮。 */
    private void addFab(Sheet page, Runnable onClick) {
        if (page.fabHost == null) return;
        ImageButton fab = new ImageButton(this);
        fab.setImageResource(R.drawable.ic_add);
        fab.setColorFilter(0xFFFFFFFF);
        fab.setScaleType(android.widget.ImageView.ScaleType.CENTER_INSIDE);
        fab.setPadding(dp(14), dp(14), dp(14), dp(14));
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(Palette.accent);
        fab.setBackground(bg);
        fab.setElevation(dp(8));
        fab.setOnClickListener(v -> onClick.run());
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(dp(56), dp(56),
                Gravity.BOTTOM | Gravity.END);
        lp.rightMargin = dp(20);
        lp.bottomMargin = dp(20);
        page.fabHost.addView(fab, lp);
    }

    private LinearLayout tileRow() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        return row;
    }

    private void addTile(LinearLayout row, final Sheet sheet, String label, int iconRes,
                         final Runnable onTap) {
        LinearLayout cell = new LinearLayout(this);
        cell.setOrientation(LinearLayout.VERTICAL);
        cell.setGravity(Gravity.CENTER);
        cell.setPadding(0, dp(10), 0, dp(6));
        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(iconRes);
        icon.setColorFilter(Palette.accent);
        GradientDrawable ib = new GradientDrawable();
        ib.setShape(GradientDrawable.OVAL);
        ib.setColor(Palette.light ? 0xFFEDF2FF : 0xFF232735);
        icon.setBackground(ib);
        icon.setPadding(dp(11), dp(11), dp(11), dp(11));
        cell.addView(icon, new LinearLayout.LayoutParams(dp(46), dp(46)));
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(12);
        t.setTextColor(Palette.text2);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(6);
        cell.addView(t, lp);
        cell.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            // 弹层关闭后 view 会被 detach，不能用 view.postDelayed（回调会丢）
            new Handler(Looper.getMainLooper()).postDelayed(onTap, 200);
        });
        row.addView(cell, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
    }

    /** 用系统的图片选择器（SAF image/*），不再走文件树。 */
    // ---------------------------------------------------------- 现代控件库

    /** 圆角填充输入框（Material 风格，替代下划线老样式）。 */
    private EditText styledInput(String hint, String value) {
        EditText e = new EditText(this);
        e.setHint(hint);
        e.setText(value);
        e.setTextSize(14);
        e.setSingleLine(true);
        e.setTextColor(Palette.text);
        e.setHintTextColor(Palette.sub);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.fieldBg);
        bg.setCornerRadius(dp(14));
        e.setBackground(bg);
        e.setPadding(dp(14), dp(12), dp(14), dp(12));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(6);
        e.setLayoutParams(lp);
        return e;
    }

    /** 多行圆角输入框。 */
    private EditText styledInputMulti(String hint, String value, int minLines) {
        EditText e = styledInput(hint, value);
        e.setSingleLine(false);
        e.setMinLines(minLines);
        e.setMaxLines(10);
        e.setGravity(Gravity.TOP | Gravity.START);
        return e;
    }

    /** 主操作按钮：accent 填充 + 全圆角。 */
    private Button filledButton(String text, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(14);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(0xFFFFFFFF);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.accent);
        bg.setCornerRadius(dp(18));
        b.setBackground(bg);
        b.setElevation(0);
        b.setStateListAnimator(null);
        b.setPadding(dp(22), dp(10), dp(22), dp(10));
        b.setOnClickListener(l);
        return b;
    }

    /** 次级操作：无边框文字按钮。 */
    private TextView textButton(String text, int color, View.OnClickListener l) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setAllCaps(false);
        t.setTextSize(14);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(color);
        t.setPadding(dp(14), dp(10), dp(14), dp(10));
        t.setOnClickListener(l);
        return t;
    }

    /** 浅色强调填充的小按钮（测试连接 / 获取模型这类）。 */
    private Button smallButton(String text, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(13);
        b.setTextColor(Palette.accent);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.light ? 0xFFE3EBFF : 0xFF1E2A45);
        bg.setCornerRadius(dp(16));
        b.setBackground(bg);
        b.setStateListAnimator(null);
        b.setPadding(dp(16), dp(8), dp(16), dp(8));
        b.setOnClickListener(l);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(8);
        lp.topMargin = dp(6);
        b.setLayoutParams(lp);
        return b;
    }

    /** 底部弹层中的一行菜单项（图标圆底 + 标题 + 可选描述，desc="del" 表示危险红色）。 */
    private void sheetRow(Sheet sheet, int iconRes, int tint, String label,
                          String desc, Runnable onTap) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(6), dp(10), dp(6), dp(10));

        android.widget.ImageView icon = new android.widget.ImageView(this);
        icon.setImageResource(iconRes);
        icon.setColorFilter(tint);
        GradientDrawable ib = new GradientDrawable();
        ib.setShape(GradientDrawable.OVAL);
        ib.setColor(Palette.light ? 0x12000000 : 0x18FFFFFF);
        icon.setBackground(ib);
        icon.setPadding(dp(8), dp(8), dp(8), dp(8));
        row.addView(icon, new LinearLayout.LayoutParams(dp(34), dp(34)));

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.leftMargin = dp(14);
        col.setLayoutParams(clp);
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(14);
        t.setTextColor("del".equals(desc) ? Palette.stop : Palette.text);
        col.addView(t);
        if (desc != null && !"del".equals(desc)) {
            TextView d = new TextView(this);
            d.setText(desc);
            d.setTextSize(11);
            d.setTextColor(Palette.sub);
            col.addView(d);
        }
        row.addView(col);

        TextView arrow = new TextView(this);
        arrow.setText("›");
        arrow.setTextSize(18);
        arrow.setTextColor(Palette.sub);
        row.addView(arrow);

        row.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            new Handler(Looper.getMainLooper()).postDelayed(onTap, 180);
        });
        sheet.body.addView(row);
    }

    /** 底部弹层里的单选卡片（命令权限等）。 */
    private LinearLayout optionCard(String title, String desc, boolean selected,
                                    Runnable onPick) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(selected ? (Palette.light ? 0xFFE3EBFF : 0xFF1E2A45) : Palette.fieldBg);
        bg.setCornerRadius(dp(16));
        bg.setStroke(dp(1), selected ? Palette.accent : Palette.divider);
        card.setBackground(bg);
        card.setPadding(dp(14), dp(12), dp(14), dp(12));

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView t = new TextView(this);
        t.setText(title);
        t.setTextSize(14);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(Palette.text);
        head.addView(t, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        if (selected) {
            TextView check = new TextView(this);
            check.setText("✓");
            check.setTextColor(Palette.accent);
            check.setTextSize(16);
            check.setTypeface(Typeface.DEFAULT_BOLD);
            head.addView(check);
        }
        card.addView(head);
        TextView d = new TextView(this);
        d.setText(desc);
        d.setTextSize(12);
        d.setTextColor(Palette.sub);
        d.setPadding(0, dp(3), 0, 0);
        card.addView(d);

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(8);
        card.setLayoutParams(lp);
        card.setOnClickListener(v -> onPick.run());
        return card;
    }

    /** 表单弹层底部操作条：左侧次级操作，右侧主按钮。 */
    private void sheetActions(Sheet sheet, TextView secondary, Button primary) {
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        if (secondary != null) bar.addView(secondary);
        View spacer = new View(this);
        bar.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));
        if (primary != null) bar.addView(primary);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(12);
        bar.setLayoutParams(lp);
        sheet.body.addView(bar);
    }

    private void pickImage() {
        try {
            if (android.os.Build.VERSION.SDK_INT >= 33) {
                // 系统照片选择器：底部弹层、可多选
                Intent i = new Intent(android.provider.MediaStore.ACTION_PICK_IMAGES);
                i.setType("image/*");
                i.putExtra(android.provider.MediaStore.EXTRA_PICK_IMAGES_MAX, 9);
                startActivityForResult(i, REQ_IMAGE);
                return;
            }
        } catch (Exception ignored) {
        }
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("image/*");
        i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        try {
            startActivityForResult(Intent.createChooser(i, "选择图片"), REQ_IMAGE);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开图片选择器", Toast.LENGTH_SHORT).show();
        }
    }

    /** 待发送图片条：缩略图 + 右上角 ×。 */
    private void refreshImageStrip() {
        if (imageStrip == null || imageStripScroll == null) return;
        imageStrip.removeAllViews();
        imageStripScroll.setVisibility(pendingImages.isEmpty() ? View.GONE : View.VISIBLE);
        for (int i = 0; i < pendingImages.size(); i++) {
            final int index = i;
            final File f = pendingImages.get(i);
            FrameLayout cell = new FrameLayout(this);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Palette.fieldBg);
            bg.setCornerRadius(dp(10));
            cell.setBackground(bg);
            cell.setClipToOutline(true);

            ImageView iv = new ImageView(this);
            iv.setScaleType(ImageView.ScaleType.CENTER_CROP);
            final String tag = f.getAbsolutePath();
            iv.setTag(tag);
            android.graphics.Bitmap cached = thumbCache.get(tag + "@" + dp(64));
            if (cached != null) {
                iv.setImageBitmap(cached);
            } else {
                thumbWorker.execute(() -> {
                    final android.graphics.Bitmap b = thumbBitmap(f, dp(64));
                    if (b != null) {
                        ui.post(() -> {
                            if (tag.equals(iv.getTag())) iv.setImageBitmap(b);
                        });
                    }
                });
            }
            cell.addView(iv, new FrameLayout.LayoutParams(dp(58), dp(58)));

            TextView close = new TextView(this);
            close.setText("×");
            close.setTextColor(0xFFFFFFFF);
            close.setTextSize(11);
            close.setGravity(Gravity.CENTER);
            GradientDrawable cb = new GradientDrawable();
            cb.setShape(GradientDrawable.OVAL);
            cb.setColor(0xB3000000);
            close.setBackground(cb);
            FrameLayout.LayoutParams clp = new FrameLayout.LayoutParams(dp(18), dp(18),
                    Gravity.TOP | Gravity.END);
            cell.addView(close, clp);
            close.setOnClickListener(v -> {
                pendingImages.remove(index);
                refreshImageStrip();
            });

            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(58), dp(58));
            lp.rightMargin = dp(8);
            cell.setLayoutParams(lp);
            imageStrip.addView(cell);
        }
    }

    private android.graphics.Bitmap thumbBitmap(File f, int px) {
        String key = f.getAbsolutePath() + "@" + px;
        synchronized (thumbCache) {
            android.graphics.Bitmap cached = thumbCache.get(key);
            if (cached != null) return cached;
        }
        try {
            android.graphics.BitmapFactory.Options o = new android.graphics.BitmapFactory.Options();
            o.inJustDecodeBounds = true;
            android.graphics.BitmapFactory.decodeFile(f.getAbsolutePath(), o);
            int sample = 1;
            while (o.outWidth / sample > px * 2 && o.outHeight / sample > px * 2) sample *= 2;
            android.graphics.BitmapFactory.Options d = new android.graphics.BitmapFactory.Options();
            d.inSampleSize = sample;
            android.graphics.Bitmap bmp =
                    android.graphics.BitmapFactory.decodeFile(f.getAbsolutePath(), d);
            if (bmp != null) {
                synchronized (thumbCache) {
                    thumbCache.put(key, bmp);
                }
            }
            return bmp;
        } catch (Throwable t) {
            return null;
        }
    }

    private void insertFileRef(File f) {
        File ws = Workspace.root(this);
        String p;
        try {
            if (f.getAbsolutePath().startsWith(ws.getAbsolutePath() + File.separator)) {
                p = ws.toPath().relativize(f.toPath()).toString();
            } else {
                p = f.getAbsolutePath();
            }
        } catch (Exception e) {
            p = f.getAbsolutePath();
        }
        insertAtCursor("@" + p.replace('\\', '/') + " ");
    }

    private void insertConversationDialog() {
        final List<ChatSession> opts = new ArrayList<>(chatSessions);
        List<String> names = new ArrayList<>();
        for (ChatSession c : opts) names.add(c.name);
        new AlertDialog.Builder(this)
                .setTitle("引用对话")
                .setItems(names.toArray(new String[0]), (d, which) -> {
                    ChatSession ref = opts.get(which);
                    String last = "";
                    for (int i = ref.messages.size() - 1; i >= 0; i--) {
                        ChatSession.Msg m = ref.messages.get(i);
                        if ("assistant".equals(m.role)) {
                            last = m.text;
                            break;
                        }
                    }
                    if (last.isEmpty()) {
                        for (int i = ref.messages.size() - 1; i >= 0; i--) {
                            if ("user".equals(ref.messages.get(i).role)) {
                                last = ref.messages.get(i).text;
                                break;
                            }
                        }
                    }
                    if (last.length() > 600) last = last.substring(0, 600) + "…";
                    insertAtCursor("【引用对话「" + ref.name + "」】\n" + last + "\n\n");
                })
                .show();
    }

    private void insertPlanDialog() {
        EditText e = new EditText(this);
        e.setHint("1. 目标\n2. 步骤…");
        e.setMinLines(4);
        e.setMaxLines(8);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(e);
        new AlertDialog.Builder(this)
                .setTitle("插入计划")
                .setView(scroll)
                .setPositiveButton("插入", (d, w) -> {
                    String p = e.getText().toString().trim();
                    if (!p.isEmpty()) insertAtCursor("【计划】\n" + p + "\n\n");
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void attachFileDialog() {
        final File ws = Workspace.root(this);
        pickFile("选择要引用的文件", f -> {
            String p;
            try {
                if (f.getAbsolutePath().startsWith(ws.getAbsolutePath() + File.separator)) {
                    p = ws.toPath().relativize(f.toPath()).toString();
                } else {
                    p = f.getAbsolutePath();
                }
            } catch (Exception e) {
                p = f.getAbsolutePath();
            }
            insertAtCursor("@" + p.replace('\\', '/') + " ");
        });
    }

    /** 文件选择器：默认工作区（/sdcard），点顶部可切到 Home。 */
    private void pickFile(String title, java.util.function.Consumer<File> onPick) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(12);
        box.setPadding(pad, pad, pad, pad);
        final AlertDialog[] holder = new AlertDialog[1];
        final File[] root = {Workspace.root(this)};
        final TextView path = new TextView(this);
        path.setTextSize(11);
        path.setTextColor(Palette.sub);
        path.setSingleLine(true);
        path.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
        path.setPadding(0, 0, 0, dp(6));
        path.setText(root[0].getAbsolutePath() + "   点此切换工作区/Home");
        LinearLayout treeBox = new LinearLayout(this);
        treeBox.setOrientation(LinearLayout.VERTICAL);
        final FileTree.Callback cb = new FileTree.Callback() {
            @Override
            public void onFile(File f) {
                if (holder[0] != null) holder[0].dismiss();
                onPick.accept(f);
            }

            @Override
            public void onDirTerminal(File d) {
            }

            @Override
            public void onFileLong(File f) {
                fileLongMenu(f);
            }

            @Override
            public void onDirLong(File d) {
                dirLongMenu(d);
            }
        };
        final FileTree.RemoteCallback remoteCb = new FileTree.RemoteCallback() {
            @Override
            public void onRemoteFile(Ssh.Conn conn, String path) {
                if (holder[0] != null) holder[0].dismiss();
                insertAtCursor("请通过 SSH 连接「" + conn.name + "」读取文件 "
                        + path + "\n");
                input.requestFocus();
            }

            @Override
            public void onRemoteTerminal(Ssh.Conn conn) {
                if (holder[0] != null) holder[0].dismiss();
                openSshTerminal(conn);
            }

            @Override
            public void onRemoteLong(Ssh.Conn conn) {
                if (holder[0] != null) holder[0].dismiss();
                sshConnLongMenu(conn);
            }
            @Override
            public void onRemoteDirLong(Ssh.Conn conn, String path) {
                if (holder[0] != null) holder[0].dismiss();
                remoteDirLongMenu(conn, path);
            }
        };
        path.setOnClickListener(v -> {
            root[0] = root[0].getAbsolutePath().equals(ShellExec.homeDir(this).getAbsolutePath())
                    ? Workspace.root(this) : ShellExec.homeDir(this);
            path.setText(root[0].getAbsolutePath() + "   点此切换工作区/Home");
            FileTree.populate(this, treeBox, root[0], cb, Ssh.list(this), remoteCb);
        });
        box.addView(path);
        box.addView(treeBox);
        FileTree.populate(this, treeBox, root[0], cb, Ssh.list(this), remoteCb);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        holder[0] = new AlertDialog.Builder(this)
                .setTitle(title)
                .setView(scroll)
                .setNegativeButton("取消", null)
                .show();
    }

    private void insertAtCursor(String text) {
        int start = Math.max(0, input.getSelectionStart());
        input.getText().insert(start, text);
    }

    /** 命令权限：底部弹层单选卡片。 */
    private void permissionDialog() {
        final Sheet sheet = newSheet("命令权限");
        boolean confirm = "confirm".equals(GoAgent.prefs(this).getString("perm", "full"));
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.addView(optionCard("完全权限", "命令直接执行，适合熟悉的环境", !confirm, () -> {
            GoAgent.prefs(this).edit().putString("perm", "full").apply();
            applyPermissionLabel();
            sheet.dialog.dismiss();
        }));
        col.addView(optionCard("每次确认", "执行前弹窗询问每一条命令", confirm, () -> {
            GoAgent.prefs(this).edit().putString("perm", "confirm").apply();
            applyPermissionLabel();
            sheet.dialog.dismiss();
        }));
        sheet.body.addView(col);
    }

    private void applyPermissionLabel() {
        if (permLabel == null) return;
        boolean confirm = "confirm".equals(GoAgent.prefs(this).getString("perm", "full"));
        permLabel.setText(confirm ? "每次确认 ▾" : "完全权限 ▾");
        permLabel.setTextColor(confirm ? Palette.warn : Palette.icon);
    }

    /** 模型切换：按供应商分组的列表（搜索 / 测试 / 长按修改）。 */
    private void modelDialog() {
        final Sheet sheet = newSheet("模型");
        final EditText search = styledInput("输入模型名称筛选", "");
        sheet.body.addView(search);
        final ScrollView scroll = new ScrollView(this);
        final LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        list.setPadding(dp(2), dp(6), dp(2), dp(2));
        scroll.addView(list);
        sheet.body.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(430)));

        final java.util.Map<String, String> probe = new java.util.HashMap<>();
        final java.util.Map<String, Boolean> folded = new java.util.HashMap<>();
        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            list.removeAllViews();
            ModelPrefs.Profile active = ModelPrefs.load(this);
            if (ModelPrefs.providers(this).isEmpty()) {
                ModelPrefs.load(this);
            }
            String actName = ModelPrefs.activeName(this);
            String actModel = active.currentModel;
            String query = search.getText().toString().trim().toLowerCase();
            boolean any = false;
            for (final ModelPrefs.ProviderConfig pc : ModelPrefs.providers(this)) {
                if (!pc.enabled && !pc.name.equals(actName)) continue;
                List<ModelPrefs.ModelInfo> models = new ArrayList<>();
                for (ModelPrefs.ModelInfo m : pc.models) {
                    if (query.isEmpty() || m.id.toLowerCase().contains(query)) models.add(m);
                }
                if (models.isEmpty() && !query.isEmpty()) continue;
                any = true;

                LinearLayout head = new LinearLayout(this);
                head.setOrientation(LinearLayout.HORIZONTAL);
                head.setGravity(Gravity.CENTER_VERTICAL);
                head.setPadding(dp(6), dp(10), dp(6), dp(6));
                TextView name = new TextView(this);
                name.setText(pc.name + " (" + models.size() + ")");
                name.setTextSize(14);
                name.setTextColor(pc.name.equals(actName) ? Palette.accent : Palette.text2);
                name.setTypeface(Typeface.DEFAULT_BOLD);
                head.addView(name, new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                TextView chev = new TextView(this);
                boolean fold = Boolean.TRUE.equals(folded.get(pc.name));
                chev.setText(fold ? "⌄" : "⌃");
                chev.setTextSize(14);
                chev.setTextColor(Palette.sub);
                head.addView(chev);
                head.setOnClickListener(v -> {
                    folded.put(pc.name, !Boolean.TRUE.equals(folded.get(pc.name)));
                    render[0].run();
                });
                head.setOnLongClickListener(v -> {
                    providerActions(pc.name, render[0]);
                    return true;
                });
                list.addView(head);

                if (fold) continue;
                LinearLayout card = new LinearLayout(this);
                card.setOrientation(LinearLayout.VERTICAL);
                GradientDrawable cb = new GradientDrawable();
                cb.setColor(Palette.card);
                cb.setCornerRadius(dp(12));
                cb.setStroke(dp(1), Palette.divider);
                card.setBackground(cb);
                card.setPadding(dp(10), dp(8), dp(10), dp(8));
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
                clp.bottomMargin = dp(8);
                list.addView(card, clp);

                for (int mi = 0; mi < models.size(); mi++) {
                    final ModelPrefs.ModelInfo m = models.get(mi);
                    if (mi > 0) {
                        View div = new View(this);
                        div.setBackgroundColor(Palette.divider);
                        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
                        dlp.topMargin = dp(6);
                        dlp.bottomMargin = dp(6);
                        card.addView(div, dlp);
                    }
                    final boolean current = pc.name.equals(actName)
                            && m.id.equals(actModel);
                    LinearLayout row = new LinearLayout(this);
                    row.setOrientation(LinearLayout.HORIZONTAL);
                    row.setGravity(Gravity.CENTER_VERTICAL);
                    row.setPadding(0, dp(2), 0, dp(2));
                    row.addView(modelBadge(m.id),
                            new LinearLayout.LayoutParams(dp(26), dp(26)));

                    LinearLayout col = new LinearLayout(this);
                    col.setOrientation(LinearLayout.VERTICAL);
                    LinearLayout.LayoutParams clp2 = new LinearLayout.LayoutParams(0,
                            ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                    clp2.leftMargin = dp(10);
                    TextView mid = new TextView(this);
                    mid.setText(m.id);
                    mid.setTextSize(14);
                    mid.setTextColor(current ? Palette.accent : Palette.text);
                    mid.setSingleLine(true);
                    mid.setEllipsize(android.text.TextUtils.TruncateAt.END);
                    col.addView(mid);
                    LinearLayout tags = new LinearLayout(this);
                    tags.setOrientation(LinearLayout.HORIZONTAL);
                    tags.setPadding(0, dp(3), 0, 0);
                    if (m.vision) tags.addView(modelChip("Image"));
                    if (m.imageOut) tags.addView(modelChip("ImageOut"));
                    if (m.audio) tags.addView(modelChip("Audio"));
                    if (m.audioOut) tags.addView(modelChip("AudioOut"));
                    if (m.videoOut) tags.addView(modelChip("VideoOut"));
                    if (m.video) tags.addView(modelChip("Video"));
                    if (m.reasoning) tags.addView(modelChip("Think"));
                    if (m.tools) tags.addView(modelChip("Tools"));
                    tags.addView(modelChip("↑ " + ModelPrefs.formatTokenValue(m.ctxIn)));
                    tags.addView(modelChip("↓ " + ModelPrefs.formatTokenValue(m.ctxOut)));
                    col.addView(tags);
                    String st = probe.get(pc.name + "\u0000" + m.id);
                    if (st != null) {
                        TextView status = new TextView(this);
                        status.setText(st);
                        status.setTextSize(11);
                        status.setTextColor(st.startsWith("✓") ? Palette.run : Palette.stop);
                        status.setPadding(0, dp(3), 0, 0);
                        col.addView(status);
                    }
                    row.addView(col, clp2);

                    TextView test = new TextView(this);
                    test.setText("测试");
                    test.setTextSize(12);
                    test.setTextColor(Palette.accent);
                    test.setPadding(dp(8), dp(4), dp(2), dp(4));
                    test.setOnClickListener(v -> {
                        probe.put(pc.name + "\u0000" + m.id, "测试中…");
                        render[0].run();
                        worker.execute(() -> {
                            String msg = probeModel(pc, m.id);
                            ui.post(() -> {
                                probe.put(pc.name + "\u0000" + m.id, msg);
                                render[0].run();
                            });
                        });
                    });
                    row.addView(test);

                    row.setOnClickListener(v -> {
                        String oldId = ModelPrefs.currentId(ModelPrefs.load(this));
                        ModelPrefs.setCurrentModel(this, pc.name, m.id);
                        refreshModeLabel();
                        if (busy) {
                            GoAgent.setLiveModel(m.id);
                            if (currentChat != null) {
                                currentChat.add("info", "模型已切换："
                                        + (oldId.isEmpty() ? "无" : oldId)
                                        + " → " + m.id + "（运行中实时生效）");
                                renderMessages();
                                saveSessions();
                            }
                        }
                        sheet.dialog.dismiss();
                    });
                    row.setOnLongClickListener(v -> {
                        new AlertDialog.Builder(this)
                                .setTitle(m.id)
                                .setItems(new String[]{"修改模型", "删除模型"}, (d, w) -> {
                                    if (w == 0) {
                                        modelEditSheet(pc.name, m, render[0]);
                                    } else {
                                        ModelPrefs.removeModel(this, pc.name, m.id);
                                        refreshModeLabel();
                                        render[0].run();
                                    }
                                })
                                .show();
                        return true;
                    });
                    card.addView(row);
                }
            }
            if (!any) {
                TextView empty = new TextView(this);
                empty.setText("还没有模型；先在「模型提供商」里配置并获取模型");
                empty.setTextSize(12);
                empty.setTextColor(Palette.sub);
                empty.setPadding(dp(8), dp(12), dp(8), dp(12));
                list.addView(empty);
            }
        };
        search.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                render[0].run();
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });
        render[0].run();

        View div = new View(this);
        div.setBackgroundColor(Palette.divider);
        sheet.body.addView(div, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1)));

        TextView effort = modelMenuItem("推理等级："
                + ModelPrefs.effortLabel(ModelPrefs.load(this).effort) + "  ▸");
        effort.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("推理等级")
                .setItems(ModelPrefs.EFFORT_LABELS, (d, w) -> {
                    ModelPrefs.Profile p = ModelPrefs.load(this);
                    p.effort = ModelPrefs.EFFORTS[w];
                    ModelPrefs.save(this, p);
                    refreshModeLabel();
                    sheet.dialog.dismiss();
                })
                .show());
        sheet.body.addView(effort);
        TextView settings = modelMenuItem("模型提供商…");
        settings.setOnClickListener(v -> {
            sheet.dialog.dismiss();
            providerListDialog();
        });
        sheet.body.addView(settings);
    }

    /** 模型标签小胶囊。 */
    private TextView modelChip(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(10);
        t.setTextColor(Palette.accent);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.light ? 0x142F6BFF : 0x223B82F6);
        bg.setCornerRadius(dp(6));
        t.setBackground(bg);
        t.setPadding(dp(6), dp(1), dp(6), dp(1));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(4);
        t.setLayoutParams(lp);
        return t;
    }

    /** 模型长按修改：ID / 图片 / 工具 / 上下文。 */
    private void modelEditSheet(String provider, final ModelPrefs.ModelInfo m,
                                final Runnable onChange) {
        final Sheet sheet = newPage("编辑模型");
        EditText id = styledInput("模型 ID", m.id);
        sheet.body.addView(id);

        sheet.body.addView(caption("能力"));
        android.widget.Switch enabled = new android.widget.Switch(this);
        enabled.setText("启用（出现在模型切换列表）");
        enabled.setTextSize(14);
        enabled.setChecked(m.enabled);
        sheet.body.addView(enabled);
        android.widget.Switch vision = new android.widget.Switch(this);
        vision.setText("图片输入");
        vision.setTextSize(14);
        vision.setChecked(m.vision);
        sheet.body.addView(vision);
        android.widget.Switch imageOut = new android.widget.Switch(this);
        imageOut.setText("图片输出");
        imageOut.setTextSize(14);
        imageOut.setChecked(m.imageOut);
        sheet.body.addView(imageOut);
        android.widget.Switch audio = new android.widget.Switch(this);
        audio.setText("语音输入");
        audio.setTextSize(14);
        audio.setChecked(m.audio);
        sheet.body.addView(audio);
        android.widget.Switch audioOut = new android.widget.Switch(this);
        audioOut.setText("语音输出");
        audioOut.setTextSize(14);
        audioOut.setChecked(m.audioOut);
        sheet.body.addView(audioOut);
        android.widget.Switch video = new android.widget.Switch(this);
        video.setText("视频输入");
        video.setTextSize(14);
        video.setChecked(m.video);
        sheet.body.addView(video);
        android.widget.Switch videoOut = new android.widget.Switch(this);
        videoOut.setText("视频输出");
        videoOut.setTextSize(14);
        videoOut.setChecked(m.videoOut);
        sheet.body.addView(videoOut);

        sheet.body.addView(caption("思考档位"));
        android.widget.CheckBox disableThink = new android.widget.CheckBox(this);
        disableThink.setText("可以关闭思考");
        disableThink.setTextSize(14);
        boolean effortsUnset0 = m.efforts == null || m.efforts.trim().isEmpty();
        disableThink.setChecked(effortsUnset0 || m.disableThink);
        sheet.body.addView(disableThink);
        final String[] levels = {"minimal", "low", "medium", "high", "xhigh", "max"};
        final String[] levelLabels = {"极低 (minimal)", "低 (low)", "中 (medium)",
                "高 (high)", "极高 (xhigh)", "最高 (max)"};
        final java.util.LinkedHashSet<String> supported = new java.util.LinkedHashSet<>();
        if (!effortsUnset0) {
            for (String s : m.efforts.split(",")) {
                if (!s.trim().isEmpty()) supported.add(s.trim());
            }
        } else {
            supported.add("minimal");
            supported.add("low");
            supported.add("high");
            supported.add("max");
        }
        for (int i = 0; i < levels.length; i++) {
            android.widget.CheckBox cb = new android.widget.CheckBox(this);
            cb.setText(levelLabels[i]);
            cb.setTextSize(14);
            cb.setChecked(supported.contains(levels[i]));
            final String lv = levels[i];
            cb.setOnCheckedChangeListener((b, c) -> {
                if (c) supported.add(lv);
                else supported.remove(lv);
            });
            sheet.body.addView(cb);
        }

        EditText ctxIn = styledInput("输入上下文，如 1m / 128k",
                ModelPrefs.formatTokenValue(m.ctxIn));
        sheet.body.addView(ctxIn);
        EditText ctxOut = styledInput("输出上限，如 32k",
                ModelPrefs.formatTokenValue(m.ctxOut));
        sheet.body.addView(ctxOut);
        sheetActions(sheet, textButton("取消", Palette.sub, v -> sheet.dialog.dismiss()),
                filledButton("保存", v -> {
                    ModelPrefs.ModelInfo info = new ModelPrefs.ModelInfo();
                    info.enabled = enabled.isChecked();
                    info.vision = vision.isChecked();
                    info.imageOut = imageOut.isChecked();
                    info.audio = audio.isChecked();
                    info.audioOut = audioOut.isChecked();
                    info.video = video.isChecked();
                    info.videoOut = videoOut.isChecked();
                    info.disableThink = disableThink.isChecked();
                    info.efforts = android.text.TextUtils.join(",", supported);
                    info.ctxIn = ModelPrefs.parseTokenValue(ctxIn.getText().toString(),
                            m.ctxIn);
                    info.ctxOut = ModelPrefs.parseTokenValue(ctxOut.getText().toString(),
                            m.ctxOut);
                    ModelPrefs.updateModel(this, provider, m.id, info,
                            id.getText().toString());
                    sheet.dialog.dismiss();
                    refreshModeLabel();
                    if (onChange != null) onChange.run();
                }));
    }

    /** 模型提供商列表：多选（全选/启用/停用/删除）、点击进入配置、长按多选。 */
    private void providerListDialog() {
        final Sheet sheet = newPage("模型提供商");
        final LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.VERTICAL);
        sheet.body.addView(body);
        final java.util.LinkedHashSet<String> sel = new java.util.LinkedHashSet<>();
        final boolean[] selectMode = {false};
        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            body.removeAllViews();
            LinearLayout bar = new LinearLayout(this);
            bar.setOrientation(LinearLayout.HORIZONTAL);
            bar.setGravity(Gravity.CENTER_VERTICAL);
            bar.setPadding(dp(2), dp(4), dp(2), dp(6));
            if (!selectMode[0]) {
                TextView mode = smallButton("☑ 多选", v -> {
                    selectMode[0] = true;
                    sel.clear();
                    render[0].run();
                });
                bar.addView(mode);
                View sp = new View(this);
                bar.addView(sp, new LinearLayout.LayoutParams(0, 1, 1f));
                TextView add = smallButton("＋ 新建", v -> {
                    sheet.dialog.dismiss();
                    providerEditDialog(null, null);
                });
                bar.addView(add);
            } else {
                TextView info = new TextView(this);
                info.setText("已选 " + sel.size() + " 项");
                info.setTextSize(13);
                info.setTextColor(Palette.accent);
                info.setPadding(dp(4), 0, dp(10), 0);
                bar.addView(info);
                bar.addView(smallButton("全选", v -> {
                    sel.clear();
                    for (ModelPrefs.ProviderConfig pc : ModelPrefs.providers(this)) {
                        sel.add(pc.name);
                    }
                    render[0].run();
                }));
                bar.addView(smallButton("启用", v -> {
                    ModelPrefs.setProvidersEnabled(this, new ArrayList<>(sel), true);
                    refreshModeLabel();
                    render[0].run();
                }));
                bar.addView(smallButton("停用", v -> {
                    ModelPrefs.setProvidersEnabled(this, new ArrayList<>(sel), false);
                    refreshModeLabel();
                    render[0].run();
                }));
                bar.addView(smallButton("删除", v -> {
                    ModelPrefs.deleteProviders(this, new ArrayList<>(sel));
                    sel.clear();
                    refreshModeLabel();
                    render[0].run();
                }));
                TextView exit = new TextView(this);
                exit.setText("✕");
                exit.setTextSize(15);
                exit.setTextColor(Palette.sub);
                exit.setPadding(dp(8), dp(4), dp(4), dp(4));
                exit.setOnClickListener(v -> {
                    selectMode[0] = false;
                    sel.clear();
                    render[0].run();
                });
                bar.addView(exit);
            }
            body.addView(bar);

            List<ModelPrefs.ProviderConfig> list = ModelPrefs.providers(this);
            if (list.isEmpty()) {
                ModelPrefs.load(this);
                list = ModelPrefs.providers(this);
            }
            String act = ModelPrefs.activeName(this);
            for (final ModelPrefs.ProviderConfig pc : list) {
                LinearLayout card = new LinearLayout(this);
                card.setOrientation(LinearLayout.HORIZONTAL);
                card.setGravity(Gravity.CENTER_VERTICAL);
                GradientDrawable bg = new GradientDrawable();
                bg.setColor(Palette.card);
                bg.setCornerRadius(dp(12));
                bg.setStroke(dp(1), pc.name.equals(act) ? Palette.accent : Palette.divider);
                card.setBackground(bg);
                card.setPadding(dp(10), dp(10), dp(10), dp(10));
                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
                lp.bottomMargin = dp(8);
                card.setLayoutParams(lp);

                if (selectMode[0]) {
                    TextView check = new TextView(this);
                    check.setText(sel.contains(pc.name) ? "☑" : "☐");
                    check.setTextSize(18);
                    check.setTextColor(sel.contains(pc.name) ? Palette.accent : Palette.sub);
                    check.setPadding(0, 0, dp(10), 0);
                    check.setOnClickListener(v -> {
                        if (sel.contains(pc.name)) sel.remove(pc.name);
                        else sel.add(pc.name);
                        render[0].run();
                    });
                    card.addView(check);
                }

                TextView badge = new TextView(this);
                badge.setText(pc.name.isEmpty() ? "?" : pc.name.substring(0, 1)
                        .toUpperCase(java.util.Locale.ROOT));
                badge.setTextColor(0xFFFFFFFF);
                badge.setTextSize(13);
                badge.setGravity(Gravity.CENTER);
                badge.setTypeface(Typeface.DEFAULT_BOLD);
                GradientDrawable bbg = new GradientDrawable();
                bbg.setColor(Palette.accent);
                bbg.setCornerRadius(dp(10));
                badge.setBackground(bbg);
                card.addView(badge, new LinearLayout.LayoutParams(dp(38), dp(38)));

                LinearLayout col = new LinearLayout(this);
                col.setOrientation(LinearLayout.VERTICAL);
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                clp.leftMargin = dp(10);
                TextView name = new TextView(this);
                name.setText(pc.name);
                name.setTextSize(15);
                name.setTypeface(Typeface.DEFAULT_BOLD);
                name.setTextColor(Palette.text);
                col.addView(name);
                LinearLayout tags = new LinearLayout(this);
                tags.setOrientation(LinearLayout.HORIZONTAL);
                tags.setPadding(0, dp(3), 0, 0);
                tags.addView(modelChip(pc.upstream));
                tags.addView(modelChip(pc.models.size() + " 个模型"));
                col.addView(tags);
                card.addView(col, clp);

                TextView status = new TextView(this);
                status.setText(pc.enabled ? "已启用" : "已停用");
                status.setTextSize(11);
                status.setTextColor(pc.enabled ? Palette.run : Palette.sub);
                GradientDrawable sbg = new GradientDrawable();
                sbg.setColor(pc.enabled ? (Palette.light ? 0x142E9E6B : 0x227FD6A4)
                        : Palette.fieldBg);
                sbg.setCornerRadius(dp(8));
                status.setBackground(sbg);
                status.setPadding(dp(8), dp(3), dp(8), dp(3));
                card.addView(status);
                TextView chev = new TextView(this);
                chev.setText("›");
                chev.setTextSize(16);
                chev.setTextColor(Palette.sub);
                chev.setPadding(dp(8), 0, dp(2), 0);
                card.addView(chev);

                card.setOnClickListener(v -> {
                    if (selectMode[0]) {
                        if (sel.contains(pc.name)) sel.remove(pc.name);
                        else sel.add(pc.name);
                        render[0].run();
                    } else {
                        sheet.dialog.dismiss();
                        providerEditDialog(pc.name, null);
                    }
                });
                card.setOnLongClickListener(v -> {
                    selectMode[0] = true;
                    sel.add(pc.name);
                    render[0].run();
                    return true;
                });
                body.addView(card);
            }
            if (list.isEmpty()) {
                TextView empty = new TextView(this);
                empty.setText("还没有模型提供商，点右上角「＋ 新建」");
                empty.setTextSize(12);
                empty.setTextColor(Palette.sub);
                empty.setPadding(dp(6), dp(10), dp(6), dp(10));
                body.addView(empty);
            }
        };
        render[0].run();
    }

    /** 新建 / 编辑供应商（全屏页，功能与原 API 设置一致）。 */
    private void providerEditDialog(final String existingName, final Runnable onChange) {
        apiPage(existingName, onChange);
    }

    private ModelPrefs.Profile newModelProfile() {
        ModelPrefs.Profile p = new ModelPrefs.Profile();
        ModelPrefs.Profile cur = ModelPrefs.load(this);
        p.systemPrompt = cur.systemPrompt;
        p.effort = cur.effort;
        p.retry = cur.retry;
        p.toolRounds = cur.toolRounds;
        p.translateThinking = cur.translateThinking;
        p.thinkingModel = cur.thinkingModel;
        p.providerName = "";
        p.upstream = "OpenAI";
        return p;
    }

    /** 模型连通性测试：发一条最小 chat 请求，返回 "✓ 连接正常 · Xms"。 */
    private String probeModel(ModelPrefs.ProviderConfig pc, String modelId) {
        long t0 = System.currentTimeMillis();
        try {
            String url = pc.baseUrl.trim().replaceAll("/+$", "");
            if (!pc.fullUrl && !url.endsWith("/chat/completions")) {
                url += "/chat/completions";
            }
            javax.net.ssl.SSLContext sc = javax.net.ssl.SSLContext.getInstance("TLS");
            sc.init(null, new javax.net.ssl.TrustManager[]{
                    new javax.net.ssl.X509TrustManager() {
                        public void checkClientTrusted(java.security.cert.X509Certificate[] c,
                                                       String a) { }
                        public void checkServerTrusted(java.security.cert.X509Certificate[] c,
                                                       String a) { }
                        public java.security.cert.X509Certificate[] getAcceptedIssuers() {
                            return new java.security.cert.X509Certificate[0];
                        }
                    }}, new java.security.SecureRandom());
            java.net.HttpURLConnection conn = (java.net.HttpURLConnection)
                    new URL(url).openConnection();
            if (conn instanceof javax.net.ssl.HttpsURLConnection) {
                ((javax.net.ssl.HttpsURLConnection) conn).setSSLSocketFactory(
                        sc.getSocketFactory());
                ((javax.net.ssl.HttpsURLConnection) conn).setHostnameVerifier(
                        (h, s) -> true);
            }
            conn.setConnectTimeout(12000);
            conn.setReadTimeout(20000);
            conn.setDoOutput(true);
            conn.setRequestMethod("POST");
            conn.setRequestProperty("Content-Type", "application/json");
            if (!pc.firstKey().isEmpty()) {
                conn.setRequestProperty("Authorization", "Bearer " + pc.firstKey());
            }
            JSONObject body = new JSONObject()
                    .put("model", modelId)
                    .put("messages", new JSONArray().put(new JSONObject()
                            .put("role", "user").put("content", "hi")))
                    .put("max_tokens", 1)
                    .put("stream", false);
            conn.getOutputStream().write(body.toString().getBytes(StandardCharsets.UTF_8));
            conn.getOutputStream().close();
            int code = conn.getResponseCode();
            conn.disconnect();
            long ms = System.currentTimeMillis() - t0;
            return code == 200 ? "✓ 连接正常 · " + ms + "ms"
                    : "✗ HTTP " + code + " · " + ms + "ms";
        } catch (Exception e) {
            return "✗ " + (e.getMessage() == null ? e.getClass().getSimpleName()
                    : e.getMessage());
        }
    }

    /** 供应商（模型分组标题）长按：编辑 / 删除。 */
    private void providerActions(final String name, final Runnable onChange) {
        new AlertDialog.Builder(this)
                .setTitle(name)
                .setItems(new String[]{"编辑提供商", "删除模型提供商"}, (d, w) -> {
                    if (w == 0) {
                        providerEditDialog(name, onChange);
                    } else {
                        List<String> names = new ArrayList<>();
                        names.add(name);
                        ModelPrefs.deleteProviders(this, names);
                        refreshModeLabel();
                        if (onChange != null) onChange.run();
                    }
                })
                .show();
    }


    private TextView modelMenuItem(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(14);
        t.setTextColor(Palette.icon);
        t.setPadding(dp(10), dp(12), dp(10), dp(12));
        return t;
    }

    private List<String> fetchModelIds(String base, String key) {
        List<String> out = new ArrayList<>();
        for (ModelPrefs.ModelInfo m : fetchModelInfos(base, key)) out.add(m.id);
        return out;
    }

    /** 拉取模型列表并尽量识别上下文窗口（接口不提供时按模型名推断）。 */
    private List<ModelPrefs.ModelInfo> fetchModelInfos(String base, String key) {
        List<ModelPrefs.ModelInfo> out = new ArrayList<>();
        try {
            String url = base.replaceAll("/+$", "");
            if (url.endsWith("/chat/completions")) {
                url = url.substring(0, url.length() - "/chat/completions".length());
            }
            url += "/models";
            HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setConnectTimeout(8000);
            conn.setReadTimeout(8000);
            if (!key.isEmpty()) {
                conn.setRequestProperty("Authorization", "Bearer " + key);
            }
            if (conn.getResponseCode() != 200) {
                conn.disconnect();
                return out;
            }
            BufferedReader r = new BufferedReader(
                    new InputStreamReader(conn.getInputStream(), StandardCharsets.UTF_8));
            StringBuilder sb = new StringBuilder();
            try {
                char[] buf = new char[4096];
                int n;
                while ((n = r.read(buf)) >= 0) sb.append(buf, 0, n);
            } finally {
                r.close();
            }
            conn.disconnect();
            JSONArray data = new JSONObject(sb.toString()).optJSONArray("data");
            if (data != null) {
                for (int i = 0; i < data.length(); i++) {
                    JSONObject m = data.optJSONObject(i);
                    if (m == null) continue;
                    String id = m.optString("id", "");
                    if (id.isEmpty()) continue;
                    ModelPrefs.ModelInfo info = new ModelPrefs.ModelInfo(id);
                    // 常见上下文窗口字段（不同网关命名不同）
                    int ctx = 0;
                    String[] keys = {"context_length", "context_window",
                            "max_context_length", "max_input_tokens", "input_token_limit",
                            "max_tokens"};
                    for (String k : keys) {
                        long v = m.optLong(k, 0);
                        if (v > 0) {
                            ctx = (int) Math.min(v, Integer.MAX_VALUE);
                            break;
                        }
                    }
                    if (ctx > 0) info.ctxIn = ctx;
                    out.add(info);
                }
            }
        } catch (Exception ignored) {
        }
        return out;
    }

    private static final String[][] SLASH_COMMANDS = {
            {"new", "新建会话"},
            {"clear", "清空当前会话"},
            {"compact", "压缩上下文（AI 摘要）"},
            {"model", "切换 / 配置模型"},
            {"terminal", "打开终端"},
            {"export", "导出对话为 Markdown"},
            {"memory", "查看 / 编辑记忆"},
            {"settings", "工具与外观设置"},
            {"api", "API 设置"},
            {"stats", "用量与统计"},
            {"help", "查看指令帮助"},
    };

    /** 输入以 / 开头且无空格时，在输入框上方展开命令面板。 */
    private void updateSlashPalette() {
        if (slashBox == null || input == null) return;
        String t = input.getText().toString();
        boolean show = t.startsWith("/") && !t.contains(" ") && !busy;
        if (!show) {
            slashBox.setVisibility(View.GONE);
            return;
        }
        String prefix = t.substring(1).toLowerCase();
        slashBox.removeAllViews();
        int shown = 0;
        for (String[] cmd : SLASH_COMMANDS) {
            if (!prefix.isEmpty() && !cmd[0].startsWith(prefix)) continue;
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(10), dp(8), dp(10), dp(8));
            TextView name = new TextView(this);
            name.setText("/" + cmd[0]);
            name.setTextSize(13);
            name.setTypeface(Typeface.DEFAULT_BOLD);
            name.setTextColor(Palette.accent);
            row.addView(name);
            TextView desc = new TextView(this);
            desc.setText("  " + cmd[1]);
            desc.setTextSize(12);
            desc.setTextColor(Palette.sub);
            desc.setSingleLine(true);
            desc.setEllipsize(android.text.TextUtils.TruncateAt.END);
            row.addView(desc, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            row.setOnClickListener(v -> {
                input.setText("");
                handleSlash("/" + cmd[0]);
            });
            slashBox.addView(row);
            shown++;
            if (shown >= 6) break;
        }
        slashBox.setVisibility(shown > 0 ? View.VISIBLE : View.GONE);
    }

    private void handleSlash(String text) {
        String cmd = text.substring(1).trim().toLowerCase();
        String head = cmd.split("\\s+")[0];
        ChatSession s = currentChat;
        switch (head) {
            case "new":
                newChatSession();
                return;
            case "clear":
                s.messages.clear();
                s.clearHistory();
                lastCtxTokens = -1;
                lastCachePct = -1;
                lastTokPerSec = 0;
                renderMessages();
                saveSessions();
                Toast.makeText(this, "已清空当前会话", Toast.LENGTH_SHORT).show();
                return;
            case "terminal":
                showTerminal();
                return;
            case "api":
                providerListDialog();
                return;
            case "compact":
                compressContext();
                return;
            case "model":
                modelDialog();
                return;
            case "export":
                exportChat();
                return;
            case "memory":
                memoryDialog();
                return;
            case "settings":
                toolSettingsDialog();
                return;
            case "stats":
                showStats();
                return;
            case "help":
                s.add("info", "可用指令：/new 新建 · /clear 清空 · /compact 压缩上下文 · "
                        + "/model 切模型 · /export 导出 · /memory 记忆 · /stats 统计 · "
                        + "/terminal 终端 · /settings 设置 · /api API 设置 · /help 帮助。"
                        + "消息长按可复制 / 引用 / 重新生成。");
                break;
            default:
                s.add("info", "未知指令 /" + head + "，输入 /help 查看");
                break;
        }
        renderMessages();
        saveSessions();
    }

    /** 「每次确认」模式下由 worker 线程同步等待弹窗结果。 */
    private boolean confirmOnUi(String command, GoAgent.CancelToken token) {
        final CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = {false};
        final AlertDialog[] holder = new AlertDialog[1];
        runOnUiThread(() -> holder[0] = new AlertDialog.Builder(this)
                .setTitle("执行命令")
                .setMessage(command)
                .setPositiveButton("执行", (d, w) -> {
                    ok[0] = true;
                    latch.countDown();
                })
                .setNegativeButton("拒绝", (d, w) -> latch.countDown())
                .setOnCancelListener(d -> latch.countDown())
                .show());
        try {
            while (!latch.await(500, TimeUnit.MILLISECONDS)) {
                if (token.isCancelled()) {
                    runOnUiThread(() -> {
                        if (holder[0] != null) holder[0].dismiss();
                    });
                    return false;
                }
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
        return ok[0];
    }

    // ------------------------------------------------------------ 底部指标

    private void refreshMetrics() {
        if (currentChat == null) return;
        ModelPrefs.Profile prof = ModelPrefs.load(this);
        // 用量圈常驻消息框，旁边只显示「上下文 x%」
        if (!ModelPrefs.isEnabled(prof)) {
            if (statsRow != null) statsRow.setVisibility(View.VISIBLE);
            long ctx = estimateContextTokens(currentChat);
            if (ctxRing != null) ctxRing.setProgress(Math.min(1f, ctx / 128000f));
            if (ctxPctText != null) {
                ctxPctText.setText("上下文 " + Math.min(100, (int) (ctx * 100 / 128000)) + "%");
            }
            return;
        }
        ModelPrefs.ModelInfo cur = ModelPrefs.current(prof);
        long limit = cur != null && cur.ctxIn > 0 ? cur.ctxIn : 128000;
        long ctx = lastCtxTokens >= 0 ? lastCtxTokens : estimateContextTokens(currentChat);
        int pct = (int) Math.min(100, ctx * 100 / Math.max(1, limit));
        if (statsRow != null) statsRow.setVisibility(View.VISIBLE);
        if (ctxRing != null) ctxRing.setProgress(pct / 100f);
        if (ctxPctText != null) ctxPctText.setText("上下文 " + pct + "%");
    }

    private static long estimateContextTokens(ChatSession s) {
        long chars = 200;
        for (ChatSession.Msg m : s.messages) {
            chars += m.text.length();
        }
        return chars / 4;
    }

    private static String fmtK(long n) {
        if (n >= 1000000) return String.format("%.1fM", n / 1000000.0);
        if (n >= 1000) return String.format("%.1fk", n / 1000.0);
        return String.valueOf(n);
    }

    private static int countUser(ChatSession s) {
        int n = 0;
        for (ChatSession.Msg m : s.messages) {
            if ("user".equals(m.role)) n++;
        }
        return n;
    }

    private static String cap(String s, int max) {
        return s.length() <= max ? s : s.substring(0, max) + "\n…[截断]";
    }

    // ------------------------------------------------------------ 页面切换

    /** 打开 HuxerUI 终端页（独立 Activity；返回键回到聊天）。 */
    private void showTerminal() {
        startActivity(new Intent(this, TerminalActivity.class));
    }


    // ------------------------------------------------------------ 左侧抽屉

    private LinearLayout buildDrawer() {
        LinearLayout p = new LinearLayout(this);
        p.setOrientation(LinearLayout.VERTICAL);
        p.setBackgroundColor(Palette.bar);
        p.setPadding(dp(16), dp(20), dp(16), dp(16));

        LinearLayout brand = new LinearLayout(this);
        brand.setOrientation(LinearLayout.HORIZONTAL);
        brand.setGravity(Gravity.CENTER_VERTICAL);
        View brandDot = new View(this);
        GradientDrawable brandDotBg = new GradientDrawable();
        brandDotBg.setShape(GradientDrawable.OVAL);
        brandDotBg.setColor(Palette.accent);
        brandDot.setBackground(brandDotBg);
        brand.addView(brandDot, new LinearLayout.LayoutParams(dp(12), dp(12)));
        TextView head = new TextView(this);
        head.setText("bocode");
        head.setTextColor(Palette.accent);
        head.setTextSize(20);
        head.setTypeface(Typeface.DEFAULT_BOLD);
        LinearLayout.LayoutParams headLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        headLp.leftMargin = dp(9);
        head.setLayoutParams(headLp);
        brand.addView(head);
        p.addView(brand);
        TextView headSub = new TextView(this);
        headSub.setText("Android AI 编程助手");
        headSub.setTextColor(Palette.sub);
        headSub.setTextSize(11);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        subLp.leftMargin = dp(21);
        subLp.topMargin = dp(3);
        headSub.setLayoutParams(subLp);
        p.addView(headSub);

        LinearLayout tabs = new LinearLayout(this);
        tabs.setOrientation(LinearLayout.HORIZONTAL);
        GradientDrawable tabsBg = new GradientDrawable();
        tabsBg.setColor(Palette.fieldBg);
        tabsBg.setCornerRadius(dp(22));
        tabs.setBackground(tabsBg);
        tabs.setPadding(dp(4), dp(4), dp(4), dp(4));
        LinearLayout.LayoutParams tabsLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tabsLp.topMargin = dp(14);
        tabSessions = tabView("会话");
        tabSessions.setOnClickListener(v -> switchDrawerTab(false));
        tabFiles = tabView("文件");
        tabFiles.setOnClickListener(v -> switchDrawerTab(true));
        tabs.addView(tabSessions, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        tabs.addView(tabFiles, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        p.addView(tabs, tabsLp);

        FrameLayout content = new FrameLayout(this);
        LinearLayout.LayoutParams contentLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        contentLp.topMargin = dp(6);

        LinearLayout sessionsCol = new LinearLayout(this);
        sessionsCol.setOrientation(LinearLayout.VERTICAL);

        // 搜索框：黑白矢量放大镜图标 + 圆角输入框
        LinearLayout searchRow = new LinearLayout(this);
        searchRow.setOrientation(LinearLayout.HORIZONTAL);
        searchRow.setGravity(Gravity.CENTER_VERTICAL);
        GradientDrawable searchBg = new GradientDrawable();
        searchBg.setColor(Palette.btn);
        searchBg.setCornerRadius(dp(10));
        searchRow.setBackground(searchBg);

        android.widget.ImageView searchIcon = new android.widget.ImageView(this);
        searchIcon.setImageResource(R.drawable.ic_search);
        searchIcon.setColorFilter(Palette.sub);
        searchIcon.setPadding(dp(10), 0, dp(6), 0);
        searchRow.addView(searchIcon, new LinearLayout.LayoutParams(
                dp(26), dp(26)));

        sessionSearch = new EditText(this);
        sessionSearch.setHint("搜索会话…");
        sessionSearch.setTextSize(13);
        sessionSearch.setSingleLine(true);
        sessionSearch.setTextColor(Palette.text);
        sessionSearch.setHintTextColor(Palette.sub);
        sessionSearch.setBackgroundColor(Color.TRANSPARENT);
        sessionSearch.setPadding(0, dp(8), dp(10), dp(8));
        searchRow.addView(sessionSearch, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams ssLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        ssLp.bottomMargin = dp(6);
        sessionsCol.addView(searchRow, ssLp);
        sessionSearch.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                sessionFilter = s.toString().trim().toLowerCase();
                refreshSessionList();
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });

        ScrollView sessionScroll = new ScrollView(this);
        sessionScroll.setFillViewport(true);
        sessionListContainer = new LinearLayout(this);
        sessionListContainer.setOrientation(LinearLayout.VERTICAL);
        sessionScroll.addView(sessionListContainer, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        sessionsCol.addView(sessionScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        sessionsPage = sessionsCol;
        content.addView(sessionsPage, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        LinearLayout files = new LinearLayout(this);
        files.setOrientation(LinearLayout.VERTICAL);
        filesPathCaption = new TextView(this);
        filesPathCaption.setText(Workspace.path(this));
        filesPathCaption.setTextColor(Palette.sub);
        filesPathCaption.setTextSize(11);
        filesPathCaption.setSingleLine(true);
        filesPathCaption.setEllipsize(android.text.TextUtils.TruncateAt.START);
        filesPathCaption.setPadding(0, dp(4), 0, dp(4));
        filesPathCaption.setOnClickListener(v -> {
            filesRootOverride = filesRootOverride == null ? ShellExec.homeDir(this) : null;
            filesPathCaption.setText(filesRootOverride == null
                    ? Workspace.path(this) + "（工作区）"
                    : filesRootOverride.getAbsolutePath() + "（Home）");
            refreshFileTree();
        });
        files.addView(filesPathCaption);
        ScrollView treeScroll = new ScrollView(this);
        treeScroll.setFillViewport(true);
        fileTreeContainer = new LinearLayout(this);
        fileTreeContainer.setOrientation(LinearLayout.VERTICAL);
        treeScroll.addView(fileTreeContainer, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        files.addView(treeScroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        filesPage = files;
        filesPage.setVisibility(View.GONE);
        content.addView(filesPage, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        p.addView(content, contentLp);

        drawerAction = new Button(this);
        drawerAction.setAllCaps(false);
        drawerAction.setTextSize(14);
        drawerAction.setTypeface(Typeface.DEFAULT_BOLD);
        GradientDrawable actionBg = new GradientDrawable();
        actionBg.setColor(Palette.accent);
        actionBg.setCornerRadius(dp(16));
        drawerAction.setBackground(actionBg);
        drawerAction.setStateListAnimator(null);
        drawerAction.setTextColor(0xFFFFFFFF);
        drawerAction.setPadding(dp(12), dp(12), dp(12), dp(12));
        LinearLayout.LayoutParams actionLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        actionLp.topMargin = dp(10);
        drawerAction.setOnClickListener(v -> {
            if (filesTab) {
                refreshFileTree();
            } else {
                newChatSession();
                drawer.close();
            }
        });
        p.addView(drawerAction, actionLp);

        styleTabs();
        return p;
    }

    private TextView tabView(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(14);
        t.setGravity(Gravity.CENTER);
        t.setPadding(0, dp(9), 0, dp(9));
        return t;
    }

    /** 选中标签：accent 胶囊；未选中：透明。 */
    private void applyTabPill(TextView t, boolean active) {
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(18));
        bg.setColor(active ? Palette.accent : Color.TRANSPARENT);
        t.setBackground(bg);
        t.setTextColor(active ? 0xFFFFFFFF : Palette.sub);
        t.setTypeface(active ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
    }

    private void styleTabs() {
        applyTabPill(tabSessions, !filesTab);
        applyTabPill(tabFiles, filesTab);
        sessionsPage.setVisibility(filesTab ? View.GONE : View.VISIBLE);
        filesPage.setVisibility(filesTab ? View.VISIBLE : View.GONE);
        drawerAction.setText(filesTab ? "刷新文件" : "＋ 新建会话");
    }

    private void switchDrawerTab(boolean files) {
        if (filesTab == files) return;
        filesTab = files;
        styleTabs();
        if (filesTab) refreshFileTree();
    }

    private void refreshDrawer() {
        refreshSessionList();
        if (filesTab) refreshFileTree();
    }

    // ------------------------------------------------------------ 会话列表

    private void newChatSession() {
        // 复用空缺编号：删掉会话2后再新建仍是「会话2」，编号不会越涨越大
        java.util.HashSet<Integer> used = new java.util.HashSet<>();
        java.util.regex.Matcher m;
        for (ChatSession s : chatSessions) {
            m = java.util.regex.Pattern.compile("^会话(\\d+)$").matcher(s.name);
            if (m.matches()) used.add(Integer.parseInt(m.group(1)));
        }
        int n = 1;
        while (used.contains(n)) n++;
        chatCounter = Math.max(chatCounter, n);
        ChatSession s = new ChatSession("会话" + n);
        chatSessions.add(s);
        currentChat = s;
        renderMessages();
        refreshSessionList();
        saveSessions();
    }

    private void refreshSessionList() {
        if (sessionListContainer == null) return;
        sessionListContainer.removeAllViews();
        List<ChatSession> ordered = new ArrayList<>(chatSessions);
        java.util.Collections.sort(ordered, (a, b) -> {
            if (a.pinned != b.pinned) return a.pinned ? -1 : 1;
            return Long.compare(b.updated, a.updated);
        });
        int shown = 0;
        boolean sectionAdded = false;
        for (ChatSession s : ordered) {
            if (!sessionFilter.isEmpty()
                    && !s.name.toLowerCase().contains(sessionFilter)) continue;
            if (!sectionAdded && s.pinned) {
                sessionListContainer.addView(sessionSection("置顶"));
                sectionAdded = true;
            } else if (sectionAdded && !s.pinned) {
                sessionListContainer.addView(sessionSection("最近"));
                sectionAdded = false;
            }
            LinearLayout item = new LinearLayout(this);
            item.setOrientation(LinearLayout.VERTICAL);
            item.setPadding(dp(12), dp(9), dp(12), dp(9));
            GradientDrawable rowBg = new GradientDrawable();
            rowBg.setCornerRadius(dp(12));
            rowBg.setColor(s == currentChat
                    ? (Palette.light ? 0xFFE3EBFF : 0xFF1E2A45) : Color.TRANSPARENT);
            item.setBackground(rowBg);
            TextView title = new TextView(this);
            title.setText((s.pinned ? "◆  " : "") + s.name);
            title.setTextColor(s == currentChat ? Palette.accent : Palette.text2);
            title.setTextSize(14);
            title.setTypeface(s == currentChat || s.pinned
                    ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            title.setSingleLine(true);
            title.setEllipsize(android.text.TextUtils.TruncateAt.END);
            item.addView(title);
            TextView meta = new TextView(this);
            meta.setText(sessionMeta(s));
            meta.setTextColor(Palette.sub);
            meta.setTextSize(11);
            LinearLayout.LayoutParams mlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            mlp.topMargin = dp(3);
            item.addView(meta, mlp);
            item.setOnClickListener(v -> {
                currentChat = s;
                renderMessages();
                refreshSessionList();
                saveSessions();
                drawer.close();
            });
            item.setOnLongClickListener(v -> {
                showChatSessionDialog(s);
                return true;
            });
            LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            rowLp.topMargin = dp(2);
            sessionListContainer.addView(item, rowLp);
            shown++;
        }
        if (shown == 0 && !sessionFilter.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("没有匹配「" + sessionFilter + "」的会话");
            empty.setTextColor(Palette.sub);
            empty.setTextSize(13);
            empty.setPadding(dp(8), dp(14), dp(8), dp(14));
            sessionListContainer.addView(empty);
        }
    }

    /** 会话列表分组小标题（置顶 / 最近）。 */
    private TextView sessionSection(String label) {
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextColor(Palette.sub);
        t.setTextSize(11);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(dp(8), dp(10), 0, dp(3));
        return t;
    }

    /** 会话副标题：提问数 · 相对更新时间。 */
    private String sessionMeta(ChatSession s) {
        long age = Math.max(0, System.currentTimeMillis() - s.updated);
        String when = age < 60000 ? "刚刚" : age < 3600000 ? (age / 60000) + " 分钟前"
                : age < 86400000 ? (age / 3600000) + " 小时前"
                : (age / 86400000) + " 天前";
        return countUser(s) + " 条提问 · " + when;
    }

    private void showChatSessionDialog(ChatSession s) {
        new AlertDialog.Builder(this)
                .setTitle(s.name)
                .setItems(new String[]{s.pinned ? "取消置顶" : "置顶会话", "重命名", "删除会话"}, (d, which) -> {
                    if (which == 0) {
                        s.pinned = !s.pinned;
                        refreshSessionList();
                        saveSessions();
                    } else if (which == 1) {
                        renameChatDialog(s);
                    } else {
                        new AlertDialog.Builder(this)
                                .setTitle("删除会话")
                                .setMessage("删除「" + s.name + "」？聊天记录会一并删除。")
                                .setPositiveButton("删除", (dd, ww) -> deleteChatSession(s))
                                .setNegativeButton("取消", null)
                                .show();
                    }
                })
                .show();
    }

    private void renameChatDialog(ChatSession s) {
        final Sheet sheet = newSheet("重命名会话");
        EditText input = styledInput("会话名", s.name);
        input.selectAll();
        sheet.body.addView(input);
        sheetActions(sheet, textButton("取消", Palette.sub, v -> sheet.dialog.dismiss()),
                filledButton("保存", v -> {
                    String n = input.getText().toString().trim();
                    if (!n.isEmpty()) {
                        s.name = n;
                        refreshSessionList();
                        saveSessions();
                        updateBarTitle();
                    }
                    sheet.dialog.dismiss();
                }));
    }

    private void deleteChatSession(ChatSession s) {
        chatSessions.remove(s);
        if (chatSessions.isEmpty()) {
            newChatSession();
            return;
        }
        if (currentChat == s) {
            currentChat = chatSessions.get(chatSessions.size() - 1);
            renderMessages();
        }
        refreshSessionList();
        saveSessions();
    }

    private void saveSessions() {
        // 200ms 合并；序列化和写盘都放后台线程，主线程完全不做 JSON 组装
        if (saveScheduled) return;
        saveScheduled = true;
        ui.postDelayed(() -> {
            saveScheduled = false;
            saveWorker.execute(() -> {
                String json = ChatStore.buildJson(chatSessions,
                        currentChat != null ? currentChat.id : null);
                ChatStore.writeJson(this, json);
            });
        }, 200);
    }

    /** 立即落盘（退后台/销毁前调用），避免合并窗口内丢数据。 */
    private void flushSessionsNow() {
        try {
            String json = ChatStore.buildJson(chatSessions,
                    currentChat != null ? currentChat.id : null);
            ChatStore.writeJson(this, json);
        } catch (Throwable ignored) {
        }
    }

    // ------------------------------------------------------------ 文件树

    private void refreshFileTree() {
        if (fileTreeContainer == null) return;
        final File root = filesRootOverride != null ? filesRootOverride : Workspace.root(this);
        final String sshSel = AppPrefs.sshWorkspace(this);
        final String sshPathSel = AppPrefs.sshWorkspacePath(this);
        final String header = sshSel == null || sshSel.isEmpty()
                ? root.getAbsolutePath()
                : "SSH 工作区：" + sshSel
                + (sshPathSel == null || sshPathSel.isEmpty() ? "" : " " + sshPathSel);
        Runnable onUp = () -> {
            if (sshSel != null && !sshSel.isEmpty()) {
                AppPrefs.setSshWorkspace(this, "");
                AppPrefs.setSshWorkspacePath(this, "");
                refreshFileTree();
                return;
            }
            File parent = root.getParentFile();
            if (parent == null || !parent.isDirectory() || !parent.canRead()) {
                Toast.makeText(this, "已经是顶层目录", Toast.LENGTH_SHORT).show();
                return;
            }
            filesRootOverride = parent;
            refreshFileTree();
        };
        FileTree.populate(this, fileTreeContainer, root,
                new FileTree.Callback() {
                    @Override
                    public void onFile(File f) {
                        previewFile(f);
                    }

                    @Override
                    public void onDirTerminal(File d) {
                        jumpToDir(d);
                    }

                    @Override
                    public void onFileLong(File f) {
                        fileLongMenu(f);
                    }

                    @Override
                    public void onDirLong(File d) {
                        dirLongMenu(d);
                    }
                }, Ssh.list(this), new FileTree.RemoteCallback() {
                    @Override
                    public void onRemoteFile(Ssh.Conn conn, String path) {
                        drawer.close();
                        insertAtCursor("请通过 SSH 连接「" + conn.name + "」读取文件 "
                                + path + "\n");
                        input.requestFocus();
                    }

                    @Override
                    public void onRemoteTerminal(Ssh.Conn conn) {
                        drawer.close();
                        openSshTerminal(conn);
                    }

                    @Override
                    public void onRemoteLong(Ssh.Conn conn) {
                        sshConnLongMenu(conn);
                    }

                    @Override
                    public void onRemoteDirLong(Ssh.Conn conn, String path) {
                        remoteDirLongMenu(conn, path);
                    }
                }, header, onUp, sshSel);
    }

    private void jumpToDir(File d) {
        drawer.close();
        Intent i = new Intent(this, TerminalActivity.class);
        i.putExtra("run", "cd \"" + d.getAbsolutePath() + "\"");
        startActivity(i);
    }

    /** 文件长按菜单。 */
    private void fileLongMenu(final File f) {
        String[] items = {"重命名", "新建文件", "新建文件夹", "删除", "其他应用打开"};
        new AlertDialog.Builder(this)
                .setTitle(f.getName())
                .setItems(items, (d, w) -> {
                    if (w == 0) renameFile(f);
                    else if (w == 1) createInDir(f.getParentFile(), false);
                    else if (w == 2) createInDir(f.getParentFile(), true);
                    else if (w == 3) deleteFile(f);
                    else openWithOtherApp(f);
                })
                .show();
    }

    /** 文件夹长按菜单。 */
    private void dirLongMenu(final File d) {
        String[] items = {"重命名", "新建文件", "新建文件夹", "添加到工作区", "删除",
                "其他应用打开", "在终端打开"};
        new AlertDialog.Builder(this)
                .setTitle(d.getName())
                .setItems(items, (dlg, which) -> {
                    if (which == 0) renameFile(d);
                    else if (which == 1) createInDir(d, false);
                    else if (which == 2) createInDir(d, true);
                    else if (which == 3) addDirToWorkspaces(d);
                    else if (which == 4) deleteFile(d);
                    else if (which == 5) openWithOtherApp(d);
                    else jumpToDir(d);
                })
                .show();
    }

    /** 把文件夹加入工作区列表（底部工作区选择界面可见）。 */
    private void addDirToWorkspaces(final File d) {
        List<JSONObject> list = workspaceList();
        for (JSONObject o : list) {
            if (d.getAbsolutePath().equals(o.optString("path", ""))) {
                Toast.makeText(this, "已在该工作区列表中", Toast.LENGTH_SHORT).show();
                return;
            }
        }
        try {
            list.add(new JSONObject().put("name", d.getName())
                    .put("path", d.getAbsolutePath()).put("internal", false));
            saveWorkspaceList(list);
            Toast.makeText(this, "已添加到工作区：" + d.getName(),
                    Toast.LENGTH_SHORT).show();
        } catch (JSONException ignored) {
        }
    }

    /** 远程文件夹长按：添加到工作区 / 在终端打开。 */
    private void remoteDirLongMenu(final Ssh.Conn conn, final String path) {
        new AlertDialog.Builder(this)
                .setTitle(conn.name + ":" + (path.isEmpty() ? "/" : path))
                .setItems(new String[]{"添加到工作区", "在终端打开"}, (d, w) -> {
                    if (w == 0) {
                        addRemoteToWorkspaces(conn, path);
                    } else {
                        openSshTerminalAt(conn, path);
                    }
                })
                .show();
    }

    /** 把远程文件夹加入工作区列表（工作区界面可见，点选即切换到该 SSH）。 */
    private void addRemoteToWorkspaces(Ssh.Conn conn, String path) {
        List<JSONObject> list = workspaceList();
        String name = conn.name + ":" + (path.isEmpty() ? "~" : path);
        for (JSONObject o : list) {
            if (name.equals(o.optString("name", ""))) {
                Toast.makeText(this, "已在工作区列表", Toast.LENGTH_SHORT).show();
                return;
            }
        }
        try {
            list.add(new JSONObject().put("name", name)
                    .put("path", path).put("internal", false)
                    .put("ssh", conn.name));
            saveWorkspaceList(list);
            Toast.makeText(this, "已添加到工作区：" + name, Toast.LENGTH_SHORT).show();
        } catch (JSONException ignored) {
        }
    }

    /** 在终端打开 SSH 并切到指定远程目录。 */
    private void openSshTerminalAt(Ssh.Conn c, String dir) {
        String remote = "cd '" + (dir == null ? "" : dir.replace("'", "'\\''"))
                + "' 2>/dev/null; exec $SHELL";
        StringBuilder cmd = new StringBuilder("ssh -o StrictHostKeyChecking=no -t -p ")
                .append(c.port).append(' ').append(c.user).append('@').append(c.host)
                .append(" \"").append(remote.replace("\"", "\\\"")).append('"');
        if (c.privateKey != null && !c.privateKey.trim().isEmpty()) {
            try {
                File dirFile = new File(getFilesDir(), "ssh");
                //noinspection ResultOfMethodCallIgnored
                dirFile.mkdirs();
                File keyFile = new File(dirFile, "key_"
                        + (c.name == null ? "conn" : c.name)
                        .replaceAll("[^A-Za-z0-9_.-]", "_"));
                FileOutputStream out = new FileOutputStream(keyFile);
                try {
                    out.write(c.privateKey.trim().getBytes(StandardCharsets.UTF_8));
                    out.write('\n');
                } finally {
                    out.close();
                }
                keyFile.setReadable(true, true);
                keyFile.setWritable(true, true);
                cmd.insert("ssh".length(), " -i '" + keyFile.getAbsolutePath() + "'");
            } catch (Exception ignored) {
            }
        }
        Intent i = new Intent(this, TerminalActivity.class);
        i.putExtra("run", cmd.toString());
        startActivity(i);
    }

    /** 文件树里长按 SSH 连接：设置/编辑/删除等。 */
    private void sshConnLongMenu(final Ssh.Conn c) {
        final boolean selected = c.name.equals(AppPrefs.sshWorkspace(this));
        new AlertDialog.Builder(this)
                .setTitle(c.name)
                .setItems(new String[]{selected ? "取消选择此工作区" : "设为 SSH 工作区",
                                "测试连接", "打开终端", "编辑", "删除"}, (dd, w) -> {
                    if (w == 0) {
                        AppPrefs.setSshWorkspace(this, selected ? "" : c.name);
                        refreshFileTree();
                    } else if (w == 1) {
                        sshTest(c);
                    } else if (w == 2) {
                        openSshTerminal(c);
                    } else if (w == 3) {
                        sshEditDialog(c, () -> refreshFileTree());
                    } else {
                        java.util.List<Ssh.Conn> list = Ssh.list(this);
                        for (int i = list.size() - 1; i >= 0; i--) {
                            if (list.get(i).name.equals(c.name)) list.remove(i);
                        }
                        Ssh.save(this, list);
                        if (c.name.equals(AppPrefs.sshWorkspace(this))) {
                            AppPrefs.setSshWorkspace(this, "");
                        }
                        refreshFileTree();
                        Toast.makeText(this, "已删除 " + c.name, Toast.LENGTH_SHORT).show();
                    }
                })
                .show();
    }

    private void renameFile(final File f) {
        final EditText input = styledInput("新名称", f.getName());
        FrameLayout wrap = new FrameLayout(this);
        int pad = dp(20);
        wrap.setPadding(pad, dp(6), pad, dp(2));
        wrap.addView(input, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        new AlertDialog.Builder(this)
                .setTitle("重命名")
                .setView(wrap)
                .setNegativeButton("取消", null)
                .setPositiveButton("确定", (d, w) -> {
                    String name = input.getText().toString().trim();
                    if (name.isEmpty() || name.contains("/")) return;
                    File target = new File(f.getParentFile(), name);
                    if (f.renameTo(target)) {
                        Toast.makeText(this, "已重命名", Toast.LENGTH_SHORT).show();
                        refreshFileTree();
                    } else {
                        Toast.makeText(this, "重命名失败", Toast.LENGTH_SHORT).show();
                    }
                })
                .show();
    }

    private void createInDir(final File dir, final boolean folder) {
        if (dir == null || !dir.isDirectory()) {
            Toast.makeText(this, "目录不可用", Toast.LENGTH_SHORT).show();
            return;
        }
        final EditText input = styledInput(folder ? "文件夹名称" : "文件名称", "");
        FrameLayout wrap = new FrameLayout(this);
        int pad = dp(20);
        wrap.setPadding(pad, dp(6), pad, dp(2));
        wrap.addView(input, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        new AlertDialog.Builder(this)
                .setTitle(folder ? "新建文件夹" : "新建文件")
                .setView(wrap)
                .setNegativeButton("取消", null)
                .setPositiveButton("创建", (d, w) -> {
                    String name = input.getText().toString().trim();
                    if (name.isEmpty() || name.contains("/")) return;
                    File f = new File(dir, name);
                    boolean ok;
                    if (folder) {
                        ok = f.mkdirs();
                    } else {
                        try {
                            ok = f.createNewFile();
                        } catch (Exception e) {
                            ok = false;
                        }
                    }
                    Toast.makeText(this, ok ? "已创建" : "创建失败", Toast.LENGTH_SHORT).show();
                    refreshFileTree();
                })
                .show();
    }

    private void deleteFile(final File f) {
        new AlertDialog.Builder(this)
                .setTitle("删除")
                .setMessage("确定删除 " + f.getName() + "？")
                .setNegativeButton("取消", null)
                .setPositiveButton("删除", (d, w) -> {
                    deleteRecursive(f);
                    refreshFileTree();
                    Toast.makeText(this, "已删除", Toast.LENGTH_SHORT).show();
                })
                .show();
    }

    private static void deleteRecursive(File f) {
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (File c : children) deleteRecursive(c);
            }
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }

    /** 复制到系统下载目录并用其他应用打开（Android 10+）。 */
    private void openWithOtherApp(final File src) {
        worker.execute(() -> {
            File f = src;
            boolean tempZip = false;
            try {
                if (src.isDirectory()) {
                    // 文件夹先打包成 zip 再交给系统「打开方式」选择
                    File zip = new File(getCacheDir(), src.getName() + "_"
                            + System.currentTimeMillis() + ".zip");
                    zipDir(src, zip);
                    f = zip;
                    tempZip = true;
                }
                if (android.os.Build.VERSION.SDK_INT < 29) {
                    final File finalF = f;
                    ui.post(() -> Toast.makeText(this,
                            "系统版本过低，无法直接调起其他应用：" + finalF.getName(),
                            Toast.LENGTH_SHORT).show());
                    return;
                }
                String mime = android.webkit.MimeTypeMap.getSingleton()
                        .getMimeTypeFromExtension(
                                android.webkit.MimeTypeMap.getFileExtensionFromUrl(
                                        f.getName().toLowerCase(java.util.Locale.ROOT)));
                if (mime == null) {
                    mime = f.getName().toLowerCase().endsWith(".zip")
                            ? "application/zip" : "*/*";
                }
                android.content.ContentValues v = new android.content.ContentValues();
                v.put(android.provider.MediaStore.Downloads.DISPLAY_NAME, f.getName());
                v.put(android.provider.MediaStore.Downloads.MIME_TYPE, mime);
                android.net.Uri uri = getContentResolver().insert(
                        android.provider.MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
                if (uri == null) throw new Exception("无法创建临时文件");
                java.io.InputStream in = new FileInputStream(f);
                java.io.OutputStream out = getContentResolver().openOutputStream(uri);
                byte[] buf = new byte[8192];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                in.close();
                out.close();
                String finalMime = mime;
                ui.post(() -> {
                    Intent view = new Intent(Intent.ACTION_VIEW);
                    view.setDataAndType(uri, finalMime);
                    view.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    try {
                        startActivity(Intent.createChooser(view, "选择打开方式"));
                    } catch (Exception e) {
                        Toast.makeText(this, "没有可打开该文件的应用",
                                Toast.LENGTH_SHORT).show();
                    }
                });
            } catch (Exception e) {
                ui.post(() -> Toast.makeText(this, "操作失败：" + e.getMessage(),
                        Toast.LENGTH_SHORT).show());
            } finally {
                if (tempZip) {
                    //noinspection ResultOfMethodCallIgnored
                    f.delete();
                }
            }
        });
    }

    /** 递归压缩目录。 */
    private static void zipDir(File dir, File outZip) throws Exception {
        java.util.zip.ZipOutputStream zos = new java.util.zip.ZipOutputStream(
                new java.io.FileOutputStream(outZip));
        try {
            String base = dir.getParentFile() == null
                    ? dir.getName() : dir.getName() + "/";
            zipEntry(dir, base, zos);
        } finally {
            zos.close();
        }
    }

    private static void zipEntry(File f, String path, java.util.zip.ZipOutputStream zos)
            throws Exception {
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children == null || children.length == 0) {
                zos.putNextEntry(new java.util.zip.ZipEntry(path));
                zos.closeEntry();
                return;
            }
            for (File c : children) zipEntry(c, path + c.getName(), zos);
            return;
        }
        zos.putNextEntry(new java.util.zip.ZipEntry(path));
        java.io.FileInputStream in = new java.io.FileInputStream(f);
        byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) zos.write(buf, 0, n);
        in.close();
        zos.closeEntry();
    }

    /** 视频播放（本地文件）。 */
    private void playVideo(File f) {
        try {
            final android.widget.VideoView vv = new android.widget.VideoView(this);
            final android.widget.MediaController mc =
                    new android.widget.MediaController(this);
            vv.setMediaController(mc);
            mc.setAnchorView(vv);
            vv.setVideoPath(f.getAbsolutePath());
            Dialog dlg = new Dialog(this, AppPrefs.light(this)
                    ? R.style.SheetDialog : R.style.SheetDialogDark);
            FrameLayout root = new FrameLayout(this);
            root.setBackgroundColor(0xFF000000);
            root.addView(vv, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(360), Gravity.CENTER));
            dlg.setContentView(root);
            dlg.setOnDismissListener(d -> {
                try {
                    vv.stopPlayback();
                } catch (Exception ignored) {
                }
            });
            vv.start();
            dlg.show();
            Window w = dlg.getWindow();
            if (w != null) {
                w.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
            }
        } catch (Exception e) {
            Toast.makeText(this, "无法播放该视频", Toast.LENGTH_SHORT).show();
        }
    }

    private void previewFile(File f) {
        String name = f.getName().toLowerCase(java.util.Locale.ROOT);
        if (name.endsWith(".jpg") || name.endsWith(".jpeg") || name.endsWith(".png")
                || name.endsWith(".webp") || name.endsWith(".gif")
                || name.endsWith(".bmp")) {
            previewImage(f);
            return;
        }
        if (name.endsWith(".mp4") || name.endsWith(".mkv") || name.endsWith(".webm")
                || name.endsWith(".mov") || name.endsWith(".3gp")
                || name.endsWith(".avi")) {
            playVideo(f);
            return;
        }
        worker.execute(() -> {
            String text;
            try {
                FileInputStream in = new FileInputStream(f);
                byte[] buf;
                try {
                    buf = new byte[(int) Math.min(f.length(), 32768)];
                    int off = 0;
                    while (off < buf.length) {
                        int n = in.read(buf, off, buf.length - off);
                        if (n < 0) break;
                        off += n;
                    }
                } finally {
                    in.close();
                }
                boolean binary = false;
                int scan = Math.min(buf.length, 8192);
                for (int i = 0; i < scan; i++) {
                    if (buf[i] == 0) {
                        binary = true;
                        break;
                    }
                }
                if (binary) {
                    text = "二进制文件（" + f.length() + " 字节），无法预览。";
                } else {
                    text = new String(buf, StandardCharsets.UTF_8);
                    if (f.length() > buf.length) text += "\n…[仅显示前 32KB]";
                    if (text.isEmpty()) text = "（空文件）";
                }
            } catch (Exception e) {
                text = "（读取失败: " + e + "）";
            }
            String finalText = text;
            ui.post(() -> {
                TextView tv = new TextView(this);
                tv.setText(finalText);
                tv.setTextSize(12);
                tv.setTypeface(Typeface.MONOSPACE);
                tv.setTextIsSelectable(true);
                tv.setPadding(dp(16), dp(12), dp(16), dp(12));
                ScrollView scroll = new ScrollView(this);
                scroll.addView(tv);
                new AlertDialog.Builder(this)
                        .setTitle(f.getName())
                        .setView(scroll)
                        .setPositiveButton("关闭", null)
                        .setNeutralButton("终端打开目录", (d, w) -> jumpToDir(f.getParentFile()))
                        .show();
            });
        });
    }

    // ------------------------------------------------------------ 设置对话框

    private void refreshModeLabel() {
        ModelPrefs.Profile p = ModelPrefs.load(this);
        boolean enabled = ModelPrefs.isEnabled(p);
        String mid = ModelPrefs.currentId(p);
        if (modelLabel != null) {
            modelLabel.setText(enabled && !mid.isEmpty() ? mid + " ▾" : "未配置模型 ▾");
        }
        if (modelDot != null) {
            GradientDrawable dot = new GradientDrawable();
            dot.setShape(GradientDrawable.OVAL);
            dot.setColor(enabled ? modelColor(mid) : Palette.dotOff);
            modelDot.setBackground(dot);
        }
        applyPermissionLabel();
        refreshMetrics();
    }

    private static int modelColor(String id) {
        String m = id == null ? "" : id.toLowerCase();
        if (m.startsWith("deepseek")) return 0xFF4D6BFE;
        if (m.contains("qwen")) return 0xFF615CED;
        if (m.contains("glm")) return 0xFF8C8C99;
        if (m.contains("kimi") || m.contains("moonshot")) return 0xFF7C5CFF;
        if (m.contains("gpt") || m.contains("openai")) return 0xFF10A37F;
        if (m.contains("claude")) return 0xFFD97757;
        if (m.contains("gemini")) return 0xFF4285F4;
        return Palette.accent;
    }

    private static String modelLetter(String id) {
        String m = id == null ? "" : id.toLowerCase();
        if (m.startsWith("deepseek")) return "D";
        if (m.contains("qwen")) return "Q";
        if (m.contains("glm")) return "G";
        if (m.contains("kimi") || m.contains("moonshot")) return "K";
        if (m.contains("gpt") || m.contains("openai")) return "O";
        if (m.contains("claude")) return "C";
        if (m.contains("gemini")) return "G";
        return "M";
    }

    /** 模型名前的彩色圆标。 */
    private TextView modelBadge(String id) {
        TextView t = new TextView(this);
        t.setText(modelLetter(id));
        t.setTextColor(0xFFFFFFFF);
        t.setTextSize(12);
        t.setGravity(Gravity.CENTER);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(modelColor(id));
        t.setBackground(bg);
        return t;
    }

    /** 打开当前供应商的配置页。 */
    private void apiDialog() {
        apiPage(ModelPrefs.activeName(this), null);
    }

    // ------------------------------------------------------------ 密钥池 / 供应商选择

    /** 供应商配置全屏页（保留原 API 设置的全部功能：Key 池/测试/模型目录/推理等级等）。 */
    private void apiPage(final String existingName, final Runnable onChange) {
        final boolean isNew = existingName == null;
        final ModelPrefs.Profile work = isNew
                ? newModelProfile() : copyProfile(ModelPrefs.profileFor(this, existingName));
        if (isNew && work.providerName.trim().isEmpty()) work.providerName = "新提供商";
        final Sheet page = newPage(isNew ? "新建模型提供商" : "编辑模型提供商");
        final LinearLayout box = page.body;

        // 供应商选择在最上面（预设站点：带出接口地址/名称）
        LinearLayout presetRow = new LinearLayout(this);
        presetRow.setOrientation(LinearLayout.HORIZONTAL);
        presetRow.setGravity(Gravity.CENTER_VERTICAL);
        GradientDrawable pbg = new GradientDrawable();
        pbg.setColor(Palette.fieldBg);
        pbg.setCornerRadius(dp(12));
        presetRow.setBackground(pbg);
        presetRow.setPadding(dp(10), dp(8), dp(10), dp(8));
        fillProviderRow(presetRow, work.provider);
        LinearLayout.LayoutParams prp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        prp.bottomMargin = dp(6);
        box.addView(presetRow, prp);

        box.addView(caption("名称"));
        EditText name = styledInput("模型提供商名称（模型列表按它分组显示）", work.providerName);
        box.addView(name);

        final EditText[] urlRef = new EditText[1];
        final List<String> pool = new ArrayList<>(work.keyList());
        final String[] singleKey = {work.key == null ? "" : work.key.trim()};
        final EditText[] singleKeyRef = new EditText[1];
        final boolean[] keyTestStop = {false};
        final Runnable[] renderKeys = new Runnable[1];

        box.addView(caption("接口地址"));
        EditText url = styledInput("https://api.example.com/v1", work.baseUrl);
        urlRef[0] = url;
        box.addView(url);
        presetRow.setOnClickListener(v -> showProviderPicker(work, () -> {
            fillProviderRow(presetRow, work.provider);
            String base = ModelPrefs.provider(work.provider).base;
            if (!base.isEmpty()) urlRef[0].setText(base);
            if (name.getText().toString().trim().isEmpty()
                    || "新提供商".contentEquals(name.getText())) {
                name.setText(work.provider);
            }
        }));

        box.addView(caption("API Key"));
        LinearLayout keyArea = new LinearLayout(this);
        keyArea.setOrientation(LinearLayout.VERTICAL);
        box.addView(keyArea);
        renderKeys[0] = () -> renderKeyPool(keyArea, work, pool, singleKey,
                singleKeyRef, keyTestStop, renderKeys[0]);
        renderKeys[0].run();

        box.addView(smallButton("测试连接", v -> {
            String b = urlRef[0].getText().toString().trim();
            String k = work.keyPool
                    ? (pool.isEmpty() ? "" : pool.get(0)) : singleKey[0].trim();
            if (b.isEmpty()) {
                Toast.makeText(this, "先填接口地址", Toast.LENGTH_SHORT).show();
                return;
            }
            Toast.makeText(this, "测试中…", Toast.LENGTH_SHORT).show();
            worker.execute(() -> {
                String msg = testConnectionMsg(b, k);
                ui.post(() -> new AlertDialog.Builder(this)
                        .setTitle("测试连接")
                        .setMessage(msg)
                        .setPositiveButton("关闭", null)
                        .show());
            });
        }));

        box.addView(caption("模型目录"));
        TextView modelSummary = new TextView(this);
        modelSummary.setTextColor(Palette.sub2);
        modelSummary.setTextSize(12);
        box.addView(modelSummary);
        LinearLayout modelList = new LinearLayout(this);
        modelList.setOrientation(LinearLayout.VERTICAL);
        box.addView(modelList);
        final Runnable[] refreshList = new Runnable[1];
        refreshList[0] = () -> renderModelList(modelList, work, modelSummary, refreshList[0]);
        refreshList[0].run();

        LinearLayout modelButtons = new LinearLayout(this);
        modelButtons.setOrientation(LinearLayout.HORIZONTAL);
        modelButtons.addView(smallButton("获取可用模型", v -> {
            String b = urlRef[0].getText().toString().trim();
            String k = work.keyPool
                    ? (pool.isEmpty() ? "" : pool.get(0)) : singleKey[0].trim();
            if (b.isEmpty()) {
                Toast.makeText(this, "先填接口地址", Toast.LENGTH_SHORT).show();
                return;
            }
            Toast.makeText(this, "获取模型列表…", Toast.LENGTH_SHORT).show();
            worker.execute(() -> {
                List<ModelPrefs.ModelInfo> infos = fetchModelInfos(b, k);
                List<String> ids = new ArrayList<>();
                for (ModelPrefs.ModelInfo mi : infos) ids.add(mi.id);
                ui.post(() -> {
                    int added = 0;
                    int updated = 0;
                    for (ModelPrefs.ModelInfo mi : infos) {
                        ModelPrefs.ModelInfo old = ModelPrefs.find(work, mi.id);
                        if (old == null) {
                            work.models.add(mi);
                            added++;
                        } else if (mi.ctxIn > 0 && old.ctxIn != mi.ctxIn) {
                            // 自动识别上下文窗口（接口字段或按模型名推断）
                            old.ctxIn = mi.ctxIn;
                            updated++;
                        }
                    }
                    // 自动剔除：本接口/key 返回列表里没有的模型
                    int removed = 0;
                    if (!ids.isEmpty()) {
                        for (int i = work.models.size() - 1; i >= 0; i--) {
                            if (!ids.contains(work.models.get(i).id)) {
                                work.models.remove(i);
                                removed++;
                            }
                        }
                        if (ModelPrefs.find(work, work.currentModel) == null) {
                            work.currentModel = work.models.isEmpty()
                                    ? "" : work.models.get(0).id;
                        }
                    }
                    refreshList[0].run();
                    Toast.makeText(this, ids.isEmpty()
                            ? "没获取到模型（检查地址/Key）"
                            : "获取到 " + ids.size() + " 个，新增 " + added
                            + (updated > 0 ? "，更新上下文 " + updated : "")
                            + (removed > 0 ? "，剔除失效 " + removed : ""),
                            Toast.LENGTH_SHORT).show();
                });
            });
        }));
        modelButtons.addView(smallButton("添加模型", v -> {
            final Sheet addSheet = newSheet("添加模型");
            EditText mid = styledInput("模型 ID，如 gpt-4o-mini", "");
            addSheet.body.addView(mid);
            sheetActions(addSheet, textButton("取消", Palette.sub, x -> addSheet.dialog.dismiss()),
                    filledButton("添加", x -> {
                        String id = mid.getText().toString().trim();
                        if (id.isEmpty()) return;
                        if (ModelPrefs.find(work, id) == null) {
                            work.models.add(new ModelPrefs.ModelInfo(id));
                        }
                        if (work.currentModel.isEmpty()) work.currentModel = id;
                        refreshList[0].run();
                        addSheet.dialog.dismiss();
                    }));
        }));
        box.addView(modelButtons);

        TextView effortBtn = pseudoButton("推理等级：" + ModelPrefs.effortLabel(work.effort) + "  ▾");
        effortBtn.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("推理等级")
                .setItems(ModelPrefs.EFFORT_LABELS, (d, which) -> {
                    work.effort = ModelPrefs.EFFORTS[which];
                    effortBtn.setText("推理等级：" + ModelPrefs.EFFORT_LABELS[which] + "  ▾");
                })
                .show());
        box.addView(effortBtn);

        box.addView(caption("自动重试"));
        EditText retry = styledInput("失败自动重试次数（0-5，默认 5）", String.valueOf(work.retry));
        retry.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
        box.addView(retry);

        box.addView(caption("工具调用轮数"));
        EditText toolRounds = styledInput("默认 600，-1 表示不限制",
                String.valueOf(work.toolRounds));
        toolRounds.setInputType(android.text.InputType.TYPE_CLASS_NUMBER
                | android.text.InputType.TYPE_NUMBER_FLAG_SIGNED);
        box.addView(toolRounds);

        box.addView(caption("思考链翻译"));
        android.widget.CheckBox translateThinking = new android.widget.CheckBox(this);
        translateThinking.setText("思考链翻译为中文（默认开启）");
        translateThinking.setTextSize(14);
        translateThinking.setChecked(work.translateThinking);
        box.addView(translateThinking);
        TextView thinkingModelBtn = pseudoButton("思考链翻译模型："
                + (work.thinkingModel.isEmpty() ? "跟随当前模型" : work.thinkingModel) + "  ▾");
        final String[] pickedThinkModel = {work.thinkingModel};
        thinkingModelBtn.setOnClickListener(v -> pickModel("思考链翻译模型", pickedThinkModel[0],
                id -> {
                    pickedThinkModel[0] = id;
                    thinkingModelBtn.setText("思考链翻译模型："
                            + (id.isEmpty() ? "跟随当前模型" : id) + "  ▾");
                }));
        box.addView(thinkingModelBtn);

        final String[] upstream = {work.upstream == null || work.upstream.isEmpty()
                ? "OpenAI" : work.upstream};
        TextView upstreamBtn = pseudoButton("上游格式：" + upstream[0] + "  ▾");
        upstreamBtn.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("上游格式")
                .setItems(new String[]{"OpenAI", "Anthropic", "Google"}, (d, w) -> {
                    upstream[0] = new String[]{"OpenAI", "Anthropic", "Google"}[w];
                    upstreamBtn.setText("上游格式：" + upstream[0] + "  ▾");
                })
                .show());
        box.addView(upstreamBtn);
        android.widget.Switch enabled = new android.widget.Switch(this);
        enabled.setText("已启用");
        enabled.setTextSize(14);
        enabled.setChecked(work.enabled);
        box.addView(enabled);
        android.widget.Switch fullUrl = new android.widget.Switch(this);
        fullUrl.setText("完整 URL（Base URL 即完整请求地址）");
        fullUrl.setTextSize(14);
        fullUrl.setChecked(work.fullUrl);
        box.addView(fullUrl);

        sheetActions(page, existingName == null ? null
                        : textButton("删除模型提供商", Palette.stop, v -> {
                    List<String> names = new ArrayList<>();
                    names.add(existingName);
                    ModelPrefs.deleteProviders(this, names);
                    refreshModeLabel();
                    page.dialog.dismiss();
                    Toast.makeText(this, "已删除提供商", Toast.LENGTH_SHORT).show();
                    if (onChange != null) onChange.run();
                }),
                filledButton("保存", v -> {
                    String n = name.getText().toString().trim();
                    if (n.isEmpty()) {
                        Toast.makeText(this, "名称不能为空", Toast.LENGTH_SHORT).show();
                        return;
                    }
                    work.providerName = n;
                    work.baseUrl = urlRef[0].getText().toString().trim();
                    List<String> finalKeys;
                    if (work.keyPool) {
                        finalKeys = new ArrayList<>(pool);
                    } else {
                        finalKeys = new ArrayList<>();
                        if (!singleKey[0].trim().isEmpty()) finalKeys.add(singleKey[0].trim());
                    }
                    work.key = finalKeys.isEmpty() ? "" : finalKeys.get(0);
                    StringBuilder rest = new StringBuilder();
                    for (int i = 1; i < finalKeys.size(); i++) {
                        if (rest.length() > 0) rest.append('\n');
                        rest.append(finalKeys.get(i));
                    }
                    work.keys = rest.toString();
                    work.retry = clampRetry(retry);
                    work.toolRounds = ModelPrefs.parseToolRounds(toolRounds.getText().toString());
                    work.translateThinking = translateThinking.isChecked();
                    work.thinkingModel = pickedThinkModel[0];
                    work.upstream = upstream[0];
                    work.enabled = enabled.isChecked();
                    work.fullUrl = fullUrl.isChecked();
                    if (ModelPrefs.current(work) == null && !work.models.isEmpty()) {
                        work.currentModel = work.models.get(0).id;
                    }
                    String activeBefore = ModelPrefs.activeName(this);
                    boolean wasActive = isNew || existingName == null
                            || existingName.equals(activeBefore) || activeBefore.isEmpty();
                    if (wasActive) {
                        ModelPrefs.save(this, work);
                        if (existingName != null && !existingName.equals(n)) {
                            List<String> old = new ArrayList<>();
                            old.add(existingName);
                            ModelPrefs.deleteProviders(this, old);
                        }
                    } else {
                        ModelPrefs.saveProvider(this, work, false, existingName);
                    }
                    AppPrefs.setKeyIndex(this, 0);
                    refreshModeLabel();
                    renderMessages();
                    page.dialog.dismiss();
                    Toast.makeText(this, "已保存", Toast.LENGTH_SHORT).show();
                    if (onChange != null) onChange.run();
                }));
    }

    /** 供应商行：彩色图标 + 名称 + ▾。 */
    private void fillProviderRow(LinearLayout row, String providerName) {
        row.removeAllViews();
        ModelPrefs.Provider p = ModelPrefs.provider(providerName);
        row.addView(providerBadge(p), new LinearLayout.LayoutParams(dp(36), dp(36)));
        TextView label = new TextView(this);
        label.setText("供应商：" + providerName);
        label.setTextSize(14);
        label.setTextColor(Palette.text);
        label.setSingleLine(true);
        label.setEllipsize(android.text.TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp.leftMargin = dp(10);
        row.addView(label, lp);
        TextView arrow = new TextView(this);
        arrow.setText("▾");
        arrow.setTextSize(13);
        arrow.setTextColor(Palette.sub);
        row.addView(arrow);
    }

    private TextView providerBadge(ModelPrefs.Provider p) {
        TextView t = new TextView(this);
        t.setText(p.badge);
        t.setTextColor(0xFFFFFFFF);
        t.setTextSize(p.badge.length() > 1 ? 10 : 13);
        t.setGravity(Gravity.CENTER);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(p.color);
        bg.setCornerRadius(dp(10));
        t.setBackground(bg);
        return t;
    }

    /** 供应商底部弹层：搜索 + 通用兼容 / 国产官方 / 本地推理 分组，带图标。 */
    private void showProviderPicker(ModelPrefs.Profile work, Runnable onPicked) {
        final Sheet sheet = newSheet("选择API提供商");
        EditText search = styledInput("搜索提供商", "");
        sheet.body.addView(search);
        ScrollView scroll = new ScrollView(this);
        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(list);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(430));
        slp.topMargin = dp(6);
        sheet.body.addView(scroll, slp);
        final Runnable[] render = new Runnable[1];
        render[0] = () -> {
            list.removeAllViews();
            String q = search.getText().toString().trim()
                    .toLowerCase(java.util.Locale.ROOT);
            String lastGroup = "";
            for (ModelPrefs.Provider p : ModelPrefs.PROVIDERS) {
                String hay = (p.name + " " + p.base).toLowerCase(java.util.Locale.ROOT);
                if (!q.isEmpty() && !hay.contains(q)) continue;
                if (!p.group.equals(lastGroup)) {
                    lastGroup = p.group;
                    TextView header = new TextView(this);
                    header.setText(p.group);
                    header.setTextSize(11);
                    header.setTextColor(Palette.sub);
                    header.setTypeface(Typeface.DEFAULT_BOLD);
                    header.setPadding(dp(4), dp(12), dp(4), dp(4));
                    list.addView(header);
                }
                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                GradientDrawable bg = new GradientDrawable();
                bg.setColor(Palette.fieldBg);
                bg.setCornerRadius(dp(12));
                row.setBackground(bg);
                row.setPadding(dp(10), dp(8), dp(10), dp(8));
                row.addView(providerBadge(p),
                        new LinearLayout.LayoutParams(dp(34), dp(34)));
                LinearLayout text = new LinearLayout(this);
                text.setOrientation(LinearLayout.VERTICAL);
                TextView name = new TextView(this);
                name.setText(p.name);
                name.setTextSize(14);
                name.setTextColor(p.name.equals(work.provider) ? Palette.accent : Palette.text);
                text.addView(name);
                if (!p.base.isEmpty()) {
                    TextView base = new TextView(this);
                    base.setText(p.base);
                    base.setTextSize(10);
                    base.setTextColor(Palette.sub);
                    base.setSingleLine(true);
                    base.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
                    text.addView(base);
                }
                LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0,
                        ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
                tlp.leftMargin = dp(10);
                row.addView(text, tlp);
                if (p.name.equals(work.provider)) {
                    TextView check = new TextView(this);
                    check.setText("✓");
                    check.setTextColor(Palette.accent);
                    check.setTextSize(14);
                    row.addView(check);
                }
                LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
                rlp.bottomMargin = dp(6);
                row.setLayoutParams(rlp);
                row.setOnClickListener(v -> {
                    work.provider = p.name;
                    if (onPicked != null) onPicked.run();
                    sheet.dialog.dismiss();
                });
                list.addView(row);
            }
            if (list.getChildCount() == 0) {
                TextView empty = new TextView(this);
                empty.setText("没有匹配的供应商");
                empty.setTextColor(Palette.sub);
                empty.setPadding(dp(8), dp(16), dp(8), dp(16));
                list.addView(empty);
            }
        };
        search.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
            @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                render[0].run();
            }
            @Override public void afterTextChanged(android.text.Editable s) { }
        });
        render[0].run();
    }

    /** API Key 区：密钥池开关 + Key 列表（状态/编辑/删除）+ 测试/导入/导出。 */
    private void renderKeyPool(LinearLayout area, ModelPrefs.Profile work,
                               List<String> pool, String[] singleKey,
                               EditText[] singleRef, boolean[] testStop,
                               Runnable rerender) {
        area.removeAllViews();
        android.widget.Switch poolSwitch = new android.widget.Switch(this);
        poolSwitch.setText("使用API密钥池");
        poolSwitch.setTextSize(14);
        poolSwitch.setChecked(work.keyPool);
        poolSwitch.setOnCheckedChangeListener((b, c) -> {
            work.keyPool = c;
            rerender.run();
        });
        area.addView(poolSwitch);

        if (!work.keyPool) {
            singleRef[0] = null;
            EditText e = styledInput("API Key", singleKey[0]);
            e.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                    | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
            e.addTextChangedListener(new android.text.TextWatcher() {
                @Override public void beforeTextChanged(CharSequence s, int a, int b, int c) { }
                @Override public void onTextChanged(CharSequence s, int a, int b, int c) {
                    singleKey[0] = s.toString();
                }
                @Override public void afterTextChanged(android.text.Editable s) { }
            });
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.addView(e, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            ImageButton eye = iconButton(R.drawable.ic_eye_off, Palette.icon);
            eye.setBackgroundColor(Color.TRANSPARENT);
            eye.setPadding(dp(6), dp(6), dp(2), dp(6));
            eye.setOnClickListener(v -> {
                boolean hidden = (e.getInputType()
                        & android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD) != 0;
                e.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                        | (hidden ? 0
                        : android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD));
                eye.setImageResource(hidden ? R.drawable.ic_eye : R.drawable.ic_eye_off);
                e.setSelection(e.getText().length());
            });
            row.addView(eye, new LinearLayout.LayoutParams(dp(34), dp(34)));
            area.addView(row);
            return;
        }

        singleRef[0] = null;
        if (pool.isEmpty()) {
            TextView empty = new TextView(this);
            empty.setText("还没有 API Key，点下方「添加API密钥」");
            empty.setTextSize(12);
            empty.setTextColor(Palette.sub);
            empty.setPadding(dp(2), dp(10), dp(2), dp(10));
            area.addView(empty);
        }
        for (int i = 0; i < pool.size(); i++) {
            area.addView(keyRow(work, pool, i, rerender));
        }

        int ok = 0, bad = 0, unknown = 0;
        for (String k : pool) {
            Integer mark = work.keyMarks.get(k);
            int v = mark == null ? 0 : mark;
            if (v == 1) ok++;
            else if (v == 2) bad++;
            else unknown++;
        }
        TextView counts = new TextView(this);
        counts.setText("可用: " + ok + "，不可用: " + bad + "，未测试: " + unknown);
        counts.setTextSize(12);
        counts.setTextColor(Palette.sub);
        counts.setPadding(dp(2), dp(10), dp(2), dp(2));
        area.addView(counts);

        LinearLayout testRow = new LinearLayout(this);
        testRow.setOrientation(LinearLayout.HORIZONTAL);
        testRow.addView(smallButton("开始测试", v -> {
            testStop[0] = false;
            final String base = work.baseUrl == null ? "" : work.baseUrl.trim();
            worker.execute(() -> {
                for (String k : new ArrayList<>(pool)) {
                    if (testStop[0]) break;
                    int st = probeKeyStatus(base, k);
                    work.keyMarks.put(k, st);
                    ui.post(rerender);
                }
            });
        }));
        testRow.addView(smallButton("暂停", v -> testStop[0] = true));
        area.addView(testRow);
        area.addView(smallButton("清除标记", v -> {
            work.keyMarks.clear();
            rerender.run();
        }));
        area.addView(filledButton("＋ 添加API密钥",
                v -> keyEditDialog(work, pool, -1, rerender)));
        area.addView(smallButton("批量导入密钥", v -> importKeys(pool, rerender)));
        area.addView(smallButton("导出密钥", v -> exportKeys(pool)));
        TextView hint = new TextView(this);
        hint.setText("批量导入请选择包含 API Key 的文本文件，每行一个");
        hint.setTextSize(11);
        hint.setTextColor(Palette.sub);
        hint.setPadding(dp(2), dp(8), dp(2), 0);
        area.addView(hint);
    }

    private LinearLayout keyRow(ModelPrefs.Profile work, List<String> pool,
                                int index, Runnable rerender) {
        final String k = pool.get(index);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.fieldBg);
        bg.setCornerRadius(dp(10));
        row.setBackground(bg);
        row.setPadding(dp(10), dp(8), dp(6), dp(8));
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = dp(6);
        row.setLayoutParams(rlp);

        Integer markObj = work.keyMarks.get(k);
        int mark = markObj == null ? 0 : markObj;
        ImageView keyIcon = new ImageView(this);
        keyIcon.setImageResource(R.drawable.ic_key);
        keyIcon.setColorFilter(mark == 1 ? 0xFF16A34A
                : mark == 2 ? Palette.stop : Palette.accent);
        row.addView(keyIcon, new LinearLayout.LayoutParams(dp(18), dp(18)));

        TextView label = new TextView(this);
        label.setText("API Key " + maskKey(k));
        label.setTextSize(13);
        label.setTextColor(Palette.text);
        label.setSingleLine(true);
        label.setEllipsize(android.text.TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        llp.leftMargin = dp(8);
        row.addView(label, llp);

        row.addView(tinyIcon(R.drawable.ic_help, Palette.sub, v ->
                new AlertDialog.Builder(this)
                        .setTitle("API Key 状态")
                        .setMessage(maskKey(k) + "\n\n" + (mark == 1
                                ? "可用：已通过 /models 测试"
                                : mark == 2 ? "不可用：测试失败或鉴权被拒"
                                : "未测试：点「开始测试」检查"))
                        .setPositiveButton("关闭", null)
                        .show()));
        row.addView(tinyIcon(R.drawable.ic_edit, Palette.sub,
                v -> keyEditDialog(work, pool, index, rerender)));
        row.addView(tinyIcon(R.drawable.ic_delete, Palette.stop, v ->
                new AlertDialog.Builder(this)
                        .setTitle("删除这个 Key？")
                        .setMessage(maskKey(k))
                        .setPositiveButton("删除", (d, w) -> {
                            pool.remove(index);
                            work.keyMarks.remove(k);
                            rerender.run();
                        })
                        .setNegativeButton("取消", null)
                        .show()));
        return row;
    }

    private ImageView tinyIcon(int res, int tint, View.OnClickListener l) {
        ImageView v = new ImageView(this);
        v.setImageResource(res);
        v.setColorFilter(tint);
        v.setPadding(dp(6), dp(6), dp(6), dp(6));
        v.setBackgroundColor(Color.TRANSPARENT);
        v.setOnClickListener(l);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(30), dp(30));
        v.setLayoutParams(lp);
        return v;
    }

    /** 添加 / 编辑单个 Key。index < 0 表示新增。 */
    private void keyEditDialog(ModelPrefs.Profile work, List<String> pool,
                               int index, Runnable rerender) {
        final boolean editing = index >= 0;
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), 0);
        EditText key = styledInput(editing ? "编辑 API Key" : "粘贴 API Key",
                editing ? pool.get(index) : "");
        key.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                | android.text.InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
        box.addView(key);
        new AlertDialog.Builder(this)
                .setTitle(editing ? "编辑 API Key" : "添加 API Key")
                .setView(box)
                .setPositiveButton(editing ? "保存" : "添加", (d, w) -> {
                    String v = key.getText().toString().trim();
                    if (v.isEmpty()) return;
                    if (editing) {
                        String old = pool.get(index);
                        pool.set(index, v);
                        Integer m = work.keyMarks.remove(old);
                        work.keyMarks.put(v, m == null ? 0 : m);
                    } else if (!pool.contains(v)) {
                        pool.add(v);
                        work.keyMarks.put(v, 0);
                    }
                    rerender.run();
                })
                .setNegativeButton("取消", null)
                .show();
    }

    /** 批量导入：选择文本文件，每行一个 Key。 */
    private void importKeys(List<String> pool, Runnable rerender) {
        keyImportTarget = lines -> {
            int added = 0;
            for (String line : lines) {
                String k = line.trim();
                if (k.isEmpty() || pool.contains(k)) continue;
                pool.add(k);
                added++;
            }
            rerender.run();
            Toast.makeText(this, "已导入 " + added + " 个 Key", Toast.LENGTH_SHORT).show();
        };
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/*");
        try {
            startActivityForResult(Intent.createChooser(i, "选择密钥文本"), REQ_KEY_FILE);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开文件选择器", Toast.LENGTH_SHORT).show();
        }
    }

    private void exportKeys(List<String> pool) {
        if (pool.isEmpty()) {
            Toast.makeText(this, "还没有 Key", Toast.LENGTH_SHORT).show();
            return;
        }
        StringBuilder sb = new StringBuilder();
        for (String k : pool) {
            if (sb.length() > 0) sb.append('\n');
            sb.append(k);
        }
        android.content.ClipboardManager cm = (android.content.ClipboardManager)
                getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(android.content.ClipData.newPlainText("bocode keys", sb));
        }
        Toast.makeText(this, "已复制 " + pool.size() + " 个 Key 到剪贴板",
                Toast.LENGTH_SHORT).show();
    }

    private static String maskKey(String k) {
        if (k == null) return "";
        if (k.length() <= 8) return k;
        return k.substring(0, 4) + " (…" + k.substring(k.length() - 4) + ")";
    }

    /** 用 /models 探活：200 可用，其余不可用。 */
    private int probeKeyStatus(String base, String key) {
        try {
            String url = base == null ? "" : base.trim().replaceAll("/+$", "");
            if (url.isEmpty()) return 2;
            if (url.endsWith("/chat/completions")) {
                url = url.substring(0, url.length() - "/chat/completions".length());
            }
            url += "/models";
            java.net.HttpURLConnection conn = (java.net.HttpURLConnection)
                    new java.net.URL(url).openConnection();
            conn.setConnectTimeout(8000);
            conn.setReadTimeout(8000);
            if (key != null && !key.isEmpty()) {
                conn.setRequestProperty("Authorization", "Bearer " + key);
            }
            int code = conn.getResponseCode();
            conn.disconnect();
            return code == 200 ? 1 : 2;
        } catch (Exception e) {
            return 2;
        }
    }

    private void renderModelList(LinearLayout list, ModelPrefs.Profile work,
                                 TextView summary, Runnable onChange) {
        list.removeAllViews();
        String cur = ModelPrefs.currentId(work);
        summary.setText("当前：" + (cur.isEmpty() ? "未选择" : cur)
                + " · 共 " + work.models.size() + " 个，启用 "
                + ModelPrefs.enabled(work).size() + " 个");
        // 按模型家族分组展示（deepseek / gpt / claude / qwen …）
        java.util.LinkedHashMap<String, List<ModelPrefs.ModelInfo>> groups =
                new java.util.LinkedHashMap<>();
        for (ModelPrefs.ModelInfo m : work.models) {
            groups.computeIfAbsent(modelFamily(m.id), k -> new ArrayList<>()).add(m);
        }
        for (java.util.Map.Entry<String, List<ModelPrefs.ModelInfo>> g : groups.entrySet()) {
            TextView header = new TextView(this);
            header.setText("▍" + g.getKey() + "  ·  " + g.getValue().size());
            header.setTextSize(12);
            header.setTypeface(Typeface.DEFAULT_BOLD);
            header.setTextColor(Palette.accent);
            header.setPadding(dp(2), dp(8), dp(2), dp(2));
            list.addView(header);
            for (ModelPrefs.ModelInfo m : g.getValue()) {
                list.addView(modelListRow(work, m, cur, onChange));
            }
        }
    }

    private LinearLayout modelListRow(ModelPrefs.Profile work, ModelPrefs.ModelInfo m,
                                      String cur, Runnable onChange) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        android.widget.CheckBox cb = new android.widget.CheckBox(this);
        cb.setChecked(m.enabled);
        cb.setOnCheckedChangeListener((b, c) -> {
            m.enabled = c;
            onChange.run();
        });
        row.addView(cb, new LinearLayout.LayoutParams(dp(38), dp(38)));
        TextView name = new TextView(this);
        name.setText(m.id + (m.vision ? "  · 图" : "")
                + (m.id.equals(cur) ? "  ✓" : "")
                + "  · " + fmtK(m.ctxIn) + "/" + fmtK(m.ctxOut));
        name.setTextSize(13);
        name.setTextColor(m.id.equals(cur) ? Palette.accent : Palette.text2);
        name.setSingleLine(true);
        name.setEllipsize(android.text.TextUtils.TruncateAt.END);
        name.setPadding(0, dp(10), 0, dp(10));
        name.setOnClickListener(v -> modelConfigDialog(work, m, onChange));
        row.addView(name, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        return row;
    }

    /** 模型家族名：按前缀/常见厂商关键词归组，其余进「其他」。 */
    private static String modelFamily(String id) {
        String m = id == null ? "" : id.toLowerCase();
        // 路径式 ID 取最后一段
        int slash = m.lastIndexOf('/');
        if (slash >= 0) m = m.substring(slash + 1);
        String[][] families = {
                {"deepseek", "DeepSeek"}, {"claude", "Claude"},
                {"gemini", "Gemini"}, {"gpt", "GPT"}, {"o1", "OpenAI o1"},
                {"o3", "OpenAI o3"}, {"o4", "OpenAI o4"},
                {"qwen", "Qwen/通义"}, {"glm", "GLM/智谱"},
                {"kimi", "Kimi"}, {"moonshot", "Kimi"},
                {"llama", "Llama"}, {"mistral", "Mistral"},
                {"grok", "Grok"}, {"ernie", "文心"}, {"hunyuan", "混元"},
                {"doubao", "豆包"}, {"minimax", "MiniMax"},
        };
        for (String[] f : families) {
            if (m.startsWith(f[0])) return f[1];
        }
        for (String[] f : families) {
            if (m.contains(f[0])) return f[1];
        }
        String head = m.split("[-_. ]")[0];
        return head.isEmpty() ? "其他" : head.toUpperCase();
    }

    private void modelConfigDialog(ModelPrefs.Profile work, ModelPrefs.ModelInfo m,
                                   Runnable onChange) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), 0);
        android.widget.CheckBox enabled = new android.widget.CheckBox(this);
        enabled.setText("启用（出现在模型切换列表）");
        enabled.setChecked(m.enabled);
        box.addView(enabled);
        android.widget.CheckBox vision = new android.widget.CheckBox(this);
        vision.setText("图片输入（@引用图片时自动上传）");
        vision.setChecked(m.vision);
        box.addView(vision);
        android.widget.CheckBox imageOut = new android.widget.CheckBox(this);
        imageOut.setText("图片输出");
        imageOut.setChecked(m.imageOut);
        box.addView(imageOut);
        android.widget.CheckBox audio = new android.widget.CheckBox(this);
        audio.setText("语音输入");
        audio.setChecked(m.audio);
        box.addView(audio);
        android.widget.CheckBox audioOut = new android.widget.CheckBox(this);
        audioOut.setText("语音输出");
        audioOut.setChecked(m.audioOut);
        box.addView(audioOut);
        android.widget.CheckBox video = new android.widget.CheckBox(this);
        video.setText("视频输入");
        video.setChecked(m.video);
        box.addView(video);
        android.widget.CheckBox videoOut = new android.widget.CheckBox(this);
        videoOut.setText("视频输出");
        videoOut.setChecked(m.videoOut);
        box.addView(videoOut);

        TextView lvTitle = new TextView(this);
        lvTitle.setText("思考档位");
        lvTitle.setTextSize(12);
        lvTitle.setTextColor(Palette.sub);
        lvTitle.setPadding(0, dp(10), 0, 0);
        box.addView(lvTitle);
        android.widget.CheckBox disableThink = new android.widget.CheckBox(this);
        disableThink.setText("可以关闭思考");
        disableThink.setChecked(m.disableThink || m.efforts == null
                || m.efforts.trim().isEmpty());
        box.addView(disableThink);
        final String[] levels = {"minimal", "low", "medium", "high", "xhigh", "max"};
        final String[] levelLabels = {"极低 (minimal)", "低 (low)", "中 (medium)",
                "高 (high)", "极高 (xhigh)", "最高 (max)"};
        final java.util.LinkedHashSet<String> supported = new java.util.LinkedHashSet<>();
        boolean effortsUnset = m.efforts == null || m.efforts.trim().isEmpty();
        if (!effortsUnset) {
            for (String s : m.efforts.split(",")) {
                if (!s.trim().isEmpty()) supported.add(s.trim());
            }
        } else {
            // 默认勾选：极低 / 低 / 高 / 最高
            supported.add("minimal");
            supported.add("low");
            supported.add("high");
            supported.add("max");
        }
        for (int i = 0; i < levels.length; i++) {
            android.widget.CheckBox cb = new android.widget.CheckBox(this);
            cb.setText(levelLabels[i]);
            cb.setChecked(supported.contains(levels[i]));
            final String lv = levels[i];
            cb.setOnCheckedChangeListener((b, c) -> {
                if (c) supported.add(lv);
                else supported.remove(lv);
            });
            box.addView(cb);
        }

        EditText ctxIn = field(box, "输入上下文（如 128k / 1m）",
                ModelPrefs.formatTokenValue(m.ctxIn));
        ctxIn.setInputType(android.text.InputType.TYPE_CLASS_TEXT);
        EditText ctxOut = field(box, "输出上限（如 32k / 1m）",
                ModelPrefs.formatTokenValue(m.ctxOut));
        ctxOut.setInputType(android.text.InputType.TYPE_CLASS_TEXT);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        new AlertDialog.Builder(this)
                .setTitle(m.id)
                .setView(scroll)
                .setPositiveButton("保存", (d, w) -> {
                    m.enabled = enabled.isChecked();
                    m.vision = vision.isChecked();
                    m.imageOut = imageOut.isChecked();
                    m.audio = audio.isChecked();
                    m.audioOut = audioOut.isChecked();
                    m.video = video.isChecked();
                    m.videoOut = videoOut.isChecked();
                    m.disableThink = disableThink.isChecked();
                    m.efforts = android.text.TextUtils.join(",", supported);
                    m.ctxIn = ModelPrefs.parseTokenValue(ctxIn.getText().toString(), 128000);
                    m.ctxOut = ModelPrefs.parseTokenValue(ctxOut.getText().toString(), 32768);
                    onChange.run();
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private static int parseIntStr(EditText e, int def) {
        try {
            int v = Integer.parseInt(e.getText().toString().trim());
            return v > 0 ? v : def;
        } catch (Exception ex) {
            return def;
        }
    }

    private static int clampRetry(EditText e) {
        try {
            return Math.max(0, Math.min(5, Integer.parseInt(e.getText().toString().trim())));
        } catch (Exception ex) {
            return 5;
        }
    }

    private static ModelPrefs.Profile copyProfile(ModelPrefs.Profile src) {
        ModelPrefs.Profile p = new ModelPrefs.Profile();
        p.providerName = src.providerName;
        p.provider = src.provider;
        p.enabled = src.enabled;
        p.upstream = src.upstream;
        p.fullUrl = src.fullUrl;
        p.baseUrl = src.baseUrl;
        p.key = src.key;
        p.keys = src.keys;
        p.keyPool = src.keyPool;
        p.insecureTLS = src.insecureTLS;
        p.keyMarks.putAll(src.keyMarks);
        p.systemPrompt = src.systemPrompt;
        p.currentModel = src.currentModel;
        p.effort = src.effort;
        p.retry = src.retry;
        p.toolRounds = src.toolRounds;
        p.translateThinking = src.translateThinking;
        p.thinkingModel = src.thinkingModel;
        for (ModelPrefs.ModelInfo m : src.models) {
            ModelPrefs.ModelInfo c = new ModelPrefs.ModelInfo();
            c.id = m.id;
            c.enabled = m.enabled;
            c.vision = m.vision;
            c.imageOut = m.imageOut;
            c.audio = m.audio;
            c.audioOut = m.audioOut;
            c.videoOut = m.videoOut;
            c.video = m.video;
            c.tools = m.tools;
            c.reasoning = m.reasoning;
            c.disableThink = m.disableThink;
            c.efforts = m.efforts;
            c.ctxIn = m.ctxIn;
            c.ctxOut = m.ctxOut;
            p.models.add(c);
        }
        return p;
    }

    private String testConnectionMsg(String base, String key) {
        try {
            String url = base.replaceAll("/+$", "");
            if (url.endsWith("/chat/completions")) {
                url = url.substring(0, url.length() - "/chat/completions".length());
            }
            url += "/models";
            HttpURLConnection conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setConnectTimeout(8000);
            conn.setReadTimeout(8000);
            if (!key.isEmpty()) {
                conn.setRequestProperty("Authorization", "Bearer " + key);
            }
            int code = conn.getResponseCode();
            String body = code >= 400 ? readAllStr(conn.getErrorStream())
                    : readAllStr(conn.getInputStream());
            conn.disconnect();
            if (code != 200) {
                return "失败：HTTP " + code + (body.isEmpty() ? "" : "\n" + cut(body, 200));
            }
            JSONArray data = new JSONObject(body).optJSONArray("data");
            int n = data == null ? 0 : data.length();
            return "连接成功，共 " + n + " 个模型";
        } catch (Exception e) {
            return "失败：" + e.getMessage();
        }
    }

    private static String readAllStr(java.io.InputStream in) throws Exception {
        if (in == null) return "";
        BufferedReader r = new BufferedReader(
                new InputStreamReader(in, StandardCharsets.UTF_8));
        StringBuilder sb = new StringBuilder();
        try {
            char[] buf = new char[8192];
            int n;
            while ((n = r.read(buf)) >= 0) sb.append(buf, 0, n);
        } finally {
            r.close();
        }
        return sb.toString();
    }

    private static String cut(String s, int n) {
        return s.length() > n ? s.substring(0, n) : s;
    }

    // ------------------------------------------------------------ 记忆

    private void memoryDialog() {
        final Sheet sheet = newSheet("记忆");
        android.widget.CheckBox global = new android.widget.CheckBox(this);
        global.setText("全局记忆（所有会话生效）");
        global.setChecked(MemoryStore.isOn(this, MemoryStore.SCOPE_GLOBAL));
        sheet.body.addView(global);
        sheet.body.addView(actionText("编辑全局记忆…",
                v -> editMemoryDialog(MemoryStore.SCOPE_GLOBAL)));
        android.widget.CheckBox project = new android.widget.CheckBox(this);
        project.setText("项目记忆（当前 $HOME 工作区）");
        project.setChecked(MemoryStore.isOn(this, MemoryStore.SCOPE_PROJECT));
        sheet.body.addView(project);
        sheet.body.addView(actionText("编辑项目记忆…",
                v -> editMemoryDialog(MemoryStore.SCOPE_PROJECT)));
        sheet.body.addView(caption("agent 也可以用 save_memory 工具自动记录。"));
        sheetActions(sheet, textButton("关闭", Palette.sub, v -> sheet.dialog.dismiss()),
                filledButton("保存", v -> {
                    MemoryStore.setOn(this, MemoryStore.SCOPE_GLOBAL, global.isChecked());
                    MemoryStore.setOn(this, MemoryStore.SCOPE_PROJECT, project.isChecked());
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "已保存", Toast.LENGTH_SHORT).show();
                }));
    }

    private void editMemoryDialog(String scope) {
        final Sheet sheet = newSheet(MemoryStore.SCOPE_GLOBAL.equals(scope) ? "全局记忆" : "项目记忆");
        EditText e = styledInputMulti("每行一条记忆，会注入系统提示词",
                MemoryStore.read(this, scope), 6);
        e.setTextSize(13);
        sheet.body.addView(e, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(220)));
        sheetActions(sheet, textButton("取消", Palette.sub, v -> sheet.dialog.dismiss()),
                filledButton("保存", v -> {
                    MemoryStore.write(this, scope, e.getText().toString());
                    sheet.dialog.dismiss();
                    Toast.makeText(this, "已保存", Toast.LENGTH_SHORT).show();
                }));
    }

    // ------------------------------------------------------------ 压缩 / 导出 / 删除

    /** 聊天区插入「已压缩上下文」分隔线；window 内已有则不重复插入（自动压缩防刷屏）。 */
    private void addCompactMarker(ChatSession s, int window) {
        int n = s.messages.size();
        int from = Math.max(0, n - window);
        for (int i = n - 1; i >= from; i--) {
            if ("compact".equals(s.messages.get(i).role)) return;
        }
        s.add("compact", "已压缩上下文");
    }

    private void compressContext() {
        final ChatSession s = currentChat;
        if (s == null || s.messages.isEmpty()) {
            Toast.makeText(this, "当前会话是空的", Toast.LENGTH_SHORT).show();
            return;
        }
        if (!GoAgent.isEnabled(this)) {
            int from = Math.max(0, s.history.length() - 8);
            JSONArray keep = new JSONArray();
            for (int i = from; i < s.history.length(); i++) keep.put(s.history.opt(i));
            s.clearHistory();
            try {
                s.history.put(new JSONObject().put("role", "user")
                        .put("content", "（早期对话已压缩，省略 " + from + " 条消息）"));
            } catch (JSONException ignored) {
            }
            for (int i = 0; i < keep.length(); i++) s.history.put(keep.opt(i));
            addCompactMarker(s, 0);
            renderMessages();
            saveSessions();
            return;
        }
        Toast.makeText(this, "正在压缩上下文…", Toast.LENGTH_SHORT).show();
        String usedCompactModel = AppPrefs.compactModel(this).trim();
        if (usedCompactModel.isEmpty()) {
            usedCompactModel = ModelPrefs.currentId(ModelPrefs.load(this));
        }
        if (!usedCompactModel.isEmpty()) {
            s.add("info", "开始压缩上下文 · 使用模型：" + usedCompactModel);
            renderMessages();
            saveSessions();
        }
        final String compactModelUsed = usedCompactModel;
        worker.execute(() -> {
            GoAgent.CancelToken t = new GoAgent.CancelToken();
            String summary = null;
            String err = null;
            try {
                summary = GoAgent.summarize(this, s, t);
            } catch (Exception e) {
                err = e.getMessage();
            }
            final String sum = summary;
            final String error = err;
            ui.post(() -> {
                if (sum == null || sum.trim().isEmpty()) {
                    Toast.makeText(this, "压缩失败" + (error == null ? "" : "：" + error),
                            Toast.LENGTH_LONG).show();
                    return;
                }
                JSONArray old = s.history;
                int from = Math.max(0, old.length() - 8);
                while (from < old.length()
                        && "tool".equals(old.optJSONObject(from).optString("role"))) {
                    from++;
                }
                JSONArray keep = new JSONArray();
                for (int i = from; i < old.length(); i++) keep.put(old.opt(i));
                s.clearHistory();
                try {
                    s.history.put(new JSONObject().put("role", "user")
                            .put("content", "（此前对话的压缩要点，继续任务时以此为准）：\n" + sum));
                } catch (JSONException ignored) {
                }
                for (int i = 0; i < keep.length(); i++) s.history.put(keep.opt(i));
                addCompactMarker(s, 0);
                s.add("assistant", "【上下文摘要】\n" + sum);
                if (s == currentChat) renderMessages();
                saveSessions();
                Toast.makeText(this, "已压缩", Toast.LENGTH_SHORT).show();
            });
        });
    }

    private void exportChat() {
        final ChatSession s = currentChat;
        if (s == null) return;
        StringBuilder sb = new StringBuilder("# ").append(s.name).append("\n\n");
        for (ChatSession.Msg m : s.messages) {
            switch (m.role) {
                case "user":
                    sb.append("## 用户\n\n").append(m.text).append("\n\n");
                    break;
                case "assistant":
                    sb.append("## 助手\n\n").append(m.text).append("\n\n");
                    break;
                case "step":
                    sb.append("### 工具：").append(m.text).append("\n\n```\n")
                            .append(m.detail == null ? "" : m.detail).append("\n```\n\n");
                    break;
                case "think":
                    sb.append("<details><summary>思考</summary>\n\n")
                            .append(m.text).append("\n\n</details>\n\n");
                    break;
                case "error":
                    sb.append("> 错误：").append(m.text).append("\n\n");
                    break;
                case "info":
                    sb.append("> ").append(m.text).append("\n\n");
                    break;
                default:
                    break;
            }
        }
        String safe = s.name.replaceAll("[\\\\/:*?\"<>|\\s]+", "_");
        if (safe.isEmpty()) safe = "chat";
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmm",
                java.util.Locale.US).format(new java.util.Date());
        File f = new File(Workspace.root(this), "bocode-" + safe + "-" + ts + ".md");
        try {
            FileOutputStream out = new FileOutputStream(f);
            try {
                out.write(sb.toString().getBytes(StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
            Toast.makeText(this, "已导出：" + f.getAbsolutePath(), Toast.LENGTH_LONG).show();
        } catch (Exception e) {
            Toast.makeText(this, "导出失败：" + e.getMessage(), Toast.LENGTH_LONG).show();
        }
    }

    private void confirmDeleteChat() {
        final ChatSession s = currentChat;
        if (s == null) return;
        new AlertDialog.Builder(this)
                .setTitle("删除对话")
                .setMessage("删除「" + s.name + "」？聊天记录会一并删除。")
                .setPositiveButton("删除", (d, w) -> deleteChatSession(s))
                .setNegativeButton("取消", null)
                .show();
    }

    // ------------------------------------------------------------ 会话统计

    private void showStats() {
        if (currentChat == null) return;
        final ChatSession s = currentChat;
        int turns = 0;
        int steps = 0;
        for (ChatSession.Msg m : s.messages) {
            if ("user".equals(m.role)) {
                turns++;
            } else if ("command".equals(m.role) || "step".equals(m.role)) {
                steps++;
            }
        }
        ModelPrefs.Profile prof = ModelPrefs.load(this);
        ModelPrefs.ModelInfo cur = ModelPrefs.current(prof);
        long limit = cur != null && cur.ctxIn > 0 ? cur.ctxIn : 128000;
        long sysTok = Math.max(1, GoAgent.buildSystemPrompt(this).length() / 4);
        long toolTok = 1500;
        long msgsTok = estimateContextTokens(s);
        long used = lastCtxTokens >= 0 ? lastCtxTokens : sysTok + toolTok + msgsTok;
        int pct = (int) Math.min(100, used * 100 / Math.max(1, limit));
        int cachePct = s.tokPrompt > 0 ? (int) (s.tokCached * 100 / s.tokPrompt)
                : Math.max(0, lastCachePct);
        double ttft = s.ttftCount > 0 ? (s.ttftSum / 1000.0 / s.ttftCount) : 0;

        final Sheet sheet = newSheet("用量与上下文");

        LinearLayout hero = new LinearLayout(this);
        hero.setOrientation(LinearLayout.HORIZONTAL);
        hero.setGravity(Gravity.CENTER_VERTICAL);
        hero.setPadding(dp(4), dp(8), dp(4), dp(10));
        FrameLayout ringBox = new FrameLayout(this);
        RingView ring = new RingView(this);
        ring.setStrokeWidth(dp(12));
        ring.setProgress(pct / 100f);
        ring.setBarColor(pct >= 90 ? Palette.stop : (pct >= 70 ? Palette.cTools : Palette.accent));
        ringBox.addView(ring, new FrameLayout.LayoutParams(dp(112), dp(112)));
        TextView pctText = new TextView(this);
        pctText.setText(pct + "%");
        pctText.setTextSize(22);
        pctText.setTypeface(Typeface.DEFAULT_BOLD);
        pctText.setTextColor(Palette.text);
        pctText.setGravity(Gravity.CENTER);
        ringBox.addView(pctText, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER));
        hero.addView(ringBox);
        LinearLayout info = new LinearLayout(this);
        info.setOrientation(LinearLayout.VERTICAL);
        info.addView(txt("上下文已用", 12, Palette.sub, false));
        info.addView(txt(fmtK(used) + " / " + fmtK(limit), 19, Palette.text, true));
        info.addView(txt("缓存命中 " + cachePct + "%", 12, Palette.cCache, false));
        LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        ilp.leftMargin = dp(18);
        hero.addView(info, ilp);
        sheet.body.addView(hero);

        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        GradientDrawable bb = new GradientDrawable();
        bb.setCornerRadius(dp(5));
        bb.setColor(Palette.light ? 0x11000000 : 0x22FFFFFF);
        bar.setBackground(bb);
        long total = Math.max(1, sysTok + toolTok + msgsTok);
        addBarSeg(bar, Palette.cSys, (int) Math.max(1, sysTok * 1000 / total));
        addBarSeg(bar, Palette.cTools, (int) Math.max(1, toolTok * 1000 / total));
        addBarSeg(bar, Palette.cMsgs, (int) Math.max(1, msgsTok * 1000 / total));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(8));
        blp.topMargin = dp(2);
        blp.bottomMargin = dp(8);
        sheet.body.addView(bar, blp);

        legend(sheet.body, Palette.cSys, "系统提示词", "~" + fmtK(sysTok));
        legend(sheet.body, Palette.cTools, "工具定义", "~" + fmtK(toolTok));
        legend(sheet.body, Palette.cMsgs, "对话消息", "~" + fmtK(msgsTok));

        sheet.body.addView(statDivider());
        sheet.body.addView(txt("Token 用量", 13, Palette.text, true));
        LinearLayout chips = new LinearLayout(this);
        chips.setOrientation(LinearLayout.HORIZONTAL);
        chips.setPadding(0, dp(6), 0, dp(4));
        chips.addView(tokenChip("输入", fmtK(s.tokPrompt), Palette.cMsgs));
        chips.addView(tokenChip("输出", fmtK(s.tokCompletion), Palette.accent));
        chips.addView(tokenChip("缓存", fmtK(s.tokCached), Palette.cCache));
        sheet.body.addView(chips);

        sheet.body.addView(statDivider());
        sheet.body.addView(txt("性能", 13, Palette.text, true));
        statRow(sheet.body, "轮 / 步", turns + " 轮 " + steps + " 步");
        statRow(sheet.body, "模型用时", fmtDur(s.modelMs));
        statRow(sheet.body, "工具调用用时", fmtDur(s.toolMs));
        statRow(sheet.body, "首 token 平均 (TTFT)",
                ttft > 0 ? String.format("%.1f 秒", ttft) : "-");
        statRow(sheet.body, "输出速度 (TPS)",
                lastTokPerSec > 0 ? lastTokPerSec + " tok/s" : "-");
    }

    private TextView txt(String text, float sp, int color, boolean bold) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    private void addBarSeg(LinearLayout bar, int color, int weight) {
        View v = new View(this);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(color);
        bg.setCornerRadius(dp(5));
        v.setBackground(bg);
        bar.addView(v, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.MATCH_PARENT, weight));
    }

    private void legend(LinearLayout box, int color, String label, String value) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(4), dp(5), dp(4), dp(5));
        View dot = new View(this);
        GradientDrawable db = new GradientDrawable();
        db.setShape(GradientDrawable.OVAL);
        db.setColor(color);
        dot.setBackground(db);
        row.addView(dot, new LinearLayout.LayoutParams(dp(9), dp(9)));
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        llp.leftMargin = dp(9);
        row.addView(txt(label, 12, Palette.text2, false), llp);
        row.addView(txt(value, 12, Palette.sub, false));
        box.addView(row);
    }

    private View tokenChip(String label, String value, int color) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.light ? 0xFFF3F5F9 : 0xFF20222B);
        bg.setCornerRadius(dp(12));
        c.setBackground(bg);
        c.setPadding(dp(10), dp(8), dp(10), dp(8));
        c.addView(txt(label, 10, Palette.sub, false));
        c.addView(txt(value, 15, color, true));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp.rightMargin = dp(6);
        c.setLayoutParams(lp);
        return c;
    }

    private void statRow(LinearLayout box, String label, String value) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(6), 0, dp(6));
        TextView l = new TextView(this);
        l.setText(label);
        l.setTextSize(13);
        l.setTextColor(Palette.sub2);
        row.addView(l, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        TextView v = new TextView(this);
        v.setText(value);
        v.setTextSize(13);
        v.setTextColor(Palette.text);
        row.addView(v);
        box.addView(row);
    }

    private View statDivider() {
        View v = new View(this);
        v.setBackgroundColor(Palette.divider);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        lp.topMargin = dp(6);
        lp.bottomMargin = dp(2);
        v.setLayoutParams(lp);
        return v;
    }

    private static String fmtDur(long ms) {
        if (ms <= 0) return "-";
        long sec = ms / 1000;
        if (sec >= 60) return (sec / 60) + " 分 " + (sec % 60) + " 秒";
        return sec + " 秒";
    }

    // ------------------------------------------------------------ 小控件

    private TextView caption(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(Palette.sub);
        t.setTextSize(12);
        t.setPadding(0, dp(10), 0, dp(2));
        return t;
    }

    private TextView pseudoButton(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(14);
        t.setTextColor(Palette.text2);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Palette.btn);
        bg.setCornerRadius(dp(8));
        t.setBackground(bg);
        t.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(8);
        t.setLayoutParams(lp);
        return t;
    }

    private TextView actionText(String text, View.OnClickListener l) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(Palette.accent);
        t.setTextSize(13);
        t.setPadding(0, dp(6), 0, dp(6));
        t.setOnClickListener(l);
        return t;
    }

    private void repoDialog() {
        worker.execute(() -> {
            String out = CliRuntime.run(this, "apt", "-repo");
            ui.post(() -> {
                String current = out == null ? "" : out.trim();
                int nl = current.indexOf('\n');
                if (nl > 0) current = current.substring(0, nl);
                if (current.startsWith("deb ")) current = current.substring(4).trim();
                String url = current.contains(" ")
                        ? current.substring(0, current.indexOf(' ')) : current;

                EditText input = new EditText(this);
                input.setText(url);
                input.setHint("https://主机/路径  或  http://IP/路径");
                input.setSingleLine();
                input.setTextSize(14);
                input.selectAll();
                LinearLayout box = new LinearLayout(this);
                box.setOrientation(LinearLayout.VERTICAL);
                box.setPadding(dp(20), dp(12), dp(20), 0);
                box.addView(input);
                new AlertDialog.Builder(this)
                        .setTitle("终端软件源")
                        .setView(box)
                        .setPositiveButton("保存", (d, w) -> {
                            String u = input.getText().toString().trim();
                            if (u.isEmpty()) {
                                Toast.makeText(this, "地址为空", Toast.LENGTH_SHORT).show();
                                return;
                            }
                            worker.execute(() -> {
                                String r = CliRuntime.run(this, "apt", "-repo", u);
                                ui.post(() -> Toast.makeText(this,
                                        r == null || r.isEmpty() ? "已设置" : r.trim(),
                                        Toast.LENGTH_LONG).show());
                            });
                        })
                        .setNegativeButton("取消", null)
                        .show();
            });
        });
    }

    private void aboutDialog() {
        String version = "?";
        try {
            version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception ignored) {
        }
        new AlertDialog.Builder(this)
                .setTitle("关于 bocode")
                .setMessage("bocode " + version + "\n\nAndroid agent + 内置 boterm 终端\n"
                        + "agent 内核：" + GoAgent.kernelLabel(this) + "\n\n"
                        + CliRuntime.readReport(this))
                .setPositiveButton("关闭", null)
                .show();
    }

    // ------------------------------------------------------------ 杂项

    private ImageButton iconButton(int iconRes, int tint) {
        ImageButton b = new ImageButton(this);
        b.setImageResource(iconRes);
        b.setColorFilter(tint);
        b.setBackgroundColor(Color.TRANSPARENT);
        b.setScaleType(android.widget.ImageView.ScaleType.CENTER_INSIDE);
        return b;
    }

    private int dp(int v) {
        return Math.round(getResources().getDisplayMetrics().density * v);
    }

    @Override
    protected void onResume() {
        super.onResume();
        applyKeepScreenOn();
        checkA11yStillEnabled();
    }

    @Override
    protected void onPause() {
        super.onPause();
        flushSessionsNow();
    }

    /** 无障碍未开启：给出三步开启引导（关键是 vivo 的「允许」弹窗）。 */
    private void a11yGuide() {
        new AlertDialog.Builder(this)
                .setTitle("开启 bocode 无障碍")
                .setMessage("1. 在「已下载的服务」里找到 bocode，打开开关\n"
                        + "2. 系统弹窗「bocode 请求监控和控制设备」点「允许」\n"
                        + "3. 若开关随后自己关闭，多半是第 2 步没点允许，重新开启即可\n\n"
                        + "开启后 agent 才能点击、滑动、返回和输入文本。")
                .setPositiveButton("去开启", (d, w) -> {
                    tryStart(new Intent(android.provider.Settings.ACTION_ACCESSIBILITY_SETTINGS));
                    a11yExpectedOn = true;
                })
                .setNegativeButton("取消", null)
                .show();
    }

    /** 无障碍已开启：提供测试手势、系统设置与应用信息入口。 */
    private void a11yOptions() {
        String[] items = {"测试无障碍手势（点屏幕左上角）", "打开系统无障碍设置", "应用信息（自启动 / 后台白名单）"};
        new AlertDialog.Builder(this)
                .setTitle("无障碍服务 · 已开启")
                .setItems(items, (d, which) -> {
                    if (which == 0) {
                        testA11yGesture();
                    } else if (which == 1) {
                        tryStart(new Intent(android.provider.Settings.ACTION_ACCESSIBILITY_SETTINGS));
                        a11yExpectedOn = true;
                    } else {
                        tryStart(new Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                android.net.Uri.parse("package:" + getPackageName())));
                    }
                })
                .show();
    }

    /** 下发一次无害的角落点击，验证无障碍手势链路。 */
    private void testA11yGesture() {
        BocodeAccessibilityService svc = BocodeAccessibilityService.instance;
        if (svc == null) {
            Toast.makeText(this, "服务尚未连接：切到桌面再回 bocode，或重新开启无障碍",
                    Toast.LENGTH_LONG).show();
            return;
        }
        boolean ok = svc.tap(4, 4);
        Toast.makeText(this, ok ? "手势已下发：无障碍工作正常" : "手势下发失败：请重新开启无障碍服务",
                Toast.LENGTH_SHORT).show();
    }

    /** 从无障碍设置页返回后：若开关被系统自动关闭，给出引导。 */
    private void checkA11yStillEnabled() {
        boolean now = DeviceTools.accessibilityEnabled(this);
        if (a11yExpectedOn && !now) {
            Toast.makeText(this,
                    "bocode 无障碍没开启成功：重新开启，并在「bocode 请求监控和控制设备」弹窗点「允许」",
                    Toast.LENGTH_LONG).show();
        }
        a11yExpectedOn = now;
    }

    /** 屏幕常亮开关（设置里控制）。 */
    private void applyKeepScreenOn() {
        if (AppPrefs.keepScreenOn(this)) {
            getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            getWindow().clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
    }

    /** 语音输入：系统语音识别，结果追加到输入框。 */
    private void startVoiceInput() {
        try {
            Intent i = new Intent(android.speech.RecognizerIntent.ACTION_RECOGNIZE_SPEECH);
            i.putExtra(android.speech.RecognizerIntent.EXTRA_LANGUAGE_MODEL,
                    android.speech.RecognizerIntent.LANGUAGE_MODEL_FREE_FORM);
            i.putExtra(android.speech.RecognizerIntent.EXTRA_LANGUAGE, "zh-CN");
            i.putExtra(android.speech.RecognizerIntent.EXTRA_PROMPT, "说话，识别后填入输入框");
            startActivityForResult(i, REQ_VOICE);
        } catch (Exception e) {
            Toast.makeText(this, "没有可用的语音识别服务", Toast.LENGTH_SHORT).show();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_VOICE) {
            if (resultCode == RESULT_OK && data != null) {
                java.util.ArrayList<String> list = data.getStringArrayListExtra(
                        android.speech.RecognizerIntent.EXTRA_RESULTS);
                if (list != null && !list.isEmpty()) {
                    String text = list.get(0);
                    int start = input.getSelectionStart();
                    input.getText().insert(Math.max(0, start), text);
                    updateSendButton();
                }
            }
            return;
        }
        if (requestCode == REQ_SSH_KEY) {
            final android.net.Uri keyUri = data == null ? null : data.getData();
            final EditText target = pendingKeyField;
            pendingKeyField = null;
            if (resultCode == RESULT_OK && keyUri != null && target != null) {
                worker.execute(() -> {
                    try {
                        InputStream in = getContentResolver().openInputStream(keyUri);
                        StringBuilder sb = new StringBuilder();
                        BufferedReader r = new BufferedReader(
                                new InputStreamReader(in, StandardCharsets.UTF_8));
                        String line;
                        while ((line = r.readLine()) != null) sb.append(line).append('\n');
                        r.close();
                        String text = sb.toString();
                        ui.post(() -> target.setText(text));
                    } catch (Exception e) {
                        ui.post(() -> Toast.makeText(this, "读取私钥失败",
                                Toast.LENGTH_SHORT).show());
                    }
                });
            }
            return;
        }
        if (requestCode == REQ_CAMERA) {
            final android.net.Uri photo = pendingCameraUri;
            pendingCameraUri = null;
            if (resultCode == RESULT_OK && photo != null) {
                imageWorker.execute(() -> {
                    File dir = new File(getFilesDir(), "tmp/picked");
                    //noinspection ResultOfMethodCallIgnored
                    dir.mkdirs();
                    File f = new File(dir, "photo_" + System.currentTimeMillis() + ".jpg");
                    try {
                        InputStream in = getContentResolver().openInputStream(photo);
                        FileOutputStream out = new FileOutputStream(f);
                        byte[] buf = new byte[8192];
                        int n;
                        while (in != null && (n = in.read(buf)) > 0) out.write(buf, 0, n);
                        out.close();
                        if (in != null) in.close();
                        ui.post(() -> {
                            pendingImages.add(f);
                            refreshImageStrip();
                            Toast.makeText(this, "照片已添加", Toast.LENGTH_SHORT).show();
                        });
                    } catch (Exception e) {
                        ui.post(() -> Toast.makeText(this, "照片保存失败",
                                Toast.LENGTH_SHORT).show());
                    }
                });
            }
            return;
        }
        if (requestCode == REQ_VIDEO) {
            final android.net.Uri video = data == null ? null : data.getData();
            if (resultCode == RESULT_OK && video != null) {
                imageWorker.execute(() -> {
                    File dir = new File(getFilesDir(), "tmp/picked");
                    //noinspection ResultOfMethodCallIgnored
                    dir.mkdirs();
                    String name = String.valueOf(video.getLastPathSegment()).toLowerCase();
                    String ext = ".mp4";
                    for (String e : new String[]{".mp4", ".mkv", ".mov", ".webm", ".3gp",
                            ".avi"}) {
                        if (name.endsWith(e)) {
                            ext = e;
                            break;
                        }
                    }
                    File f = new File(dir, "vid_" + System.currentTimeMillis() + ext);
                    try {
                        InputStream in = getContentResolver().openInputStream(video);
                        FileOutputStream out = new FileOutputStream(f);
                        byte[] buf = new byte[8192];
                        int n;
                        while (in != null && (n = in.read(buf)) > 0) out.write(buf, 0, n);
                        out.close();
                        if (in != null) in.close();
                        ui.post(() -> {
                            pendingImages.add(f);
                            refreshImageStrip();
                            Toast.makeText(this, "视频已添加", Toast.LENGTH_SHORT).show();
                        });
                    } catch (Exception e) {
                        ui.post(() -> Toast.makeText(this, "视频保存失败",
                                Toast.LENGTH_SHORT).show());
                    }
                });
            }
            return;
        }
        if (resultCode != RESULT_OK || data == null) return;
        final android.net.Uri uri = data.getData();
        if (uri == null && data.getClipData() == null) return;
        if (requestCode == REQ_SKILL_FILE) {
            final String hint = uri.getLastPathSegment();
            final boolean global = pendingSkillGlobal;
            Toast.makeText(this, "导入中…", Toast.LENGTH_SHORT).show();
            worker.execute(() -> {
                String name;
                try {
                    InputStream in = getContentResolver().openInputStream(uri);
                    name = Skills.importStream(this, hint, in, global);
                    if (in != null) in.close();
                } catch (Exception e) {
                    name = null;
                }
                final String n = name;
                ui.post(() -> Toast.makeText(this, n == null
                        ? "导入失败（需要 SKILL.md 或包含它的 zip）" : "已安装技能 " + n,
                        Toast.LENGTH_SHORT).show());
            });
        } else if (requestCode == REQ_IMAGE) {
            android.content.ClipData clip = data.getClipData();
            if (clip != null) {
                for (int i = 0; i < clip.getItemCount(); i++) {
                    android.net.Uri u = clip.getItemAt(i).getUri();
                    if (u != null) handlePickedImage(u);
                }
            } else if (uri != null) {
                handlePickedImage(uri);
            }
        } else if (requestCode == REQ_KEY_FILE) {
            final java.util.function.Consumer<List<String>> target = keyImportTarget;
            keyImportTarget = null;
            worker.execute(() -> {
                List<String> lines = new ArrayList<>();
                try {
                    InputStream in = getContentResolver().openInputStream(uri);
                    BufferedReader r = new BufferedReader(
                            new InputStreamReader(in, StandardCharsets.UTF_8));
                    String line;
                    while ((line = r.readLine()) != null) lines.add(line);
                    r.close();
                } catch (Exception ignored) {
                }
                ui.post(() -> {
                    if (target != null) target.accept(lines);
                });
            });
        } else if (requestCode == REQ_WORKSPACE_DIR) {
            String p = uriToPath(uri);
            if (p == null) {
                Toast.makeText(this, "无法解析该目录，请手动输入路径", Toast.LENGTH_LONG).show();
                return;
            }
            List<JSONObject> list = workspaceList();
            boolean exists = false;
            for (JSONObject o : list) {
                if (p.equals(o.optString("path", ""))) exists = true;
            }
            if (!exists) {
                try {
                    String name = new File(p).getName();
                    list.add(new JSONObject().put("name",
                            name == null || name.isEmpty() ? p : name)
                            .put("path", p).put("internal", false));
                } catch (JSONException ignored) {
                }
                saveWorkspaceList(list);
            }
            activateWorkspace(p);
            workspaceSheet();
        }
    }

    /** 把选中的图片复制到应用临时目录（安全文件名，避免 @路径 遇到空格），加入待发送列表。 */
    private void handlePickedImage(android.net.Uri uri) {
        imageWorker.execute(() -> {
            String ext = ".png";
            String name = String.valueOf(uri.getLastPathSegment()).toLowerCase();
            for (String e : new String[]{".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp"}) {
                if (name.endsWith(e)) {
                    ext = e;
                    break;
                }
            }
            File dir = new File(getFilesDir(), "tmp/picked");
            //noinspection ResultOfMethodCallIgnored
            dir.mkdirs();
            File f = new File(dir, "img_" + System.currentTimeMillis()
                    + "_" + (int) (Math.random() * 1000) + ext);
            try {
                java.io.InputStream in = getContentResolver().openInputStream(uri);
                FileOutputStream out = new FileOutputStream(f);
                byte[] buf = new byte[8192];
                int n;
                while (in != null && (n = in.read(buf)) > 0) out.write(buf, 0, n);
                out.close();
                if (in != null) in.close();
            } catch (Exception e) {
                f = null;
            }
            // 大图先降采样，避免缩略图/上传卡顿（视觉模型上限 4MB，2048px 足够）
            if (f != null && f.isFile() && f.length() > 4L * 1024 * 1024) {
                try {
                    android.graphics.BitmapFactory.Options o =
                            new android.graphics.BitmapFactory.Options();
                    o.inJustDecodeBounds = true;
                    android.graphics.BitmapFactory.decodeFile(f.getAbsolutePath(), o);
                    int sample = 1;
                    int max = Math.max(o.outWidth, o.outHeight);
                    while (max / sample > 2048) sample *= 2;
                    android.graphics.BitmapFactory.Options d =
                            new android.graphics.BitmapFactory.Options();
                    d.inSampleSize = sample;
                    android.graphics.Bitmap bmp =
                            android.graphics.BitmapFactory.decodeFile(f.getAbsolutePath(), d);
                    if (bmp != null) {
                        File small = new File(dir, "img_" + System.currentTimeMillis()
                                + "_s.jpg");
                        FileOutputStream so = new FileOutputStream(small);
                        bmp.compress(android.graphics.Bitmap.CompressFormat.JPEG, 85, so);
                        so.close();
                        bmp.recycle();
                        //noinspection ResultOfMethodCallIgnored
                        f.delete();
                        f = small;
                    }
                } catch (Throwable ignored) {
                }
            }
            File img = f;
            ui.post(() -> {
                if (img == null || !img.isFile()) {
                    Toast.makeText(this, "无法读取所选图片", Toast.LENGTH_SHORT).show();
                    return;
                }
                String n = img.getName().toLowerCase();
                if (!(n.endsWith(".png") || n.endsWith(".jpg") || n.endsWith(".jpeg")
                        || n.endsWith(".webp") || n.endsWith(".gif") || n.endsWith(".bmp"))) {
                    Toast.makeText(this, "这不是图片文件", Toast.LENGTH_SHORT).show();
                    return;
                }
                pendingImages.add(img);
                refreshImageStrip();
            });
        });
    }

    /** ACTION_OPEN_DOCUMENT 返回的单文档 URI → 本地路径（尽力而为）。 */
    private String docToPath(android.net.Uri uri) {
        try {
            String docId = android.provider.DocumentsContract.getDocumentId(uri);
            if (docId.startsWith("raw:")) return docId.substring(4);
            int c = docId.indexOf(':');
            if (c > 0) {
                String vol = docId.substring(0, c);
                String rest = docId.substring(c + 1);
                if ("primary".equals(vol)) return "/sdcard/" + rest;
                if ("home".equals(vol)) return "/storage/emulated/0/" + rest;
                return "/storage/" + vol + "/" + rest;
            }
        } catch (Exception ignored) {
        }
        return null;
    }

    private String uriToPath(android.net.Uri uri) {
        try {
            String docId = android.provider.DocumentsContract.getTreeDocumentId(uri);
            if (docId.startsWith("primary:")) return "/sdcard/" + docId.substring(8);
            if (docId.startsWith("raw:")) return docId.substring(4);
            int c = docId.indexOf(':');
            if (c > 0) return "/storage/" + docId.substring(0, c) + "/" + docId.substring(c + 1);
        } catch (Exception ignored) {
        }
        return null;
    }

    @Override
    protected void onDestroy() {
        if (token != null) token.cancel();
        ui.removeCallbacks(ticker);
        flushSessionsNow();
        worker.shutdownNow();
        imageWorker.shutdownNow();
        saveWorker.shutdownNow();
        thumbWorker.shutdownNow();
        evolveWorker.shutdownNow();
        super.onDestroy();
    }

    @Override
    public void onBackPressed() {
        if (drawer != null && drawer.isOpen()) {
            drawer.close();
            return;
        }
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            android.view.WindowInsets insets = getWindow().getDecorView().getRootWindowInsets();
            if (insets != null && insets.isVisible(android.view.WindowInsets.Type.ime())) {
                View f = getCurrentFocus();
                if (f != null) {
                    android.view.inputmethod.InputMethodManager imm =
                            (android.view.inputmethod.InputMethodManager)
                                    getSystemService(INPUT_METHOD_SERVICE);
                    if (imm != null) imm.hideSoftInputFromWindow(f.getWindowToken(), 0);
                }
                return;
            }
        }
        super.onBackPressed();
    }
}