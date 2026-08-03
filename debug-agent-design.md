# Agent 调试闭环设计

## 目标

为 WebSocket JSON-RPC Agent 提供适合探索式调试的暂停闭环：Agent 发起一次运行操作，等待断点或异常事件，并直接获得可用于下一步决策的调试上下文。

## 当前能力与缺口

现有协议已经提供 `debug.continue`、单步、`debug.run_to`、`debug.wait_for` 以及寄存器、栈、线程和模块查询。主要缺口是：

- 暂停没有稳定的上下文标识，过期请求可能作用于新的暂停状态；
- Agent 需要先等待事件，再发起多个查询才能得到寄存器和当前指令；
- `debug.run_to` 只能表达单一地址/表达式，无法作为统一的自动化调试入口。

## 协议设计

### `debug.run_until`

请求：

```json
{
  "jsonrpc": "2.0",
  "id": 1,
  "method": "debug.run_until",
  "params": {
    "expression": "resolve_hostname",
    "condition": "arg1 == 0",
    "ignore_count": 2,
    "stop_on": ["breakpoint", "exception", "process_exit"]
  }
}
```

`expression` 是 x64dbg 可解析的地址、符号或模块表达式。可选 `condition` 使用 x64dbg 表达式语法，只有条件为真时才报告断点命中。`ignore_count` 由 Agent 管理，前 N 次命中会自动继续，最终命中才发送事件并删除临时断点。当 `stop_on` 包含 `breakpoint` 时必须提供表达式；如果只关注 `exception` 或 `process_exit`，可以省略表达式，服务端直接执行 `run`。带表达式的模式使用临时断点，因此命中后不会污染长期断点配置。请求立即返回 `operation_id`；最终结果通过 `event.breakpoint_hit`、`event.exception` 或 `event.process_exit` 发送。

### 暂停事件

所有由 Agent 可观察的暂停事件包含 `stop_id`。同一个调试会话中每次暂停递增一次：

```json
{
  "method": "event.breakpoint_hit",
  "params": {
    "stop_id": 7,
    "reason": "run_until",
    "thread_id": 1234,
    "address": "0x7ff900001234",
    "registers": {
      "cip": "0x7ff900001234",
      "csp": "0x0000001234fff000",
      "eflags": "0x202"
    }
  }
}
```

### `debug.minidump`

在目标暂停时调用 x64dbg 原生 `minidump` 命令生成包含完整内存、线程、句柄和模块信息的 Windows minidump：

```json
{"method":"debug.minidump","params":{"path":"C:\\temp\\sample.dmp"}}
```

该操作异步返回 `operation_id`，结果通过 `debug.operation_status` 和 `event.command_completed` 查询。运行状态下生成转储会被调试引擎拒绝。

### `debug.exception_dump_policy`

可以让 Agent 在收到异常事件后自动生成转储：

```json
{"method":"debug.exception_dump_policy","params":{"enabled":true,"path":"C:\\temp\\last-exception.dmp"}}
```

可选 `codes` 进一步限制自动转储的异常码；空数组表示不匹配任何异常，省略或
传 `null` 表示匹配全部异常。例如只对访问冲突生成转储：

```json
{"method":"debug.exception_dump_policy","params":{"enabled":true,"codes":["0xC0000005"]}}
```

异常事件仍会完整发布，过滤只影响自动 `minidump` 动作，不会隐藏调试器观察到的异常。

异常发生时服务端发送 `event.exception_dump_scheduled`，随后以匿名异步操作调用 `minidump`；结果仍通过 `event.command_completed` 或 `event.debugger_error` 上报。关闭策略：

```json
{"method":"debug.exception_dump_policy","params":{"enabled":false}}
```

### `debug.context`

在暂停状态下返回当前进程、线程、停止编号和寄存器快照。没有活动调试目标或目标未暂停时返回错误。`stop_id` 用于判断客户端保存的上下文是否仍然有效。

执行控制请求（`continue`、`step_*`、`run_to`、`run_until` 等）可以携带 `stop_id`。服务端发现编号过期时返回 `-32011`，避免多个 Agent 或延迟请求破坏当前调试状态。未携带该字段时保留兼容行为。

`event.exception` 还会携带异常代码、线程、当前指令地址和寄存器快照，Agent 可以直接构造崩溃摘要，而不必在异常事件后立即发起多次查询。

## Agent 使用流程

```text
session.launch
      ↓
debug.run_until
      ↓
event.breakpoint_hit / event.debug_stopped
      ↓
读取事件中的快照，必要时调用 debug.context、stack.read、disassemble
      ↓
分析并执行 step/continue/write 等下一步操作
```

## 一致性规则

1. `stop_id` 只在暂停时生成，进程退出或 detach 后失效。
2. `debug.context` 返回当前 `stop_id`；客户端发现与事件中的编号不一致时必须重新读取上下文。
3. `operation_id` 表示运行操作，`stop_id` 表示暂停状态，两者不能混用。
4. 该版本的 `stop_on` 用于声明 Agent 关注的停止原因；表达式仍是必需的停止条件。异常和进程退出继续通过既有事件上报。
5. 生产环境仍需补充条件断点、异常过滤、崩溃转储和多客户端控制锁。

## 多客户端控制权

同一调试会话允许多个客户端订阅事件和读取状态，但执行类操作由单一控制者串行化：

- 首个控制请求会自动取得控制权，兼容单 Agent 使用；
- `debug.control_acquire` 显式取得控制权；
- `debug.control_release` 释放控制权；
- `debug.control_status` 查询占用者；
- 其他客户端执行控制请求返回 `-32012`；
- 控制者断开后自动释放，并广播 `event.control_owner_changed`。

## 验证标准

- `debug.run_until` 能返回可查询的 `operation_id`；
- 命中后事件含 `stop_id`、线程、地址和寄存器快照；
- `debug.context` 能返回相同 `stop_id`；
- 无调试目标时 `debug.context` 明确失败；
- x64/x86 headless target 均能通过编译。
