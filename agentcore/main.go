// bocode agent 内核（Go 版）。
//
// 以原生可执行文件随 APK 打包（jniLibs/libagentcore.so），通过 stdin/stdout
// 的行式 JSON 协议与 Java 界面通信。内核负责：OpenAI 兼容 /chat/completions
// 的 SSE 流式解析、工具调用循环编排、失败自动重试、不支持字段降级、上下文
// 自动压缩与 token 统计。工具的实际执行（shell/SSH/MCP/记忆/搜索）留在
// Java 侧：内核发出 tool_call 事件后阻塞等待 tool_result 应答。
//
// 协议（一行一个 JSON）：
//   Java -> Go:
//     {"type":"start","cfg":{...},"messages":[...]}   开始一轮工具循环
//     {"type":"tool_result","call_id":"..","result":".."}
//     {"type":"quick","id":"q1","model":"..","system":"..","messages":[..]}
//     {"type":"cancel"}
//   Go -> Java:
//     {"type":"hello","version":1,"go":"go1.23.4"}
//     {"type":"delta","text":..} / {"type":"reasoning","text":..}   （累计文本）
//     {"type":"first_token","ms":..}
//     {"type":"message","json":{..}}          落入协议历史的 assistant/tool 消息
//     {"type":"tool_call","call_id":"..","name":"..","args":{..},"preview":".."}
//     {"type":"assistant","text":..}          整轮最终回答
//     {"type":"usage","prompt":..,"completion":..,"cached":..,"ms":..}
//     {"type":"notice","text":..} / {"type":"error","message":..} / {"type":"cancelled"}
//     {"type":"quick_result","id":"q1","text":..} / {"type":"quick_error","id":"q1","message":..}
//     {"type":"turn_done"}
package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const protocolVersion = 1

// 与 Java 侧保持一致的默认参数。
const (
	defaultMaxRounds    = 600
	defaultToolCap      = 4000
	defaultHistoryCap   = 60
	defaultImageBudget  = 3
	defaultCtxTokens    = 128000
	maxRetryCap         = 5
	imageMaxBytes       = 4 * 1024 * 1024
)

// ---------------------------------------------------------------- 协议类型

type Config struct {
	BaseURL    string          `json:"base_url"`
	FullURL    bool            `json:"full_url"`
	APIKey     string          `json:"api_key"`
	APIKeys    []string        `json:"api_keys"`
	KeyIndex   int             `json:"key_index"`
	InsecureTLS bool           `json:"insecure_tls"`
	Model      string          `json:"model"`
	Effort     string          `json:"effort"`
	Retry      int             `json:"retry"`
	System     string          `json:"system"`
	CtxIn      int             `json:"ctx_in"`
	CtxOut     int             `json:"ctx_out"`
	Vision     bool            `json:"vision"`
	MaxRounds  int             `json:"max_rounds"`
	ToolCap    int             `json:"tool_cap"`
	HistoryCap int             `json:"history_cap"`
	CompactPct int             `json:"compact_pct"`
	SubagentOn bool            `json:"subagent_on"`
	ProxyOn    bool            `json:"proxy_on"`
	HasSSH     bool            `json:"has_ssh"`
	McpTools   []McpTool       `json:"mcp_tools"`
	Agents     []CustomAgent   `json:"custom_agents"`
	Depth      int             `json:"depth"`
}

// 自定义子代理：设置里手动添加（名称/提示词/模型），内核为每个注册一个
// agent_<名> 工具；执行由 Java 侧另起内核进程完成。
type CustomAgent struct {
	Name        string `json:"name"`
	Description string `json:"description"`
	Prompt      string `json:"prompt"`
	Model       string `json:"model"`
}

// turn 内的 API Key 轮换状态。
type keyRing struct {
	cfg Config
	cur int
}

func (k *keyRing) apiKey() string {
	keys := k.cfg.APIKeys
	if len(keys) == 0 {
		return k.cfg.APIKey
	}
	if k.cur < 0 || k.cur >= len(keys) {
		k.cur = 0
	}
	return keys[k.cur]
}

// 401/403/429 时切下一个 Key；返回 false 表示没有可切换的。
func (k *keyRing) rotate() bool {
	if len(k.cfg.APIKeys) < 2 {
		return false
	}
	k.cur = (k.cur + 1) % len(k.cfg.APIKeys)
	emit(map[string]interface{}{
		"type": "key_switch", "index": k.cur, "total": len(k.cfg.APIKeys)})
	emit(map[string]interface{}{"type": "notice",
		"text": fmt.Sprintf("API Key 不可用，已切换到第 %d 个 Key", k.cur+1)})
	return true
}

type McpTool struct {
	Wire        string          `json:"wire"`
	Description string          `json:"description"`
	Schema      json.RawMessage `json:"schema"`
}

// ---------------------------------------------------------------- 输出通道

var (
	outMu      sync.Mutex
	out        *bufio.Writer
	cancelFlag atomic.Bool
	cancelCtx  atomic.Value // context.CancelFunc，取消当前 HTTP 请求
	turnActive atomic.Bool
)

func emit(v map[string]interface{}) {
	b, err := json.Marshal(v)
	if err != nil {
		return
	}
	outMu.Lock()
	out.Write(b)
	out.WriteByte('\n')
	out.Flush()
	outMu.Unlock()
}

func emitType(t string) { emit(map[string]interface{}{"type": t}) }

// ---------------------------------------------------------------- 入口

