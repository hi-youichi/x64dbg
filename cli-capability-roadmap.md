# x64dbg CLI 能力路线图

> **状态**: MVP 已实现 / P0 typed breakpoint 首批已实现
> **相关代码**: `src/headless/headless.cpp`、`src/headless/agent_server.cpp`、`src/headless/cli_options.cpp`
> **交叉参考**: [cli-plan.md](./cli-plan.md)、[cli-agent-debug-design.md](./cli-agent-debug-design.md)、[Commandline.md](./docs/introduction/Commandline.md)、[demo/README.md](./demo/README.md)

---

## 1. 文档目的

本文档定义 x64dbg 从“可以执行原生命令的 headless CLI”演进为“可被 Agent 稳定驱动的 typed debugging backend”时，应该继续 CLI 化的能力、协议边界和开发顺序。

本文档不要求把 GUI 的每个按钮转换成 CLI 命令。CLI 应暴露 debugger state、debugger data 和可验证的 execution operation；GUI-only 的窗口、布局和交互控件不属于 CLI API。

## 2. 核心结论

当前实现已经完成 Agent 调试的 MVP 闭环：

```text
Agent
  ↓ WebSocket / JSON-RPC 2.0
Agent Server
  ↓ serialized operation queue
x64dbg debugger engine
  ↓
Target process
```

下一阶段最大的缺口不是传输层，而是 typed API 覆盖率：当前很多能力仍通过 `debug.execute_command` 传递字符串。字符串命令适合长尾兼容，但不适合作为 Agent 的主要控制面，因为参数、结果、错误和异步完成条件都不够稳定。

推荐目标：

1. 高频调试行为有稳定的 typed JSON-RPC 方法。
2. 原生命令继续作为兼容 fallback，不被删除。
3. 所有改变 debugger state 的操作都有 `operation_id`、完成事件和取消语义。
4. 所有 inspection API 返回结构化数据，不要求 Agent 解析日志文本。
5. CLI 不模拟 QWidget，不依赖用户点击或 GUI 对话框。

## 3. 当前 MVP 能力

### 3.1 Session 和 lifecycle

当前已支持：

- `session.get`
- `session.authenticate`
- `session.launch`
- `session.attach`
- `session.reconnect`
- `session.events_since`
- `session.close`
- `process.info`
- `process.terminate`
- `process.detach`

`session.launch` 当前支持 `program`、`args`、`working_dir`、`environment` 和可选 `architecture`。
此外支持 `timeout_ms`，首次断点未及时到达时发布 `event.launch_timeout` 并将 operation 标记为失败；
迟到的 `event.command_completed` 不会覆盖该失败终态。
`architecture` 可取 `auto` 或当前 CLI 匹配的 `x86`/`x64`，不匹配时显式拒绝；`session.get`
也会返回实际架构。`initial_break` 支持 `system`、`entry` 和 `none`，由 daemon 在
`event.initial_break` 后通过状态机继续执行。`exit_policy` 支持 `detach`、`terminate` 和 `keep`，
分别在 session.close 时分离、终止或分离并保留目标。`environment` 的字符串/null
覆盖会在目标创建期间生效。`user_dir` 和 `auto_initial_break` 仍属于未实现字段，
必须显式拒绝，不能静默忽略。
生命周期事件和 `process.info` 现在统一返回 CLI 架构；启动事件包含 PID/主线程 ID，退出事件包含
PID/退出码，detach 事件包含 PID，便于 Agent 在目标退出或重连后区分目标生命周期。
新增 `process.children`，在暂停态通过 Windows 进程快照返回当前目标直接子进程的 PID、父 PID、线程数、
可执行文件名和镜像路径。TitanEngine 当前使用 `DEBUG_ONLY_THIS_PROCESS`，自动 follow children 仍需要
多进程 backend，因此协议先提供可验证的进程树观测，不把它伪装成自动接管。
`process.info` 和生命周期事件还携带稳定的 `identity`（PID 加创建时间）、镜像路径、父 PID、会话 ID
和 WOW64 标志，为未来的多进程上下文路由提供不会随 PID 重用而混淆的进程键。

### 3.2 Execution

当前已支持：

- `debug.execute_command`
- `debug.continue`
- `debug.pause`
- `debug.step_into`
- `debug.step_over`
- `debug.step_out`
- `debug.run_to`

命令请求返回 `operation_id` 和 `accepted`，完成后发送 `event.command_completed`。失败命令另外发送 `event.debugger_error`。`debug.operation_status` 可在断线重连后查询 accepted/completed/failed/cancelled 状态。`debug.run_to` 使用一次性软件断点，并支持 `debug.wait_for` 和 `debug.wait_cancel`。

另外已提供 typed execution wrappers：`debug.restart`、`debug.continue_pass_exception`、
`debug.continue_swallow_exception`、三种 pass-exception step、`debug.run_to_user_code`
和 `debug.skip_instruction`。restart 复用当前 Agent session 最近一次 launch 配置，所有操作
仍通过 `operation_id` 和 `event.command_completed` 返回异步结果。

