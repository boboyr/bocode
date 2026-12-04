#include "pty_host.h"

#include <dlfcn.h>
#include <jni.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>

namespace boterm {
namespace {

// Zig 核心的 JNI 入口签名（libboterm-core.so）。这里只需要函数指针。
using CreateFn = jlong (*)(JNIEnv*, jclass, jint, jint);
using DestroyFn = void (*)(JNIEnv*, jclass, jlong);
using SpawnFn = jint (*)(JNIEnv*, jclass, jlong, jstring, jstring, jstring, jstring, jint, jint);
using ReadFn = jint (*)(JNIEnv*, jclass, jlong);
using WriteFn = jint (*)(JNIEnv*, jclass, jlong, jbyteArray, jint, jint);
using ResizeFn = void (*)(JNIEnv*, jclass, jlong, jint, jint);
using VersionFn = jlong (*)(JNIEnv*, jclass, jlong);
using SnapshotFn = jint (*)(JNIEnv*, jclass, jlong, jintArray);
using CursorFn = jint (*)(JNIEnv*, jclass, jlong);
using ScrollFn = jint (*)(JNIEnv*, jclass, jlong, jint);
using ScrollOffsetFn = jint (*)(JNIEnv*, jclass, jlong);
using HistoryFn = jint (*)(JNIEnv*, jclass, jlong);
using TextFn = jbyteArray (*)(JNIEnv*, jclass, jlong, jint, jint);
using KillFn = void (*)(JNIEnv*, jclass, jlong);
using ExitFn = jint (*)(JNIEnv*, jclass, jlong);
using PidFn = jint (*)(JNIEnv*, jclass, jlong);

struct Core {
  CreateFn create = nullptr;
  DestroyFn destroy = nullptr;
  SpawnFn spawn = nullptr;
  ReadFn read = nullptr;
  WriteFn write = nullptr;
  ResizeFn resize = nullptr;
  VersionFn version = nullptr;
  SnapshotFn snapshot = nullptr;
  CursorFn cursor = nullptr;
  ScrollFn scroll = nullptr;
  ScrollOffsetFn scroll_offset = nullptr;
  HistoryFn history = nullptr;
  TextFn text = nullptr;
  KillFn kill = nullptr;
  ExitFn exit = nullptr;
  PidFn pid = nullptr;
  bool ready = false;
};

Core g_core;
JavaVM* g_vm = nullptr;
std::once_flag g_core_once;

void LoadCore() {
  // RTLD_GLOBAL：让后面 dlsym 拿到的符号在整个进程可见。
  void* handle = ::dlopen("libboterm-core.so", RTLD_NOW | RTLD_GLOBAL);
  if (handle == nullptr) {
    return;
  }
  auto bind = [handle](const char* name) { return ::dlsym(handle, name); };
  g_core.create = reinterpret_cast<CreateFn>(
      bind("Java_com_boterm_lib_BotermNative_nativeCreate"));
  g_core.destroy = reinterpret_cast<DestroyFn>(
      bind("Java_com_boterm_lib_BotermNative_nativeDestroy"));
  g_core.spawn = reinterpret_cast<SpawnFn>(
      bind("Java_com_boterm_lib_BotermNative_nativeSpawn"));
  g_core.read = reinterpret_cast<ReadFn>(bind("Java_com_boterm_lib_BotermNative_nativeRead"));
  g_core.write = reinterpret_cast<WriteFn>(bind("Java_com_boterm_lib_BotermNative_nativeWrite"));
  g_core.resize = reinterpret_cast<ResizeFn>(bind("Java_com_boterm_lib_BotermNative_nativeResize"));
  g_core.version =
      reinterpret_cast<VersionFn>(bind("Java_com_boterm_lib_BotermNative_nativeVersion"));
  g_core.snapshot =
      reinterpret_cast<SnapshotFn>(bind("Java_com_boterm_lib_BotermNative_nativeSnapshot"));
  g_core.cursor = reinterpret_cast<CursorFn>(bind("Java_com_boterm_lib_BotermNative_nativeCursor"));
  g_core.scroll = reinterpret_cast<ScrollFn>(bind("Java_com_boterm_lib_BotermNative_nativeScroll"));
  g_core.scroll_offset = reinterpret_cast<ScrollOffsetFn>(
      bind("Java_com_boterm_lib_BotermNative_nativeScrollOffset"));
  g_core.history = reinterpret_cast<HistoryFn>(
      bind("Java_com_boterm_lib_BotermNative_nativeHistoryCount"));
  g_core.text = reinterpret_cast<TextFn>(bind("Java_com_boterm_lib_BotermNative_nativeText"));
  g_core.kill = reinterpret_cast<KillFn>(bind("Java_com_boterm_lib_BotermNative_nativeKill"));
  g_core.exit = reinterpret_cast<ExitFn>(bind("Java_com_boterm_lib_BotermNative_nativeExitStatus"));
  g_core.pid = reinterpret_cast<PidFn>(bind("Java_com_boterm_lib_BotermNative_nativePid"));
  g_core.ready = g_core.create != nullptr && g_core.spawn != nullptr && g_core.read != nullptr &&
                 g_core.snapshot != nullptr && g_core.write != nullptr &&
                 g_core.version != nullptr && g_core.cursor != nullptr &&
                 g_core.resize != nullptr && g_core.kill != nullptr && g_core.destroy != nullptr &&
                 g_core.exit != nullptr && g_core.pid != nullptr;
}

/// 当前线程的 JNIEnv（UI 线程已附着，读线程会被附着上）。
JNIEnv* Attach() {
  if (g_vm == nullptr) {
    return nullptr;
  }
  JNIEnv* env = nullptr;
  if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
    return env;
  }
  if (g_vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
    return env;
  }
  return nullptr;
}

jstring JStr(JNIEnv* env, const std::string& text) {
  return env->NewStringUTF(text.c_str());
}

}  // namespace