func main() {
	in := bufio.NewReaderSize(os.Stdin, 1<<20)
	out = bufio.NewWriterSize(os.Stdout, 1<<16)
	emit(map[string]interface{}{
		"type":    "hello",
		"version": protocolVersion,
		"go":      runtime.Version(),
	})

	for {
		line, err := in.ReadString('\n')
		line = strings.TrimSpace(line)
		if line != "" {
			handleLine(line)
		}
		if err != nil {
			// stdin 关闭：宿主已退出
			return
		}
	}
}

func handleLine(line string) {
	var req struct {
		Type     string          `json:"type"`
		ID       string          `json:"id"`
		Cfg      json.RawMessage `json:"cfg"`
		Messages json.RawMessage `json:"messages"`
		CallID   string          `json:"call_id"`
		Result   string          `json:"result"`
		Model    string          `json:"model"`
		System   string          `json:"system"`
		BaseURL  string          `json:"base_url"`
		FullURL  bool            `json:"full_url"`
		APIKey   string          `json:"api_key"`
	}
	if err := json.Unmarshal([]byte(line), &req); err != nil {
		return
	}
	switch req.Type {
	case "cancel":
		cancelFlag.Store(true)
		if fn, ok := cancelCtx.Load().(context.CancelFunc); ok && fn != nil {
			fn()
		}
	case "tool_result":
		pushToolResult(req.CallID, req.Result)
	case "set_model":
		if m := strings.TrimSpace(req.Model); m != "" {
			liveModel.Store(m)
		}
	case "quick":
		cfg := loadConfig()
		if req.BaseURL != "" {
			cfg.BaseURL = req.BaseURL
			cfg.FullURL = req.FullURL
		}
		if req.APIKey != "" {
			cfg.APIKey = req.APIKey
		}
		go runQuick(req.ID, cfg, req.Model, req.System, req.Messages)
	case "start":
		if !turnActive.CompareAndSwap(false, true) {
			emit(map[string]interface{}{"type": "error", "message": "内核正忙"})
			emitType("turn_done")
			return
		}
		cancelFlag.Store(false)
		var cfg Config
		json.Unmarshal(req.Cfg, &cfg)
		var msgs []json.RawMessage
		json.Unmarshal(req.Messages, &msgs)
		// 工具循环在独立 goroutine 里跑：主 goroutine 继续读 stdin，
		// 否则等 tool_result 时会死锁（请求和应答在同一条管道上）。
		go func() {
			runTurn(cfg, msgs)
			turnActive.Store(false)
			emitType("turn_done")
		}()
	}
}

// 配置快照：quick 请求用最近一次 start 的配置兜底。
var lastCfg atomic.Value

// 运行中切换模型（下一轮请求立即使用）。
var liveModel atomic.Value

func loadConfig() Config {
	if v := lastCfg.Load(); v != nil {
		if c, ok := v.(Config); ok {
			return c
		}
	}
	return Config{}
}

// ---------------------------------------------------------------- 工具应答

type toolResultMsg struct {
	callID string
	result string
}

var toolCh = make(chan toolResultMsg, 8)

func pushToolResult(callID, result string) {
	toolCh <- toolResultMsg{callID, result}
}

// ---------------------------------------------------------------- 主循环

func runTurn(cfg Config, msgs []json.RawMessage) {
	// 轮数：-1 表示不限制；0 或小于 -1 视为非法回退默认 600
	if cfg.MaxRounds == 0 || cfg.MaxRounds < -1 {
		cfg.MaxRounds = defaultMaxRounds
	}
	if cfg.ToolCap <= 0 {
		cfg.ToolCap = defaultToolCap
	}
	if cfg.HistoryCap <= 0 {
		cfg.HistoryCap = defaultHistoryCap
	}
	lastCfg.Store(cfg)
	liveModel.Store(cfg.Model)

	history := make([]json.RawMessage, len(msgs))
	copy(history, msgs)

	ring := &keyRing{cfg: cfg, cur: cfg.KeyIndex}

	for round := 0; cfg.MaxRounds == -1 || round < cfg.MaxRounds; round++ {
		if cancelled() {
			emitType("cancelled")
			return
		}
		// 运行中切换模型：每一轮请求前读取最新选择
		if v := liveModel.Load(); v != nil {
			if id, ok := v.(string); ok && id != "" && id != cfg.Model {
				cfg.Model = id
				lastCfg.Store(cfg)
			}
		}
		msg, usage, elapsed, err := completeWithRetry(cfg, ring, history)
		if err != nil {
			if cancelled() {
				emitType("cancelled")
			} else {
				emit(map[string]interface{}{"type": "error", "message": err.Error()})
			}
			return
		}
		if usage != nil {
			u := map[string]interface{}{"type": "usage", "ms": elapsed}
			if p, ok := usage["prompt_tokens"].(float64); ok {
				u["prompt"] = int64(p)
			}
			if c, ok := usage["completion_tokens"].(float64); ok {
				u["completion"] = int64(c)
			}
			cached := int64(-1)
			if d, ok := usage["prompt_tokens_details"].(map[string]interface{}); ok {
				if c, ok := d["cached_tokens"].(float64); ok {
					cached = int64(c)
				}
			}
			if cached < 0 {
				if c, ok := usage["prompt_cache_hit_tokens"].(float64); ok {
					cached = int64(c)
				}
			}
			u["cached"] = cached
			emit(u)
		}

		history = append(history, mustJSON(msg))
		emit(map[string]interface{}{"type": "message", "json": msg})

		calls, ok := msg["tool_calls"].([]interface{})
		if !ok || len(calls) == 0 {
			text := contentText(msg)
			if text == "" {
				emit(map[string]interface{}{"type": "error",
					"message": "API 返回了空内容（模型 " + cfg.Model + "）"})
			} else {
				emit(map[string]interface{}{"type": "assistant", "text": text})
			}
			return
		}

		for _, c := range calls {
			call, _ := c.(map[string]interface{})
			if call == nil {
				continue
			}
			callID, _ := call["id"].(string)
			if callID == "" {
				callID = fmt.Sprintf("call_%d_%d", round, len(history))
			}
			name := ""
			args := "{}"
			if fn, ok := call["function"].(map[string]interface{}); ok {
				name, _ = fn["name"].(string)
				if a, ok := fn["arguments"].(string); ok && a != "" {
					args = a
				}
			}
			var argsMap map[string]interface{}
			json.Unmarshal([]byte(args), &argsMap)

			if cancelled() {
				// 剩余调用补占位 tool 消息，保持协议历史合法
				emit(map[string]interface{}{"type": "message", "json": map[string]interface{}{
					"role": "tool", "tool_call_id": callID,
					"content": "（用户已停止，命令未执行或已中断）"}})
				continue
			}

			emit(map[string]interface{}{
				"type": "tool_call", "call_id": callID, "name": name,
				"args": argsMap, "preview": previewFor(cfg, name, argsMap),
			})
			res := <-toolCh
			if len(res.result) > cfg.ToolCap {
				res.result = res.result[:cfg.ToolCap] + "\n[截断]"
			}
			toolMsg := map[string]interface{}{
				"role": "tool", "tool_call_id": res.callID, "content": res.result,
			}
			history = append(history, mustJSON(toolMsg))
			emit(map[string]interface{}{"type": "message", "json": toolMsg})
			if cancelled() {
				emitType("cancelled")
				return
			}
		}
	}
	emit(map[string]interface{}{"type": "error",
		"message": fmt.Sprintf("工具调用超过 %d 轮，已停止。可发消息让它继续。", cfg.MaxRounds)})
}

