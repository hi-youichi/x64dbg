# x64dbg Agent Debug Session 设计方案

> **状态**: Draft / 待评审
> **相关代码**: `src/headless/headless.cpp`、`src/headless/cli_output.cpp`、`src/bridge/bridgemain.cpp`
> **交叉参考**: [cli-plan.md](./cli-plan.md)、[cli-capability-roadmap.md](./cli-capability-roadmap.md)、[Commandline.md](./docs/introduction/Commandline.md)、[demo/README.md](./demo/README.md)

---

## 1. 背景与问题

当前 `x64dbg-cli.exe` 可以在无 GUI 环境下加载目标程序、读取 stdin 命令，并通过 text/JSONL 输出日志。它适合人工交互、CI smoke test 和固定命令脚本，但不适合 Agent 的探索式调试。

探索式调试需要 Agent 根据断点、异常、模块加载和寄存器状态动态决策；在同一会话中反复读取寄存器、栈、内存、模块、符号和反汇编；并区分命令被接受、命令完成和调试事件发生。stdin/stdout 管道还缺少连接恢复、请求关联、会话标识和访问控制。

因此，在现有 headless frontend 和 debugger engine 之上增加长期运行的 Debug Session Server：使用 WebSocket 维护双向连接，使用 JSON-RPC 2.0 提供命令和事件协议。

## 2. 目标与非目标

### 2.1 目标

- 提供长期运行的 Debug Session daemon，保持目标进程和 x64dbg 调试状态。
- 使用 WebSocket 支持 Agent 与 daemon 双向通信和异步事件推送。
- 使用 JSON-RPC 2.0 统一 request、response、notification 和 error。
- 在一次会话内完成 launch、attach、断点、继续、单步、上下文读取和退出。
- 将常用 debugger command 映射为 typed API，并保留原生命令 fallback。
- 保留现有 `x64dbg-cli.exe` stdin/stdout 模式，不破坏 GUI 和旧 CLI。
- MVP 只支持一个 daemon 进程维护一个 debug session。

### 2.2 非目标

- 第一阶段不重写 debugger command parser。
- 第一阶段不实现公网远程调试，默认只监听 `127.0.0.1`。
- 第一阶段不保证所有 GUI command 在 headless 下等价运行。
- 不让多个 session 共享同一组 x64dbg global state。
- 不把 WebSocket 直接耦合到 `dbg` 内部全局变量或裸指针。

## 3. 设计决策

| 维度 | 决定 | 说明 |
|------|------|------|
| 传输层 | WebSocket | 长连接、双向通信、异步事件 |
| RPC | JSON-RPC 2.0 | `id` 关联请求和响应，notification 推送事件 |
| 消息 | UTF-8 JSON text frame | 便于 Agent、Python、Node.js 和 PowerShell 使用 |
| 会话 | 一个 daemon 对应一个 debug session | 适配 x64dbg process-global 状态 |
| 多会话 | 后续由 supervisor 创建 daemon 子进程 | 进程隔离优先于改造全局 engine |
| 命令 | typed API + `debug.execute_command` | 高频能力稳定化，长尾命令兼容 |
| 调度 | 单 session 串行队列 | 防止并发修改 debugger state |
| 事件 | 状态、进程、断点、异常、模块、线程 | Agent 以事件驱动探索 |
| 安全 | loopback 默认 + token 可选 | 限制本机和远程访问风险 |

## 4. 总体架构

```text
Agent ⇅ WebSocket / JSON-RPC 2.0 ⇅ Debug Session Server ⇅ x64dbg Bridge / Debug Engine ⇅ Target Process
```

| 组件 | 职责 |
|------|------|
| `WebSocket Server` | 连接、ping/pong、frame 限制、收发 JSON |
| `RPC Dispatcher` | JSON-RPC 校验、method 查找、参数校验、错误响应 |
| `Session Manager` | 创建、查找、关闭和恢复 session |
| `Command Scheduler` | 串行执行改变 debug state 的 operation |
| `Event Publisher` | 将 x64dbg callback、日志和状态转为事件 |
| `Output Adapter` | 复用 `CliOutput`，补充 session/event 元数据 |
| `Bridge Adapter` | 调用 `DbgCmdExecDirect`、Bridge API 和 callback |