struct PtyHost::Impl {
  struct Session {
    int id = 0;
    jlong handle = 0;
    int rows = 0;
    int cols = 0;
    int pid = -1;
    std::atomic<bool> running{true};
    std::atomic<bool> exited{false};
    std::atomic<long long> version{0};
    std::atomic<bool> ctrl{false};
    std::thread reader;
    // 快照缓冲：Zig 侧往这个 jintArray 里写，我们再拷进 UI 的 int[]。
    jintArray array = nullptr;
    int array_cells = 0;
  };

  std::mutex mutex;
  std::map<int, std::shared_ptr<Session>> sessions;
  int next_id = 1;
};

// BotermApplication 在启动时通过 nativeUsrEnsure 走到这里，顺手把 JavaVM 存下来。
void PtyHostSetJavaVm(JavaVM* vm);

PtyHost& PtyHost::Shared() {
  static PtyHost instance;
  return instance;
}

PtyHost::PtyHost() : impl_(std::make_shared<Impl>()) {
  std::call_once(g_core_once, LoadCore);
}

int PtyHost::Create(int rows, int cols, const std::string& shell, const std::string& cwd,
                    const std::string& argv_blob, const std::string& env_blob) {
  if (!g_core.ready || rows <= 0 || cols <= 0) {
    return -1;
  }
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return -1;
  }
  const jlong handle = g_core.create(env, nullptr, rows, cols);
  if (handle == 0) {
    return -1;
  }
  jstring js_shell = JStr(env, shell);
  jstring js_cwd = JStr(env, cwd);
  jstring js_argv = JStr(env, argv_blob);
  jstring js_env = JStr(env, env_blob);
  const jint rc = g_core.spawn(env, nullptr, handle, js_shell, js_cwd, js_argv, js_env, rows, cols);
  env->DeleteLocalRef(js_shell);
  env->DeleteLocalRef(js_cwd);
  env->DeleteLocalRef(js_argv);
  env->DeleteLocalRef(js_env);
  if (rc != 0) {
    g_core.destroy(env, nullptr, handle);
    return -1;
  }

  auto session = std::make_shared<Impl::Session>();
  session->id = impl_->next_id++;
  session->handle = handle;
  session->rows = rows;
  session->cols = cols;
  session->pid = g_core.pid != nullptr ? g_core.pid(env, nullptr, handle) : -1;
  session->array_cells = rows * cols * 4;
  // 必须 GlobalRef：局部引用在 JNI 调用返回（回到 Java）后就失效了，
  // 存着它下一帧 getArrayLength 会拿到野指针（0xdead10c0 那种地址）。
  {
    jintArray local = env->NewIntArray(session->array_cells);
    session->array = static_cast<jintArray>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
  }

  const int id = session->id;
  std::shared_ptr<Impl::Session> shared = session;
  session->reader = std::thread([shared, id] {
    JNIEnv* thread_env = Attach();
    while (shared->running.load(std::memory_order_relaxed)) {
      if (thread_env == nullptr) {
        break;
      }
      const jint n = g_core.read(thread_env, nullptr, shared->handle);
      if (n < 0) {
        break;
      }
      if (n > 0) {
        shared->version.fetch_add(1, std::memory_order_release);
      } else {
        // nativeRead 是非阻塞的（WouldBlock 返回 0）：不睡就是 100% 占一个核。
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
      }
    }
    shared->exited.store(true, std::memory_order_release);
    (void)id;
  });

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->sessions[id] = std::move(session);
  }
  return id;
}

