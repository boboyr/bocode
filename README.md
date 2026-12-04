# bocode

bocode 是一个运行在 Android 手机上的 AI 编程助手：单 APK，内置自建的 boterm 安卓终端模拟器（原生 Android 终端，非 proot，不是 Linux 终端套壳），把「对话式 Agent」和「真机终端 / 文件 / SSH / 设备控制」放在同一个应用里。

当前版本：**1.15.0**（versionCode 40，minSdk 24，targetSdk 28）

## 下载

- **Release 下载（推荐）**：https://github.com/boboyr/bocode/releases/latest
  - `bocode_1.15.0.apk`（release，仅 arm64-v8a，约 34.4 MB）
- 仓库内备用文件：[release/bocode_1.15.0.apk](release/bocode_1.15.0.apk)
- SHA-256：`7d2c7c8508ab490a258ff2650501643815c805f1ffbf00ce73d80208542cbdd9`

## 功能

- **AI 编程助手**：多轮工具调用，读写文件、执行命令、搜索网页、查看图片、生成任务清单、向用户提问。
- **内置 boterm 终端**：直接运行在 Android 上的原生终端模拟器，**非 proot、无需 root**；随 APK 解压自建软件仓库（bash、coreutils、apt/dpkg、xz/zstd、curl、zcli 等），命令与 Agent 共用同一环境。
- **多模型提供商**：供应商 / API Key 池 / 模型目录管理，支持图片、语音、视频等能力标记与推理强度；模型切换运行中实时生效。
- **工作区**：本地目录与 SSH 远程工作区；左侧文件树支持预览、重命名、新建、删除、压缩、调用其他应用打开。
- **SSH**：密码或私钥登录，SFTP 远程文件树，可在内置终端里直接连接远端。
- **MCP 与服务扩展**：接入外部 MCP 工具服务。
- **技能系统**：全局 / 项目技能，GitHub、Gitee 与本地导入，可自动进化；内置技能市场。
- **提示词片段**：内置规则按编号分条展示，可追加全局 / 项目片段，支持一键禁用全部内置提示词。
- **子代理与团队**：自定义子代理（作用域、模型、思考强度、权限、注入规则），支持多成员团队协作。
- **设备能力**：无障碍点击 / 滑动 / 返回 / 输入、打开应用、虚拟屏、无视屏截图等（受 Android 权限限制）。
- **上下文管理**：自动 / 手动压缩，压缩后显示分隔线；运行中插话或排队发送。

## 内置软件仓库

- 软件仓库由项目**自建**，不依赖 Termux 的仓库与目录布局。
- **非 proot / 非 chroot**，不套 Linux 容器层，直接调用 Android 系统接口运行原生命令。
- 仓库内所有软件包**不含任何路径硬编码**，安装位置跟随应用 `usr/` 根目录变化，可整体搬迁。
- 可移植性强，适合直接内置到 APK 中分发；开箱即用的完整度与体验**远超 Termux**。
- **boterm 是 Android 终端模拟器**，直接运行在 Android 上，不是把 Linux 终端套壳。

## 工程结构

```
bocode/
├── app/                Android 应用壳（Java UI、Agent 调度、工具分发、设置页）
│   └── src/main/
│       ├── java/com/bocode/app/
│       └── jniLibs/     预编译的 libagentcore / zip / tar 等
├── agentcore/          Go 编写的 Agent 内核（stdin/stdout JSON lines，SSE 流式）
├── boterm-ui/          C++ 终端与 HuxerUI 运行时（编译为 libboterm.so）
├── terminal/           终端模块资源：toolchains.tar.xz（bash/apt/zcli 等）
├── tools/              zcli 等配套工具源码与第三方依赖
├── build.gradle
├── settings.gradle
└── gradlew
```

运行时关系：

1. Java 层负责界面、会话、模型配置与工具分发；
2. `libagentcore.so` 负责与模型 API 通信、工具循环、上下文压缩；
3. `libboterm.so` 负责 PTY 终端、`usr/` 环境解压与命令执行；
4. 工具链压缩包首次启动解压到应用私有 `files/usr`，后续按版本标记自动升级。

## 构建

### 环境

- JDK 17
- Android SDK 36、Build Tools 36
- Android NDK（项目当前使用 NDK 30，Gradle 中也声明了 27）
- Go（构建 `agentcore` 时需要）
- CMake / Ninja（构建 `boterm-ui` 时需要，Android Studio 自带）

### local.properties

仓库不包含 `local.properties`，构建前在根目录创建：

```properties
sdk.dir=/path/to/Android/Sdk
ndk.dir=/path/to/Android/Sdk/ndk/<version>
# HuxerUI 源码路径（boterm-ui 依赖）
huxerui.dir=/path/to/HuxerUI
```

`huxerui.dir` 指向外部 HuxerUI 工程；缺少它时 `boterm-ui` 无法编译。

### 构建 Agent 内核（可选）

`app/src/main/jniLibs` 已包含预编译的 `libagentcore.so`。修改 `agentcore/` 后重新生成：

```bash
cd agentcore
BOCODE_GO=/path/to/go ./build.sh
```

### 打包

```bash
# Debug（arm64-v8a + x86_64）
./gradlew assembleDebug

# Release（默认同样包含两个 ABI；仅 arm64 时把 app/build.gradle 的 abiFilters 改为 'arm64-v8a'）
./gradlew assembleRelease
```

产物：

- `app/build/outputs/apk/debug/app-debug.apk`
- `app/build/outputs/apk/release/app-release.apk`

## 说明

- `targetSdk` 固定为 28：更高的 targetSdk 会让应用数据目录进入受限 SELinux 域，`files/usr/bin` 下的移植命令无法执行。
- 内置工具链以 arm64 为主；x86_64 主要用于模拟器调试。
- 截图、`logcat` 全量日志、`ps` 全进程等能力受 Android 权限限制。
- 安装未知应用、忽略电池优化、所有文件访问、无障碍等需要在系统设置中手动授权。

## 第三方

- [HuxerUI](https://github.com/) 终端 UI 运行时
- Android NDK / Bionic
- OpenJDK（可选安装）
- 其余命令与库来自各自上游项目，遵循其原始许可证。