MVP 启动方式为 `x64dbg-agentd.exe --port 8765`，一个 daemon 只管理一个 session。后续由 `x64dbg-agent-supervisor.exe` 启动多个 daemon 子进程，每个子进程隔离一个目标。

## 5. Session 生命周期

状态：`Created → Starting → InitialBreak → Running → Paused → Exited → Closed`。

- `breakpoint.set` 在 `InitialBreak` 或 `Paused` 执行。
- `continue` 在 `InitialBreak` 或 `Paused` 执行。
- `registers.read`、`stack.read`、`memory.read` 默认只在 `Paused` 执行。
- `step_*` 只在 `Paused` 执行。
- `session.close` 可在任何非 `Closed` 状态执行。
- 同一 session 同时只能运行一个改变 debugger state 的 operation。

WebSocket 断开时，session 默认继续保持，目标进程不立即退出。客户端通过 `session.reconnect` 恢复控制；超过 `session.ttl` 后按配置执行 detach 或 kill。

## 6. JSON-RPC 协议

### 6.1 Request 和 Response

请求示例：`{"jsonrpc":"2.0","id":1,"method":"session.launch","params":{"program":"C:/work/dns_demo.exe","args":["example.com"]}}`。

响应示例：`{"jsonrpc":"2.0","id":1,"result":{"session_id":"sess-001","state":"starting"}}`。

`id` 由客户端生成，同一 WebSocket connection 内必须唯一。`launch`、`continue` 和 `step_*` 返回时只表示请求已接受，最终状态通过 event notification 表达。

### 6.2 Error

错误响应包含 `jsonrpc`、原始 `id`、`error.code`、`error.message` 和可选 `error.data`。

| 错误码 | 含义 |
|--------|------|
| `-32600` | Invalid Request |
| `-32601` | Method not found |
| `-32602` | Invalid params |
| `-32001` | Session not found |
| `-32002` | Session is busy |
| `-32003` | Invalid session state |
| `-32004` | Debugger command failed |
| `-32005` | Target process exited |
| `-32006` | Permission denied |
| `-32007` | Operation timeout |
| `-32008` | Internal debugger error |

### 6.3 Event notification

事件没有 `id`，使用 `method: event.<name>` 和 `params` 推送。每个事件必须带 `session_id`、`event_id`、`timestamp`、`event_seq` 和 `state`。

事件包括：`event.session_state`、`event.process_started`、`event.initial_break`、`event.breakpoint_hit`、`event.exception`、`event.module_loaded`、`event.module_unloaded`、`event.thread_created`、`event.thread_exited`、`event.process_exit`、`event.process_detached`、`event.output`、`event.command_completed`、`event.debugger_error` 和 `event.connection_lost`。

## 7. API 设计

### 7.1 Session API

`session.create`、`session.list`、`session.get`、`session.launch`、`session.attach`、`session.reconnect`、`session.close`。

当前 MVP 的 `session.launch` 支持 `program`、`args`、`working_dir`、`environment` 和可选的
`architecture` 和 `initial_break`；目标架构由当前 CLI 构建决定，不匹配时请求会被拒绝。
`session.get` 返回实际 `architecture`。`initial_break` 支持 `system`、`entry` 和 `none`，
由 daemon 在初始断点事件后异步继续执行。`exit_policy` 支持 `detach`、`terminate` 和 `keep`，
在 session.close 时应用。`environment` 使用字符串或 `null` 值，在目标创建期间
临时覆盖 daemon 环境，创建调用返回后恢复 daemon 环境。用户目录通过进程启动参数
`-userdir` 配置，session 初始化后不动态切换；`auto_initial_break` 仍属于保留字段，

未实现前不得静默传入，后续版本需要增加明确的运行时语义。

### 7.2 Execution API

`debug.continue`、`debug.pause`、`debug.step_into`、`debug.step_over`、`debug.step_out`、`debug.run_to` 和 `debug.execute_command`。