void PtyHost::Write(int id, const void* data, std::size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return;
    }
    session = it->second;
  }
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return;
  }
  jbyteArray bytes = env->NewByteArray(static_cast<jsize>(len));
  env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(len), static_cast<const jbyte*>(data));
  g_core.write(env, nullptr, session->handle, bytes, 0, static_cast<jint>(len));
  env->DeleteLocalRef(bytes);
}

void PtyHost::Resize(int id, int rows, int cols) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return;
    }
    session = it->second;
  }
  if (rows <= 0 || cols <= 0 || (rows == session->rows && cols == session->cols)) {
    return;
  }
  session->rows = rows;
  session->cols = cols;
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return;
  }
  const int cells = rows * cols * 4;
  if (cells != session->array_cells) {
    if (session->array != nullptr) {
      env->DeleteGlobalRef(session->array);
    }
    jintArray local = env->NewIntArray(cells);
    session->array = static_cast<jintArray>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    session->array_cells = cells;
  }
  g_core.resize(env, nullptr, session->handle, rows, cols);
  // 尺寸变了画面必须重新拉；否则要等到下一次输出才刷新（看起来像卡住）。
  session->version.fetch_add(1, std::memory_order_release);
}

long long PtyHost::Version(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  if (it == impl_->sessions.end()) {
    return 0;
  }
  return it->second->version.load(std::memory_order_acquire);
}

long long PtyHost::Snapshot(int id, int* dst, int cells) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return -1;
    }
    session = it->second;
  }
  if (dst == nullptr || cells <= 0 || cells > session->array_cells) {
    return -1;
  }
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return -1;
  }
  const jint rc = g_core.snapshot(env, nullptr, session->handle, session->array);
  if (rc < 0) {
    return -1;
  }
  env->GetIntArrayRegion(session->array, 0, cells, dst);
  return session->version.load(std::memory_order_acquire);
}

int PtyHost::Cursor(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  if (it == impl_->sessions.end()) {
    return 0;
  }
  JNIEnv* env = Attach();
  return env == nullptr ? 0 : g_core.cursor(env, nullptr, it->second->handle);
}

void PtyHost::SetCtrl(int id, bool armed) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  if (it != impl_->sessions.end()) {
    it->second->ctrl.store(armed, std::memory_order_relaxed);
  }
}

bool PtyHost::Ctrl(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  return it != impl_->sessions.end() && it->second->ctrl.load(std::memory_order_relaxed);
}

