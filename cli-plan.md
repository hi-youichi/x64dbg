# x64dbg CLI 开发计划

> **状态**: Draft / 待评审
> **相关代码**: `src/headless/headless.cpp`、`src/dbg/x64dbg.cpp`、`src/bridge/bridgemain.cpp`
> **交叉参考**: [script-plan.md](./script-plan.md)、[Commandline.md](./docs/introduction/Commandline.md)

---

## 1. 背景与问题

x64dbg 的调试核心已经通过 `dbg.dll` 独立出来，并通过 Bridge 与 GUI 交互。仓库中也已经存在 `headless` target：它使用标准输入接收 x64dbg 命令，将日志输出到标准输出，并实现了 Ctrl+C、插件加载、脚本语言注册和部分 GUI 状态适配。

当前 headless 前端更接近内部测试工具，还不是稳定的 CLI 产品，主要问题如下：

1. 命令行接口仍以内部 `-c`、`-cf`、`-pid` 参数为主，缺少清晰的批处理和交互模式定义。
2. `-c` 和脚本命令通过异步命令队列提交，调用方无法准确判断命令何时完成。
3. 输出直接通过 `printf` 写入 stdout，HTML 日志、状态消息和错误消息没有统一的机器可读格式。
4. `run`、断点命中、进程退出、detach 和 CLI 退出之间缺少明确的生命周期协议。
5. 当前 headless GUI adapter 只实现了部分 GUI 消息，插件或命令依赖 GUI 行为时可能得到 `[TODO]` 或静默失败。

本计划的目标是把现有 headless 前端演进为正式 CLI，同时最大程度复用现有命令系统、插件系统、脚本系统和 Bridge API。

## 2. 目标与非目标

### 2.1 目标

- 提供 `x64dbg-cli.exe` 和 `x32dbg-cli.exe` 两个架构对应的 CLI 程序。
- 兼容现有 x64dbg debugger command，优先支持原生命令透传。
- 支持交互模式、一次性命令模式和脚本批处理模式。
- 提供人类可读的 text 输出和稳定的 JSONL 输出。
- 提供可预测的退出码、超时和 Ctrl+C 行为。
- 保持现有 GUI 程序、插件 ABI 和调试核心接口不变。
- 为 CI、自动化逆向分析和测试脚本提供稳定入口。

### 2.2 非目标

- 第一阶段不重写 debugger command parser。
- 第一阶段不设计独立于 x64dbg command 的完整调试协议。
- 第一阶段不要求所有 GUI command 都在 headless 模式下实现等价功能。
- 第一阶段不改变现有 GUI 程序的启动参数和行为。
- 不允许 CLI 绕过 Bridge 直接依赖大量 `dbg` 内部全局变量。

## 3. 设计决策

| 维度 | 决定 | 说明 |
|------|------|------|
| 调试核心 | 复用现有 `dbg.dll` | 避免复制命令注册、插件加载和调试事件逻辑 |
| 前端 | 从现有 `headless` 演进 | 现有代码已经具备 console GUI adapter 和命令循环 |
| 命令协议 | 原生命令优先 | `bp`、`run`、`eval`、`disasm` 等命令保持兼容 |
| 交互传输 | stdin/stdout | 适合 PowerShell、CI 和父进程管道控制 |
| 机器输出 | JSONL | 每条事件一行，便于流式处理和故障恢复 |
| 命令执行 | 统一串行调度 | 输入线程不直接操作调试核心，避免线程竞态 |
| 配置目录 | 复用 `-userdir` | 保持与 GUI 和现有 Bridge 初始化逻辑一致 |
| 架构选择 | 由二进制决定 | `x64dbg-cli.exe` 调试 x64，`x32dbg-cli.exe` 调试 x86 |

## 4. 用户接口

### 4.1 启动形式

```powershell
# 交互模式
x64dbg-cli.exe

# 启动目标并执行命令
x64dbg-cli.exe sample.exe -c "bp main; run"

# 启动目标并执行脚本
x64dbg-cli.exe sample.exe -cf analysis.txt

# 附加进程
x64dbg-cli.exe -pid 1234

# 指定被调试进程参数和工作目录
x64dbg-cli.exe sample.exe --args "-input sample.bin" --cwd C:\work
```

### 4.2 参数

第一阶段兼容已有参数，并增加 CLI 友好的长参数：

