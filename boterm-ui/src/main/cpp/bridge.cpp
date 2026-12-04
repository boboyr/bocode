#include "bridge.h"

#include "app_model.h"

#include <string>
#include <vector>

namespace boterm {
namespace {

std::shared_ptr<BotermModel> bridge_model;
JavaVM* bridge_vm = nullptr;

// Java 推来但 InstallApplication 还没跑的缓存（主线程读写，无需加锁）。
bool pending_restore_has = false;
std::string pending_restore_ids;
std::string pending_restore_names;
int pending_restore_active = 0;
int pending_restore_counter = 0;
bool pending_intent_valid = false;
std::string pending_intent_run;
bool pending_intent_bench = false;
bool pending_intent_drawer = false;

/// 在 HuxerUI UI 线程上调用 BotermBridge 的静态方法（线程已 attach）。
JNIEnv* BridgeEnv() {
  if (bridge_vm == nullptr) {
    return nullptr;
  }
  JNIEnv* environment = nullptr;
  const jint result =
      bridge_vm->GetEnv(reinterpret_cast<void**>(&environment), JNI_VERSION_1_6);
  if (result == JNI_EDETACHED) {
    // 少数回调（PTY 读线程）没有 attach：daemon attach 后常驻，省得每次重挂。
    if (bridge_vm->AttachCurrentThreadAsDaemon(&environment, nullptr) != JNI_OK) {
      return nullptr;
    }
    return environment;
  }
  if (result != JNI_OK || environment == nullptr) {
    return nullptr;
  }
  return environment;
}

jclass BridgeClass(JNIEnv* environment) {
  if (environment == nullptr) {
    return nullptr;
  }
  static jclass cached = nullptr;  // global ref 懒加载；进程内常驻
  if (cached != nullptr) {
    return cached;
  }
  jclass local = environment->FindClass("com/boterm/app/BotermBridge");
  if (local == nullptr) {
    environment->ExceptionClear();
    return nullptr;
  }
  cached = static_cast<jclass>(environment->NewGlobalRef(local));
  environment->DeleteLocalRef(local);
  return cached;
}

void CallStaticVoid(const char* name) {
  JNIEnv* environment = BridgeEnv();
  jclass cls = BridgeClass(environment);
  if (environment == nullptr || cls == nullptr) {
    return;
  }
  jmethodID method = environment->GetStaticMethodID(cls, name, "()V");
  if (method != nullptr) {
    environment->CallStaticVoidMethod(cls, method);
  }
  environment->ExceptionClear();
}

void CallStaticVoidInt(const char* name, int value) {
  JNIEnv* environment = BridgeEnv();
  jclass cls = BridgeClass(environment);
  if (environment == nullptr || cls == nullptr) {
    return;
  }
  jmethodID method = environment->GetStaticMethodID(cls, name, "(I)V");
  if (method != nullptr) {
    environment->CallStaticVoidMethod(cls, method, static_cast<jint>(value));
  }
  environment->ExceptionClear();
}

bool CallStaticBool(const char* name) {
  JNIEnv* environment = BridgeEnv();
  jclass cls = BridgeClass(environment);
  if (environment == nullptr || cls == nullptr) {
    return false;
  }
  jmethodID method = environment->GetStaticMethodID(cls, name, "()Z");
  if (method == nullptr) {
    environment->ExceptionClear();
    return false;
  }
  jboolean result = environment->CallStaticBooleanMethod(cls, method);
  environment->ExceptionClear();
  return result == JNI_TRUE;
}

void ApplyPendingRestore() {
  if (!bridge_model || !pending_restore_has) {
    return;
  }
  bridge_model->RestoreSessions(pending_restore_ids, pending_restore_names, pending_restore_active,
                                pending_restore_counter);
  pending_restore_has = false;  // 只消费一次
}

}  // namespace

std::shared_ptr<BotermModel> BridgeModel() {
  return bridge_model;
}

std::string JniToString(JNIEnv* environment, jstring value) {
  if (environment == nullptr || value == nullptr) {
    return {};
  }
  const char* utf = environment->GetStringUTFChars(value, nullptr);
  if (utf == nullptr) {
    return {};
  }
  std::string result(utf);
  environment->ReleaseStringUTFChars(value, utf);
  return result;
}

void SetBridgeModel(std::shared_ptr<BotermModel> model) {
  bridge_model = std::move(model);
  ApplyPendingRestore();
  if (bridge_model && pending_intent_valid) {
    bridge_model->PullIntent(pending_intent_run, pending_intent_bench, pending_intent_drawer);
    pending_intent_valid = false;
  }
}

void SetBridgeJavaVM(JavaVM* vm) {
  bridge_vm = vm;
}

void DeliverRestore(bool has_restore, std::string ids_csv, std::string names_joined, int active_index,
                    int counter) {
  pending_restore_has = has_restore && !ids_csv.empty();
  pending_restore_ids = std::move(ids_csv);
  pending_restore_names = std::move(names_joined);
  pending_restore_active = active_index;
  pending_restore_counter = counter;
  ApplyPendingRestore();
}

void DeliverIntent(std::string run, bool bench, bool drawer) {
  if (bridge_model) {
    bridge_model->PullIntent(std::move(run), bench, drawer);
    return;
  }
  pending_intent_valid = true;
  pending_intent_run = std::move(run);
  pending_intent_bench = bench;
  pending_intent_drawer = drawer;
}

void RequestRepo() {
  CallStaticVoid("requestRepo");
}

void ApplyRepo(const std::string& url) {
  JNIEnv* environment = BridgeEnv();
  jclass cls = BridgeClass(environment);
  if (environment == nullptr || cls == nullptr) {
    return;
  }
  jmethodID method = environment->GetStaticMethodID(cls, "applyRepo", "(Ljava/lang/String;)V");
  if (method == nullptr) {
    environment->ExceptionClear();
    return;
  }
  jstring arg = environment->NewStringUTF(url.c_str());
  environment->CallStaticVoidMethod(cls, method, arg);
  environment->DeleteLocalRef(arg);
  environment->ExceptionClear();
}

void RecoverWindow() {
  CallStaticVoid("recoverWindow");
}

bool HideImeIfVisible() {
  return CallStaticBool("hideImeIfVisible");
}

void OpenStorageSettings() {
  CallStaticVoid("openStorageSettings");
}

void OpenAdbPair() {
  CallStaticVoid("requestAdbPair");
}

void UpdateKeepAlive() {
  int count = 0;
  if (bridge_model) {
    for (const auto& session : bridge_model->sessions) {
      if (!session.exited) {
        ++count;
      }
    }
  }
  CallStaticVoidInt("updateKeepAlive", count);
}

bool StorageGranted() {
  return CallStaticBool("storageGranted");
}

bool HandleBack() {
  if (!bridge_model) {
    return false;
  }
  if (bridge_model->drawer_open) {
    bridge_model->CloseDrawer();
    return true;
  }
  return HideImeIfVisible();
}

}  // namespace boterm

