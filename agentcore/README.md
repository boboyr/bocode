# agentcore — bocode 的 Go agent 内核

随 APK 打包的原生可执行文件（jniLibs 里命名为 `libagentcore.so`，
targetSdk 28 允许从 `nativeLibraryDir` 直接执行）。
负责：OpenAI 兼容接口的 SSE 流式解析、工具调用循环编排、失败自动重试、
服务端不支持字段的自动降级、上下文自动压缩、token 用量统计。

工具的实际执行（shell / SSH / MCP / 记忆 / 网页搜索 / 图片理解 / 子 agent）
留在 Java 侧（`Tools.java`），内核发出 `tool_call` 事件后阻塞等待
`tool_result` 应答。

## 协议（stdin/stdout，一行一个 JSON）

Java → Go：

```json
{"type":"start","cfg":{...},"messages":[...]}   开始一轮工具循环
{"type":"tool_result","call_id":"..","result":".."}
{"type":"quick","id":"q1","model":"..","system":"..","base_url":"..","api_key":"..","messages":[..]}
{"type":"cancel"}
```

Go → Java：

```json
{"type":"hello","version":1,"go":"go1.x"}
{"type":"first_token","ms":..}
{"type":"delta","text":累计} / {"type":"reasoning","text":累计}
{"type":"message","json":{assistant/tool 消息，落协议历史}}
{"type":"tool_call","call_id":"..","name":"..","args":{..},"preview":".."}
{"type":"assistant","text":整轮最终回答}
{"type":"usage","prompt":..,"completion":..,"cached":..,"ms":..}
{"type":"notice"|"error"|"cancelled"} / {"type":"quick_result","id":"..","text":".."}
{"type":"turn_done"}
```

## 构建

- Windows：`build.bat`（或设 `BOCODE_GO` 指向 go.exe）
- 其他：`./build.sh`

产物写入 `app/src/main/jniLibs/{arm64-v8a,x86_64}/libagentcore.so`。
`android/amd64` 需要 cgo 外链，因此模拟器 ABI 用静态 `linux/amd64` 代替。

## 修改内核后

重新运行构建脚本，再 `gradlew assembleDebug` 重新打包即可；
`GoAgent.available()` 检测不到内核时 app 自动回退到旧 Java 内核
（`AgentClient.java`）。