func cancelled() bool { return cancelFlag.Load() }

func mustJSON(v interface{}) json.RawMessage {
	b, _ := json.Marshal(v)
	return b
}

func previewFor(cfg Config, name string, args map[string]interface{}) string {
	get := func(k string) string {
		s, _ := args[k].(string)
		return s
	}
	var p string
	switch name {
	case "save_memory":
		p = "保存记忆：" + get("text")
	case "web_search":
		p = "搜索：" + get("query")
	case "image_understand":
		p = "看图：" + get("path")
	case "update_tasks":
		n := 0
		if arr, ok := args["tasks"].([]interface{}); ok {
			n = len(arr)
		}
		p = fmt.Sprintf("更新任务清单（%d 项）", n)
	case "load_skill":
		p = "加载技能：" + get("name")
	case "ask_user":
		p = "询问：" + get("question")
	case "delegate_task":
		p = "子 agent：" + get("task")
	case "proxy_task":
		p = "子代理：" + get("task")
	case "run_command":
		p = get("command")
	case "ssh_run":
		conn := strings.TrimSpace(get("connection"))
		if conn != "" {
			p = "ssh " + conn + " " + get("command")
		} else {
			p = "ssh " + get("command")
		}
	default:
		if strings.HasPrefix(name, "agent_") {
			// 自定义子代理：还原可读名字
			for _, a := range cfg.Agents {
				if "agent_"+sanitizeAgentName(a.Name) == name {
					p = "子代理[" + a.Name + "]：" + get("task")
					break
				}
			}
			if p == "" {
				p = name + " " + get("task")
			}
		} else if strings.HasPrefix(name, "mcp__") {
			a, _ := json.Marshal(args)
			s := string(a)
			if len(s) > 2 && s != "{}" {
				p = name + " " + s
			} else {
				p = name
			}
		} else {
			p = name
		}
	}
	p = strings.TrimSpace(p)
	if len(p) > 300 {
		p = p[:300] + "…"
	}
	return p
}

// ---------------------------------------------------------------- 请求构造

func apiURL(base string) string {
	u := strings.TrimSpace(base)
	if !strings.HasPrefix(u, "http://") && !strings.HasPrefix(u, "https://") {
		u = "https://" + u
	}
	u = strings.TrimRight(u, "/")
	if strings.HasSuffix(u, "/chat/completions") {
		return u
	}
	return u + "/chat/completions"
}

// endpoint：完整 URL 模式下直接用配置地址，否则拼接 /chat/completions。
func endpoint(cfg Config) string {
	if cfg.FullURL {
		u := strings.TrimSpace(cfg.BaseURL)
		if !strings.HasPrefix(u, "http://") && !strings.HasPrefix(u, "https://") {
			u = "https://" + u
		}
		return u
	}
	return apiURL(cfg.BaseURL)
}

// 本次进程生命周期内已确认被服务端拒绝的字段。
var strippedFields = make(map[string]bool)
var stripMu sync.Mutex

// 401/403/429（鉴权失败 / 限流）提示该换下一个 Key 了。
func shouldRotateKey(err error) bool {
	m := err.Error()
	return strings.Contains(m, "HTTP 401") || strings.Contains(m, "HTTP 403") ||
		strings.Contains(m, "HTTP 429")
}

