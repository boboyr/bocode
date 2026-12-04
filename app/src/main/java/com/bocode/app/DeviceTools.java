package com.bocode.app;

import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;

import org.json.JSONObject;

import java.util.List;

/**
 * device_* 工具：直接调用本应用内的无障碍服务（BocodeAccessibilityService），
 * 不再依赖第二个 APK / 跨进程 IPC。
 */
public final class DeviceTools {

    private static final String NEED =
            "（需要先开启 bocode 无障碍：设置 → 无障碍 → 已下载的服务 → bocode → 开启）";

    private DeviceTools() {
    }

    /** 无障碍服务是否已开启。 */
    public static boolean accessibilityEnabled(Context ctx) {
        return BocodeAccessibilityService.isEnabled(ctx);
    }

    public static String dispatch(Context ctx, String name, JSONObject args) {
        BocodeAccessibilityService svc = BocodeAccessibilityService.instance;
        switch (name) {
            case "device_open_app":
                return openApp(ctx, args.optString("package", "").trim());
            case "device_tap": {
                if (svc == null) return NEED;
                int x = (int) args.optDouble("x", 0);
                int y = (int) args.optDouble("y", 0);
                return svc.tap(x, y) ? "已点击 (" + x + "," + y + ")" : "(手势下发失败)";
            }
            case "device_swipe": {
                if (svc == null) return NEED;
                return svc.swipe((int) args.optDouble("x1", 0), (int) args.optDouble("y1", 0),
                        (int) args.optDouble("x2", 0), (int) args.optDouble("y2", 0),
                        (long) args.optDouble("ms", 300))
                        ? "已滑动" : "(手势下发失败)";
            }
            case "device_back": {
                if (svc == null) return NEED;
                return svc.global(android.accessibilityservice.AccessibilityService.GLOBAL_ACTION_BACK)
                        ? "已返回" : "(返回失败)";
            }
            case "device_home": {
                if (svc == null) return NEED;
                return svc.global(android.accessibilityservice.AccessibilityService.GLOBAL_ACTION_HOME)
                        ? "已回到桌面" : "(失败)";
            }
            case "device_text": {
                if (svc == null) return NEED;
                return svc.inputText(args.optString("text", ""))
                        ? "已输入文本" : "(没有找到可编辑的输入框)";
            }
            default:
                return "(未知设备工具: " + name + ")";
        }
    }

    /** 按包名或应用名模糊匹配启动应用。 */
    private static String openApp(Context ctx, String query) {
        if (query.isEmpty()) return "(应用名为空)";
        PackageManager pm = ctx.getPackageManager();
        List<ApplicationInfo> all = pm.getInstalledApplications(0);
        String pkg = null;
        for (ApplicationInfo info : all) {
            if (info.packageName.equalsIgnoreCase(query)) {
                pkg = info.packageName;
                break;
            }
        }
        if (pkg == null) {
            String q = query.toLowerCase();
            for (ApplicationInfo info : all) {
                String label = String.valueOf(info.loadLabel(pm)).toLowerCase();
                if (label.contains(q) || info.packageName.toLowerCase().contains(q)) {
                    pkg = info.packageName;
                    break;
                }
            }
        }
        if (pkg == null) return "(找不到应用: " + query + ")";
        Intent launch = pm.getLaunchIntentForPackage(pkg);
        if (launch == null) return "(应用没有可启动的入口: " + pkg + ")";
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            ctx.startActivity(launch);
            return "已启动应用: " + pkg;
        } catch (Throwable t) {
            return "(启动失败: " + t.getMessage() + ")";
        }
    }
}
