// adb-silent: make `flutter install` / `adb install` silent on vendor ROMs.
//
// vivo/OriginOS 等 ROM 会对 adb 传输通道的 `adb install` 弹「安全守护」确认框，
// 但本机 shell 直接 `pm install` 是静默的（Shizuku 的静默安装就是 shell 身份
// 跑 pm install）。这里把 SDK 里的 adb 换成一层壳：install 子命令改写成
// push + `pm install`，其它命令原样透传给 adb.real。
#include "common.h"

#include <sys/stat.h>
#include <unistd.h>

namespace {

bool is_exec(const std::string& p) {
  return !p.empty() && ::access(p.c_str(), X_OK) == 0;
}

bool is_file(const std::string& p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string find_adb() {
  const char* envs[] = {"ANDROID_HOME", "ANDROID_SDK_ROOT"};
  for (const char* e : envs) {
    const char* v = std::getenv(e);
    if (v && *v) {
      std::string p = std::string(v) + "/platform-tools/adb";
      if (is_exec(p) || is_file(p)) return p;
    }
  }
  const char* home = std::getenv("HOME");
  if (home && *home) {
    std::string p = std::string(home) + "/Android/Sdk/platform-tools/adb";
    if (is_exec(p) || is_file(p)) return p;
  }
  const char* usr = std::getenv("USR");
  if (usr && *usr) {
    std::string p = std::string(usr) + "/opt/android-sdk/platform-tools/adb";
    if (is_exec(p) || is_file(p)) return p;
  }
  return "";
}

const char* kWrap = R"SH(#!/system/bin/sh
# Boterm adb wrapper: `install` -> push + pm install (silent on vendor ROMs).
# Everything else is passed through to adb.real.
DIR=$(dirname "$0")
REAL="$DIR/adb.real"
[ -x "$REAL" ] || REAL="$DIR/adb"

# 本机无线调试的连接地址（配对成功后由 Boterm 写入）：每次调用前确保
# 设备在线，flutter devices/install 就不用用户先手动 adb connect。
CONF="$DIR/adb.boterm.conf"
if [ -f "$CONF" ]; then . "$CONF"; fi
if [ -n "$BOTERM_ADB_CONNECT" ]; then
  "$REAL" connect "$BOTERM_ADB_CONNECT" >/dev/null 2>&1
fi

GLOBALS=""
IS_INSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    -s|-p|-H|-P|-L|-t)
      GLOBALS="$GLOBALS $1 $2"; shift 2 ;;
    install)
      IS_INSTALL=1; shift; break ;;
    *)
      exec "$REAL" $GLOBALS "$@"
      ;;
  esac
done
[ "$IS_INSTALL" = 1 ] || exec "$REAL" $GLOBALS

PMFLAGS=""
USERN=""
STREAM=""
APK=""
while [ $# -gt 0 ]; do
  case "$1" in
    -r|-t|-d|-g|-l) PMFLAGS="$PMFLAGS $1"; shift ;;
    --user) USERN="$2"; shift 2 ;;
    -S) STREAM="$2"; shift 2 ;;
    -p) shift 2 ;;
    --streaming|--no-streaming|--instant|-i) shift ;;
    -*) shift ;;
    *) APK="$1"; shift ;;
  esac
done
if [ -n "$USERN" ]; then PMFLAGS="$PMFLAGS --user $USERN"; fi

# flutter 用 -s 指定设备。本机串口如果是 IP:端口 且连接掉了，先自动连上。
SERIAL=""
PREV=""
for tok in $GLOBALS; do
  if [ "$PREV" = "-s" ]; then SERIAL="$tok"; fi
  PREV="$tok"
done
case "$SERIAL" in
  *:*) "$REAL" connect "$SERIAL" >/dev/null 2>&1 ;;
esac

REMOTE=/data/local/tmp/boterm_install.apk
# vivo 的安装校验只放行 AOSP testkey 等白名单证书：先在本地用随包 testkey
# 重签，再 push 过去（推不进去就算了，用原 APK）。
KEYDIR="$(dirname "$HOME")/usr/etc/flutter-signing"
LOCAL_SIGNED="$HOME/.boterm-install.apk"
SIGNED=0
if [ -n "$STREAM" ]; then
  STREAM_FILE="$HOME/.boterm-stream.apk"
  cat > "$STREAM_FILE" || exit 1
  APK="$STREAM_FILE"
fi
if [ -f "$APK" ] && [ -f "$KEYDIR/testkey.pk8" ] && [ -f "$KEYDIR/testkey.x509.pem" ]; then
  BT="$HOME/Android/Sdk/build-tools/$(ls "$HOME/Android/Sdk/build-tools" 2>/dev/null | tail -1)"
  if "$BT/apksigner" sign --key "$KEYDIR/testkey.pk8" --cert "$KEYDIR/testkey.x509.pem" --out "$LOCAL_SIGNED" "$APK" >/dev/null 2>&1; then
    if "$REAL" $GLOBALS push "$LOCAL_SIGNED" "$REMOTE" >/dev/null 2>&1; then
      SIGNED=1
    fi
  fi