`debug.execute_command` 是过渡入口，用于 `bplist`、`eval` 和暂未类型化的原生 x64dbg command。

所有命令型 operation 都可以通过 `debug.operation_status` 按 `operation_id` 查询，
返回 `accepted`、`completed`、`failed` 或 `cancelled`；该状态保留在 daemon 内，
因此客户端断线重连后不必仅依赖实时 notification。

### 7.3 Typed Debug API

优先实现：`breakpoint.set/remove/list`、`registers.read`、`memory.read/write`、`stack.read`、`modules.list`、`threads.list`、`disassemble`、`symbols.lookup`、`symbols.source_lookup` 和 `evaluate`。

当前 MVP 已实现：`session.get`、`session.authenticate`、`session.launch`、
`session.attach`、`session.events_since`、`session.close`、`session.reconnect`、
`debug.execute_command`、`debug.continue`、`debug.pause`、`breakpoint.set`、
`breakpoint.create/enable/disable/delete/update`、`breakpoint.hit_count_reset`、
`debug.restart`、`debug.continue_pass_exception`、`debug.continue_swallow_exception`、
`debug.step_*_pass_exception`、`debug.run_to_user_code`、`debug.skip_instruction`、
`debug.trace_start/trace_stop/trace_until`、
`script.load`、`script.execute`、`script.run`、
`registers.read`、`memory.read`、`memory.map`、`modules.list`、`threads.list`、
`memory.write`、`breakpoint.list/remove`、`symbols.lookup`、`disassemble`、
`process.info`、`stack.read`、`debug.step_into/over/out`、`debug.run_to`、`debug.restart`、
`debug.continue_pass_exception`、`debug.continue_swallow_exception`、`debug.run_to_user_code`、
`debug.skip_instruction`、`script.load/execute/run` 和 `evaluate`。事件保留最近 256 条，客户端可用
`event_seq` 断线补取；`session.get` 返回 `session_id`、协议版本和能力列表。
`process.terminate` 是显式的目标进程终止接口，必须传入 `confirm=true`，完成后通过
`event.process_exit` 通知；它不等同于 `session.close`。
`process.detach` 同样要求 `confirm=true`，解除调试器与目标的关联但不主动终止目标，
完成后发布 `event.process_detached`，daemon 保持可连接状态。
`debug.wait_for` 是服务端事件等待接口，按 `event`、可选 `event_seq`、`operation_id`、
`kind` 和 `address` 过滤事件，并以 `timeout_ms` 控制最长等待时间，避免 Agent 为了
等待异步调试结果而自行高频轮询；`debug.wait_cancel` 可按原 JSON-RPC request id
取消同一连接上的 pending wait。
连接默认接收全部实时事件；`events.subscribe` 可将当前连接限制为指定事件名，
`events.unsubscribe` 删除过滤项，省略事件数组时恢复接收全部事件。事件历史仍保存
完整事件，`session.events_since` 不受实时订阅过滤影响。

当前 headless 事件适配器还会发布 `event.session_state`、`event.process_started`、`event.process_exit`、`event.process_detached`、
`event.breakpoint_hit`、`event.breakpoints_changed`、`event.exception`、
`event.thread_changed`、`event.modules_changed`、`event.module_loaded`、
`event.module_unloaded`、`event.thread_created`、`event.thread_exited` 和
`event.command_completed` 和 `event.debugger_error`。
命令执行失败时另外发布 `event.debugger_error`，携带相同的 `operation_id`、原始
`command` 和 `kind=command`，Agent 不需要从非结构化日志推断失败类型。
`event.exception` 保留异常 `code`，并在调试上下文可用时附带 `thread_id` 与 `address`。
`event.initial_break` 和 `event.breakpoint_hit` 也携带暂停时的 `thread_id`。
调试器文本、HTML 和符号日志通过 `event.output` 转发，并携带 `format` 与 `source` 字段。
连接断开时发布 `event.connection_lost`；每个连接有独立 `connection_id`，重连时
通过 `session_id` 校验后获取新的连接标识。
每次 `session.launch` 或 `session.attach` 后，第一次成功读取调试上下文的暂停会
发布 `event.initial_break`；后续暂停若对应有效断点地址，则发布 `event.breakpoint_hit`。
调试器回调可能来自 engine 线程，事件统一投递到 Qt Agent Server 线程后再访问
WebSocket，避免跨线程操作 Qt socket。