extern "C" {

jint JNI_OnLoad(JavaVM* vm, void*) {
  boterm::SetBridgeJavaVM(vm);
  return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeDeliverRestore(
    JNIEnv* environment, jclass, jboolean has_restore, jstring ids_csv, jstring names_joined,
    jint active_index, jint counter) {
  boterm::DeliverRestore(has_restore == JNI_TRUE, boterm::JniToString(environment, ids_csv),
                          boterm::JniToString(environment, names_joined), active_index, counter);
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeIntentChanged(JNIEnv* environment,
                                                                              jclass, jstring run,
                                                                              jboolean bench,
                                                                              jboolean drawer) {
  boterm::DeliverIntent(boterm::JniToString(environment, run), bench == JNI_TRUE,
                         drawer == JNI_TRUE);
}

JNIEXPORT jboolean JNICALL Java_com_boterm_app_BotermBridge_nativeBack(JNIEnv*, jclass) {
  return boterm::HandleBack() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeFocusTerminal(JNIEnv*, jclass) {
  auto model = boterm::BridgeModel();
  if (model) {
    model->RequestFocus();
  }
}

JNIEXPORT jintArray JNICALL Java_com_boterm_app_BotermBridge_nativeCaptureIds(JNIEnv* env, jclass) {
  auto model = boterm::BridgeModel();
  if (!model || model->sessions.empty()) {
    return nullptr;
  }
  const std::size_t n = model->sessions.size();
  jintArray out = env->NewIntArray(static_cast<jsize>(n));
  std::vector<jint> ids;
  ids.reserve(n);
  for (const auto& session : model->sessions) {
    ids.push_back(static_cast<jint>(session.id));
  }
  env->SetIntArrayRegion(out, 0, static_cast<jsize>(n), ids.data());
  return out;
}

JNIEXPORT jobjectArray JNICALL Java_com_boterm_app_BotermBridge_nativeCaptureNames(JNIEnv* env,
                                                                                     jclass) {
  auto model = boterm::BridgeModel();
  if (!model || model->sessions.empty()) {
    return nullptr;
  }
  const std::size_t n = model->sessions.size();
  jclass string_class = env->FindClass("java/lang/String");
  if (string_class == nullptr) {
    env->ExceptionClear();
    return nullptr;
  }
  jobjectArray out = env->NewObjectArray(static_cast<jsize>(n), string_class, nullptr);
  for (std::size_t i = 0; i < n; ++i) {
    jstring name = env->NewStringUTF(model->sessions[i].name.c_str());
    env->SetObjectArrayElement(out, static_cast<jsize>(i), name);
    env->DeleteLocalRef(name);
  }
  env->DeleteLocalRef(string_class);
  return out;
}

JNIEXPORT jintArray JNICALL Java_com_boterm_app_BotermBridge_nativeCaptureMeta(JNIEnv* env, jclass) {
  auto model = boterm::BridgeModel();
  if (!model || model->sessions.empty()) {
    return nullptr;
  }
  jint meta[3] = {static_cast<jint>(model->sessions.size()), model->active, model->counter};
  jintArray out = env->NewIntArray(3);
  env->SetIntArrayRegion(out, 0, 3, meta);
  return out;
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeRepoResult(JNIEnv* environment,
                                                                           jclass, jstring text) {
  auto model = boterm::BridgeModel();
  if (model) {
    model->SetRepo(boterm::JniToString(environment, text));
  }
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeRepoApplied(JNIEnv* environment,
                                                                            jclass, jboolean ok,
                                                                            jstring message) {
  auto model = boterm::BridgeModel();
  if (model) {
    model->SetStatus(ok == JNI_TRUE ? boterm::JniToString(environment, message)
                                    : std::string("切换失败"));
  }
}

JNIEXPORT jint JNICALL Java_com_boterm_app_BotermBridge_nativeSessionCount(JNIEnv*, jclass) {
  auto model = boterm::BridgeModel();
  if (!model) {
    return 0;
  }
  int count = 0;
  for (const auto& session : model->sessions) {
    if (!session.exited) {
      ++count;
    }
  }
  return count;
}

JNIEXPORT void JNICALL Java_com_boterm_app_BotermBridge_nativeStatus(JNIEnv* environment, jclass,
                                                                       jstring text) {
  auto model = boterm::BridgeModel();
  if (model) {
    model->SetStatus(boterm::JniToString(environment, text));
  }
}

}  // extern "C"