int PtyHost::ScrollBy(int id, int delta) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return 0;
    }
    session = it->second;
  }
  if (g_core.scroll == nullptr) {
    return 0;
  }
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return 0;
  }
  const jint offset = g_core.scroll(env, nullptr, session->handle, delta);
  session->version.fetch_add(1, std::memory_order_release);
  return offset;
}

int PtyHost::ScrollOffset(int id) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return 0;
    }
    session = it->second;
  }
  if (g_core.scroll_offset == nullptr) {
    return 0;
  }
  JNIEnv* env = Attach();
  return env == nullptr ? 0 : g_core.scroll_offset(env, nullptr, session->handle);
}

int PtyHost::HistoryCount(int id) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return 0;
    }
    session = it->second;
  }
  if (g_core.history == nullptr) {
    return 0;
  }
  JNIEnv* env = Attach();
  return env == nullptr ? 0 : g_core.history(env, nullptr, session->handle);
}

std::string PtyHost::LineText(int id, int from, int to) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return {};
    }
    session = it->second;
  }
  if (g_core.text == nullptr || to < from) {
    return {};
  }
  JNIEnv* env = Attach();
  if (env == nullptr) {
    return {};
  }
  jbyteArray bytes = g_core.text(env, nullptr, session->handle, from, to);
  if (bytes == nullptr) {
    return {};
  }
  const jsize len = env->GetArrayLength(bytes);
  std::string out(static_cast<std::size_t>(len), '\0');
  if (len > 0) {
    env->GetByteArrayRegion(bytes, 0, len, reinterpret_cast<jbyte*>(out.data()));
  }
  env->DeleteLocalRef(bytes);
  return out;
}

int PtyHost::Pid(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  return it == impl_->sessions.end() ? -1 : it->second->pid;
}

bool PtyHost::Alive(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  return it != impl_->sessions.end() && !it->second->exited.load(std::memory_order_acquire);
}

int PtyHost::ExitStatus(int id) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sessions.find(id);
  if (it == impl_->sessions.end()) {
    return -1;
  }
  JNIEnv* env = Attach();
  return env == nullptr ? -1 : g_core.exit(env, nullptr, it->second->handle);
}

void PtyHost::Release(int id) {
  std::shared_ptr<Impl::Session> session;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->sessions.find(id);
    if (it == impl_->sessions.end()) {
      return;
    }
    session = it->second;
    impl_->sessions.erase(it);
  }
  session->running.store(false, std::memory_order_relaxed);
  // 回收放到后台：kill + join 读线程 + destroy 都可能等到下一次 IO 才返回，
  // 直接做会把 UI 线程卡住（删会话当场 ANR）。
  std::thread([session] {
    JNIEnv* env = Attach();
    if (env != nullptr) {
      g_core.kill(env, nullptr, session->handle);
    }
    if (session->reader.joinable()) {
      session->reader.join();
    }
    env = Attach();
    if (env != nullptr) {
      g_core.destroy(env, nullptr, session->handle);
      if (session->array != nullptr) {
        env->DeleteGlobalRef(session->array);
      }
    }
  }).detach();
}

std::vector<int> PtyHost::Ids() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::vector<int> ids;
  ids.reserve(impl_->sessions.size());
  for (const auto& entry : impl_->sessions) {
    ids.push_back(entry.first);
  }
  return ids;
}

namespace {
/// usr.cpp 的 JNI 入口里调用，把 JavaVM 交给 PTY 宿主（读线程要 Attach）。
void CacheJavaVm(JNIEnv* env) {
  if (env != nullptr && g_vm == nullptr) {
    env->GetJavaVM(&g_vm);
  }
}
}  // namespace
}  // namespace boterm

// 供 usr.cpp 调用：缓存 JavaVM。
extern "C" void BotermCacheJavaVm(JNIEnv* env);
extern "C" void BotermCacheJavaVm(JNIEnv* env) {
  boterm::CacheJavaVm(env);
}