脚本首批 wrapper 也已提供：`script.load`、`script.execute` 和 `script.run`，分别映射
`scriptload`、`scriptexec` 和 `scriptrun`；脚本执行同样通过 operation completion 追踪，
不会把脚本命令的同步返回误认为脚本已完成。

### 3.3 Inspection

当前已支持：

- `registers.read`
- `memory.read`
- `memory.write`
- `memory.map`
- `modules.list`
- `threads.list`
- `breakpoint.list`
- `symbols.lookup`
- `symbols.source_lookup`
- `symbols.source_address`
- `disassemble`
- `stack.read`
- `debug.stack_trace`（栈帧包含可用的源码文件、行号和地址位移）
- `evaluate`

其中 `memory.read` 和 `memory.write` 只允许在 `Paused` 状态执行，以避免 Agent 读取到不一致的调试上下文。

### 3.4 Typed breakpoint 首批实现

以下接口已经从 JSON 参数转换为 x64dbg 原生命令，并返回稳定的 Agent breakpoint ID：

- `breakpoint.create`：`software`、`hardware`、`memory`、`dll`、`exception`
- `breakpoint.enable`
- `breakpoint.disable`
- `breakpoint.delete`
- `breakpoint.update`：名称、条件、日志、命令、fast-resume、single-shot、silent
- `breakpoint.hit_count_reset`

`breakpoint.list` 还会返回 `typed_breakpoints`，包含当前 Agent 管理的稳定 ID、类型和位置，
因此断线重连后可以恢复 typed breakpoint 的管理关系，不必依赖原生地址反查。
`breakpoint.create` 支持在创建请求中一次提交条件、日志、命令、fast-resume、single-shot
和 silent 属性，并将其保存在 typed 元数据中。
硬件断点请求会校验执行断点必须为 1 字节、数据断点地址必须按访问宽度对齐，且 32 位后端
拒绝 8 字节硬件数据断点，减少异步原生命令失败。
`debug.restart` 会在新一轮初始断点自动重装仍存在的 typed breakpoint，保持 Agent ID 不变。

创建请求返回 `breakpoint_id`、`breakpoint_kind`、`breakpoint_location` 和异步
`operation_id`。启用、禁用和删除只接受该 ID，避免 Agent 依赖地址或原生命令文本反查。
当前首批 API 已覆盖 `access`、`size`、`restore`、DLL `mode`、exception `chance`、
`name` 和 `single_shot` 等常用参数；条件、日志动作、命令属性和命中计数重置也已提供 typed
更新入口。`breakpoint.batch` 已支持最多 64 项的 create/enable/disable/delete/update/hit_count_reset patch；
条件组合已支持 `condition.all`/`condition.any`，richer breakpoint list 仍是后续扩展。

### 3.5 Event 和 connection

当前已支持：

- `event.session_state`
- `event.process_started`
- `event.initial_break`
- `event.breakpoint_hit`
- `event.exception`
- `event.module_loaded`
- `event.module_unloaded`
- `event.thread_created`
- `event.thread_exited`
- `event.process_exit`
- `event.process_detached`
- `event.command_completed`
- `event.command_cancelled`
- `event.debugger_error`
- `event.output`
- `event.connection_lost`
- `events.subscribe`
- `events.unsubscribe`
- `debug.wait_for`
- `debug.wait_cancel`

事件具有 `session_id`、`connection_id`、`event_id`、`event_seq` 和 timestamp。事件历史有数量和总大小限制，断线后可通过 `session.events_since` 补取。

## 4. CLI 化原则

### 4.1 Typed API 优先，原生命令兜底

适合 typed API 的能力具有以下特征：

- Agent 高频使用。
- 参数结构稳定。
- 结果可以明确建模。
- 失败原因可以分类。
- 存在明确的异步完成事件。

例如，推荐：

```json
{
  "jsonrpc": "2.0",
  "id": "bp-1",
  "method": "breakpoint.set",
  "params": {
    "kind": "software",
    "location": "ws2_32!getaddrinfo",
    "condition": "arg.get(0) != 0",
    "log": "getaddrinfo called",
    "break": true
  }
}
```

而不是要求 Agent 拼接：

```text
bp ws2_32!getaddrinfo, "arg.get(0) != 0", "getaddrinfo called"
```

`debug.execute_command` 仍保留，用于尚未类型化的 x64dbg command、插件命令和专家用户操作。

### 4.2 改变状态的操作必须可追踪

任何可能改变目标执行状态的操作都必须：

1. 在同一 session 的 operation queue 中串行化。
2. 返回唯一 `operation_id`。
3. 发布接受、完成、失败或取消事件。
4. 明确操作是否可以被 `debug.cancel` 取消。
5. 不让客户端通过日志文本猜测完成状态。

