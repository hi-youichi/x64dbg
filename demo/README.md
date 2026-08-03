# C DNS Demo + x64dbg CLI

这个 Demo 使用 Windows Winsock 的 `getaddrinfo` 解析域名，并通过
`x64dbg-cli.exe` 加载程序、PDB 和 `ws2_32.dll`，验证调试器能够进入目标的
初始系统断点。

## 编译

```powershell
.\demo\build-dns-demo.ps1
```

## 直接运行

```powershell
.\demo\dns_demo.exe example.com
```

## 使用 x64dbg CLI 分析

```powershell
.\demo\dns-cli-analysis.ps1 -Hostname example.com
```

分析日志保存到 `demo-output/dns-cli-analysis.jsonl`。脚本执行的核心调试命令是：

```text
run
exit
```

## Agent WebSocket 会话

Batch CLI：

```powershell
.\build-release\x64dbg-cli.exe --format jsonl `
    --command 'log "batch command executed"' --timeout 5000
.\build-release\x64dbg-cli.exe --format jsonl `
    --script (Resolve-Path .\demo\agent_test_script.txt).Path --timeout 5000
.\build-release\x64dbg-cli.exe --format jsonl `
    --jsonl-file .\demo\batch-output.jsonl --args 'example.com' `
    --cwd (Resolve-Path .\demo).Path --command 'log "batch with target context"' `
    (Resolve-Path .\demo\dns_demo.exe).Path
.\build-release\x64dbg-cli.exe --format jsonl `
    --wait-for paused --no-initial-break --command 'log "state reached"' `
    (Resolve-Path .\demo\dns_demo.exe).Path --timeout 5000
```

批处理命令完成后自动退出；失败返回 command failure，超时返回 timeout exit code。

启动长期运行的 Agent session：

```powershell
.\build-release\x64dbg-cli.exe --server --server-port 18765 `
    (Resolve-Path .\demo\dns_demo.exe).Path -- example.com
```

另一个终端连接同一个 debug session：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws
```

客户端会依次调用 `session.get`、`threads.list`、`registers.read`、`evaluate`、
`memory.read`、`disassemble`、`stack.read`、`memory.map`、`modules.list`、
`memory.write`、`symbols.lookup`、`symbols.source_lookup/source_address`、`process.info`、
`breakpoint.list/remove`、`breakpoint.set`、
`debug.execute_command`、`session.events_since` 和 `session.close`。
这些请求在同一个 WebSocket 和同一个 x64dbg 进程内完成。
目标程序加载和符号初始化可能需要一段时间，客户端会保持连接并等待首次暂停。

`session.launch` 支持 `timeout_ms`（默认 30000，最大 300000）；如果首次断点未在窗口内
到达，会发布 `event.launch_timeout`，并将对应 operation 标记为 `failed`。
`process.children` 可在暂停态枚举当前目标直接创建的子进程，返回 PID、父 PID、线程数、可执行文件名
和镜像路径；它用于 Agent 的进程树观测。当前 TitanEngine 后端仍按单进程调试，自动跟踪子进程需要后续
多进程 backend 支持，因此不会把观测接口伪装成自动 follow。
`process.info` 还返回稳定的 `identity`（PID 加进程创建时间）、镜像路径、父 PID、Windows 会话 ID 和
WOW64 标志；生命周期事件复用同一个 `identity`，避免 PID 重用时把不同进程的现场混在一起。
`debug.stack_trace` 的帧现在附带 `stack_address`、`call_address` 和 `return_address`；`debug.stack_frame`
可按帧索引返回对应栈窗口、源码、符号和 `data_hex`，减少 Agent 先回溯、再手工计算栈地址的步骤。
`disassemble` 的每条指令现在还返回 `arguments`，包含参数类型、段寄存器、助记符、常量值、解析值和内存值，
Agent 可以直接构造操作数级分析，不必解析格式化汇编文本。

typed breakpoint 回归可运行：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --typed-breakpoint-test .\demo\dns_demo.exe
```

该测试在首次暂停后依次创建并删除 software、hardware、memory、DLL 和 exception
断点，同时验证 `breakpoint.update`、`breakpoint.hit_count_reset`、
`breakpoint.disable`、`breakpoint.enable` 和稳定 `breakpoint_id`。