| 参数 | 说明 | 阶段 |
|------|------|------|
| `-pid` / `--pid` | 附加到进程 | 已有 / 稳定化 |
| `-c` / `--command` | 启动时执行命令，可重复 | 已有 / 稳定化 |
| `-cf` / `--script` | 执行命令脚本 | 已有 / 稳定化 |
| `-workingDir` / `--cwd` | 设置目标进程工作目录 | 已有 / 稳定化 |
| `--args` | 设置目标进程参数 | 新增 |
| `-plugin` / `--plugin` | 预加载插件，可重复 | 已有 / 稳定化 |
| `-userdir` / `--userdir` | 指定用户目录 | 已有 / 稳定化 |
| `--format text\|jsonl` | 选择输出格式 | 新增 |
| `--timeout <ms>` | 设置批处理超时 | 新增 |
| `--detach-on-exit` | 目标进程退出后自动结束 CLI | 新增 |
| `--kill-on-exit` | CLI 退出时停止目标进程 | 新增 |
| `--help` | 输出 CLI 帮助 | 稳定化 |

### 4.3 交互命令

原生命令直接透传；CLI 仅保留少量 frontend command：

```text
exit       退出 CLI
quit       exit 的别名
state      输出当前调试状态
langs      输出已注册脚本语言
format     查看或切换输出格式
help       输出 CLI 帮助
```

后续可增加高层 alias，但 alias 必须转换为现有 debugger command，不应形成第二套调试语义：

```text
open <file>
attach <pid>
continue
evaluate <expression>
breakpoint add <expression>
```

## 5. 架构设计

```text
CLI frontend
 ├── ArgumentParser
 ├── InputReader
 ├── CommandScheduler
 ├── LifecycleController
 └── OutputSink
       ├── TextSink
       └── JsonlSink
              │
              ▼
       headless GUI adapter
              │
              ▼
            Bridge
              │
              ▼
           dbg.dll
```

### 5.1 InputReader

负责读取 stdin、启动参数和脚本文件，将输入转换为统一的 `CliCommand`。输入线程只解析和排队，不直接调用 `DbgCmdExecDirect`。

### 5.2 CommandScheduler

负责保证调试命令按顺序执行，并为每条命令提供完成结果：

```cpp
struct CliCommandResult
{
    bool success;
    int errorCode;
    std::string message;
};
```

普通查询命令可以同步执行；`run`、`pause`、`step` 等会等待调试事件的命令必须通过调试状态事件完成，而不能只等待 `DbgCmdExec` 返回。

### 5.3 LifecycleController

统一管理以下状态：

```text
Starting
Idle
Launching
Running
Paused
Exited
Detached
Stopping
Failed
```

状态转换来源必须是 debugger event 和 `GUI_SET_DEBUG_STATE`，不能只根据输入命令名称推断。需要特别区分：

- 命令提交成功
- 命令执行完成
- debuggee 进入 Running
- debuggee 停止或命中断点
- debuggee 退出
- CLI 自身退出

这与 [script-plan.md](./script-plan.md) 中关于真实 session lifecycle 和异步 yield 的设计保持一致。

### 5.4 OutputSink

当前 `GUI_ADD_MSG_TO_LOG` 和 `GUI_ADD_MSG_TO_LOG_HTML` 都进入 stdout。正式 CLI 应在 headless adapter 内转换为统一事件：

```cpp
struct CliEvent
{
    std::string type;       // log, state, breakpoint, error, result, exit
    std::string message;
    std::string command;
    std::string state;
};
```

text 模式输出简洁文本；JSONL 模式保证每个事件一行、UTF-8 编码，并将 HTML 日志转成纯文本或保留 `format: html` 字段。

示例：

```json
{"type":"state","state":"Paused"}
{"type":"log","message":"Breakpoint hit at kernel32!CreateFileW"}
{"type":"result","command":"eval rip","value":"0x7ff812341234"}
{"type":"exit","code":0}
```

## 6. 执行语义

### 6.1 启动命令

现有 `-c` 的实现通过 `DbgCmdExec` 异步提交命令。需要增加启动 barrier：

1. 初始化 Bridge 和 debugger。
2. 加载目标、插件和脚本。
3. 按参数顺序提交命令。
4. 等待每个命令对应的完成条件。
5. 进入交互模式，或者根据 `--detach-on-exit` 和脚本结果结束。

### 6.2 脚本模式

脚本模式必须区分：

- 脚本解析失败
- 普通命令失败
- debug event 导致的临时 yield
- 用户取消
- debugger shutdown

临时 yield 不能被报告成脚本失败；这部分复用并遵循 [script-plan.md](./script-plan.md) 的 interrupt reason 模型。

### 6.3 Ctrl+C

第一次 Ctrl+C：请求 pause 或停止当前等待操作。

第二次 Ctrl+C：请求结束 CLI，并按照 `--kill-on-exit` 或默认 detach/stop 策略清理 debuggee。

处理过程必须保证：