func stripUnsupported(prof Config, msg string) bool {
	fields := []string{"stream_options", "reasoning_effort", "max_tokens"}
	m := strings.ToLower(msg)
	stripMu.Lock()
	defer stripMu.Unlock()
	for _, f := range fields {
		if strings.Contains(m, f) && !strippedFields[f] {
			strippedFields[f] = true
			return true
		}
	}
	if strings.Contains(m, "unknown") || strings.Contains(m, "unexpected") ||
		strings.Contains(m, "unsupported") || strings.Contains(m, "not support") {
		for _, f := range fields {
			if !strippedFields[f] {
				strippedFields[f] = true
				return true
			}
		}
	}
	return false
}

func buildTools(cfg Config) []map[string]interface{} {
	fn := func(name, desc string, props map[string]interface{}, required []string) map[string]interface{} {
		return map[string]interface{}{
			"type": "function",
			"function": map[string]interface{}{
				"name":        name,
				"description": desc,
				"parameters": map[string]interface{}{
					"type": "object", "properties": props, "required": required,
				},
			},
		}
	}
	s := func(desc string) map[string]interface{} { return map[string]interface{}{"type": "string", "description": desc} }
	tools := []map[string]interface{}{
		fn("run_command", "在 Android 终端环境执行一条 shell 命令，返回合并的 stdout/stderr。",
			map[string]interface{}{"command": s("要执行的 shell 命令")}, []string{"command"}),
		fn("save_memory", "把用户偏好或项目约定写入长期记忆。",
			map[string]interface{}{
				"scope": map[string]interface{}{"type": "string",
					"enum": []string{"global", "project"},
					"description": "global=跨项目偏好，project=当前工作区"},
				"text": s("一句话记忆内容"),
			}, []string{"text"}),
		fn("web_search", "联网搜索网页，返回标题、链接和摘要。",
			map[string]interface{}{"query": s("搜索关键词")}, []string{"query"}),
		fn("image_understand", "用图片理解模型回答工作区内一张图片的问题。",
			map[string]interface{}{
				"path":     s("图片路径（相对工作区或绝对路径）"),
				"question": s("想问的问题，可留空"),
			}, []string{"path"}),
		fn("load_skill", "按名称加载一个已保存的技能（返回技能内容全文）。",
			map[string]interface{}{"name": s("技能名")}, []string{"name"}),
		fn("update_tasks", "维护当前任务清单（多步骤任务时使用）：传入完整任务数组，覆盖旧列表；界面会实时显示任务卡片。",
			map[string]interface{}{
				"tasks": map[string]interface{}{
					"type":        "array",
					"description": "完整任务列表，按执行顺序排列",
					"items": map[string]interface{}{
						"type": "object",
						"properties": map[string]interface{}{
							"title": s("任务标题（简短）"),
							"status": map[string]interface{}{"type": "string",
								"enum":        []string{"pending", "doing", "done"},
								"description": "pending=待处理, doing=进行中, done=已完成"},
						},
						"required": []string{"title", "status"},
					},
				},
			}, []string{"tasks"}),
		fn("ask_user", "向用户提问并给出若干选项，等待用户选择；用于方案取舍或重要确认。返回用户的选择。",
			map[string]interface{}{
				"question": s("要问用户的问题（一句话）"),
				"options": map[string]interface{}{
					"type":        "array",
					"description": "2-4 个候选方案，第一个写推荐项并在 recommended 标 true",
					"items": map[string]interface{}{
						"type": "object",
						"properties": map[string]interface{}{
							"label":       s("选项名称（简短）"),
							"description": s("选项说明（一两句话）"),
							"recommended": map[string]interface{}{"type": "boolean",
								"description": "是否推荐该选项"},
						},
						"required": []string{"label"},
					},
				},
			}, []string{"question", "options"}),
	}
	if cfg.SubagentOn && cfg.Depth < 2 {
		tools = append(tools, fn("delegate_task",
			"把一项子任务交给子 agent 独立完成，返回结果。",
			map[string]interface{}{"task": s("子任务描述")}, []string{"task"}))
	}
	if cfg.ProxyOn && cfg.Depth < 2 {
		tools = append(tools, fn("proxy_task",
			"把一项子任务交给子代理（可并行/独立模型）完成，返回结果。",
			map[string]interface{}{"task": s("子任务描述")}, []string{"task"}))
	}
	if cfg.HasSSH {
		tools = append(tools, fn("ssh_run",
			"通过已配置的 SSH 连接在远程机器执行 shell 命令，返回合并输出。",
			map[string]interface{}{
				"command":    s("远程要执行的命令"),
				"connection": s("连接名，留空用第一个连接"),
			}, []string{"command"}))
	}
	for _, t := range cfg.McpTools {
		var schema interface{}
		json.Unmarshal(t.Schema, &schema)
		if schema == nil {
			schema = map[string]interface{}{"type": "object"}
		}
		tools = append(tools, map[string]interface{}{
			"type": "function",
			"function": map[string]interface{}{
				"name": t.Wire, "description": t.Description, "parameters": schema,
			},
		})
	}
	// 设备控制（无障碍服务）+ 虚拟屏：服务未开启时 Java 侧返回引导文案
	tools = append(tools,
		fn("device_open_app", "启动手机上的一个应用（按包名或应用名模糊匹配）。",
			map[string]interface{}{"package": s("应用包名，如 com.tencent.mm；也接受应用名关键字")}, []string{"package"}),
		fn("device_tap", "在屏幕坐标处点击一次（无障碍手势）。",
			map[string]interface{}{
				"x": map[string]interface{}{"type": "integer", "description": "像素 X"},
				"y": map[string]interface{}{"type": "integer", "description": "像素 Y"},
			}, []string{"x", "y"}),
		fn("device_swipe", "从一点滑动到另一点。",
			map[string]interface{}{
				"x1": map[string]interface{}{"type": "integer", "description": "起点 X"},
				"y1": map[string]interface{}{"type": "integer", "description": "起点 Y"},
				"x2": map[string]interface{}{"type": "integer", "description": "终点 X"},
				"y2": map[string]interface{}{"type": "integer", "description": "终点 Y"},
				"ms": map[string]interface{}{"type": "integer", "description": "时长毫秒，可省略（默认 300）"},
			}, []string{"x1", "y1", "x2", "y2"}),
		fn("device_back", "按系统返回键。", map[string]interface{}{}, []string{}),
		fn("device_home", "回到桌面。", map[string]interface{}{}, []string{}),
		fn("device_text", "向当前输入框填入文本。",
			map[string]interface{}{"text": s("要输入的文本")}, []string{"text"}),
		fn("virtual_screen", "在应用的虚拟屏（虚拟显示器）上显示或清空内容，供展示/调试。",
			map[string]interface{}{
				"action": map[string]interface{}{"type": "string",
					"enum":       []string{"show", "hide"},
					"description": "show=显示文本，hide=关闭虚拟屏"},
				"text": s("要显示的内容（show 时）"),
			}, []string{"action"}))
	// 自定义子代理：每个注册一个 agent_<名> 工具（执行在 Java 侧）
	for _, a := range cfg.Agents {
		wire := "agent_" + sanitizeAgentName(a.Name)
		if wire == "agent_" {
			continue
		}
		desc := a.Description
		if desc == "" {
			desc = "把一项子任务交给子代理「" + a.Name + "」独立完成，返回结果。"
		}
		tools = append(tools, fn(wire, desc,
			map[string]interface{}{"task": s("子任务描述")}, []string{"task"}))
	}
	return tools
}