fi
if [ "$SIGNED" = 0 ]; then
  if [ ! -f "$APK" ]; then
    echo "adb: cannot stat '$APK'" >&2
    exit 1
  fi
  "$REAL" $GLOBALS push "$APK" "$REMOTE" >/dev/null || exit 1
fi
rm -f "$LOCAL_SIGNED" "$HOME/.boterm-stream.apk" 2>/dev/null

OUT=$("$REAL" $GLOBALS shell pm install $PMFLAGS "$REMOTE" 2>&1)
echo "$OUT"
"$REAL" $GLOBALS shell rm -f "$REMOTE" >/dev/null 2>&1
case "$OUT" in
  *Failure*) exit 1 ;;
  *Success*) exit 0 ;;
  *) exit 1 ;;
esac
)SH";

std::string real_path(const std::string& adb) { return adb + ".real"; }

// adb-silent off 写的否决文件：$USR/etc/adb-silent.off，应用启动时的自动
// 启用看到它就不再动手。
std::string veto_path() {
  const char* usr = std::getenv("USR");
  if (usr && *usr) return std::string(usr) + "/etc/adb-silent.off";
  return std::string();
}

void write_veto(bool on) {
  const std::string path = veto_path();
  if (path.empty()) return;
  if (on) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f) std::fclose(f);
  } else {
    ::unlink(path.c_str());
  }
}

bool looks_wrapped(const std::string& adb) {
  FILE* f = std::fopen(adb.c_str(), "rb");
  if (!f) return false;
  char buf[64] = {0};
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  return n >= 2 && buf[0] == '#' && buf[1] == '!';
}

}  // namespace

int adbsilent_main(const zc::Args& a) {
  const std::string action = a.empty() ? std::string("status") : a[0];
  const std::string adb = find_adb();
  if (adb.empty()) {
    zc::err("没找到 adb：先 `apt install android-sdk`（含 platform-tools），"
            "或设置 ANDROID_HOME");
    return 1;
  }
  const std::string real = real_path(adb);
  zc::wrln("adb: " + adb);

  if (action == "status") {
    if (is_exec(real) && looks_wrapped(adb)) {
      zc::wrln("已启用：install 走 push + pm install（静默）");
    } else if (is_exec(real)) {
      zc::wrln("部分状态：adb.real 存在但 adb 不是壳");
    } else {
      zc::wrln("未启用：flutter install 会走厂商确认框");
    }
    return 0;
  }

  if (action != "on" && action != "off") {
    zc::err("用法：adb-silent on|off|status");
    return 2;
  }

  if (action == "on") {
    if (looks_wrapped(adb)) {
      if (!is_exec(real)) {
        zc::err("adb 已经是壳但 adb.real 不存在（SDK 被替换过？），请重装 android-sdk");
        return 1;
      }
      // 已启用：把壳更新到当前版本（加自动重连等），adb.real 不动。
      FILE* existing = std::fopen(adb.c_str(), "wb");
      if (existing) {
        std::fwrite(kWrap, 1, std::strlen(kWrap), existing);
        std::fclose(existing);
        ::chmod(adb.c_str(), 0755);
      }
      write_veto(false);
      return 0;
    }
    if (::rename(adb.c_str(), real.c_str()) != 0) {
      zc::err("无法把 adb 改名为 adb.real（权限？）");
      return 1;
    }
    FILE* f = std::fopen(adb.c_str(), "wb");
    if (!f) {
      zc::err("无法写入 adb 壳");
      return 1;
    }
    std::fwrite(kWrap, 1, std::strlen(kWrap), f);
    std::fclose(f);
    ::chmod(adb.c_str(), 0755);
    write_veto(false);
    zc::wrln("完成：以后 `flutter install` / `adb install` 都走 pm install（静默）");
    zc::wrln("想恢复：adb-silent off");
    return 0;
  }

  // off
  if (!looks_wrapped(adb) || !is_exec(real)) {
    zc::wrln("当前没有启用壳，无需恢复");
    return 0;
  }
  ::unlink(adb.c_str());
  if (::rename(real.c_str(), adb.c_str()) != 0) {
    zc::err("恢复 adb 失败");
    return 1;
  }
  write_veto(true);
  zc::wrln("已恢复原始 adb（下次启动不会再自动启用；adb-silent on 可重新打开）");
  return 0;
}

ZC_CMD("adb-silent", adbsilent_main,
       "make adb/flutter install silent via pm install (on|off|status)");