- 不在线程控制回调中直接调用复杂 debugger API。
- 取消请求通过 `CommandScheduler` 传递。
- `DbgExit()` 只调用一次。

## 7. 退出码

| 退出码 | 含义 |
|-------:|------|
| `0` | 正常结束 |
| `1` | 参数、命令或脚本错误 |
| `2` | Bridge/debugger 初始化失败 |
| `3` | 启动或附加目标失败 |
| `4` | 超时 |
| `5` | 未处理异常或 CLI 内部错误 |
| `6` | 用户取消 |

当前实现的退出码由 `CliExitCode` 集中定义：普通命令失败为 `1`，Bridge/debugger 初始化失败为 `2`，`init`/`attach` 目标失败为 `3`，内部 Agent Server 启动失败为 `5`，Ctrl+C/系统取消为 `6`。JSON-RPC 的 `debug.wait_for` 超时和取消是请求级结果，不改变长期运行 daemon 的进程退出码。

## 8. 实现阶段

### Phase 1: 稳定现有 headless

目标：让现有 headless 成为可重复运行的批处理入口。

- 抽取 `InputReader`、`CommandScheduler` 和 `OutputSink`。
- 统一 stdin、`-c`、`-cf` 的命令提交路径。
- 修复异步启动命令缺少完成等待的问题。
- 明确 stdin EOF、`exit` 和 Ctrl+C 行为。
- 增加初始化失败、命令失败和目标启动失败的退出码。

验收：可以从 PowerShell 或 CI 稳定执行一个目标程序、设置断点、运行脚本并获得正确退出码。

### Phase 2: 正式 CLI target

目标：将内部 `headless` target 整理为正式产物。

- 产出 `x64dbg-cli.exe` / `x32dbg-cli.exe`。
- 增加 `--command`、`--script`、`--args`、`--cwd`、`--format`、`--timeout`。
- 完善 `--help` 和参数错误提示。
- 保持旧参数兼容，并在帮助文本中标注兼容别名。
- 将 CLI 专用 frontend command 与 debugger command 分离。

验收：GUI 构建和 CLI 构建可以同时生成，且 CLI 不加载 Qt Widgets。

### Phase 3: JSONL 与生命周期事件

目标：支持自动化工具可靠消费调试事件。

- 实现 `TextSink` 和 `JsonlSink`。
- 输出 state、log、breakpoint、exception、module、result、error、exit 事件。
- 建立 `LifecycleController` 状态机。
- 为 `run`、pause、step、进程退出和 detach 增加等待条件。

验收：外部脚本可以只依赖 JSONL 事件判断断点命中和进程退出，不需要解析自然语言日志。

### Phase 4: 插件与高级自动化

目标：提高与现有生态的兼容性。

- 梳理插件使用的 GUI 消息。
- 为常见无界面操作补充 headless 行为。
- 增加插件注册命令和插件产生事件的输出规范。
- 增加超时、取消、detach/kill 策略。
- 已落地 WebSocket + JSON-RPC 2.0 Agent Server，支持长期保持 debug session、断线重连、事件补取、认证和消息大小限制。
- 已增加服务端 `debug.wait_for`/`debug.wait_cancel`、按连接事件订阅及 token-file/只读 capability，支持按事件、事件序号、operation、kind 和地址等待、超时、取消、实时过滤与权限隔离；后续继续补充多 session。

## 9. 改动文件清单

| 文件 | 改动类型 | 说明 |
|------|----------|------|
| `src/headless/headless.cpp` | 重构 | CLI 主循环、GUI adapter、生命周期和输出接入 |
| `src/headless/cli_input.*` | 新增 | stdin、参数和脚本输入抽象 |
| `src/headless/cli_scheduler.*` | 新增 | 命令串行调度与完成等待 |
| `src/headless/cli_output.*` | 新增 | text/JSONL 输出 sink |
| `src/headless/cli_lifecycle.*` | 新增 | debug session 状态机 |
| `src/headless/agent_server.*` | 新增 | WebSocket、JSON-RPC、session 和事件服务 |
| `demo/agent_client.py` | 新增 | Agent 协议回归客户端 |
| `demo/dns_demo.c` | 新增 | C DNS 调试目标 |
| `src/dbg/x64dbg.cpp` | 修改 | 启动参数兼容、命令完成通知和测试模式适配 |
| `src/bridge/bridgemain.h` | 谨慎修改 | 仅在现有 Bridge API 不足时增加事件接口 |
| `src/bridge/bridgemain.cpp` | 谨慎修改 | 转发 CLI 所需的生命周期或输出事件 |
| `CMakeLists.txt` | 修改 | 正式 CLI target、输出文件名和安装依赖 |
| `src/tests/` | 新增/修改 | CLI 端到端测试与退出码测试 |
| `docs/introduction/Commandline.md` | 修改 | CLI 参数和批处理模式文档 |