// 工具名清洗：保留字母数字下划线，转小写。
func sanitizeAgentName(name string) string {
	var b strings.Builder
	for _, r := range strings.ToLower(name) {
		if (r >= 'a' && r <= 'z') || (r >= '0' && r <= '9') || r == '_' || r == '-' {
			if r == '-' {
				r = '_'
			}
			b.WriteRune(r)
		}
	}
	return b.String()
}

// ---------------------------------------------------------------- 压缩

type compacted struct {
	messages []json.RawMessage
	removed  int
}

func compactHistory(history []json.RawMessage, ctxIn int, cap int, pct int) compacted {
	if len(history) <= cap {
		return compacted{history, 0}
	}
	limit := defaultCtxTokens
	if ctxIn > 0 {
		limit = ctxIn
	}
	if pct <= 0 || pct > 100 {
		pct = 90
	}
	budget := int64(float64(limit) * 4 * float64(pct) / 100)
	total := int64(0)
	for _, m := range history {
		total += int64(len(m))
	}
	if total <= budget {
		return compacted{history, 0}
	}
	start := len(history)
	acc := int64(0)
	for start > 0 {
		m := history[start-1]
		if acc+int64(len(m)) > budget && start < len(history) {
			break
		}
		acc += int64(len(m))
		start--
	}
	for start < len(history) && roleOf(history[start]) == "tool" {
		start++
	}
	out := make([]json.RawMessage, 0, len(history)-start+1)
	if start > 0 {
		note, _ := json.Marshal(map[string]interface{}{
			"role":    "user",
			"content": fmt.Sprintf("（早期对话已自动压缩，省略 %d 条较早消息；请基于后续内容继续当前任务。）", start),
		})
		out = append(out, note)
	}
	out = append(out, history[start:]...)
	return compacted{out, start}
}

func roleOf(raw json.RawMessage) string {
	var probe struct {
		Role string `json:"role"`
	}
	if json.Unmarshal(raw, &probe) != nil {
		return ""
	}
	return probe.Role
}

// ---------------------------------------------------------------- 单次请求

func completeWithRetry(cfg Config, ring *keyRing, history []json.RawMessage) (map[string]interface{}, map[string]interface{}, int64, error) {
	maxRetry := cfg.Retry
	if maxRetry < 0 {
		maxRetry = 0
	}
	if maxRetry > maxRetryCap {
		maxRetry = maxRetryCap
	}
	attempt := 0
	for {
		msg, usage, elapsed, err := complete(cfg, ring, history)
		if err == nil {
			return msg, usage, elapsed, nil
		}
		if cancelled() {
			return nil, nil, 0, err
		}
		if shouldRotateKey(err) && ring.rotate() {
			continue
		}
		if stripUnsupported(cfg, err.Error()) {
			continue
		}
		if attempt >= maxRetry {
			return nil, nil, 0, err
		}
		attempt++
		emit(map[string]interface{}{"type": "notice",
			"text": fmt.Sprintf("请求失败（%s），%d/%d 次重试…", shortMsg(err), attempt, maxRetry)})
		if !sleepCancelable(time.Duration(attempt) * 800 * time.Millisecond) {
			return nil, nil, 0, err
		}
	}
}

func sleepCancelable(d time.Duration) bool {
	end := time.Now().Add(d)
	for time.Now().Before(end) {
		if cancelled() {
			return false
		}
		time.Sleep(100 * time.Millisecond)
	}
	return !cancelled()
}

