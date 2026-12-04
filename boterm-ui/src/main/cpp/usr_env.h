// usr_env.h —— usr.cpp 提供、C++ 侧（终端控件）直接用的 $USR 环境。
#pragma once

#include <string>

namespace boterm {

/// shell 可执行路径（优先 $USR/bin/bash，其次 $USR/bin/sh）。
std::string UsrShellPath();
/// 传给新会话的 argv[0]（bash 要用 "bash"，否则 bash 会进 POSIX 模式）。
std::string UsrShellName();
/// $HOME。
std::string UsrHomePath();
/// 一整套环境变量（KEY=VALUE\n）。
std::string UsrShellEnv();

}  // namespace boterm
