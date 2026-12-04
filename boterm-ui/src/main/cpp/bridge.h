#pragma once

#include <jni.h>

#include <memory>
#include <string>

namespace boterm {

struct BotermModel;

/// 桥生命周期：InstallApplication 注入模型，JNI_OnLoad 注入 JavaVM。
void SetBridgeModel(std::shared_ptr<BotermModel> model);
void SetBridgeJavaVM(JavaVM* vm);

/// JNI 实现里访问当前模型（可能为空：Runtime 还没跑 InstallApplication）。
std::shared_ptr<BotermModel> BridgeModel();

/// JNI 字符串工具（extern "C" 实现共用）。
std::string JniToString(JNIEnv* environment, jstring value);

/// Java 主动推过来的恢复数据 / 启动参数（先落缓存，InstallApplication 消费）。
void DeliverRestore(bool has_restore, std::string ids_csv, std::string names_joined, int active_index,
                    int counter);
void DeliverIntent(std::string run, bool bench, bool drawer);

/// C++ → Java（HuxerUI UI 线程调用，线程已 attach）。
void RequestRepo();
void ApplyRepo(const std::string& url);
void RecoverWindow();
bool HideImeIfVisible();
void OpenStorageSettings();
bool StorageGranted();

/// 侧栏「ADB 配对」：交给 Java 打开开发者选项 + mDNS 发现 + 通知栏输入配对码。
void OpenAdbPair();
/// 会话数变化 → 刷新前台服务通知（服务未启动时 Java 侧忽略）。
void UpdateKeepAlive();

/// 返回键逐级上交：侧栏 → 软键盘 → 交给系统（false）。
bool HandleBack();

}  // namespace boterm