execution wrapper 回归：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --execution-test .\demo\dns_demo.exe
```

该测试验证 `debug.skip_instruction` 和复用最近 launch 配置的 `debug.restart`。
测试还会调用 `script.execute` 执行 [agent_test_script.txt](agent_test_script.txt)，
验证脚本执行完成事件和 operation 状态。

初始断点策略回归：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --initial-break-test .\demo\dns_demo.exe
```

该测试验证 `session.launch.initial_break=entry` 会在初始系统断点后自动继续，
最终仍以 paused 状态交给 Agent。

`session.launch.exit_policy` 可取 `detach`、`terminate` 或 `keep`；在 `session.close`
时分别分离目标、终止目标，或分离并保留目标进程。

session 级环境变量覆盖回归：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --environment-test .\demo\dns_demo.exe
```

`session.launch.environment` 接收字符串或 `null` 值；目标启动时继承覆盖值，CLI
进程自身环境在 `init` 返回后恢复。`-userdir` 属于进程启动级参数，必须在启动
`x64dbg-cli.exe` 时指定，不能在已初始化的 session 中动态切换。

Agent host 也支持等价的长参数：

```powershell
.\build-release\x64dbg-cli.exe --server --user-dir C:\\tmp\\x64dbg-agent
```

trace recording 回归：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --trace-test .\demo\dns_demo.exe
```

该测试验证 `debug.trace_start` 和 `debug.trace_stop` 的 operation completion。

`session.get` 返回 `session_id`、`connection_id`、`protocol_version`、能力列表、
`server_capability_versions`、`capability_schema_version` 和当前 `event_seq`；Agent 应先协商
能力版本再解析对应响应 schema。
断线后可用 `session.reconnect` 恢复会话，再通过 `session.events_since` 补取最近 256 条事件。若返回
`history_truncated=true`，说明客户端保存的序号过旧，需要重新读取当前会话状态。

调试状态、模块、线程和断点变化通过 `event.*` notification 推送；事件携带
`session_id`、`event_id`、`event_seq` 和 UTC `timestamp`，无需轮询才能发现状态变化。
调试器文本、HTML 和符号日志通过 `event.output` 推送，事件中的 `format` 字段区分
`text`/`html`，`source` 字段区分 `debugger`/`symbol`。
目标进入 initialized 状态后会发送 `event.process_started`，其中包含目标 PID、主线程 ID 和 CLI 架构；
`event.process_exit` 还会携带 PID、退出码和架构，`event.process_detached` 携带 PID 和架构；模块变化同时
提供 `event.module_loaded`/`event.module_unloaded` 增量事件和 `event.modules_changed` 全量快照。
线程变化提供 `event.thread_created`/`event.thread_exited` 增量事件，并继续发送
`event.thread_changed` 通知。
异常事件包含异常码；如果调试上下文可用，还会包含线程 ID 和指令地址。
初始断点与断点命中事件包含暂停线程的 `thread_id`。
命令型请求返回的 `operation_id` 会出现在对应的 `event.command_completed` 中，
即使命令执行失败也会发布完成事件；失败命令还会收到带相同 `operation_id` 的
`event.debugger_error`，便于 Agent 不依赖日志文本判断失败。

`debug.run_to` 接收 `expression`，内部设置一次性软件断点后继续运行；命中后通过
`event.breakpoint_hit` 通知 Agent，适合探索式调试中的“运行到函数/地址”。
所有停点事件（`event.initial_break`、`event.debug_stopped`、`event.breakpoint_hit`）
以及 `event.exception` 都直接携带当前 `instruction` 对象，包括机器码、指令类型、
操作数结构、符号和源码位置；Agent 无需为每个停点再次调用 `disassemble`。
异常事件另外携带 `first_chance`、`flags`、`exception_address` 和
`information`，可直接判断访问冲突的读写类型及访问地址。

硬件断点真实命中回归：

```powershell
python .\demo\hardware_breakpoint_test.py ws://127.0.0.1:19094/ws .\demo\exception_demo.exe
```