### 7.4 异步 operation

`continue`、step、断点控制和 `debug.execute_command` 返回 `operation_id` 和
`accepted=true`；执行结束时发送带有相同 `operation_id`、`command` 和 `success`
的 `event.command_completed`。同一 session 内 `event_seq` 单调递增；重连后通过
`session.events_since` 补取遗漏事件。
`debug.wait_for` 不启动新的调试操作，只等待事件历史中满足过滤条件的新事件；省略
`event_seq` 时从接收请求时的最新事件序号开始等待。命中时返回 `{matched:true,event}`，
超时返回 `{matched:false,timeout:true,event_seq}`；取消时原等待请求返回
`{matched:false,cancelled:true,event_seq}`。
`memory.read` 和 `memory.write` 只允许在 `Paused` 状态执行；Agent 应先等待
`event.initial_break` 或 `event.breakpoint_hit`，再读取或修改目标内存。
显式 `debug.pause` 会清除未命中的 `debug.run_to` pending 状态，防止自动继续覆盖
Agent 的暂停请求，并发送带原 `operation_id` 的 `event.command_cancelled`；命中时
`event.breakpoint_hit` 也携带对应的 `operation_id`。

## 8. WebSocket 连接管理

MVP endpoint：`ws://127.0.0.1:8765/ws`，可提供 `GET /health` 健康检查。

默认 loopback 监听时不要求认证；配置 `--server-token` 后，客户端必须先发送
`session.authenticate`，未认证连接只能读取基础 `session.get` 信息。认证失败返回
`-32003`，认证成功后才允许调试控制、内存和事件恢复操作。
完整 token 可通过 `--token-file` 从文件读取；`--server-readonly-token` 提供只读身份，
该身份不能执行启动、控制、断点、写内存、终止进程和关闭 session 等 control 方法，
服务端在 `session.get` 与认证响应中返回 `access` 和 `client_capabilities`。
配置 `--server-cert` 与 `--server-key` 后启用 WSS；非 loopback 监听必须配置 token 或
这组 TLS 文件，否则 CLI 在初始化前拒绝启动。

单个 JSON-RPC 请求/响应上限为 4 MiB，`params` 统一要求 object；超限连接使用
WebSocket `1009 (CloseCodeTooMuchData)` 关闭，避免异常输入无限占用 daemon 内存。
事件历史同时受 256 条和 8 MiB 总大小限制；`event.output.text` 单条最多保留 64 KiB，
超出时设置 `truncated=true`。事件序号仍连续，历史被淘汰时由 `history_truncated` 表示。

- 默认只监听 loopback。
- 非 loopback 监听必须显式提供 token 或 TLS。
- 支持 `--token-file`，daemon 从文件读取完整控制 token，客户端仍通过 `session.authenticate` 提交 token。
- 支持 `--server-readonly-token`，为观察型 Agent 提供 read-only capability。
- 禁止通过 URL query 传递长期 token。
- 单 frame 默认上限 1 MiB，memory/disassemble 支持分页和 `max_bytes`。
- 限制并发 request、session 队列长度和 event 输出速率。
- 单个连接最多保留 64 个 pending `debug.wait_for` 请求，超出返回 `-32006`。
- `memory.write`、`process.terminate` 和插件加载需要 capability 检查。

## 9. 内部执行模型

WebSocket read loop 只负责解析、校验和创建 `CommandJob`；job 进入 session queue 后，由 debugger owner thread 串行执行；执行结果通过 response 和 event publisher 返回。

| 类型 | 示例 | 语义 |
|------|------|------|
| `sync` | `modules.list`、`registers.read` | response 返回时已完成 |
| `accepted` | `debug.continue`、`debug.pause` | 已入队，完成由事件表达 |
| `waitable` | `debug.run_to`、`debug.wait_for` | 返回 operation id 或等待事件结果 |