`dbg.dll` 和 Bridge 的 ABI 不应因 CLI 需求重构；新增能力通过现有 Bridge 和 GUI 消息适配，避免把 WebSocket 依赖扩散到调试引擎。

当前 Agent Server MVP 已完成的协议范围包括：

- session：`get`、`authenticate`、`launch`、`attach`、`reconnect`、`events_since`、`close`；
- inspection：`process.info`、`registers.read`、`memory.read/write/map`、`modules.list`、`threads.list`、`stack.read`、`disassemble`、`symbols.lookup`、`evaluate`；
- lifecycle：`process.terminate`、`process.detach`（要求 `confirm=true`）；
- control：`continue`、`pause`、`step_into`、`step_over`、`step_out`、`run_to`、`execute_command`；
- wait：`debug.wait_for`、`debug.wait_cancel`（服务端事件过滤等待、超时和取消）；
- subscriptions：`events.subscribe`、`events.unsubscribe`（按连接实时事件过滤）；
- breakpoint：`list`、`set`、`remove`；
- events：状态变化、初始断点、断点命中、异常、线程/模块/断点变化、命令完成、debugger error、日志输出、进程退出、进程 detach 和连接断开。

## 10. 测试计划

| 测试 | 验证点 |
|------|--------|
| `--help` | 帮助输出、非法参数和退出码 |
| 启动 PE | `sample.exe` 可以启动并进入调试状态 |
| `-pid` | 可以附加到已有进程 |
| `--args` / `--cwd` | 目标参数和工作目录正确传递 |
| `-c` 多命令 | 命令顺序和完成等待正确 |
| `-cf` | 脚本执行完成后返回正确结果 |
| 断点脚本 | `run` 被断点打断时不会误报 script failure |
| JSONL | 每行是合法 JSON，事件顺序稳定 |
| stdout/stderr | 正常事件与错误信息不会互相污染 |
| Ctrl+C | 第一次取消等待，第二次安全退出 |
| 目标正常退出 | 根据策略自动结束或继续交互 |
| detach | CLI 退出后目标进程按预期继续运行 |
| plugin | 常见命令型插件在 CLI 中可以加载和执行 |
| x32/x64 | 两种架构分别构建并调试匹配目标 |
| 重复退出 | `DbgExit()`、输出 sink 和临时文件不会重复清理 |

## 11. 风险与处理

| 风险 | 影响 | 处理方式 |
|------|------|----------|
| debugger command 异步执行 | 批处理结果不确定 | 增加 command completion/lifecycle barrier |
| GUI 消息不完整 | 插件或 GUI command 失败 | 分级实现消息；未支持消息产生明确事件 |
| 日志内容包含 HTML | JSON 消费者难以处理 | OutputSink 统一转义并提供纯文本字段 |
| 脚本 yield 与 abort 混淆 | 脚本误报失败 | 使用独立 interrupt reason，遵循 `script-plan.md` |
| 插件依赖窗口句柄 | headless 行为不兼容 | 明确 headless capability，必要时返回可识别错误 |
| 退出阶段线程仍在运行 | 崩溃或死锁 | 统一 shutdown owner，保证 scheduler 和 command thread 先停止 |

## 12. 完成标准

CLI 具备以下能力时可认为第一版完成：

1. 可以通过命令行启动或附加目标。
2. 可以执行现有 debugger command 和脚本。
3. 可以稳定等待断点、暂停和进程退出事件。
4. text 和 JSONL 输出都具备明确语义。
5. 错误、超时、取消和正常退出具有不同退出码。
6. GUI 构建、x64 构建和 x86 构建均不回归。
7. 至少有一组 CI 可运行的 CLI 端到端测试。

第一版的核心原则是：CLI 只负责输入、调度、事件输出和生命周期控制；调试语义继续由现有 x64dbg command system 和 `dbg.dll` 提供。

## 13. 详细代码方案

本节将前面的架构收敛为可以直接拆分 issue 和提交的代码方案。第一版优先改造现有 `src/headless/headless.cpp`，确认行为稳定后再拆分文件；不要在第一步同时重构 Bridge、command parser 和 debugger lifecycle。

### 13.1 `CliHost` 生命周期

新增一个拥有 CLI 全部运行状态的对象，避免当前文件级全局变量继续增长：