内存断点命中事件的 `breakpoint_hit_detail` 包含 `access`、`configured_access`、
`access_address`、`breakpoint_address`、`breakpoint_size`、异常码和断点名称；
Agent 可以直接区分读、写、执行访问，并将访问地址关联到页级内存断点。

内存写断点真实命中回归：

```powershell
python .\demo\memory_breakpoint_test.py ws://127.0.0.1:19095/ws .\demo\exception_demo.exe
```

`debug.run_until` 是统一的探索式调试入口：它返回 `operation_id`，命中后事件会携带 `stop_id`、线程、地址和寄存器快照；随后可调用 `debug.context` 校验当前暂停上下文：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --run-until-context-test .\demo\dns_demo.exe
```

该测试还会调用 `debug.minidump`，验证暂停进程可以生成非空 Windows minidump。

详细协议和一致性规则见 [debug-agent-design.md](../debug-agent-design.md)。

异常自动转储测试：

```powershell
.\demo\build-exception-demo.ps1
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --exception-dump-test .\demo\exception_demo.exe
```

命中忽略计数测试：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --ignore-count-test .\demo\exception_demo.exe
```

多客户端控制权测试：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --control-lock-test
```
也可以使用 `debug.wait_for` 在服务端等待断点事件：

```json
{
  "jsonrpc": "2.0",
  "id": "wait",
  "method": "debug.wait_for",
  "params": {
    "event": "event.breakpoint_hit",
    "operation_id": 2,
    "kind": "run_to",
    "timeout_ms": 10000
  }
}
```

命中时返回 `matched=true` 和完整事件；超时返回 `matched=false`，不会改变调试器状态。
如果 Agent 需要提前结束等待，可在同一连接调用 `debug.wait_cancel`，参数为原等待请求的
`request_id`；原等待请求会返回 `cancelled=true`。

连接默认接收全部实时事件。使用 `events.subscribe` 传入事件名数组可以只接收关注的事件；
也可以增加 `thread_id`、`operation_id`、`address` 或 `kind`，进一步筛选指定线程、操作、地址
或事件类型。`events.unsubscribe` 删除过滤项，不传数组则恢复全部事件并清除过滤器。
`session.events_since` 始终从
完整事件历史中补取，不受实时过滤影响。
在目标命中前调用 `debug.pause` 会取消自动继续，保留当前暂停状态。
取消会通过 `event.command_cancelled` 返回原 `operation_id`，命中事件也会携带该字段。

可用下面的命令验证断线重连和 `event.connection_lost`：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws --disconnect-test
```

如果监听非 loopback 地址，建议启用 token：

```powershell
.\build-release\x64dbg-cli.exe --server --server-listen 0.0.0.0 `
    --server-port 18765 --server-token dev-secret
```

也可以把完整控制 token 放在文件中，避免出现在进程命令行：

```powershell
.\build-release\x64dbg-cli.exe --server --server-port 18765 --token-file .\agent-token.txt
```

如果只需要观察权限，可配置 `--server-readonly-token`；该 token 可以查询、订阅事件和补取
历史，但不能启动/控制目标、写内存或终止进程。客户端可用 `--readonly-test` 验证。

客户端必须先调用 `session.authenticate`，认证后才能执行调试控制和读写操作。
可用 `--auth-test dev-secret` 验证认证成功、错误 token 和未认证访问被拒绝。

daemon 也可以不带目标程序启动，再由 Agent 动态加载目标：

```powershell
python .\demo\agent_client.py ws://127.0.0.1:18765/ws `
    --launch-test (Resolve-Path .\demo\dns_demo.exe).Path