func shortMsg(err error) string {
	s := err.Error()
	if len(s) > 80 {
		s = s[:80]
	}
	return s
}

// 组装请求消息：system 提示词 + 压缩后的协议历史。
func buildMessages(cfg Config, history []json.RawMessage) []interface{} {
	comp := compactHistory(history, cfg.CtxIn, cfg.HistoryCap, cfg.CompactPct)
	if comp.removed > 0 {
		emit(map[string]interface{}{"type": "notice",
			"text": fmt.Sprintf("上下文接近上限，已自动压缩 %d 条早期消息", comp.removed)})
	}
	out := make([]interface{}, 0, len(comp.messages)+1)
	if cfg.System != "" {
		out = append(out, map[string]interface{}{"role": "system", "content": cfg.System})
	}
	for _, m := range comp.messages {
		var v interface{}
		json.Unmarshal(m, &v)
		out = append(out, v)
	}
	return out
}

func complete(cfg Config, ring *keyRing, history []json.RawMessage) (map[string]interface{}, map[string]interface{}, int64, error) {
	t0 := time.Now()

	body := map[string]interface{}{
		"model":       cfg.Model,
		"messages":    buildMessages(cfg, history),
		"tools":       buildTools(cfg),
		"tool_choice": "auto",
		"stream":      true,
	}
	stripMu.Lock()
	skipStream := strippedFields["stream_options"]
	skipEffort := strippedFields["reasoning_effort"]
	skipMax := strippedFields["max_tokens"]
	stripMu.Unlock()
	if !skipStream {
		body["stream_options"] = map[string]interface{}{"include_usage": true}
	}
	if cfg.Effort != "none" && cfg.Effort != "" && !skipEffort {
		eff := cfg.Effort
		if eff == "max" {
			eff = "high"
		}
		body["reasoning_effort"] = eff
	}
	if cfg.CtxOut > 0 && !skipMax {
		body["max_tokens"] = cfg.CtxOut
	}
	payload, _ := json.Marshal(body)

	ctx, cfn := context.WithCancel(context.Background())
	cancelCtx.Store(cfn)
	defer func() {
		cancelCtx.Store(context.CancelFunc(nil))
		cfn()
	}()

	req, err := http.NewRequestWithContext(ctx, "POST", endpoint(cfg), bytes.NewReader(payload))
	if err != nil {
		return nil, nil, 0, err
	}
	req.Header.Set("Content-Type", "application/json")
	// SSE 必须逐段到达：避免压缩层把小的数据包攒成一批
	req.Header.Set("Accept", "text/event-stream")
	req.Header.Set("Accept-Encoding", "identity")
	if ring.apiKey() != "" {
		req.Header.Set("Authorization", "Bearer "+ring.apiKey())
	}

	resp, err := httpClient(cfg.InsecureTLS).Do(req)
	if err != nil {
		return nil, nil, 0, err
	}
	defer resp.Body.Close()
	// 流式读取的停滞看门狗：150 秒没有任何数据到达则主动断开
	// （等价于旧实现 HttpURLConnection 的 120s readTimeout）
	act := &activityTracker{}
	act.bump()
	done := make(chan struct{})
	defer close(done)
	go func() {
		for {
			select {
			case <-done:
				return
			case <-time.After(15 * time.Second):
			}
			if cancelled() || act.stalled(150*time.Second) {
				cfn()
				return
			}
		}
	}()
	if resp.StatusCode != 200 {
		b, _ := io.ReadAll(io.LimitReader(resp.Body, 4096))
		return nil, nil, 0, fmt.Errorf("HTTP %d: %s", resp.StatusCode, trunc(string(b), 300))
	}

	var msg map[string]interface{}
	var usage map[string]interface{}
	ctype := resp.Header.Get("Content-Type")
	if strings.Contains(strings.ToLower(ctype), "text/event-stream") {
		msg, usage, err = readStream(resp.Body, t0, act)
	} else {
		b, e := io.ReadAll(resp.Body)
		if e != nil {
			return nil, nil, 0, e
		}
		var root map[string]interface{}
		if e := json.Unmarshal(b, &root); e != nil {
			return nil, nil, 0, fmt.Errorf("响应解析失败: %v", e)
		}
		choices, _ := root["choices"].([]interface{})
		if len(choices) == 0 {
			return nil, nil, 0, fmt.Errorf("响应没有 choices: %s", trunc(string(b), 300))
		}
		c0, _ := choices[0].(map[string]interface{})
		msg, _ = c0["message"].(map[string]interface{})
		usage, _ = root["usage"].(map[string]interface{})
		if msg != nil {
			reason := firstString(msg, "reasoning_content", "reasoning")
			if reason != "" {
				emit(map[string]interface{}{"type": "first_token", "ms": ms(t0)})
				emit(map[string]interface{}{"type": "reasoning", "text": reason})
			}
			if text := contentText(msg); text != "" {
				emit(map[string]interface{}{"type": "first_token", "ms": ms(t0)})
				emit(map[string]interface{}{"type": "delta", "text": text})
			}
		}
	}
	if err != nil {
		return nil, nil, 0, err
	}
	if cancelled() {
		return nil, nil, 0, errors.New("cancelled")
	}
	return msg, usage, ms(t0), nil
}