WebSocket read loop 不得直接调用 `DbgCmdExecDirect`。所有改变 debugger state 的操作必须由 session owner thread 执行。

## 10. 与现有代码的集成

复用 `src/headless/headless.cpp` 的初始化和清理、`CliLifecycle` 的状态管理、`CliOutput` 的日志能力、`DbgCmdExecDirect` 的原生命令 fallback，以及 Bridge 的调试状态、插件和 callback。

建议新增：

| 文件 | 职责 |
|------|------|
| `src/agent/agent_server.*` | WebSocket server 生命周期 |
| `src/agent/agent_connection.*` | 单 connection 生命周期 |
| `src/agent/jsonrpc.*` | JSON-RPC codec 和 error |
| `src/agent/rpc_dispatcher.*` | method registry 和参数校验 |
| `src/agent/session_manager.*` | session 管理和恢复 |
| `src/agent/debug_session.*` | session state machine |
| `src/agent/command_scheduler.*` | 串行调度 debugger operation |
| `src/agent/event_publisher.*` | callback 到事件转换 |
| `src/agent/rpc_types.h` | 稳定协议类型 |

stdin/stdout frontend 和 WebSocket frontend 共享 debugger initialization、Bridge、command registry、lifecycle 和 event adapter，但不共享 transport、connection management 和 RPC request id。

## 11. 配置与安全

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `--server` | 启动 WebSocket server | 关闭 |
| `--server-listen <address>` | 监听地址 | `127.0.0.1` |
| `--server-port <port>` | WebSocket 端口 | `8765` |
| `--server-cert <path>` | PEM TLS 证书，启用 WSS | 无 |
| `--server-key <path>` | PEM TLS 私钥，启用 WSS | 无 |
| `--server-max-clients <n>` | WebSocket 最大并发客户端数 | `8` |
| `--server-max-queued-bytes <bytes>` | 每个客户端待发送队列上限 | `8388608` |
| `--server-max-requests-per-second <n>` | 每个客户端请求速率，`0` 为关闭 | `0` |
| `--server-audit-file <path>` | JSONL 请求审计文件，不记录 token/params | 无 |
| `--server-audit-max-bytes <bytes>` | Agent 审计文件轮转阈值 | `67108864` |
| `x64dbg-supervisor.exe` | 多 session 进程隔离和 RPC 转发 | 独立进程 |
| `--max-sessions <n>` | Supervisor 最大子 daemon 数 | `8` |
| `--max-clients <n>` | Supervisor 最大 WebSocket 客户端数 | `16` |
| `--max-requests-per-second <n>` | Supervisor 每客户端请求速率，`0` 为关闭 | `0` |
| `--max-sessions-per-client <n>` | 每客户端最大 session 数 | `4` |
| `--child-port-base <port>` | 子 daemon 起始端口 | `19000` |
| `--audit-file <path>` | Supervisor JSONL 生命周期/请求审计文件 | 无 |
| `--audit-max-bytes <bytes>` | Supervisor 审计文件轮转阈值 | `67108864` |

Supervisor 子 daemon 异常退出时最多自动重启 3 次；重启期间保持
`supervisor_session_id` 不变，发布 `event.supervisor_child_restarting`，恢复后
客户端可以继续通过原 session ID 查询。超过重试次数则发布
`event.supervisor_child_failed` 并释放该 session。
Supervisor 会将子 daemon 的响应/事件摘要追加到自身 `--audit-file`，形成单一
审计入口；记录只包含 session、消息类型和阶段，不复制调试参数或 token。
| `--token-file <path>` | 认证 token 文件 | 无 |
| `--server-readonly-token <token>` | 只读 token | 无 |
| `--session-ttl <ms>` | 断线保留时间 | `300000` |
| `--max-frame-size <bytes>` | frame 上限 | `1048576` |
| `--shutdown-policy detach\|kill\|keep` | daemon 退出策略 | `kill` |
| `--log-level error\|info\|debug` | 日志级别 | `info` |

