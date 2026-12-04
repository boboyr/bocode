package com.bocode.app;

/** 亮/暗双主题调色板。默认亮色。 */
public final class Palette {

    public static boolean light;
    public static int bg;
    public static int bar;
    public static int card;
    public static int group;
    public static int bubbleAi;
    public static int btn;
    public static int codeBg;
    public static int accent;
    public static int icon;
    public static int text;
    public static int text2;
    public static int sub;
    public static int sub2;
    public static int codeText;
    public static int divider;
    /** 输入框填充色。 */
    public static int fieldBg;
    public static int fabBg;
    public static int think;
    public static int run;
    public static int toolIcon;
    public static int stop;
    public static int warn;
    public static int errorBg;
    public static int errorText;
    public static int dotOff;
    public static int cSys;
    public static int cTools;
    public static int cMsgs;
    public static int cCache;

    private Palette() {
    }

    public static void init(boolean isLight) {
        light = isLight;
        if (isLight) {
            bg = 0xFFF5F6F8;
            bar = 0xFFFFFFFF;
            card = 0xFFFFFFFF;
            group = 0xFFEFF1F5;
            bubbleAi = 0xFFF0F2F5;
            btn = 0xFFE8EBF0;
            codeBg = 0xFFF2F4F7;
            accent = 0xFF2F6BFF;
            icon = 0xFF5A6270;
            text = 0xFF1F2329;
            text2 = 0xFF3C4452;
            sub = 0xFF7A8290;
            sub2 = 0xFF5F6B7A;
            codeText = 0xFF2A2F36;
            divider = 0x14000000;
            fieldBg = 0xFFF1F3F7;
            fabBg = 0xFF2F6BFF;
            think = 0xFF3F6BE0;
            run = 0xFF2E9E6B;
            toolIcon = 0xFFC98A2E;
            stop = 0xFFE5484D;
            warn = 0xFFC77700;
            errorBg = 0xFFFDECEC;
            errorText = 0xFFB3261E;
            dotOff = 0xFFB7BDC7;
            cSys = 0xFF8B5CF6;
            cTools = 0xFFF59E0B;
            cMsgs = 0xFF3B82F6;
            cCache = 0xFF10B981;
        } else {
            bg = 0xFF0E0E12;
            bar = 0xFF15161C;
            card = 0xFF1A1B22;
            group = 0xFF17181E;
            bubbleAi = 0xFF1E1F26;
            btn = 0xFF22232B;
            codeBg = 0xFF101014;
            accent = 0xFF3B82F6;
            icon = 0xFFC9C9D4;
            text = 0xFFE4E4E4;
            text2 = 0xFFD6D6DE;
            sub = 0xFF7A7A86;
            sub2 = 0xFF9AA9C8;
            codeText = 0xFFB9C6B9;
            divider = 0x14FFFFFF;
            fieldBg = 0xFF23242C;
            fabBg = 0xFF2A2C36;
            think = 0xFF9BB4FF;
            run = 0xFF7FD6A4;
            toolIcon = 0xFFE2B36B;
            stop = 0xFFFF5757;
            warn = 0xFFFFC46B;
            errorBg = 0xFF2A1518;
            errorText = 0xFFFF8A8A;
            dotOff = 0xFF4A4C56;
            cSys = 0xFFA78BFA;
            cTools = 0xFFFBBF24;
            cMsgs = 0xFF60A5FA;
            cCache = 0xFF34D399;
        }
    }
}