```

对应 RPC 为 `session.launch`，当前参数为 `program`、`args`、`working_dir`；附加已有进程使用
`session.attach`，参数为 `pid`。尚未实现的启动策略字段不会被 Demo 使用。

终止目标进程使用 `process.terminate`，必须显式传递 `{"confirm": true}`；目标退出后会收到
`event.process_exit`，该操作不会自动关闭 Agent daemon。

解除调试但保留目标进程运行使用 `process.detach`，同样需要 `{"confirm": true}`；完成后收到
`event.process_detached`，daemon 仍保持可连接。
可用 `--detach-test` 验证确认参数、`detached` 状态和事件。

Agent Server 对单个 JSON-RPC 消息和响应限制为 4 MiB，且 `params` 必须是 JSON object；
可用 `--limit-test` 验证超限消息、非法参数和 pending wait 数量限制。
事件历史最多保留 256 条且总大小不超过 8 MiB，单条 `event.output.text` 最多 64 KiB；
被截断的输出会带有 `truncated: true`。

生产环境可增加连接、队列和请求速率限制，并开启 JSONL 审计：

```powershell
.\build-release\x64dbg-cli.exe --server `
    --server-max-clients 8 `
    --server-max-queued-bytes 8388608 `
    --server-max-requests-per-second 100 `
    --server-audit-file .\agent-audit.jsonl
```

审计记录只包含方法、连接 ID、请求 ID、访问级别和结果阶段，不写入 token 或请求参数。

启动限流 daemon 后，可用 `agent_limits_test.py` 验证第一个请求成功、后续请求返回
`-32010`，并检查 `agent-audit.jsonl` 中的 `accepted` 与 `rate_limited` 记录：

```powershell
python .\demo\agent_limits_test.py ws://127.0.0.1:18765/ws
```

多 session 场景使用独立 Supervisor 进程；Supervisor 为每个 session 启动一个隔离的
`x64dbg-cli.exe` 子进程，并负责生命周期回收：

```powershell
Start-Process .\build-release\x64dbg-supervisor.exe -ArgumentList `
    '--child', '.\build-release\x64dbg-cli.exe', '--server-port', '18876'
python .\demo\supervisor_test.py ws://127.0.0.1:18876/ws
```