// 默认 DNS：Android 上关闭 cgo 时 pure-Go 解析器读不到有效的 resolv.conf，
// 会回落到 ::1:53 / 127.0.0.1:53（vivo 上直接拒连）。这里固定使用公共 DNS，
// 并保留国内 DNS 兜底，避免 8.8.8.8 被网络屏蔽时整体失败。
func init() {
	net.DefaultResolver = &net.Resolver{
		PreferGo: true,
		Dial: func(ctx context.Context, network, _ string) (net.Conn, error) {
			d := &net.Dialer{Timeout: 6 * time.Second}
			var lastErr error
			for _, server := range []string{
				"8.8.8.8:53", "8.8.4.4:53",
				"223.5.5.5:53", "119.29.29.29:53",
			} {
				conn, err := d.DialContext(ctx, network, server)
				if err == nil {
					return conn, nil
				}
				lastErr = err
			}
			return nil, lastErr
		},
	}
}

var (
	clientMu sync.Mutex
	clients  = map[bool]*http.Client{}
)

func httpClient(insecure bool) *http.Client {
	clientMu.Lock()
	defer clientMu.Unlock()
	if c := clients[insecure]; c != nil {
		return c
	}
	c := &http.Client{
		Transport: &http.Transport{
			Proxy: func(r *http.Request) (*url.URL, error) {
				return http.ProxyFromEnvironment(r)
			},
			DialContext: (&net.Dialer{Timeout: 15 * time.Second}).DialContext,
			TLSClientConfig: &tls.Config{
				MinVersion:         tls.VersionTLS12,
				InsecureSkipVerify: insecure,
			},
			ResponseHeaderTimeout: 120 * time.Second,
			ForceAttemptHTTP2:     true,
		},
	}
	clients[insecure] = c
	return c
}

func ms(t0 time.Time) int64 { return time.Since(t0).Milliseconds() }

func trunc(s string, n int) string {
	r := []rune(s)
	if len(r) > n {
		return string(r[:n])
	}
	return s
}

func firstString(m map[string]interface{}, keys ...string) string {
	for _, k := range keys {
		if s, ok := m[k].(string); ok && s != "" {
			return s
		}
	}
	return ""
}

func contentText(msg map[string]interface{}) string {
	switch c := msg["content"].(type) {
	case string:
		return strings.TrimSpace(c)
	case []interface{}:
		var sb strings.Builder
		for _, part := range c {
			if p, ok := part.(map[string]interface{}); ok {
				if t, ok := p["text"].(string); ok {
					sb.WriteString(t)
				}
			}
		}
		return strings.TrimSpace(sb.String())
	}
	return ""
}

// ---------------------------------------------------------------- SSE 解析

type callAcc struct {
	id   string
	name strings.Builder
	args strings.Builder
}

// 响应活动追踪：看门狗用它判断流是否停滞。
type activityTracker struct {
	last atomic.Int64
}

func (a *activityTracker) bump() { a.last.Store(time.Now().UnixMilli()) }

func (a *activityTracker) stalled(d time.Duration) bool {
	l := a.last.Load()
	return l > 0 && time.Since(time.UnixMilli(l)) > d
}

func readStream(r io.Reader, t0 time.Time, act *activityTracker) (map[string]interface{}, map[string]interface{}, error) {
	scanner := bufio.NewScanner(r)
	scanner.Buffer(make([]byte, 0, 256*1024), 8*1024*1024)

	var text, reasoning strings.Builder
	calls := map[int]*callAcc{}
	var usage map[string]interface{}
	firstSent := false
	order := []int{}

	for scanner.Scan() {
		act.bump()
		if cancelled() {
			return nil, nil, errors.New("cancelled")
		}
		line := strings.TrimSpace(scanner.Text())
		if line == "" || strings.HasPrefix(line, ":") || !strings.HasPrefix(line, "data:") {
			continue
		}
		payload := strings.TrimSpace(line[5:])
		if payload == "[DONE]" {
			break
		}
		var chunk struct {
			Usage   map[string]interface{} `json:"usage"`
			Choices []struct {
				Delta struct {
					Content          json.RawMessage   `json:"content"`
					ReasoningContent json.RawMessage   `json:"reasoning_content"`
					Reasoning        json.RawMessage   `json:"reasoning"`
					ToolCalls        []json.RawMessage `json:"tool_calls"`
				} `json:"delta"`
			} `json:"choices"`
		}
		if err := json.Unmarshal([]byte(payload), &chunk); err != nil {
			continue
		}
		if chunk.Usage != nil {
			usage = chunk.Usage
		}
		if len(chunk.Choices) == 0 {
			continue
		}
		delta := chunk.Choices[0].Delta

		contentStr := rawString(delta.Content)
		reasonStr := rawString(delta.ReasoningContent)
		if reasonStr == "" {
			reasonStr = rawString(delta.Reasoning)
		}
		hasSomething := contentStr != "" || reasonStr != "" || len(delta.ToolCalls) > 0
		if hasSomething && !firstSent {
			firstSent = true
			emit(map[string]interface{}{"type": "first_token", "ms": ms(t0)})
		}
		if contentStr != "" {
			text.WriteString(contentStr)
			emit(map[string]interface{}{"type": "delta", "text": text.String()})
		}
		if reasonStr != "" {
			reasoning.WriteString(reasonStr)
			emit(map[string]interface{}{"type": "reasoning", "text": reasoning.String()})
		}
		for _, tc := range delta.ToolCalls {
			var call struct {
				Index    *int   `json:"index"`
				ID       string `json:"id"`
				Function struct {
					Name      string `json:"name"`
					Arguments string `json:"arguments"`
				} `json:"function"`
			}
			if err := json.Unmarshal(tc, &call); err != nil {
				continue
			}
			idx := 0
			if call.Index != nil {
				idx = *call.Index
			} else {
				idx = len(order)
			}
			acc := calls[idx]
			if acc == nil {
				acc = &callAcc{}
				calls[idx] = acc
				order = append(order, idx)
			}
			if call.ID != "" {
				acc.id = call.ID
			}
			if call.Function.Name != "" {
				acc.name.WriteString(call.Function.Name)
			}
			if call.Function.Arguments != "" {
				acc.args.WriteString(call.Function.Arguments)
			}
		}
	}
	if err := scanner.Err(); err != nil && !cancelled() {
		return nil, nil, err
	}

	msg := map[string]interface{}{"role": "assistant"}
	if text.Len() > 0 {
		msg["content"] = text.String()
	} else {
		msg["content"] = nil
	}
	if len(order) > 0 {
		assembled := make([]interface{}, 0, len(order))
		for _, idx := range order {
			acc := calls[idx]
			id := acc.id
			if id == "" {
				id = fmt.Sprintf("call_%d", idx)
			}
			assembled = append(assembled, map[string]interface{}{
				"id":   id,
				"type": "function",
				"function": map[string]interface{}{
					"name":      acc.name.String(),
					"arguments": acc.args.String(),
				},
			})
		}
		msg["tool_calls"] = assembled
	}
	return msg, usage, nil
}