### 4.3 Inspection 不应返回 GUI 文本

反汇编、寄存器、内存、符号、模块和线程等能力必须返回 JSON 数据。`event.output` 只负责日志和诊断信息，不作为业务数据接口。

## 5. P0：下一阶段必须 CLI 化的能力

### 5.1 完整目标启动配置

新增或完善：

| 能力 | 建议 API | 说明 |
|------|----------|------|
| 显式架构 | `session.launch.architecture` | 已实现，校验目标与 `x32dbg-cli`/`x64dbg-cli` 匹配 |
| 用户目录 | 启动参数 `-userdir` | 已实现为进程启动级配置；session 初始化后不允许动态切换 |
| 初始断点策略 | `session.launch.initial_break` | 已实现 `system`、`entry`、`none` |
| 退出策略 | `session.launch.exit_policy` | 已实现 `detach`、`terminate`、`keep` |
| 环境变量 | `session.launch.environment` | 已实现，目标创建期间临时覆盖并在 daemon 侧恢复 |
| 工作目录 | `session.launch.working_dir` | 当前 MVP 已支持，需补测试和规范化 |
| 参数 | `session.launch.args` | 当前已支持，需统一 Windows quoting 规则 |
| 子进程 | `session.launch.follow_children` | 是否跟踪子进程创建和退出 |
| 启动超时 | `session.launch.timeout_ms` | 超时应返回明确的 target-start timeout |

启动响应应区分：

- 请求已接受。
- 目标已创建。
- 目标进入初始断点。
- 目标启动失败。
- 目标在初始断点前退出。

### 5.2 结构化断点

当前 `breakpoint.set` 只覆盖表达式到原生命令的最小路径；首批 typed create/enable/disable/delete
已实现，下一版应继续定义完整 breakpoint model：

```json
{
  "kind": "software|hardware|memory|dll|exception",
  "location": "address-or-expression",
  "size": 1,
  "access": "execute|read|write|read_write",
  "condition": "expression",
  "log_condition": "expression",
  "log_message": "text",
  "command": "debugger command",
  "break": true,
  "enabled": true,
  "hit_count": 0
}
```

需要提供：

- `breakpoint.create`
- `breakpoint.update`（已实现首批属性）
- `breakpoint.enable`
- `breakpoint.disable`
- `breakpoint.delete`
- `breakpoint.list`
- `breakpoint.hit_count_reset`（已实现）

返回值必须包含 debugger 分配的稳定 breakpoint ID，而不是要求客户端用地址反查。

### 5.3 完整 execution control

剩余建议增加：

- `debug.trace_start`
- `debug.trace_stop`
- `debug.trace_until`
- `debug.coverage.get`
- `debug.operation_status`

其中 restart、异常策略执行、run-to-user-code、skip instruction、trace start/stop、
conditional trace 和 `debug.coverage.get` 已实现。coverage 通过 bridge 从 debugger
核心导出原生 TraceRecord 页级 JSON，包含模块、RVA、记录类型和压缩执行数据；后续
可在协议层增加按指令展开或按模块聚合的视图。

不要把所有命令简单地用字符串前缀判断。每个 control method 应注册自己的：

- 允许状态。
- 目标 command。
- 完成条件。
- 可取消性。
- 失败类型。

### 5.4 脚本和插件生命周期

需要将 x64dbg 的 script/plugin 能力从“可执行命令”提升为可追踪 operation：

- `script.load`
- `script.execute`
- `script.pause`
- `script.resume`
- `script.cancel`
- `script.status`
- `plugin.list`

其中 `script.load`、`script.execute`、`script.run`、`script.pause`、`script.resume`、
`script.abort`、`script.cancel` 和 `script.status` 已实现；`script.cancel` 是面向 Agent 的兼容别名，
与 `script.abort` 共享同一中断路径。`plugin.list`、`plugin.capabilities` 已接入原生插件注册表，
并通过插件句柄校验后再执行 `plugin.command_execute`，避免把任意调试命令伪装成插件命令。
- `plugin.capabilities`
- `plugin.command_execute`

脚本结果至少包含：

```json
{
  "script_id": "script-1",
  "status": "completed|yielded|failed|cancelled",
  "exit_code": 0,
  "error": null
}
```

插件 callback 必须经过 owner thread 和 event publisher；插件卸载后不能继续调用已注销的 callback。

### 5.5 逆向 inspection API

优先补充：

| 分组 | API 示例 |
|------|----------|
| 搜索 | `memory.search`（hex/wildcard）、`search.pattern`、`search.string`、`search.references` |
| 代码 | `code.assemble`、`code.patch`、`code.restore`、`code.analyze` |
| 符号 | `symbols.load`、`symbols.reload`、`symbols.source_lookup` |
| PE | `modules.sections`、`modules.imports`、`modules.exports`（均支持分页） |
| 调试上下文 | `seh.list`、`handles.list`、`connections.list` |
| 标注 | `annotations.comment`、`annotations.label`、`annotations.bookmark` |
| 数据库 | `database.load`、`database.save` |