Supervisor RPC 包含 `session.create`、`session.list`，其余调试 RPC 通过
`supervisor_session_id` 路由到对应的子 daemon。
Supervisor 自身也支持 `--server-token`；启用后客户端必须先调用
`session.authenticate`，再创建或访问子 session。
多个客户端可以使用同一个 `supervisor_session_id` 共享 session；可用
`supervisor_shared_test.py` 验证相同请求 ID 在两个连接上的响应不会串线。
共享 session 默认采用 Supervisor 级控制租约：创建 session 的客户端初始持有控制权，
其他客户端仍可读取状态，但调试执行、断点、内存写入和关闭等控制请求会返回
`-32012`。客户端可调用 `debug.control_status` 查看状态，调用
`debug.control_acquire`/`debug.control_release` 交接控制权；控制权变化会广播
`event.control_owner_changed`。默认租约为 60 秒，每次控制请求自动续租；可用
`--control-lease-ms 0` 禁用过期，或设置其他毫秒数。可用
`supervisor_control_lock_test.py` 验证该行为。
子 daemon 异常退出时 Supervisor 最多自动重启 3 次，并发送
`event.supervisor_child_restarting`；可用 `supervisor_restart_test.py` 验证。
Supervisor 默认限制 16 个客户端和 8 个子 session，可分别用 `--max-clients` 与
`--max-sessions` 调整；单个 JSON-RPC 消息同样限制为 4 MiB。使用
`--audit-file` 可记录 Supervisor 自身的请求和鉴权阶段。
使用 `--max-requests-per-second` 可按客户端限制 Supervisor 入口请求速率，
超限返回 `-32010`。
可用 `supervisor_limits_test.py` 验证该限制。
`--max-sessions-per-client` 默认限制每个客户端创建 4 个 session，超限返回 `-32024`；
Supervisor 转发到子 daemon 的 RPC 默认 120 秒超时，超时返回 `-32027` 并清理请求映射；
可用 `--request-timeout-ms 0` 禁用，或设置其他毫秒数。子 daemon 重启和断开分别使用
`-32025` 与 `-32026` 结束未完成请求。
Supervisor 还会为每个 session 保留最近 256 条调试事件；使用
`session.events_since` 可按 `event_seq: 0` 或上次返回的序号补拉事件。Supervisor 使用
独立的 `supervisor_event_seq`，因此子 daemon 重启造成的内部序号重置不会破坏上层恢复。
Agent 提供 `debug.snapshot` 作为一次 RPC 的暂停态分析快照，默认包含
`context`、`registers`、`threads`、`modules`、`stack` 和 `stack_trace`；可用 `include` 选择字段、
`instruction` 可在当前 CIP 位置附带反汇编，`instruction_count` 控制指令数量，
`breakpoints` 可附带当前原生断点列表，
`strict` 要求所有字段都成功、`stack_size` 控制栈读取大小。快照返回顶层 `stop_id`，
便于 agent 将分析结果与后续执行控制绑定。`include` 增加 `annotations` 时，快照会按当前
CIP（或显式 `address`）返回 comment、label、bookmark 和函数范围。`include` 增加 `thread_contexts` 时，快照会基于
线程列表批量采集每个线程的寄存器和调试寄存器，结果位于 `thread_contexts.contexts`，并受
`strict` 控制单个线程失败时的整体行为。单独调用 `debug.stack_trace` 可使用
`max_frames` 限制调用栈深度，并获得地址、调用来源、目标、注释和符号名。
`symbols.load`、`symbols.download` 和 `symbols.unload` 将符号生命周期操作包装为 typed
异步 operation，完成状态通过 `operation_id` 与 `event.command_completed` 查询。
`threads.context` 按 `thread_id` 读取指定线程的寄存器和调试寄存器，解决 `debug.context` 只针对活动线程的问题。
多线程控制也提供 typed API：`threads.select`、`threads.suspend`、`threads.resume`、
`threads.suspend_all`、`threads.resume_all`、`threads.set_name` 和 `threads.set_priority`；这些操作返回标准
`operation_id`，不需要拼接原生命令。`threads.list` 同时返回线程名称、挂起计数、优先级、等待原因和最近错误码。
Watch API (`watch.create`、`watch.update`、`watch.delete`、`watch.list`、`watch.evaluate`) 可以为寄存器、
符号或内存表达式建立持久观察项。每次初始断点、断点命中或异常暂停事件都会附带 `watch_values`；发生变化
的项目会出现在 `watch_changed`，Agent 不需要为每个停点重新发起一组 `evaluate` 请求。
`debug.module_snapshot` 可按模块名一次获取 sections、imports、exports 和 PE 元数据，
并支持 `strict` 控制缺失子项是否导致整体失败。`disassemble` 结果现在包含可用的
机器码 bytes 与当前地址对应的 symbol。
`code.assemble` 可在暂停态按地址汇编指令并返回写入后的 bytes 与反汇编结果，要求控制权限和显式 `confirm=true`，
并支持 `stop_id` 防止基于过期暂停上下文修改代码。
`memory.pointer_chain` 可在暂停态按 `base` 表达式和 `offsets` 数组逐级解引用，返回
每一步的读取地址、指针值、偏移和下一跳地址，最多支持 64 级。
`debug.control_flow` 使用 x64dbg 原生函数分析生成结构化 CFG，返回基本块边界、
条件分支、出口、终止/分裂标志和指令地址；可用 `max_nodes` 限制返回规模。
CFG 中每条指令还包含完整的 `detail` 对象，复用停点反汇编 schema，提供机器码、
操作数、符号和源码位置；如果存在函数标记，响应同时返回 `function_start`/`function_end`。

结构化 CFG 回归：

```powershell
python .\demo\control_flow_test.py ws://127.0.0.1:19097/ws .\demo\exception_demo.exe
```

`code.analyze` 在 CFG 之外一次返回函数/参数范围、函数类型、循环、入口 XREF 和 CFG 摘要，
适合 Agent 进行函数级静态归因。
`function.list` 支持 `offset`/`limit`/`next_offset` 分页，返回函数起止地址、父函数、
指令数量、手工标记和模块名；所有地址均使用 `0x` 十六进制字符串，避免 x64 地址被
JSON number 精度截断。

调试数据库也提供 typed 持久化接口：`database.save`、`database.load` 和
`database.clear`，均要求显式 `confirm=true`，并通过标准 `operation_id` 跟踪完成状态。
数据库回归会保存、清空并重新加载断点状态：

