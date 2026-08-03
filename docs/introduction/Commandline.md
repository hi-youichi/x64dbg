# Command line

x64dbg supports the following command line:

- 1 argument: `x64dbg filename.exe` will debug `filename.exe`.
- 2 arguments: `x64dbg -p PID` will attach to the process with `PID` PID.
- 2 arguments: `x64dbg filename.exe cmdline` will debug `filename.exe` with `cmdline` as command line.
- 3 arguments: `x64dbg filename.exe cmdline currentdir` will debug `filename.exe` with `cmdline` as command line and `currentdir` as current directory.

## Headless CLI

The build also provides `x64dbg-cli.exe` and `x32dbg-cli.exe`. The CLI uses
the same debugger commands as the GUI and reads interactive commands from
standard input.

For the x86 build, the headless Agent host is compiled with deterministic
MSVC code generation (`/Od`) while the debugger and GUI remain optimized.
This avoids an x86 Qt JSON-RPC event-boundary code-generation fault and keeps
the x32 CLI behavior aligned with the x64 Agent.

```text
x64dbg-cli.exe sample.exe
x64dbg-cli.exe sample.exe -c "bp main; run"
x64dbg-cli.exe sample.exe -cf analysis.txt
x64dbg-cli.exe -pid 1234
```

CLI-specific options are:

- `--format text|jsonl` selects human-readable or JSON Lines output.
- `--detach-on-exit` detaches from the debuggee when the CLI exits.
- `--kill-on-exit` stops the debuggee when the CLI exits.
- `--help` prints CLI host options.

The existing debugger options `-c`, `-cf`, `-pid`, `-plugin` and `-userdir`
remain available. In JSONL mode, each output event is emitted as one JSON
object per line on standard output; argument and initialization errors are
written to standard error.

The typed Agent API capability roadmap is documented in
[cli-capability-roadmap.md](../../cli-capability-roadmap.md). It separates the
current MVP from planned breakpoint, script, inspection, batch CLI and
multi-session capabilities.