这些 API 必须返回分页结果，不能把大型搜索结果一次性放进单个 JSON response。

`memory.search` 已支持 `offset`/`limit`/`next_offset` 分页，同时兼容历史 `max_results` 参数；
`memory.search_string` 提供 ASCII、UTF-8 和 UTF-16LE 的 typed 搜索入口。
`memory.hash` 已提供暂停态 SHA-256 内存摘要，最多 64 MiB，避免 Agent 为完整性比较传输大块内存。
`search.references` 已接入 x64dbg XREF 索引，按目标地址返回来源地址与引用类型，并支持分页。
`registers.write` 已提供暂停态批量通用寄存器写入，要求控制权限和显式 `confirm=true`，并可用 `stop_id`
防止写入过期上下文；通用寄存器支持 `expected_registers` 前置条件，返回旧值与新值便于审计。
`code.assemble` 已提供暂停态结构化汇编写入，并返回写入 bytes 与验证后的反汇编结果。
`threads.context` 已支持按线程 ID读取指定线程的通用寄存器和调试寄存器，补齐多线程分析闭环。
新增 `threads.select`、`threads.suspend`、`threads.resume`、`threads.suspend_all` 和
`threads.resume_all`、`threads.set_name` 和 `threads.set_priority`，并在 `threads.list` 返回挂起计数、优先级、
等待原因和最近错误码，补齐 Agent 对多线程执行状态的结构化控制。
新增 `watch.create`、`watch.update`、`watch.delete`、`watch.list` 和 `watch.evaluate`，为 Agent 维护持久的
寄存器、符号和内存表达式观察项。初始断点、断点命中和异常暂停事件会附带 `watch_values`，只在值变化时
增加 `watch_changed`，减少探索式调试中的重复 RPC 和停点竞态。
`debug.snapshot` 的 `thread_contexts` 选项已支持在一次快照 RPC 中批量返回所有线程上下文，减少 Agent 逐线程往返。
`registers.read` 和 `debug.context` 支持 `include_simd=true`，返回 x86/x64 对应数量的 ZMM、8 个
opmask 和 MXCSR；默认不包含 SIMD，避免普通暂停事件和快照响应膨胀。
同时支持 `include_debug=true` 返回 DR0–DR7 与 CS/SS/DS/ES/FS/GS 段寄存器，便于 Agent 诊断硬件断点
和异常上下文；默认不包含这些扩展字段。
`registers.write` 支持 `simd` 对象写入 ZMM/YMM/XMM/K buffer，严格校验 64/32/16/8 字节宽度，并在结果中
返回 `simd_count`；因此 Agent 可以在暂停态完成向量寄存器的读取、部分修改和验证闭环。
`symbols.source_lookup` 使用 x64dbg 已有的 PDB/DIA 源码行缓存，将地址映射为
`source_file` 和 `source_line`；`symbols.source_address` 按模块、源码文件和行号反查地址；
`debug.stack_trace` 同样在可用时为每个栈帧附加源码字段。没有加载源码符号时返回
`found:false`，不会把符号缺失当成 RPC 错误。
`symbols.source_address` 的 `module` 参数同时接受地址表达式、模块名和完整模块路径，
避免 Agent 为了源码定位额外调用 `modules.list` 再自行解析基址。
`debug.stack_trace` 支持 `max_frames`、`cache` 和 `thread_id`；
指定线程时使用原生线程上下文进行栈回溯，适合异常线程与后台工作线程的并行分析。
新增 `debug.stack_frame`，按帧索引返回栈地址、调用/返回地址、源码、符号以及可配置的栈窗口，
并在 `debug.stack_trace` 帧中同步返回 `stack_address`、`call_address` 和 `return_address`。
`disassemble` 也已返回结构化 `arguments`，包括参数类型、段、助记符、常量、解析值和内存值，
避免 Agent 依赖本地化的格式化汇编文本。
停点事件 `event.initial_break`、`event.debug_stopped`、`event.breakpoint_hit` 以及
`event.exception` 同样携带当前结构化 `instruction`，包含机器码、操作数、符号和源码，
使 Agent 能在单次事件中完成停点归因和下一步决策。
`event.exception` 还返回 `first_chance`、异常标志、异常地址和
`ExceptionInformation[]`，可直接区分访问冲突的读写方向与目标地址；该记录通过 bridge
消息通道从 debugger 核心复制，保持 DLL 分层边界。
`debug.auto_triage` 现在自动返回 `source`（当前 CIP）和
`exception_source`（最近一次异常地址）；`debug.snapshot` 默认也包含当前
源码位置，Agent 不需要再为异常定位发起额外 RPC。
`event.initial_break`、`event.debug_stopped` 和
`event.breakpoint_hit` 也直接携带同样的 `source` 对象，事件消费者无需维护
额外的地址查询状态。
`event.exception` 也携带异常 CIP 对应的 `source`，因此异常事件本身即可用于
源码级告警、聚合和自动归因。
`debug.stack_trace` 的每个栈帧也提供 `source` 对象，同时保留
`source_file/source_line` 扁平字段，兼容旧版 Agent。
`disassemble` 的每条指令也提供 `source`，使控制流、反汇编和源码行可以在
单次 inspection 响应中直接关联。
`debug.control_flow` 的基本块和块内指令也提供 `source`，CFG 消费者不必
重新遍历每个节点地址。
CFG 指令现在同时提供完整 `detail` 反汇编对象，包含机器码、操作数、符号和源码，
并在可用时返回函数起止地址，Agent 可以直接进行函数级静态分析。
新增 `code.analyze` 聚合函数范围、参数范围、函数类型、循环、入口 XREF 和 CFG 摘要，
避免 Agent 为一次函数分析拼接多个 inspection 请求。
新增 `function.list` 分页导出 x64dbg 原生函数数据库，返回函数范围、父函数、指令数量、
手工标记和模块归属，支持 Agent 从模块级别开始探索。
`threads.list` 的每个线程条目也提供当前 CIP 的 `source`，支持一次筛选出
位于目标源码、系统库或未知地址的线程。
`modules.list` 现在返回 `symbol_status`（`loaded/loading/unloaded`），
Agent 可以区分源码缺失、PDB 异步加载和符号已就绪等情况。
所有统一的 `source` 对象也携带 `symbol_status`，因此无需额外查询模块状态
即可判断单个地址的源码定位是否可能因符号加载而暂时不完整。
`symbols.lookup` 现在一次返回符号信息、`source` 和 `symbol_status`，
符号查询不再需要与源码查询 RPC 组合。
新增 `symbols.source_lookup_many`，一次支持最多 1024 个地址表达式，适合批量
分析线程、trace、CFG 或自定义地址集合。
批量结果与单地址结果使用完全相同的 `source` schema，包含
`symbol_status`，便于 Agent 无差别合并分析结果。
typed breakpoint 命中事件已在可解析地址上回填稳定的 `breakpoint_id`、类型和原始位置；重启后的地址会在初始断点重新解析。
`breakpoint.list` 已将可解析 typed breakpoint 与原生断点状态关联，直接返回启用状态和命中计数。
该列表支持按类型、启用状态和 Agent 命中次数过滤，并提供 `typed_offset`/`typed_limit` 分页及总数元数据。
同时维护 Agent 侧命中状态：typed 条目返回累计命中次数和最近命中线程/事件，命中事件直接携带逐断点计数；
单项及批量 `hit_count_reset` 会同步清除该状态。
硬件断点命中事件还会根据 DR6 与 native breakpoint slot 返回 `breakpoint_hit_detail`，
包含触发槽位、监视地址、访问类型、宽度和 DR6，避免 Agent 只能看到单步异常。
`demo/hardware_breakpoint_test.py` 已覆盖硬件执行断点的真实设置、命中、typed ID 关联和删除。
`breakpoint.update` 已支持 `properties` 对象一次提交多个字符串/布尔属性，同时保留单属性
兼容格式；多个属性会进入同一个 debugger command operation，并在完成事件中整体回写 typed
breakpoint 状态，减少 Agent 在断点配置阶段的竞态窗口。
新增 `breakpoint.batch`，最多 64 项预校验后以单一 operation 串行执行 create/enable/disable/delete/update/
hit_count_reset；update 支持 `properties` 对象，完成事件携带逐项动作元数据并同步 typed 属性；它不伪称跨
原生命令的回滚事务，
部分 native command 失败仍遵循 x64dbg 原生命令语义。
`debug.auto_triage` 已直接返回当前 CIP 指令反汇编、标准化停止原因和对应停止事件，减少 Agent 的二次查询。
同时返回当前 CIP 的 comment、label、bookmark 和函数范围，形成单 RPC 停点归因闭环。
`debug.exception_dump_policy` 已支持 `codes` 过滤器（数字或 `0x` 字符串，最多 128 个），
只对匹配异常自动生成 Minidump，同时保留完整 `event.exception` 事件流。
若存在最近异常，`debug.auto_triage` 还会聚合 `exception`、`exception_code`、
`exception_address`、`exception_thread_id` 和 `exception_event_seq`，形成单 RPC 异常分析闭环。
`debug.snapshot` 也支持显式 `instruction` 字段和 `instruction_count`，可在组合快照中直接获取当前指令。
快照还支持显式 `breakpoints` 字段，便于 Agent 将当前暂停点与有效断点状态绑定。
`debug.coverage.summary` 已将压缩 TraceRecord 解码为分页页摘要和模块聚合，返回执行字节数与命中次数。
`patch.apply`/`patch.restore` 已增加显式确认；patch 应用结果返回旧字节和新字节，支持 Agent 审计与回滚。
`annotations.set` 已支持 comment、bookmark 和 label 三类标注，并允许用 `null` 清除标注。
`events.subscribe` 已支持按 `thread_id` 过滤实时事件，减少多线程目标的事件噪声。
同时支持 `operation_id`、`address` 和 `kind` 过滤，使 Agent 可以只接收当前探索操作相关的事件。
新增 `events.ack` 维护每个连接的单调事件确认序号，返回积压数量和历史截断边界；`session.reconnect`
可携带 `ack_event_seq` 恢复确认进度，并返回 `since_operation_id` 之后仍未完成的
`recoverable_operations` 及 operation 边界。
operation 记录发起连接；连接断开后通过 `debug.operation_claim` 显式接管，`debug.cancel` 拒绝未接管的
他人 operation，形成并发控制边界。
控制锁支持 1000–600000ms 可选租约和 `debug.control_renew`，到期自动释放并广播 lease_expired；不传租约
保持无限租约兼容。
执行命令入队前增加单活跃 operation guard，并持续到对应 operation 的终态事件；并发
run/step/run-to/continue 返回 `-32014`，inspection、pause 和 cancel 保持可用。
`debug.continue_until_any` 的内部继续执行也纳入同一 guard，并在等待匹配、超时、取消或目标退出时释放。
`symbols.load`、`symbols.download` 和 `symbols.unload` 已提供 typed 异步入口，底层命令完成仍通过 operation/event 表达。
`memory.read_many` 提供最多 128 个暂停态内存读取的批量入口，并支持逐项错误与 strict 模式。
`memory.write_many` 提供带 `confirm=true` 的批量写入入口，最多 64 项，并支持逐项结果与 strict 模式。
`memory.write_many` 还支持 `atomic=true`：预读所有旧值，失败时逆序回滚，并返回提交/回滚状态。
`memory.write` 也要求匹配当前 `stop_id`（如提供），支持 `expected_data_hex` 乐观并发前置条件，
并返回修改前后的字节，便于 Agent 审计单次内存修改。
新增 typed `memory.protect`，可在暂停态安全读取/修改页面权限，要求 `confirm=true`，返回
`old_rights`/`new_rights`，并支持 `stop_id` 与 `expected_rights` 乐观并发前置条件。
`database.save`、`database.load` 和 `database.clear` 已包装 x64dbg 原生数据库命令，
要求显式 `confirm=true`，通过 operation 完成事件报告状态，适合 Agent 持久化断点、注释、
标签和分析结果。