```powershell
python .\demo\database_test.py ws://127.0.0.1:19099/ws .\demo\exception_demo.exe
```
`memory.find_pointers` 可扫描可读内存中指向目标地址的指针，支持 `start/end`、
`alignment`、`max_results` 和 `max_scan_bytes`，适合定位对象引用、函数指针和 vtable。
`memory.search` 支持 `offset`、`limit` 和 `next_offset` 分页字段；旧的 `max_results` 参数仍可用。
`memory.search_string` 提供 ASCII、UTF-8 和 UTF-16LE 字符串搜索，并复用相同分页字段。
`memory.hash` 在暂停态直接对内存区间计算 SHA-256，返回地址、长度和摘要，最多支持 64 MiB，
适合快速检测 patch、模块或目标状态变化。
`search.references` 按目标地址读取 x64dbg 已建立的交叉引用索引，返回引用来源、类型和分页游标；
没有索引时返回空结果，不需要通过 `reffind` 字符串命令解析 GUI 输出。
`annotations.set` 支持 `comment`、`bookmark` 和 `label` 的结构化设置，传入 `null` 可清除对应标注；
`annotations.get` 会统一返回三类标注；`annotations.list` 将 comments、labels 和 bookmarks
合并为一个按地址排序的分页结果，返回 `total`、`offset`、`limit` 和 `next_offset`，适合 Agent
一次发现目标中已有的全部人工标注。
`memory.read_many` 可在一次暂停态 RPC 中读取最多 128 个内存区段，支持逐项错误和 `strict` 模式。
`memory.write` 与 `memory.write_many` 可在暂停态写入内存，必须显式传入 `confirm=true`；写入接口支持
`stop_id` 防止使用过期暂停上下文；可选 `expected_data_hex` 提供乐观并发前置条件，并返回
`old_data_hex`/`new_data_hex`；批量接口最多 64 个区段，
同样支持逐项结果和 `strict`。
`memory.protect` 以 typed 方式读取并修改调试目标页权限（输入使用 x64dbg 的
`Execute`/`ReadWrite` 等权限名，可选 `G` guard 前缀；返回值使用 `ERW-` 形式），要求 `confirm=true`，返回
`old_rights`/`new_rights`，并支持 `stop_id` 与 `expected_rights` 前置条件。
额外传入 `atomic=true` 时会先读取全部旧值；任一写入失败则按逆序回滚，并返回 `committed`、
`rolled_back` 和 `failed_index` 状态。
`patch.apply`/`patch.restore` 也要求显式 `confirm=true`；应用 patch 时返回 `old_data_hex` 和
`new_data_hex`，便于 Agent 记录修改前后状态并审计回滚。
`plugin.command_execute` 同样要求 control 权限、已注册的插件命令和显式 `confirm=true`，避免插件
命令成为绕过 Agent 安全确认的后门。
`evaluate_many` 可在一次暂停状态中批量求值最多 256 个表达式；默认逐项返回有效性，
也可用 `strict` 遇到非法表达式时整体失败。
`debug.trace_records` 将原始 trace coverage 数据包装为可分页结果，返回
`total/offset/limit/records/next_offset`；需要完整原始数据库格式时仍使用
`debug.coverage.get`。
`debug.coverage.summary` 会解码 TraceRecord 压缩页并按页、模块聚合，返回执行字节数、命中次数、
分页页摘要和模块摘要，Agent 不需要理解 x64dbg 的原始压缩格式。
`session.event_summary` 可按事件序号范围和事件名称过滤，直接返回事件总数、首尾序号
以及各事件类型计数，适合 agent 快速判断一次调试操作的行为结果。
`events.ack` 可按连接单调确认已处理的 `event_seq`，返回未确认数量、历史最早序号和
`history_truncated`；`session.reconnect` 可携带 `ack_event_seq` 恢复客户端进度。
重连响应还会返回 `since_operation_id` 之后仍未完成的 `recoverable_operations`，以及
`operation_floor`/`latest_operation_id`，Agent 可直接恢复异步 operation 追踪。
每个 operation 记录发起连接；断线后需通过控制连接调用 `debug.operation_claim` 才能接管，
`debug.cancel` 会拒绝未 claim 的他人 operation，避免并发 Agent 误取消调试任务。
控制权还支持可选租约：`debug.control_acquire`/`debug.control_renew` 的 `lease_ms` 范围为 1000–600000，
到期后 daemon 自动释放并发送 `event.control_owner_changed(reason=lease_expired)`；不传租约保持无限期兼容模式。
执行控制采用单活跃 operation 保护，并持续到 `event.command_completed`、`event.command_cancelled` 或
`event.debugger_error` 终态；并发的 run/step/run-to/continue 会返回 `-32014` 及当前活跃命令，
inspection、pause 和 cancel 不受该 guard 阻塞。可运行 `agent_concurrency_test.py` 验证。
`debug.operation_history` 可按操作序号增量查询最近的调试操作状态，支持 `status` 和
`limit` 过滤，并保留已完成命令、断点元数据和失败原因，适合 Agent 在长会话中恢复和审计异步操作。
`breakpoint.list` 除原生断点数组外还返回 `typed_breakpoints`，其中包含 Agent 分配的
稳定 `breakpoint_id`、类型和位置，便于断线重连后继续管理断点。
`breakpoint.create` 还可在一次请求中设置 `name`、`condition`、日志、命令、`fast_resume`、
`single_shot` 和 `silent`，这些配置会在 `typed_breakpoints.properties` 中保留。
硬件执行断点强制 `size=1`，数据断点会校验地址按访问宽度对齐；32 位调试器拒绝 8 字节硬件
数据断点，避免把原生调试器失败延迟到异步命令阶段。
对于可解析为地址的 typed breakpoint，命中事件会额外返回稳定的 `breakpoint_id`、
`breakpoint_kind` 和 `breakpoint_location`，避免 Agent 通过地址反查；`debug.restart` 后会重新解析位置。
`breakpoint.list` 同时在 typed 条目中附带匹配的 `native` 断点状态，包含启用状态、命中计数和原生地址。
可用 `typed_kind`、`typed_enabled`、`typed_min_hit_count`、`typed_max_hit_count` 过滤 Agent 管理的断点，
并用 `typed_offset`/`typed_limit` 分页；响应返回 `typed_total` 和 `typed_has_more`。
typed 条目还包含 `status.agent_hit_count`、最近命中的事件序号、线程和地址；`event.breakpoint_hit` 会同步
携带 `breakpoint_hit_count` 与 `breakpoint_hit_counts`，Agent 不需要再次轮询断点列表即可判断命中历史。
硬件断点命中时，事件还会返回 `breakpoint_hit_detail`，包含 DR6、触发的 DR 槽位、
断点地址、访问类型（`read_write`/`write`/`execute`）和监视宽度。
调用 `debug.restart` 时，Agent 会在新的初始断点自动重装这些 typed breakpoint，并保留原有 ID。
`breakpoint.batch` 可在一次 RPC 中对最多 64 个断点执行 `create`、`enable`、`disable`、`delete`、`update` 或
`hit_count_reset`；创建项使用 `kind`、`location` 及可选的 `properties`，已有断点操作使用稳定 ID。其中
`update` 使用每项的 `properties` 对象修改条件、日志、命令和布尔属性，重置动作可通过 `hit_count` 指定计数。
请求会先完整校验所有 ID、动作
和属性，再以单一 `operation_id` 串行提交；完成事件包含 `breakpoint_batch` 和 `breakpoint_batch_count`，
删除成功后同步清理 Agent 元数据，更新成功后同步 typed breakpoint 属性。它遵循原生命令的部分失败语义，
不伪装成跨命令事务。