```cpp
class CliHost
{
public:
    int run(int argc, char** argv);
    void requestShutdown(CliShutdownReason reason);
    void requestCancel();

private:
    CliOptions options;
    CliOutput output;
    CliLifecycle lifecycle;
    CliCommandQueue commands;
    std::thread inputThread;
    std::atomic<bool> shutdownRequested{false};
    std::atomic<bool> exitReported{false};
    std::once_flag exitOnce;
};
```

`_gui_guiinit()` 只负责调用 `CliHost::run()`；`_gui_sendmessage()` 不直接拥有生命周期逻辑，而是转发到当前 `CliHost`。这样可以继续满足 Bridge 所需的三个导出函数：

```cpp
extern "C" __declspec(dllexport) int _gui_guiinit(int argc, char* argv[]);
extern "C" __declspec(dllexport) void* _gui_sendmessage(GUIMSG type, void* param1, void* param2);
extern "C" __declspec(dllexport) const char* _gui_translate_text(const char* source);
```

### 13.2 参数解析

不要在 `headless.cpp` 中重新实现 debugger 参数解析。`src/dbg/x64dbg.cpp` 已经在 `DbgInit` 阶段解析真实进程命令行，因此 CLI 参数应分成两类：

1. **Host 参数**：由 `headless` 解析，例如 `--format`、`--timeout`、`--detach-on-exit`。
2. **Debugger 参数**：继续由 `x64dbg.cpp` 解析，例如 `-c`、`-cf`、`-pid`、`-plugin`。

建议新增 `src/headless/cli_options.h`：

```cpp
enum class CliOutputFormat
{
    Text,
    Jsonl,
};

enum class CliExitPolicy
{
    Interactive,
    DetachOnExit,
    KillOnExit,
};

struct CliOptions
{
    CliOutputFormat format = CliOutputFormat::Text;
    CliExitPolicy exitPolicy = CliExitPolicy::Interactive;
    uint32_t timeoutMs = INFINITE;
    bool commandLineMode = false;
    bool showHelp = false;
};
```

Host 参数解析必须支持 `--` 终止 host 参数解析，后面的内容作为目标程序参数或原样传给 debugger。参数错误在调用 `BridgeInit` 前处理，并返回 `2`，避免初始化 DLL 后才发现参数错误。

### 13.3 输入模型

所有输入源统一转成 `CliRequest`：

```cpp
enum class CliRequestKind
{
    DebuggerCommand,
    FrontendCommand,
    Shutdown,
};

struct CliRequest
{
    uint64_t id = 0;
    CliRequestKind kind;
    std::string text;
    bool waitForCompletion = true;
    std::shared_ptr<std::promise<CliCommandResult>> completion;
};
```

输入来源和处理规则：

| 来源 | 线程 | 行为 |
|------|------|------|
| `-c` / `--command` | 初始化线程 | 按参数出现顺序生成 request |
| `-cf` / `--script` | 初始化线程 | 交给现有 script engine；每个脚本作为一个 lifecycle operation |
| stdin | input thread | 一行一个 request，空行忽略 |
| `exit` / `quit` | input thread | 生成 `Shutdown` request |
| Ctrl+C | Windows handler | 只设置 atomic 标志并投递取消 request |

输入线程禁止直接调用 `DbgCmdExec`、`DbgCmdExecDirect` 或 `DbgExit`。这些操作必须在 host 的 owner 线程执行。

### 13.4 命令调度

保留现有 `moodycamel::BlockingConcurrentQueue`，但把 `std::function<bool()>` 替换为明确的 request：

```cpp
class CliCommandQueue
{
public:
    void push(CliRequest request);
    bool pop(CliRequest& request);
    void close();

private:
    moodycamel::BlockingConcurrentQueue<CliRequest> queue;
};
```

主线程循环改为：

```cpp
while(!host.shutdownRequested())
{
    CliRequest request;
    if(!commands.pop(request))
        break;

    auto result = executeRequest(request);
    output.emitCommandResult(request, result);
    if(request.completion)
        request.completion->set_value(result);
}
```

`executeRequest()` 的分派规则：

```cpp
CliCommandResult CliHost::executeRequest(const CliRequest& request)
{
    if(request.kind == CliRequestKind::FrontendCommand)
        return executeFrontendCommand(request.text);
    if(request.kind == CliRequestKind::Shutdown)
    {
        requestShutdown(CliShutdownReason::User);
        return CliCommandResult::success();
    }

    return executeDebuggerCommand(request.text, request.waitForCompletion);
}
```

### 13.5 Debugger command 的执行策略

不能简单把所有命令替换成 `DbgCmdExecDirect`。现有 API 的语义不同：

- `DbgCmdExec`：提交到 debugger command queue 后立即返回。
- `DbgCmdExecDirect`：在调用线程同步执行 command callback。