## 6. P1：CLI 和 Agent 工程能力

### 6.1 Batch CLI

现有 stdin 模式之外，需要补齐：

- `--command <command>`
- `--script <file>`
- `--timeout <ms>`
- `--wait-for <event>`
- `--no-initial-break`
- `--jsonl-file <path>`

其中 `--command`、`--script`、`--timeout`、`--args`、`--cwd` 和 `--jsonl-file` 已实现；批处理命令进入与 Agent
相同的 debugger queue，真实执行返回后自动退出，并用 timeout 退出码区分超时。
`--wait-for` 支持等待 `initialized`、`running`、`paused`、`stopped` 和 `detached` 状态；
batch watchdog 超时会设置 Timeout 退出码、取消当前同步 I/O 并阻止后续命令进入队列；
`--no-initial-break` 会自动继续目标首次入口断点。

批处理模式必须等待真实完成条件，不能把“命令提交成功”当作“目标已经运行完成”。

### 6.2 协议可靠性

需要完善：

- response schema versioning。
- 大内存和大搜索结果的分页/分块；`memory.map` 和 `modules.list` 已支持 `offset`/`limit`/`next_offset`。
- request cancellation 的通用方法。
- `debug.cancel` 已支持取消仍处于运行状态的 `debug.run_to` operation；`script.cancel` 与 `script.abort`
  共享脚本中断路径；其他已完成或不可取消 operation 返回明确错误。