条件支持兼容字符串和结构化组合：`{"condition":{"all":["expr1","expr2"]}}` 会编译为
`(expr1) && (expr2)`，`any` 则编译为 `||`；`all`/`any` 最多各含 16 个非空表达式。
`debug.wait_for_any` 可同时等待多个事件名称，任一事件匹配即返回，支持与
`debug.wait_for` 相同的 `event_seq`、`operation_id`、`kind`、`address`、`thread_id` 和超时参数。
`events.subscribe` 除事件名外支持可选 `thread_id`，只推送指定线程参数匹配的事件；
`events.unsubscribe` 不带事件数组时会清除事件和线程过滤器。
`registers.write` 可在暂停态一次更新多个通用寄存器，要求控制权限和显式 `confirm=true`，并支持 `stop_id`
防止基于过期上下文写入；可选 `expected_registers` 会在写入前校验旧值，结果返回每个通用寄存器的
`old_value` 与新 `value`。寄存器名和值均采用结构化字段，不需要拼接 `r` 命令。
`registers.read` 和 `debug.context` 支持 `include_simd=true`，在保留通用寄存器结果的同时返回
`simd.zmm`、`simd.opmask` 和 `simd.mxcsr`；ZMM 数据以固定长度的原始 `data_hex` 返回，x86 返回 8 个、
x64 返回 32 个 ZMM 条目。默认关闭该字段，避免普通 Agent 探索响应过大。
同样传入 `include_debug=true` 时会返回 `debug.dr0`–`debug.dr7` 和 `debug.segments`，用于验证硬件断点
状态和异常现场；这两个扩展字段默认关闭。
`registers.write` 也接受可选的 `simd` 对象，例如
`{"simd":{"zmm0":"<128 hex chars>","ymm0":"<64 hex chars>","xmm0":"<32 hex chars>","k0":"<16 hex chars>"}}`；
写入结果包含 `simd_count`，宽度错误、越界寄存器名和非十六进制数据都会返回明确错误。
`debug.continue_until_any` 将继续执行与多事件等待合并为一个 RPC，避免 continue
与 wait 之间的事件竞态；它使用同样的过滤、超时、取消和 `stop_id` 校验机制，并占用
单活跃执行槽，直到匹配、超时、取消或目标退出。传入
`ignore_first_chance_exceptions=true` 时，会自动放行 first-chance exception，继续等待
second-chance exception、断点或进程退出。对 `debug.continue_until_any`，超时和连接断开
默认会暂停目标，分别可用 `pause_on_timeout=false`、`pause_on_disconnect=false` 关闭；
超时响应会返回 `paused_on_timeout`。

