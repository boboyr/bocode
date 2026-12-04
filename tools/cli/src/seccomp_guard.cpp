// seccomp_guard.cpp —— 让本程序在 Android app 的 seccomp 沙箱里活下去。
//
// 背景：Android 给 app 域装了一层 seccomp 过滤器。静态链接的二进制里，
// 只要调用了被标记为 SECCOMP_RET_TRAP / KILL_PROCESS 的系统调用，内核
// 就直接抛 SIGSYS（shell 里显示 "Bad system call"，退出码 159），
// 进程当场死掉 —— 连 main 都进不去，没有任何可诊断的输出。
//
// 做法：在 .preinit_array 里（早于所有构造函数和 main）装一个 SIGSYS 处理器。
// 命中时把该调用的返回值改成 -ENOSYS 并跳过出错的那条 svc 指令，让调用方
// 走"这个系统调用不支持"的正常分支，程序继续跑。
//
// 这不是绕过安全策略：我们没有提权、没有改 SELinux，只是把"被禁止"当作
// "不存在"来处理，和内核用 SECCOMP_RET_ERRNO(ENOSYS) 的效果一致。
//
// Android 构建（NDK / bionic）不需要这段兜底：bionic 的启动路径本身就在
// app 的 seccomp 策略内设计，不会在 main 之前被 SIGSYS 打死。此文件在
// __ANDROID__ 下编成空单元。
#if !defined(__ANDROID__) && defined(__aarch64__)

#include <cerrno>
#include <csignal>
#include <cstring>
#include <ucontext.h>
#include <unistd.h>

namespace {

// 只记录一次，避免刷屏；顺序无关紧要，这里用极短的自旋做互斥。
bool g_reported = false;

void raw_msg(const char* s) {
  // 不能用 printf/fprintf：SIGSYS 处理器里要尽量少碰库函数
  const char* p = s;
  size_t n = 0;
  while (p[n]) n++;
  ssize_t r = ::write(2, p, n);
  (void)r;
}

void raw_num(long v) {
  char buf[24];
  int i = 23;
  buf[i--] = 0;
  bool neg = v < 0;
  unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
  if (!u) buf[i--] = '0';
  while (u) {
    buf[i--] = (char)('0' + (u % 10));
    u /= 10;
  }
  if (neg) buf[i--] = '-';
  raw_msg(buf + i + 1);
}

void on_sigsys(int, siginfo_t* info, void* uctx) {
  ucontext_t* uc = static_cast<ucontext_t*>(uctx);
  // aarch64: x8 是系统调用号，x0 是返回值
  long nr = (long)uc->uc_mcontext.regs[8];
  long ret = (long)(int)info->si_errno;
  (void)ret;

  if (!g_reported) {
    g_reported = true;
    raw_msg("zcli: seccomp 拦住了系统调用 ");
    raw_num(nr);
    raw_msg("，已按 ENOSYS 跳过\n");
  }

  uc->uc_mcontext.regs[0] = (unsigned long)(-ENOSYS);
  uc->uc_mcontext.pc += 4;   // 跳过触发的那条 svc
}

void install_guard() {
  struct sigaction sa;
  std::memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_sigsys;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  ::sigaction(SIGSYS, &sa, nullptr);
}

// .preinit_array 里的函数在 libc 初始化之后、任何 C++ 构造函数之前运行，
// 早于 ZC_CMD 的静态注册和 main。
__attribute__((section(".preinit_array"), used))
void (*const g_preinit_install)(void) = install_guard;

}  // namespace

#else

#endif