- operation status 查询。
- 并发操作冲突错误。
- 事件过滤和事件确认。
- 连接断开后的 operation 恢复策略。
- backpressure 和输出速率限制。
- capability version，而不只是 method 名称列表；`session.get` 现在返回统一的
  `server_capability_versions` 与 `capability_schema_version`。

协议应继续采用 JSON-RPC 的 request/response/notification 分离，并借鉴 GDB/MI 对 token 和异步 stop event 的处理方式。GDB/MI 的设计目标就是把 debugger 作为更大系统中的一个组件。[GDB/MI 参考](https://www.sourceware.org/gdb/current/onlinedocs/gdb.html/GDB_002fMI.html)

### 6.3 安全

公网或非 loopback 使用前仍建议补齐：

- WSS/TLS。
- token 文件权限和轮换。
- 控制权限与读取权限分离。
- 更细粒度的租户配额。
- `memory.write`、`memory.write_many`、`process.terminate`、patch 和 plugin 操作均要求
  control 权限；内存写入、进程终止、patch 和 plugin.command_execute 还要求显式 `confirm=true`。
- 审计轮转、集中收集和长期保留策略。
- 禁止 URL query 携带长期 token。

当前 daemon 已提供基础资源保护：`--server-max-clients` 限制并发 WebSocket
连接数，`--server-max-queued-bytes` 限制每个连接的待发送队列；超过限制的新
连接或慢客户端会被明确关闭，避免无界积压。supervisor 级配额仍属于后续工作。

request 级保护现已提供：`--server-max-requests-per-second` 按连接限制请求
速率（默认 `0` 表示关闭），`--server-audit-file` 以 JSONL 记录时间、连接、
方法、请求 ID、访问级别和处理阶段，不记录 token 或 params。

## 7. P2：多会话和后端扩展

### 7.1 Supervisor

由于 x64dbg debugger state 具有 process-global 特征，多 session 不应直接在一个进程内共享全局变量。建议增加：

```text
Agent
  ↓
Supervisor
  ├── x32dbg-cli daemon / session A
  ├── x64dbg-cli daemon / session B
  └── x64dbg-cli daemon / session C
```

Supervisor 负责：

- daemon 创建和回收。
- session ID 到进程的映射。
- 崩溃重启。
- 资源配额。
- 日志和审计隔离。

当前已提供最小 Supervisor 实现：`x64dbg-supervisor.exe`/`x32dbg-supervisor.exe`
通过 `session.create` 为每个会话启动独立 CLI 子进程，通过
`supervisor_session_id` 转发调试 RPC，并提供 `session.list` 和子进程回收。
Supervisor 已支持多个客户端通过 `supervisor_session_id` 共享同一 session，
并在请求路由表中按客户端和 request ID 区分响应；同时具备客户端数和 4 MiB
消息上限。子 daemon 异常退出时最多自动重启 3 次，并发布
`event.supervisor_child_restarting`/`event.supervisor_child_failed`；审计文件支持
可配置大小轮转（保留 `.1` 文件），后续再增加集中式审计收集。

### 7.2 Debug backend abstraction

长期可以抽象统一的 `DebugBackend`：

```text
Agent Protocol
  ├── x64dbg backend       用户态逆向
  ├── DbgEng backend       WinDbg/CDB、Dump、TTD、Kernel
  └── future backend       其他调试器或虚拟化调试器
```

这不是当前 MVP 的必需改动。第一阶段应保持 x64dbg 专用实现稳定，等 typed API 和事件模型成熟后再抽象 backend。

## 8. 不应 CLI 化的 GUI 能力

以下能力只需在 headless 下安全忽略或返回 capability error：

- QWidget 创建、销毁和布局。
- 菜单、快捷键、主题和窗口焦点。
- 表格 repaint 和视图刷新。
- 用户选择对话框。
- GUI 最近文件列表。
- 只影响可视化位置的 selection。

如果插件依赖这些能力，headless 应返回明确的 `gui_capability_unavailable`，禁止静默成功。

## 9. 实施阶段

### Phase 1：Typed launch 和 breakpoint

- 定义 launch schema 和状态转换。
- 实现完整 breakpoint model。
- 增加 restart、exception handling 和 run-to-user-code。
- 为每个 control method 增加 operation completion test。

验收：Agent 不需要拼接 breakpoint 字符串即可完成常见断点探索流程。

### Phase 2：Script、plugin 和 inspection

- 脚本生命周期 API。
- `script.abort` 已提供运行中脚本的显式终止入口；`plugin.list` 已提供插件清单及注册命令。
- `plugin.capabilities` 和 `plugin.command_execute` 已实现，并保留 control 权限校验。
- 搜索、Patch、PE、SEH、handles 和 annotations API。
- `handles.list` 已接入原生句柄枚举，支持分页并尽力返回句柄名称和类型。
- `patch.list` 已接入原生 patch 枚举，支持分页返回地址、模块及旧/新字节。
- `patch.apply`/`patch.restore` 已接入原生 patch 管理器，支持记录旧字节并恢复。
- `annotations.get`/`annotations.set` 已接入模块、标签、注释、书签和函数范围等常用标注信息。
- `connections.list` 已接入 TCP 连接枚举；`seh.list` 已接入当前线程 SEH 链查询，均支持分页。
- 内存断点命中事件已结构化输出访问类型、实际访问地址、页基址、页大小和配置访问权限，
  并支持与 typed breakpoint ID 做范围关联；硬件断点事件同样输出 DR6 slot 详情。
- `modules.pe` 已接入原生模块 PE 头解析，返回机器类型、入口点、镜像大小、对齐参数和时间戳。
- `windows.list` 与 `heaps.list` 已接入原生窗口/堆枚举，支持分页返回结构化信息。
- 所有大型结果支持分页。

验收：Agent 可以完成“定位 API → 设置条件断点 → 运行 → 读取上下文 → 修改/保存”的闭环。

### Phase 3：Batch CLI 和安全

- 补充通用 batch 取消，并将等待条件扩展为可组合事件过滤。
- 通用 cancellation 和 operation status。
- WSS/TLS 已支持 `--server-cert` 与 `--server-key`；非 loopback 监听无 token/TLS 时启动前拒绝。
- 基础连接配额和发送背压已支持：`--server-max-clients` 与
  `--server-max-queued-bytes`；超限连接会收到明确 close reason。
- request 级限流和本地 JSONL 审计已支持：`--server-max-requests-per-second`
  与 `--server-audit-file`。
- supervisor 级配额、按客户端请求限流、session 配额、审计轮转和子 daemon 审计摘要
  集中收集已支持；后续可增加远程日志汇聚和更细粒度租户策略。

验收：CI 可以在无交互环境中稳定执行脚本并依据退出码判断结果。

### Phase 4：Supervisor 和 backend

- 多 daemon supervisor 已提供：独立子进程、端口分配、session.create/list、
  JSON-RPC 转发、多客户端共享和鉴权。
- session 隔离和崩溃恢复已支持；单个 child 最多自动重启 3 次。
- 抽象 `DebugBackend`。
- 评估 DbgEng/WinDbg backend。

验收：多个 Agent session 可以并行运行，单个目标或 daemon 崩溃不影响其他 session。

## 10. 文件和模块规划

| 文件/模块 | 责任 |
|-----------|------|
| `src/headless/agent_server.*` | WebSocket、JSON-RPC、认证和连接生命周期 |
| `src/headless/cli_lifecycle.*` | session/debugger 状态和 generation |
| `src/headless/cli_output.*` | text/JSONL 输出和序列号 |
| `src/headless/cli_options.*` | CLI 参数与退出策略 |
| `src/headless/cli_scheduler.*` | operation queue、完成和取消 |
| `src/headless/cli_breakpoints.*` | typed breakpoint schema 和 command adapter |
| `src/headless/cli_scripts.*` | script/plugin 生命周期 |
| `src/headless/cli_inspection.*` | typed inspection 和分页 |
| `src/headless/cli_protocol.*` | schema、错误码和 capability version |
| `src/agent/supervisor.*` | 多 daemon 管理，后续阶段引入 |

拆分时应保持 debugger API 访问集中在 owner thread，不能让 WebSocket callback 直接访问 debugger global state。

## 11. 测试计划

| 测试 | 验证点 |
|------|--------|
| launch matrix | program、args、working_dir、user_dir、architecture 和初始断点 |
| breakpoint matrix | software、hardware、memory、DLL、exception、condition 和 hit count |
| execution matrix | continue、pause、step、restart、exception handling、cancel |
| inspection pagination | memory、search、modules、threads、symbols 和大响应 |
| script lifecycle | completed、yielded、failed、cancelled 和 plugin unload |
| event ordering | operation_id、event_seq、断线补取和重复连接 |
| batch CLI | command、script、timeout、stdin EOF 和退出码 |
| security | token、readonly、TLS、权限边界和审计 |
| x86/x64 | 目标匹配、运行时 DLL、用户目录和协议一致性 |
| supervisor | 并行 session、崩溃重启和资源隔离 |

每个 typed API 至少应有：成功、参数错误、错误状态、目标退出、超时和取消六类测试。

## 12. 完成标准

下一阶段不以“方法数量”作为唯一完成标准，而以 Agent 是否可以不解析 GUI 文本完成稳定闭环作为标准：

1. 可以结构化启动或附加目标。
2. 可以创建、更新和等待多种断点。
3. 可以执行、取消并确认控制操作完成。
4. 可以读取完整的调试上下文和逆向数据。
5. 可以运行和取消脚本，并获得明确结果。
6. 大结果不会破坏 JSON-RPC connection。
7. 断线、目标退出和 daemon 崩溃有可恢复或可诊断语义。
8. batch CLI 和 Agent API 的退出码、错误码和事件语义一致。
9. GUI、x86、x64 和已有 debugger command 行为不回归。

## 13. 参考产品

- [Microsoft CDB](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/debugging-a-user-mode-process-using-cdb)：参考命令行启动、附加、脚本和远程调试。
- [GDB/MI](https://www.sourceware.org/gdb/current/onlinedocs/gdb.html/GDB_002fMI.html)：参考机器可读结果、token 和异步事件。
- [LLDB](https://lldb.llvm.org/)：参考可嵌入 API 和脚本能力。
- [Binary Ninja Debugger](https://docs.binary.ninja/guide/debugger/index.html)：参考 Debug Adapter、多后端和 headless 自动化。
- [x64dbg feature set](https://help.x64dbg.com/en/latest/introduction/Feature-set.html)：确定现有 x64dbg 原生能力和命令映射边界。