// content 可能是字符串、null 或分段数组：只有字符串形式返回文本。
func rawString(raw json.RawMessage) string {
	if len(raw) == 0 || bytes.Equal(raw, []byte("null")) {
		return ""
	}
	var s string
	if err := json.Unmarshal(raw, &s); err == nil {
		return s
	}
	return ""
}

// ---------------------------------------------------------------- quick 请求

// 独立的非流式轻量请求（压缩摘要 / 图片理解）：与主循环并发执行。
func runQuick(id string, cfg Config, model, system string, messages json.RawMessage) {
	if model == "" {
		model = cfg.Model
	}
	var msgs []interface{}
	if system != "" {
		msgs = append(msgs, map[string]interface{}{"role": "system", "content": system})
	}
	var userMsgs []json.RawMessage
	json.Unmarshal(messages, &userMsgs)
	for _, m := range userMsgs {
		var v interface{}
		json.Unmarshal(m, &v)
		msgs = append(msgs, v)
	}

	body, _ := json.Marshal(map[string]interface{}{
		"model":    model,
		"messages": msgs,
		"stream":   true,
	})

	ctx, cfn := context.WithCancel(context.Background())
	cancelCtx.Store(cfn)
	defer cfn()

	req, err := http.NewRequestWithContext(ctx, "POST", endpoint(cfg), bytes.NewReader(body))
	if err != nil {
		emit(map[string]interface{}{"type": "quick_error", "id": id, "message": err.Error()})
		return
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Accept", "text/event-stream")
	req.Header.Set("Accept-Encoding", "identity")
	if cfg.APIKey != "" {
		req.Header.Set("Authorization", "Bearer "+cfg.APIKey)
	}
	resp, err := httpClient(cfg.InsecureTLS).Do(req)
	if err != nil {
		emit(map[string]interface{}{"type": "quick_error", "id": id, "message": err.Error()})
		return
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		b, _ := io.ReadAll(io.LimitReader(resp.Body, 2048))
		emit(map[string]interface{}{"type": "quick_error", "id": id,
			"message": fmt.Sprintf("HTTP %d: %s", resp.StatusCode, trunc(string(b), 200))})
		return
	}

	act := &activityTracker{}
	act.bump()
	done := make(chan struct{})
	defer close(done)
	go func() {
		for {
			select {
			case <-done:
				return
			case <-time.After(15 * time.Second):
			}
			if cancelled() || act.stalled(150*time.Second) {
				cfn()
				return
			}
		}
	}()

	var text strings.Builder
	ctype := resp.Header.Get("Content-Type")
	if strings.Contains(strings.ToLower(ctype), "text/event-stream") {
		scanner := bufio.NewScanner(resp.Body)
		scanner.Buffer(make([]byte, 0, 256*1024), 8*1024*1024)
		for scanner.Scan() {
			act.bump()
			line := strings.TrimSpace(scanner.Text())
			if !strings.HasPrefix(line, "data:") {
				continue
			}
			payload := strings.TrimSpace(line[5:])
			if payload == "[DONE]" {
				break
			}
			var chunk struct {
				Choices []struct {
					Delta struct {
						Content json.RawMessage `json:"content"`
					} `json:"delta"`
				} `json:"choices"`
			}
			if json.Unmarshal([]byte(payload), &chunk) != nil {
				continue
			}
			for _, ch := range chunk.Choices {
				if s := rawString(ch.Delta.Content); s != "" {
					text.WriteString(s)
				}
			}
		}
	} else {
		b, _ := io.ReadAll(resp.Body)
		var root struct {
			Choices []struct {
				Message struct {
					Content json.RawMessage `json:"content"`
				} `json:"message"`
			} `json:"choices"`
		}
		if json.Unmarshal(b, &root) == nil && len(root.Choices) > 0 {
			text.WriteString(rawString(root.Choices[0].Message.Content))
		}
	}
	out := strings.TrimSpace(text.String())
	if out == "" {
		emit(map[string]interface{}{"type": "quick_error", "id": id, "message": "没有返回内容"})
		return
	}
	emit(map[string]interface{}{"type": "quick_result", "id": id, "text": out})
}