执行安全回归：

```powershell
python .\\demo\\execution_safety_test.py ws://127.0.0.1:19112/ws .\\demo\\dns_demo.exe
```

异常过滤回归：

```powershell
python .\\demo\\exception_filter_test.py ws://127.0.0.1:19105/ws .\\demo\\exception_demo.exe
```
`debug.auto_triage` 面向断点/异常后的自动诊断，一次返回 context、stack trace、线程、
模块、当前 CIP 指令、当前地址标注、栈数据、停止原因、对应停止事件、最近事件及事件计数；可用
`instruction_count` 控制当前指令反汇编数量，`recent_events` 控制事件数量，`strict` 要求
所有分析项成功。
如果事件历史中存在最近一次 `event.exception`，还会在同一响应中返回 `exception`、
`exception_code`、`exception_address`、`exception_thread_id` 和 `exception_event_seq`，
Agent 无需再次从事件历史中解析异常上下文。
同时返回 `recent_operations`，包含最近异步命令及其完成/失败结果。
`debug.last_exception` 可直接取得最近一次异常事件及其寄存器/线程上下文；若启用了
自动 minidump，还会返回关联的 `event.exception_dump_scheduled`。
`debug.stop_history` 按停止序号返回最近的初始断点、断点命中、普通暂停和异常停止事件，便于
agent 重建调试状态演化；可用 `limit` 限制返回数量，并用 `after_stop_id` 增量查询。
`debug.stop_diff` 比较两个停止点的寄存器快照，返回变更寄存器的前后值；省略 `from_stop_id`
时自动比较目标停止点与其前一个停止点，适合 Agent 判断单步或断点操作造成的状态变化。
Supervisor 的中央审计也会收集子 daemon 的消息摘要。
`--audit-max-bytes` 和 `--server-audit-max-bytes` 达到阈值后将当前日志重命名为
`.1` 并开始新的日志文件。
可用 `audit_rotation_test.py` 生成回归流量并验证轮转文件。

进入交互分析时，可以在初始断点后执行：

```text
bp resolve_hostname
bp ws2_32!getaddrinfo
run
```