参数错误、状态错误和权限错误只影响当前 request，不应导致 daemon 退出。Bridge/engine 错误发布 `event.debugger_error`，标记 operation failed；不可恢复时发布 `event.session_failed` 并关闭 session。

## 12. 分阶段开发计划

### Phase 0：协议冻结

确认状态机、method、错误码、事件命名、协议版本、JSON Schema 和单进程单 session 约束。

### Phase 1：Session abstraction

从 `headless.cpp` 提取 `DebugSession`；将 `CliLifecycle` 绑定到 session；把 debugger callback 转为 `DebugEvent`；为命令队列增加 operation id 和 completion callback；保持 stdin CLI 测试通过。

### Phase 2：JSON-RPC core

实现 request/response/notification/error 类型、method registry、参数校验、capability 查询和 session scope。

### Phase 3：WebSocket transport

实现 server、connection lifecycle、ping/pong、backpressure、loopback listener、token authentication 和 Python/PowerShell client。

### Phase 4：调试 API

实现 launch、attach、close、continue、pause、step、breakpoint、modules、threads、registers、memory、stack、disassemble 和事件推送。

### Phase 5：稳定性和 Agent 体验

实现 reconnect、`events_since`、timeout、TTL、cancellation、协议 fuzz、并发、背压、异常恢复和 supervisor 多 session。

## 13. 测试计划

| 测试 | 验证点 |
|------|--------|
| JSON-RPC codec | request、response、notification、错误、未知字段 |
| RPC validation | 缺参、类型错误、未知 method、重复 id |
| WebSocket lifecycle | connect、ping/pong、close、reconnect |
| Session launch | 目标进程、PDB、initial_break 事件 |
| Breakpoint | 设置、删除、命中、条件和事件 |
| Execution | continue、pause、step_into、step_over、step_out |
| Context | registers、stack、memory、modules、threads、disassemble |
| Async ordering | response、state event、completion event 顺序 |
| Backpressure | 大输出、慢客户端、队列上限和取消 |
| Recovery | target crash、daemon crash、WebSocket 断开 |
| Security | 非 loopback、错误 token、危险操作和路径校验 |
| x86/x64 matrix | `x32dbg-cli` 和 `x64dbg-cli` 一致性 |
| Agent E2E | DNS Demo 探索式调试流程 |

DNS Demo E2E：`session.launch` → `event.initial_break` → `breakpoint.set(resolve_hostname)` → `debug.continue` → `event.breakpoint_hit` → `registers.read`/`memory.read` → `breakpoint.set(ws2_32!getaddrinfo)` → `debug.continue` → `stack.read` → `event.process_exit` → `session.close`。

## 14. 兼容性、验收和风险

兼容性要求：现有 GUI 和 stdin/stdout CLI 不变；JSON-RPC 只新增稳定 API；协议提供 `protocol_version` 和 `server_capabilities`；旧 daemon 对未知 method 返回 `-32601`。

MVP 验收标准：Agent 能通过一次 WebSocket 连接启动 DNS Demo、等待 initial break、设置断点、继续、收到 breakpoint event、读取寄存器/栈/内存并关闭 session；断线后 session 可按策略恢复；异步 command 不被误判为同步失败；默认只监听 loopback；正常 close 后进程、线程、队列和 socket 均释放。

| 风险 | 影响 | 建议 |
|------|------|------|
| process-global 状态 | 多 session 隔离困难 | MVP 单进程单 session，后续 supervisor 隔离 |
| GUI capability 不完整 | 部分插件/命令失败 | capability registry，明确返回错误 |
| callback 线程复杂 | 事件乱序或死锁 | callback 先进入 event queue |
| `run` 异步返回 | Agent 误判完成 | operation id + completion event |
| 大量 memory/output | 背压和内存增长 | 分页、上限、取消和采样 |
| 远程控制风险 | 主机被控制 | loopback、token、TLS、capability |
| 第三方依赖 | 构建和许可证复杂 | 锁定版本并做链接评估 |

未决问题：WebSocket 库和 JSON 库选型、第一版是否严格限制 loopback、是否支持多订阅者，以及 `memory.write`/`process.terminate` 是否使用独立 capability token。