建议分三类处理：

#### A. 查询/配置命令

例如表达式、断点配置、标签和注释操作，使用 `DbgCmdExecDirect`：

```cpp
auto ok = DbgCmdExecDirect(request.text.c_str());
return ok ? CliCommandResult::success()
          : CliCommandResult::commandFailure(request.text);
```

#### B. 调试控制命令

例如 `run`、`pause`、`step`、`detach`，使用异步提交加状态等待：

```cpp
auto before = lifecycle.snapshot();
if(!DbgCmdExec(request.text.c_str()))
    return CliCommandResult::submitFailure(request.text);

auto condition = lifecycle.conditionFor(request.text, before);
if(!lifecycle.waitFor(condition, options.timeoutMs))
    return CliCommandResult::timeout(request.text);

return lifecycle.commandResult(request.text);
```

第一版可以先维护一个明确的小集合：`run`, `pause`, `stop`, `detach`, `sti`, `stepout`, `next`。不允许使用模糊的字符串前缀匹配扩张集合；新增控制命令必须同时增加单元测试。

#### C. 脚本命令

脚本通过现有 `scriptexec` / `scriptcmd` 进入 engine，但 CLI 必须等待脚本终态事件。不能把“命令已经提交”当成“脚本已经完成”。脚本 yield、debug event 和真实 abort 的区分遵循 [script-plan.md](./script-plan.md)。

如果第一阶段无法可靠获得脚本完成事件，`--script` 模式应明确标记为实验能力，并禁止据此返回成功退出码。

### 13.6 生命周期状态机

新增 `src/headless/cli_lifecycle.h/.cpp`：

```cpp
enum class CliState
{
    Starting,
    Initialized,
    Launching,
    Running,
    Paused,
    Stopped,
    Detached,
    Failed,
    ShuttingDown,
};

struct CliStateEvent
{
    CliState state;
    DBGSTATE debuggerState;
    DWORD processId = 0;
    DWORD threadId = 0;
    uint32_t exceptionCode = 0;
};
```

headless adapter 收到 `GUI_SET_DEBUG_STATE` 时，只做两件事：

1. 将 `DBGSTATE` 转成 `CliStateEvent`，投递给 `CliLifecycle`。
2. 将事件交给 `OutputSink`。

不得在 `_gui_sendmessage()` 中直接等待 condition variable 或执行 `DbgCmdExec`，否则可能在 debugger callback 内形成死锁。

状态转换建议：

```text
Starting   -> Initialized   : DbgInitBlocking 成功
Initialized-> Launching     : 收到 init/attach 的启动事件
Launching  -> Running       : GUI_SET_DEBUG_STATE(running)
Launching  -> Paused        : 初始断点或系统断点
Running    -> Paused        : GUI_SET_DEBUG_STATE(paused)
Running    -> Stopped       : GUI_SET_DEBUG_STATE(stopped)
Paused     -> Running       : run/step 命令成功恢复
Paused     -> Detached      : detach 完成
任意状态   -> Failed        : 初始化、命令或异常失败
任意状态   -> ShuttingDown  : 用户退出、Ctrl+C、超时
```

状态机需要保存 `condition_variable` 和递增的 `generation`：每次状态更新递增 generation，等待者以 `(目标状态, 起始 generation)` 判断，避免消费到旧状态。

### 13.7 输出实现

新增 `src/headless/cli_output.h/.cpp`：

```cpp
class CliOutput
{
public:
    explicit CliOutput(CliOutputFormat format);
    void emit(const CliEvent& event);
    void emitLog(const char* text, bool html);
    void emitState(const CliStateEvent& event);
    void emitCommandResult(const CliRequest& request,
                           const CliCommandResult& result);
    void flush();

private:
    std::mutex mutex;
    CliOutputFormat format;
};
```

所有 stdout/stderr 写入集中到 `CliOutput`，禁止新代码直接调用 `printf`。`_gui_sendmessage()` 可能从 debugger 线程触发，因此 `emit()` 必须持锁，JSON 序列化和一行写入必须在同一临界区内完成。

输出规则：

- stdout：正常 log、state、result、exit 事件。
- stderr：参数错误、初始化失败、内部错误和不可恢复的 warning。
- JSONL：每行一个完整 JSON 对象，禁止输出未包装的 banner。
- text：保留当前日志的可读性，但为错误和状态增加固定前缀。

建议 JSON 字段：

```json
{
  "seq": 12,
  "type": "state",
  "state": "paused",
  "pid": 1234,
  "tid": 5678,
  "timestamp": 1720000000000
}
```

`seq` 由 `CliOutput` 递增，保证并发事件在输出层可排序；不要把 Windows thread id 当作事件顺序。

### 13.8 headless GUI message 分层

把当前 `_gui_sendmessage()` 的大 switch 分为三组：

1. **CLI 必须支持**：日志、状态、脚本语言注册、关闭应用、窗口标题、全局/调试器 notes。
2. **CLI 可记录但无需执行**：刷新 GUI、repaint、focus、table update、symbol progress。
3. **CLI 不支持**：需要真实 QWidget、对话框或用户选择的消息。

第二组统一输出 debug-level event 或忽略，不再打印大量 `[TODO]`；第三组返回失败或输出 capability error，禁止静默成功。

`GUI_REGISTER_SCRIPT_LANG` 仍需注册，因为插件和 debugger 初始化可能依赖默认 script language。注册信息必须复制到 CLI-owned 容器，不能保存插件栈上的临时指针：

```cpp
struct RegisteredScriptLanguage
{
    int id;
    std::string name;
    GUISCRIPTEXECUTE execute;
    GUISCRIPTCOMPLETER completeCommand;
};
```

### 13.9 Ctrl+C 和 shutdown

当前 Windows console handler 的安全边界应保留：handler 只设置标志、记录 Ctrl 类型、调用 `CancelSynchronousIo`，不直接执行 debugger API。

建议将 shutdown 统一收敛到一个函数：

```cpp
void CliHost::shutdown(CliShutdownReason reason)
{
    std::call_once(exitOnce, [&]
    {
        lifecycle.transition(CliState::ShuttingDown, reason);
        commands.close();
        stopInputThread();
        applyExitPolicy(options.exitPolicy);
        DbgExit();
        output.emitExit(exitCodeFor(reason));
        output.flush();
    });
}
```

推荐顺序：

1. 设置 `shutdownRequested`。
2. 停止接收新输入。
3. 取消当前等待操作。
4. 根据策略执行 detach 或 stop/kill。
5. 调用一次 `DbgExit()`。
6. 等待 input thread 退出。
7. 关闭输出并发送最终 `exit` 事件。

`DbgExit()` 不能在 input thread、console handler 或 `_gui_sendmessage()` 中直接调用。

### 13.10 CMake 方案

第一阶段继续使用现有 target 名 `headless`，仅修改输出名称，避免影响依赖关系：

```cmake
set(headless_SOURCES
    "src/headless/cli_command.h"
    "src/headless/cli_command.cpp"
    "src/headless/cli_input.h"
    "src/headless/cli_input.cpp"
    "src/headless/cli_lifecycle.h"
    "src/headless/cli_lifecycle.cpp"
    "src/headless/cli_output.h"
    "src/headless/cli_output.cpp"
    "src/headless/headless.cpp"
    ...
)

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set_target_properties(headless PROPERTIES OUTPUT_NAME "x32dbg-cli")
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set_target_properties(headless PROPERTIES OUTPUT_NAME "x64dbg-cli")
endif()
```

`headless` 仍然链接 `bridge`，并依赖 `exe` 以确保运行目录中的 `dbg.dll`、依赖 DLL 和数据文件已经生成。CLI 不应链接 Qt Widgets；如果新增代码需要 Qt 类型，说明依赖边界设计错误。

### 13.11 代码提交顺序

建议拆成以下提交，每个提交都可以单独构建：

1. `headless: introduce cli options and exit codes`
2. `headless: extract thread-safe output sink`
3. `headless: introduce typed command queue`
4. `headless: add lifecycle state machine`
5. `headless: wait for debugger control command completion`
6. `headless: add jsonl output mode`
7. `build: rename headless artifacts to x64dbg-cli and x32dbg-cli`
8. `tests: add cli integration coverage`

每个提交都必须运行 `git diff --check`；涉及 debugger command 或 shutdown 的提交必须运行至少一项 CLI smoke test。

## 14. 关键实现伪代码

### 14.1 `_gui_guiinit`

```cpp
extern "C" __declspec(dllexport) int _gui_guiinit(int argc, char* argv[])
{
    static CliHost host;
    return host.run(argc, argv);
}
```

`host` 必须是进程生命周期对象。Bridge 调用 `_gui_guiinit()` 后不会再次初始化同一个 GUI module，因此不需要支持重复 run；如果未来需要支持测试中的重复初始化，必须先增加显式 `reset()` 和资源所有权设计。

### 14.2 `run()` 主循环

```cpp
int CliHost::run(int argc, char** argv)
{
    if(!parseHostOptions(argc, argv, options))
        return CLI_EXIT_ARGUMENT;

    installConsoleHandler(*this);
    if(const char* error = DbgInitBlocking())
        return failInitialization(error);

    inputThread = std::thread([this] { readInputLoop(); });
    emitReady();

    CliRequest request;
    while(!shutdownRequested && commands.pop(request))
        process(request);

    shutdown(CliShutdownReason::Normal);
    return exitCode;
}
```

现有 `DbgInitBlocking()` 已负责初始化 debugger、注册 commands、解析 `-c/-cf/-pid` 并加载插件。CLI 不应复制这些步骤；CLI host 只负责在其前后补充输入、输出和生命周期控制。

### 14.3 `_gui_sendmessage`

```cpp
extern "C" __declspec(dllexport)
void* _gui_sendmessage(GUIMSG type, void* param1, void* param2)
{
    auto* host = CliHost::instance();
    if(!host)
        return nullptr;

    switch(type)
    {
    case GUI_ADD_MSG_TO_LOG:
        host->output().emitLog((const char*)param1, false);
        return nullptr;
    case GUI_ADD_MSG_TO_LOG_HTML:
        host->output().emitLog((const char*)param1, true);
        return nullptr;
    case GUI_SET_DEBUG_STATE:
        host->lifecycle().onDebuggerState(DBGSTATE(duint(param1)));
        return nullptr;
    case GUI_CLOSE_APPLICATION:
        host->requestShutdown(CliShutdownReason::Debugger);
        return nullptr;
    default:
        return host->handleGuiCapability(type, param1, param2);
    }
}
```

这个函数不能返回指向临时字符串的指针，也不能把 `param1`/`param2` 的裸指针保存到异步队列；如果事件需要延迟处理，必须立即复制内容。

## 15. 实现前需要先解决的问题

以下问题在编码前必须通过小实验或测试确认，否则不能宣称批处理语义稳定：

1. `DbgCmdExecDirect("run")` 在 headless owner thread 中是否会阻塞 GUI message 处理。
2. `GUI_SET_DEBUG_STATE(stopped)` 是否覆盖正常进程退出、stop、detach 三种路径。
3. `scriptexec` 是否有可被 headless 可靠观察的完成事件。
4. debugger callback 中调用 `_gui_sendmessage()` 的线程集合，是否存在递归进入或 shutdown 竞态。
5. 默认插件加载是否会请求对话框、窗口句柄或用户确认。
6. `BridgeSettingFlush()`、notes 保存和 `DbgExit()` 的实际调用顺序是否允许 CLI 输出最终事件。

这些问题应各自形成最小测试，而不是通过增加 sleep 或扩大 timeout 掩盖。

## 16. 新增测试代码建议

建议在 `src/tests/` 增加 host-side 单元测试，并在构建产物可用时增加 process-level integration test。

### 16.1 单元测试

```text
cli_options_help
cli_options_invalid_argument
cli_command_queue_fifo
cli_output_text_is_serialized
cli_output_jsonl_is_one_object_per_line
cli_lifecycle_rejects_invalid_transition
cli_lifecycle_wait_ignores_old_generation
cli_shutdown_is_idempotent
```

### 16.2 进程级测试

每个测试启动 `x64dbg-cli.exe` 或 `x32dbg-cli.exe`，通过 stdin 写入命令并读取 stdout/stderr：

```text
cli_help_exit_code
cli_open_and_exit
cli_breakpoint_and_run
cli_script_success
cli_script_failure
cli_jsonl_validity
cli_timeout
cli_ctrl_c
cli_detach_policy
cli_target_exit
```

测试目标应使用仓库已有的最小测试 executable；不得依赖用户机器上的系统程序、安装路径或当前桌面状态。

## 17. 代码审查检查项

- [x] input thread 不直接访问 debugger API。
- [x] `_gui_sendmessage()` 不执行阻塞等待、不调用 `DbgExit()`。
- [x] stdout/stderr 所有 CLI 会话写入均经过 `CliOutput`。
- [x] JSONL 模式没有 banner、HTML 或未转义换行污染协议。
- [x] 每个异步等待都有 timeout 和取消路径。
- [x] `DbgExit()` 只有一个 owner，并且最多调用一次。
- [x] `GUI_REGISTER_SCRIPT_LANG` 的字符串和 callback 生命周期安全；注销保留稳定 ID 但清除 callback，调用路径受 mutex 保护。
- [x] CLI 构建不链接 Qt Widgets；headless 仅链接 Qt Core/WebSockets，并通过独立部署步骤复制运行时 DLL。
- [x] x86/x64 输出名称、依赖 DLL 和用户目录行为分别验证。
- [x] 命令失败、初始化失败、目标启动失败和用户取消返回不同退出码；Agent 请求超时/取消只结束对应请求，不终止 daemon。
