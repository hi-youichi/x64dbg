"""Minimal JSON-RPC/WebSocket client for the x64dbg Agent Session MVP."""

import asyncio
import json
from pathlib import Path
import sys
import tempfile

import websockets


def valid_source(value):
    return isinstance(value, dict) and value.get("symbol_status") in {"loaded", "loading", "unloaded"}


async def call(socket, request_id, method, params=None, observed=None):
    request = {
        "jsonrpc": "2.0",
        "id": request_id,
        "method": method,
        "params": {} if params is None else params,
    }
    await socket.send(json.dumps(request))
    while True:
        message = json.loads(await socket.recv())
        if message.get("id") == request_id:
            return message
        if message.get("method") in {"event.initial_break", "event.debug_stopped", "event.breakpoint_hit"}:
            if not valid_source(message.get("params", {}).get("source")):
                raise RuntimeError(f"stop event did not contain structured source location: {message}")
        if observed is not None:
            observed.append(message)
        print(json.dumps(message, ensure_ascii=False))


async def main(uri, probe=False):
    # Startup symbol loading can temporarily occupy the debugger thread; keep
    # the WebSocket session open while the daemon reaches its first pause.
    async with websockets.connect(uri, ping_interval=None) as socket:
        if probe:
            await socket.send(json.dumps({"jsonrpc": "2.0", "method": "session.get", "params": {}}))
            response = await call(socket, "probe-session", "session.get")
            print(json.dumps(response, ensure_ascii=False))
            capabilities = response.get("result", {}).get("server_capabilities", [])
            architecture = response.get("result", {}).get("architecture")
            required_capabilities = {
                "breakpoint.update", "breakpoint.hit_count_reset",
                "debug.restart", "debug.run_to_user_code", "debug.skip_instruction",
                "script.load", "script.execute", "script.run",
                "debug.trace_start", "debug.trace_stop", "debug.trace_until", "debug.coverage.get", "debug.coverage.summary",
                "memory.search", "debug.cancel", "script.abort",
                "modules.sections", "modules.imports", "modules.exports", "modules.pe", "windows.list", "heaps.list", "handles.list", "patch.list", "patch.apply", "patch.restore", "annotations.get", "annotations.set", "annotations.list", "connections.list", "seh.list", "script.status", "script.pause", "script.resume", "script.abort", "script.cancel", "plugin.list", "plugin.capabilities", "plugin.command_execute",
                "symbols.source_lookup", "symbols.source_lookup_many",
                "symbols.source_address",
                "debug.context",
                "threads.select", "threads.suspend", "threads.resume",
                "threads.suspend_all", "threads.resume_all", "threads.set_name", "threads.set_priority",
                "watch.create", "watch.update", "watch.delete", "watch.list", "watch.evaluate",
                "process.children",
                "debug.stack_frame",
            }
            if not required_capabilities.issubset(capabilities):
                raise RuntimeError("session.get capability declaration is incomplete")
            capability_versions = response.get("result", {}).get("server_capability_versions", {})
            if response.get("result", {}).get("capability_schema_version") != 1 \
                    or any(capability_versions.get(capability) != 1 for capability in required_capabilities):
                raise RuntimeError("session.get capability version declaration is incomplete")
            response = await call(socket, "reconnect-probe", "session.reconnect")
            print(json.dumps(response, ensure_ascii=False))
            response = await call(socket, "bad-reconnect", "session.reconnect", {"session_id": "wrong-session"})
            print(json.dumps(response, ensure_ascii=False))
            command_observed = []
            response = await call(socket, "op-probe", "debug.execute_command", {"command": "agent_command_that_does_not_exist"}, command_observed)
            print(json.dumps(response, ensure_ascii=False))
            await call(socket, "op-drain", "session.get", observed=command_observed)
            if not any(message.get("method") == "event.debugger_error" and message.get("params", {}).get("operation_id") == response.get("result", {}).get("operation_id") for message in command_observed):
                raise RuntimeError("failed command did not produce event.debugger_error")
            status = await call(socket, "op-status", "debug.operation_status", {
                "operation_id": response.get("result", {}).get("operation_id"),
            })
            print(json.dumps(status, ensure_ascii=False))
            if status.get("result", {}).get("status") != "failed":
                raise RuntimeError("debug.operation_status did not report failed operation")
            mismatched_architecture = "x86" if architecture == "x64" else "x64"
            response = await call(socket, "launch-field-probe", "session.launch", {"program": "probe.exe", "architecture": mismatched_architecture})
            print(json.dumps(response, ensure_ascii=False))
            if response.get("error", {}).get("code") != -32602:
                raise RuntimeError("unsupported session.launch field was not rejected")
            response = await call(socket, 2, "session.events_since", {"event_seq": 0})
            print(json.dumps(response, ensure_ascii=False))
            response = await call(socket, "wait-timeout", "debug.wait_for", {"event": "event.never", "timeout_ms": 50})
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("matched") is not False or response.get("result", {}).get("timeout") is not True:
                raise RuntimeError("debug.wait_for timeout behavior is invalid")
            response = await call(socket, "memory-search-probe", "memory.search", {"pattern": "90", "max_results": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or not isinstance(response["result"].get("matches"), list):
                raise RuntimeError("memory.search did not return a match list")
            response = await call(socket, "modules-page-probe", "modules.list", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "total" not in response["result"] or "next_offset" not in response["result"]:
                raise RuntimeError("modules.list pagination metadata is incomplete")
            response = await call(socket, "memory-map-page-probe", "memory.map", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "count" not in response["result"] or "next_offset" not in response["result"]:
                raise RuntimeError("memory.map pagination metadata is incomplete")
            for method in ("modules.sections", "modules.imports", "modules.exports"):
                response = await call(socket, f"{method}-probe", method, {"module": "dns_demo.exe", "offset": 0, "limit": 1})
                print(json.dumps(response, ensure_ascii=False))
                if "result" not in response or "items" not in response["result"] or "total" not in response["result"]:
                    raise RuntimeError(f"{method} did not return paginated items")
            response = await call(socket, "handles-page-probe", "handles.list", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "handles" not in response["result"] or "total" not in response["result"]:
                raise RuntimeError("handles.list did not return paginated handles")
            response = await call(socket, "patch-page-probe", "patch.list", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "patches" not in response["result"] or "total" not in response["result"]:
                raise RuntimeError("patch.list did not return paginated patches")
            response = await call(socket, "annotations-probe", "annotations.get", {"address": "dns_demo.exe"})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "address" not in response["result"]:
                raise RuntimeError("annotations.get did not return an address")
            response = await call(socket, "connections-probe", "connections.list", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "connections" not in response["result"] or "total" not in response["result"]:
                raise RuntimeError("connections.list did not return paginated connections")
            response = await call(socket, "seh-probe", "seh.list", {"offset": 0, "limit": 1})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or "records" not in response["result"] or "total" not in response["result"]:
                raise RuntimeError("seh.list did not return paginated records")
            response = await call(socket, "pe-probe", "modules.pe", {"module": "dns_demo.exe"})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or not response["result"].get("module", "").startswith("dns_demo") or "entry_point" not in response["result"]:
                raise RuntimeError("modules.pe did not return PE metadata")
            for method, field in (("windows.list", "windows"), ("heaps.list", "heaps")):
                response = await call(socket, f"{method}-probe", method, {"offset": 0, "limit": 1})
                print(json.dumps(response, ensure_ascii=False))
                if method == "heaps.list" and response.get("error", {}).get("code") == -32004:
                    continue
                if "result" not in response or field not in response["result"] or "total" not in response["result"]:
                    raise RuntimeError(f"{method} did not return paginated data")
            response = await call(socket, "patch-apply-probe", "patch.apply", {"address": "dns_demo.exe+0x1000", "data_hex": "90", "confirm": True})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or response["result"].get("size") != 1 \
                    or "old_data_hex" not in response["result"] \
                    or response["result"].get("new_data_hex") != "90":
                raise RuntimeError("patch.apply did not report the patched byte")
            response = await call(socket, "patch-restore-probe", "patch.restore", {"address": "dns_demo.exe+0x1000", "confirm": True})
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or response["result"].get("restored") is not True:
                raise RuntimeError("patch.restore did not restore the patched byte")
            response = await call(socket, "script-status-probe", "script.status")
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or response["result"].get("state") not in ("paused", "stepping", "running", "unknown"):
                raise RuntimeError("script.status returned an invalid state")
            response = await call(socket, "script-cancel-probe", "script.cancel")
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or response["result"].get("accepted") is not True:
                raise RuntimeError("script.cancel was not accepted")
            response = await call(socket, "plugin-list-probe", "plugin.list")
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or not isinstance(response["result"].get("plugins"), list):
                raise RuntimeError("plugin.list did not return a plugin list")
            response = await call(socket, "plugin-capabilities-probe", "plugin.capabilities")
            print(json.dumps(response, ensure_ascii=False))
            if "result" not in response or not isinstance(response["result"].get("plugins"), list):
                raise RuntimeError("plugin.capabilities did not return plugin capabilities")
            missing_confirm = await call(socket, "plugin-command-missing-confirm", "plugin.command_execute", {"plugin_handle": -1, "command": "not_registered"})
            if missing_confirm.get("error", {}).get("code") != -32602:
                raise RuntimeError("plugin command without confirmation was not rejected")
            response = await call(socket, "plugin-command-probe", "plugin.command_execute", {"plugin_handle": -1, "command": "not_registered", "confirm": True})
            print(json.dumps(response, ensure_ascii=False))
            if response.get("error", {}).get("code") != -32004:
                raise RuntimeError("unregistered plugin command was not rejected")
            wait_observed = []
            await socket.send(json.dumps({"jsonrpc": "2.0", "id": "long-wait", "method": "debug.wait_for", "params": {"event": "event.never", "timeout_ms": 5000}}))
            await asyncio.sleep(0.05)
            response = await call(socket, "cancel-wait", "debug.wait_cancel", {"request_id": "long-wait"}, wait_observed)
            print(json.dumps(response, ensure_ascii=False))
            canceled_wait = next((message for message in wait_observed if message.get("id") == "long-wait"), None)
            if response.get("result", {}).get("cancelled") is not True or canceled_wait is None or canceled_wait.get("result", {}).get("cancelled") is not True:
                raise RuntimeError("debug.wait_cancel did not cancel pending wait")
            response = await call(socket, "subscribe", "events.subscribe", {"events": ["event.output"]})
            print(json.dumps(response, ensure_ascii=False))
            subscription_observed = []
            response = await call(socket, "filtered-command", "debug.execute_command", {"command": "subscription_filter_probe"}, subscription_observed)
            print(json.dumps(response, ensure_ascii=False))
            await call(socket, "filtered-drain", "session.get", observed=subscription_observed)
            if any(message.get("method") == "event.command_completed" and message.get("params", {}).get("command") == "subscription_filter_probe" for message in subscription_observed):
                raise RuntimeError("event subscription filter leaked event.command_completed")
            response = await call(socket, "unsubscribe", "events.unsubscribe", {"events": ["event.output"]})
            print(json.dumps(response, ensure_ascii=False))
            subscription_observed = []
            response = await call(socket, "unfiltered-command", "debug.execute_command", {"command": "subscription_unfilter_probe"}, subscription_observed)
            print(json.dumps(response, ensure_ascii=False))
            await call(socket, "unfiltered-drain", "session.get", observed=subscription_observed)
            if not any(message.get("method") == "event.command_completed" and message.get("params", {}).get("command") == "subscription_unfilter_probe" for message in subscription_observed):
                raise RuntimeError("event unsubscribe did not restore event delivery")
            response = await call(socket, "kind-filter", "events.subscribe", {
                "events": ["event.command_completed"],
                "kind": "agent_kind_that_does_not_exist",
            })
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("kind") != "agent_kind_that_does_not_exist":
                raise RuntimeError("event kind filter was not acknowledged")
            subscription_observed = []
            response = await call(socket, "kind-filtered-command", "debug.execute_command", {
                "command": "subscription_kind_filter_probe",
            }, subscription_observed)
            print(json.dumps(response, ensure_ascii=False))
            await call(socket, "kind-filtered-drain", "session.get", observed=subscription_observed)
            if any(message.get("method") == "event.command_completed"
                   and message.get("params", {}).get("command") == "subscription_kind_filter_probe"
                   for message in subscription_observed):
                raise RuntimeError("event kind filter leaked a non-matching event")
            response = await call(socket, "clear-filters", "events.unsubscribe")
            print(json.dumps(response, ensure_ascii=False))
            response = await call(socket, 3, "session.close")
            print(json.dumps(response, ensure_ascii=False))
            return
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get")
            state = response.get("result", {}).get("state")
            if state in ("paused", "stopped"):
                break
            await asyncio.sleep(0.25)
        architecture = response.get("result", {}).get("architecture", "x64")
        module_name = "dns_demo32.exe" if architecture == "x86" else "dns_demo.exe"
        thread_id = None
        for request_id, method, params in [
            (1, "session.get", {}),
            (2, "threads.list", {}),
            (3, "registers.read", {}),
            (4, "evaluate", {"expression": "cip"}),
            (5, "memory.read", {"address": "cip", "size": 16}),
            (5.5, "memory.search", {"pattern": "90", "max_results": 1}),
            (6, "memory.write", {"address": "cip", "data_hex": "eb004883", "confirm": True}),
            (7, "disassemble", {"address": "cip", "count": 8}),
            (8, "debug.step_into", {}),
            (9, "stack.read", {"size": 64}),
            (10, "memory.map", {}),
            (11, "modules.list", {}),
            (12, "symbols.lookup", {"address": "cip"}),
            (12.5, "symbols.source_lookup", {"address": "cip"}),
            (12.6, "symbols.source_lookup_many", {"addresses": ["cip", "csp"]}),
            (12.75, "symbols.source_address", {"module": module_name, "source_file": "dns_demo.c", "source_line": 11}),
            (12.8, "debug.stack_trace", {"max_frames": 16, "cache": True}),
            (13, "breakpoint.list", {}),
            (14, "breakpoint.set", {"expression": "resolve_hostname"}),
            (15, "breakpoint.list", {}),
            (16, "breakpoint.remove", {"expression": "resolve_hostname"}),
            (17, "breakpoint.list", {}),
            (18, "debug.execute_command", {"command": "bplist"}),
            (19, "session.events_since", {"event_seq": 0}),
            (20, "process.info", {}),
        ]:
            response = await call(socket, request_id, method, params)
            if method == "symbols.source_address":
                source_result = response.get("result", {})
                if "error" in response or not isinstance(source_result.get("found"), bool) \
                        or source_result.get("symbol_status") not in {"loaded", "loading", "unloaded"}:
                    raise RuntimeError(f"symbols.source_address returned an invalid response: {response}")
            if method == "symbols.source_lookup_many":
                batch_result = response.get("result", {})
                if "error" in response or batch_result.get("count") != 2 \
                        or len(batch_result.get("results", [])) != 2 \
                        or any(not valid_source(item) for item in batch_result["results"]):
                    raise RuntimeError(f"symbols.source_lookup_many returned an invalid response: {response}")
            if method == "symbols.lookup":
                symbol_result = response.get("result", {})
                if "error" in response or not valid_source(symbol_result.get("source")) \
                        or symbol_result.get("symbol_status") not in {"loaded", "loading", "unloaded"}:
                    raise RuntimeError(f"symbols.lookup lacked source metadata: {response}")
            if method == "debug.stack_trace":
                stack_result = response.get("result", {})
                if "error" in response or not isinstance(stack_result.get("frames"), list):
                    raise RuntimeError(f"debug.stack_trace returned an invalid response: {response}")
                if any(not valid_source(frame.get("source")) for frame in stack_result["frames"]):
                    raise RuntimeError(f"debug.stack_trace frames lacked source objects: {response}")
            if method == "disassemble":
                instructions = response.get("result", {}).get("instructions", [])
                if "error" in response or any(not valid_source(item.get("source")) for item in instructions):
                    raise RuntimeError(f"disassemble instructions lacked source objects: {response}")
            if method == "debug.control_flow":
                nodes = response.get("result", {}).get("nodes", [])
                if "error" in response or any(not valid_source(node.get("source"))
                                              or any(not valid_source(item.get("source"))
                                                     for item in node.get("instructions", []))
                                              for node in nodes):
                    raise RuntimeError(f"control-flow nodes lacked source objects: {response}")
            if method == "threads.list":
                threads = response.get("result", {}).get("threads", [])
                if "error" in response or any(not valid_source(thread.get("source")) for thread in threads):
                    raise RuntimeError(f"thread entries lacked source objects: {response}")
            if method == "modules.list":
                modules = response.get("result", {}).get("modules", [])
                if "error" in response or any(module.get("symbol_status") not in {"loaded", "loading", "unloaded"}
                                              for module in modules):
                    raise RuntimeError(f"module entries lacked symbol status: {response}")
            if method == "threads.list" and "result" in response:
                threads = response["result"].get("threads", [])
                if threads:
                    thread_id = threads[0].get("id")
            if method == "memory.map" and "result" in response:
                print(json.dumps({"id": request_id, "method": method, "count": response["result"].get("count")}, ensure_ascii=False))
            elif method == "modules.list" and "result" in response:
                print(json.dumps({"id": request_id, "method": method, "count": len(response["result"].get("modules", []))}, ensure_ascii=False))
            else:
                print(json.dumps(response, ensure_ascii=False))

        if thread_id is not None:
            response = await call(socket, 12.9, "debug.stack_trace", {"thread_id": thread_id, "max_frames": 16})
            if "error" in response or not isinstance(response.get("result", {}).get("frames"), list):
                raise RuntimeError(f"thread-specific debug.stack_trace returned an invalid response: {response}")
            if any(not valid_source(frame.get("source")) for frame in response["result"]["frames"]):
                raise RuntimeError(f"thread-specific stack frames lacked source objects: {response}")
            print(json.dumps({"id": 12.9, "method": "debug.stack_trace", "thread_id": thread_id,
                              "frame_count": len(response["result"]["frames"])}, ensure_ascii=False))

        response = await call(socket, 21, "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def disconnect_test(uri):
    async with websockets.connect(uri, ping_interval=None) as socket:
        first = await call(socket, "first", "session.get")
        print(json.dumps(first, ensure_ascii=False))
        session_id = first.get("result", {}).get("session_id")
    await asyncio.sleep(0.2)
    async with websockets.connect(uri, ping_interval=None) as socket:
        reconnected = await call(socket, "reconnect", "session.reconnect", {"session_id": session_id})
        print(json.dumps(reconnected, ensure_ascii=False))
        events = await call(socket, "events", "session.events_since", {"event_seq": 0})
        print(json.dumps(events, ensure_ascii=False))
        closed = await call(socket, "close", "session.close")
        print(json.dumps(closed, ensure_ascii=False))


async def auth_test(uri, token):
    async with websockets.connect(uri, ping_interval=None) as socket:
        for request_id, method, params in [
            ("public", "session.get", {}),
            ("blocked", "session.events_since", {"event_seq": 0}),
            ("wrong", "session.authenticate", {"token": "wrong-token"}),
            ("auth", "session.authenticate", {"token": token}),
            ("allowed", "session.events_since", {"event_seq": 0}),
        ]:
            response = await call(socket, request_id, method, params)
            print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def readonly_test(uri, token):
    async with websockets.connect(uri, ping_interval=None) as socket:
        response = await call(socket, "auth", "session.authenticate", {"token": token})
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("access") != "read_only":
            raise RuntimeError("readonly token did not produce read_only access")
        response = await call(socket, "get", "session.get")
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("access") != "read_only":
            raise RuntimeError("session.get did not report read_only access")
        for request_id, method, params in [
            ("launch", "session.launch", {"program": "probe.exe"}),
            ("command", "debug.execute_command", {"command": "state"}),
            ("write", "memory.write", {"address": "0", "data_hex": "90"}),
        ]:
            response = await call(socket, request_id, method, params)
            print(json.dumps(response, ensure_ascii=False))
            if response.get("error", {}).get("code") != -32004:
                raise RuntimeError(f"readonly token unexpectedly allowed {method}")


async def launch_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            state = response.get("result", {}).get("state")
            if state in ("paused", "stopped"):
                print(json.dumps(response, ensure_ascii=False))
                break
            await asyncio.sleep(0.25)
        if not any(message.get("method") == "event.output" for message in observed):
            raise RuntimeError("launch test did not receive event.output")
        if not any(message.get("method") == "event.process_started" for message in observed):
            raise RuntimeError("launch test did not receive event.process_started")
        if not any(message.get("method") == "event.module_loaded" for message in observed):
            raise RuntimeError("launch test did not receive event.module_loaded")
        if not any(message.get("method") == "event.thread_created" for message in observed):
            raise RuntimeError("launch test did not receive event.thread_created")
        response = await call(socket, "process-info", "process.info")
        print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def typed_breakpoint_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]})
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("success") is not True:
            raise RuntimeError("typed breakpoint test failed to launch target")
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        })
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("typed breakpoint test did not complete launch operation")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            if state.get("result", {}).get("state") == "stopped":
                raise RuntimeError("typed breakpoint test target stopped before breakpoint checks")
            await asyncio.sleep(0.25)
        else:
            raise RuntimeError("typed breakpoint test target did not reach a paused state")

        # launch 完成时目标通常仍处于 initialized 状态，cip 只有在暂停上下文中
        # 才是稳定的表达式。使用 demo 已加载的函数符号，避免把测试和初始断点
        # 时序绑定在一起。
        specs = [
            ("software", {"kind": "software", "location": "resolve_hostname", "name": "agent-software",
                           "condition": "1", "log_message": "agent hit", "log_condition": "1",
                           "command": "log \"agent command\"", "command_condition": "1",
                           "fast_resume": True, "single_shot": False, "silent": True}),
            ("hardware", {"kind": "hardware", "location": "resolve_hostname", "access": "x", "size": 1}),
            ("memory", {"kind": "memory", "location": "resolve_hostname", "access": "x", "restore": True}),
            ("dll", {"kind": "dll", "location": "ws2_32.dll", "mode": "l"}),
            ("exception", {"kind": "exception", "location": "0xC0000005", "chance": "first"}),
        ]
        for name, params in specs:
            response = await call(socket, f"create-{name}", "breakpoint.create", params)
            print(json.dumps(response, ensure_ascii=False))
            result = response.get("result", {})
            breakpoint_id = result.get("breakpoint_id")
            if not breakpoint_id or result.get("success") is not True:
                raise RuntimeError(f"typed {name} breakpoint creation failed")
            response = await call(socket, f"list-{name}", "breakpoint.list")
            typed_breakpoints = response.get("result", {}).get("typed_breakpoints", [])
            typed_item = next((item for item in typed_breakpoints if item.get("breakpoint_id") == breakpoint_id), None)
            if typed_item is None:
                raise RuntimeError(f"typed {name} breakpoint was not recoverable from breakpoint.list")
            if name == "software" and typed_item.get("properties", {}).get("condition") != "1":
                raise RuntimeError("typed software breakpoint properties were not preserved")
            if name == "software" and not typed_item.get("resolved_address"):
                raise RuntimeError("typed software breakpoint address was not resolved")
            if name == "software" and not isinstance(typed_item.get("native"), dict):
                raise RuntimeError("typed software breakpoint native state was not attached")
            response = await call(socket, f"update-{name}", "breakpoint.update", {
                "breakpoint_id": breakpoint_id,
                "properties": {"condition": "1", "silent": True},
            })
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("success") is not True:
                raise RuntimeError(f"typed {name} breakpoint update failed")
            response = await call(socket, f"list-after-update-{name}", "breakpoint.list")
            updated_item = next((item for item in response.get("result", {}).get("typed_breakpoints", [])
                                 if item.get("breakpoint_id") == breakpoint_id), None)
            if updated_item is None or updated_item.get("properties", {}).get("condition") != "1" \
                    or updated_item.get("properties", {}).get("silent") is not True:
                raise RuntimeError(f"typed {name} breakpoint list did not reflect update")
            response = await call(socket, f"reset-hit-count-{name}", "breakpoint.hit_count_reset", {"breakpoint_id": breakpoint_id, "hit_count": 0})
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("success") is not True:
                raise RuntimeError(f"typed {name} breakpoint hit count reset failed")
            for action in ("disable", "enable", "delete"):
                response = await call(socket, f"{action}-{name}", f"breakpoint.{action}", {"breakpoint_id": breakpoint_id})
                print(json.dumps(response, ensure_ascii=False))
                if response.get("result", {}).get("success") is not True:
                    raise RuntimeError(f"typed {name} breakpoint {action} failed")
        persistent = await call(socket, "create-persistent", "breakpoint.create", {
            "kind": "software", "location": "resolve_hostname", "condition": "1",
        })
        persistent_id = persistent.get("result", {}).get("breakpoint_id")
        if not persistent_id:
            raise RuntimeError("persistent typed breakpoint creation failed")
        before_restart = await call(socket, "before-restart", "session.get")
        restart = await call(socket, "restart", "debug.restart")
        restart_operation = restart.get("result", {}).get("operation_id")
        if not restart_operation:
            raise RuntimeError("typed breakpoint restart did not return operation_id")
        completed = await call(socket, "restart-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": before_restart.get("result", {}).get("event_seq", 0),
            "operation_id": restart_operation,
            "timeout_ms": 15000,
        })
        if completed.get("result", {}).get("matched") is not True:
            raise RuntimeError("typed breakpoint restart did not complete")
        for request_id in range(500, 560):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        else:
            raise RuntimeError("typed breakpoint restart did not reach paused state")
        listed = await call(socket, "persistent-list", "breakpoint.list")
        if not any(item.get("breakpoint_id") == persistent_id
                   for item in listed.get("result", {}).get("typed_breakpoints", [])):
            raise RuntimeError("typed breakpoint was not preserved across restart")
        before_hit = await call(socket, "before-typed-hit", "session.get")
        hit_observed = []
        run_to = await call(socket, "run-to-typed-hit", "debug.run_to", {
            "expression": "resolve_hostname",
        }, observed=hit_observed)
        if run_to.get("result", {}).get("success") is not True:
            raise RuntimeError("run_to for typed breakpoint hit was not accepted")
        hit = await call(socket, "wait-typed-hit", "debug.wait_for", {
            "event": "event.breakpoint_hit",
            "event_seq": before_hit.get("result", {}).get("event_seq", 0),
            "operation_id": run_to.get("result", {}).get("operation_id"),
            "kind": "run_to",
            "timeout_ms": 15000,
        }, observed=hit_observed)
        hit_event = hit.get("result", {}).get("event", {}).get("params", {})
        if hit.get("result", {}).get("matched") is not True \
                or (hit_event.get("breakpoint_id") != persistent_id
                    and persistent_id not in hit_event.get("breakpoint_ids", [])):
            print(json.dumps({"typed_hit_wait": hit, "observed": hit_observed[-5:]}, ensure_ascii=False))
            raise RuntimeError("typed breakpoint hit did not carry its stable breakpoint_id")
        deleted = await call(socket, "delete-persistent", "breakpoint.delete", {"breakpoint_id": persistent_id})
        if deleted.get("result", {}).get("success") is not True:
            raise RuntimeError("persistent typed breakpoint delete failed")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def execution_capability_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"], "initial_break": "entry"})
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("success") is not True:
            raise RuntimeError("execution capability test failed to launch target")
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        })
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("execution capability test did not complete launch")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.25)
        else:
            raise RuntimeError("execution capability test did not reach initial pause")
        for request_id, method, params in [
            ("skip", "debug.skip_instruction", {"count": 1}),
            ("restart", "debug.restart", {}),
            ("script-execute", "script.execute", {"path": str(Path(__file__).with_name("agent_test_script.txt").resolve())}),
        ]:
            before = await call(socket, f"before-{request_id}", "session.get") if method == "debug.restart" else None
            response = await call(socket, request_id, method, params)
            print(json.dumps(response, ensure_ascii=False))
            if method == "debug.restart":
                wait = await call(socket, "restart-complete", "debug.wait_for", {
                    "event": "event.command_completed",
                    "event_seq": before.get("result", {}).get("event_seq", 0),
                    "operation_id": response.get("result", {}).get("operation_id"),
                    "timeout_ms": 15000,
                })
                if wait.get("result", {}).get("matched") is not True:
                    raise RuntimeError("debug.restart did not complete")
                for state_request_id in range(200, 260):
                    state = await call(socket, state_request_id, "session.get")
                    if state.get("result", {}).get("state") == "paused":
                        break
                    await asyncio.sleep(0.25)
                else:
                    raise RuntimeError("debug.restart did not reach a paused state")
            if response.get("result", {}).get("success") is not True:
                history = await call(socket, f"events-{request_id}", "session.events_since", {"event_seq": 0})
                print(json.dumps(history, ensure_ascii=False))
                raise RuntimeError(f"{method} failed")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def initial_break_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["example.com"],
            "initial_break": "entry",
        })
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("success") is not True:
            raise RuntimeError("initial_break test failed to launch target")
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        })
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("initial_break entry launch did not complete")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                print(json.dumps(state, ensure_ascii=False))
                break
            await asyncio.sleep(0.25)
        else:
            raise RuntimeError("initial_break entry did not leave target paused")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def environment_test(uri, program):
    program = str(Path(program).resolve())
    result_file = Path(program).with_name("agent-environment-result.txt")
    if result_file.exists():
        result_file.unlink()
    observed = []
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["example.com"],
            "environment": {
                "X64DBG_AGENT_TEST": "inherited-value",
                "X64DBG_AGENT_TEST_FILE": str(result_file),
            },
        }, observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("success") is not True:
            raise RuntimeError("environment test failed to launch target")
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        }, observed)
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("environment test did not complete launch")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get", observed=observed)
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        else:
            raise RuntimeError("environment test did not reach initial pause")
        for continue_id in range(3):
            response = await call(socket, f"continue-{continue_id}", "debug.continue", {}, observed)
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("success") is not True:
                raise RuntimeError("environment test continue failed")
            for request_id in range(180 + continue_id * 40, 220 + continue_id * 40):
                state = await call(socket, request_id, "session.get", observed=observed)
                current_state = state.get("result", {}).get("state")
                if current_state in ("stopped", "detached"):
                    break
                if current_state == "paused":
                    break
                await asyncio.sleep(0.1)
            if current_state in ("stopped", "detached"):
                break
        if not result_file.exists() or result_file.read_text(encoding="utf-8").strip() != "inherited-value":
            history = await call(socket, "history", "session.events_since", {"event_seq": 0}, observed)
            print(json.dumps(history, ensure_ascii=False))
            raise RuntimeError("target did not inherit session.launch.environment")
        result_file.unlink()
        response = await call(socket, "close", "session.close", observed=observed)
        print(json.dumps(response, ensure_ascii=False))


async def exit_policy_test(uri, policy, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["example.com"],
            "exit_policy": policy,
        })
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("success") is not True:
            raise RuntimeError("exit policy test failed to launch target")
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        })
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("exit policy test did not complete launch")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.25)
        else:
            raise RuntimeError("exit policy test did not reach paused state")
        response = await call(socket, "process-info", "process.info")
        print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def trace_test(uri, program):
    program = str(Path(program).resolve())
    trace_path = str(Path(tempfile.gettempdir()) / "x64dbg-agent.trace64")
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]})
        print(json.dumps(response, ensure_ascii=False))
        wait = await call(socket, "launch-complete", "debug.wait_for", {
            "event": "event.command_completed",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": response.get("result", {}).get("operation_id"),
            "timeout_ms": 15000,
        })
        if wait.get("result", {}).get("matched") is not True:
            raise RuntimeError("trace test did not complete launch")
        for request_id in range(100, 160):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.25)
        else:
            raise RuntimeError("trace test did not reach paused state")
        for request_id, method, params in [
            ("trace-start", "debug.trace_start", {"path": trace_path}),
            ("trace-stop", "debug.trace_stop", {}),
        ]:
            response = await call(socket, request_id, method, params)
            print(json.dumps(response, ensure_ascii=False))
            if response.get("result", {}).get("success") is not True:
                raise RuntimeError(f"{method} failed")
        response = await call(socket, "coverage", "debug.coverage.get")
        print(json.dumps(response, ensure_ascii=False))
        if not isinstance(response.get("result"), dict):
            raise RuntimeError("debug.coverage.get did not return structured JSON")
        raw_coverage = response
        response = await call(socket, "coverage-summary", "debug.coverage.summary", {"offset": 0, "limit": 8})
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("schema") != 1 \
                or not isinstance(response.get("result", {}).get("modules"), list) \
                or not isinstance(response.get("result", {}).get("pages"), list):
            raise RuntimeError("debug.coverage.summary did not return structured aggregates")
        raw_records = raw_coverage.get("result", {}).get("tracerecord", [])
        if isinstance(raw_records, list) and raw_records and not response.get("result", {}).get("pages"):
            raise RuntimeError("debug.coverage.summary dropped raw trace pages")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))
    try:
        Path(trace_path).unlink()
    except FileNotFoundError:
        pass


async def attach_test(uri, pid):
    async with websockets.connect(uri, ping_interval=None) as socket:
        response = await call(socket, "attach", "session.attach", {"pid": int(pid)})
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get")
            state = response.get("result", {}).get("state")
            if state in ("paused", "stopped"):
                print(json.dumps(response, ensure_ascii=False))
                break
            await asyncio.sleep(0.25)
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def run_to_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            state = response.get("result", {}).get("state")
            if state in ("paused", "stopped"):
                break
            await asyncio.sleep(0.25)
        baseline = await call(socket, "run-to-baseline", "session.get", observed=observed)
        response = await call(socket, "run-to", "debug.run_to", {"expression": "resolve_hostname"}, observed)
        print(json.dumps(response, ensure_ascii=False))
        operation_id = response.get("result", {}).get("operation_id")
        wait = await call(
            socket,
            "wait-breakpoint",
            "debug.wait_for",
            {
                "event": "event.breakpoint_hit",
                "event_seq": baseline.get("result", {}).get("event_seq", 0),
                "operation_id": operation_id,
                "kind": "run_to",
                "timeout_ms": 10000,
            },
            observed,
        )
        print(json.dumps(wait, ensure_ascii=False))
        hit_event = wait.get("result", {}).get("event") if wait.get("result", {}).get("matched") else None
        if hit_event is None or hit_event.get("params", {}).get("thread_id", 0) <= 0:
            raise RuntimeError("run_to test did not receive event.breakpoint_hit(kind=run_to) with thread_id")
        print(json.dumps({"run_to_hit": hit_event}, ensure_ascii=False))
        response = await call(socket, "registers", "registers.read", observed=observed)
        print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "events", "session.events_since", {"event_seq": 0}, observed)
        print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def run_to_pause_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") in ("paused", "stopped"):
                break
            await asyncio.sleep(0.1)
        response = await call(socket, "modules", "modules.list", observed=observed)
        modules = response.get("result", {}).get("modules", [])
        ntdll = next((module for module in modules if module.get("name", "").lower() == "ntdll.dll"), None)
        if ntdll is None:
            raise RuntimeError("run_to pause test could not find ntdll.dll")
        target = hex(int(ntdll["base"], 16) + 0x1000)
        response = await call(socket, "run-to", "debug.run_to", {"expression": target}, observed)
        print(json.dumps(response, ensure_ascii=False))
        operation_id = response.get("result", {}).get("operation_id")
        response = await call(socket, "cancel", "debug.cancel", {"operation_id": operation_id}, observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("cancelled") is not True:
            raise RuntimeError("debug.cancel did not cancel pending run_to")
        await asyncio.sleep(0.25)
        response = await call(socket, "events", "session.events_since", {"event_seq": 0}, observed)
        print(json.dumps(response, ensure_ascii=False))
        events = response.get("result", {}).get("events", [])
        if not any(event.get("method") == "event.command_cancelled" and event.get("params", {}).get("reason") == "cancelled_by_client" for event in events):
            raise RuntimeError("debug.cancel did not publish command cancellation")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def terminate_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") in ("paused", "stopped"):
                break
            await asyncio.sleep(0.1)
        response = await call(socket, "missing-confirm", "process.terminate", {}, observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("error", {}).get("code") != -32602:
            raise RuntimeError("process.terminate accepted without confirm=true")
        response = await call(socket, "terminate", "process.terminate", {"confirm": True}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(340, 540):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") == "stopped":
                break
            await asyncio.sleep(0.05)
        response = await call(socket, "events", "session.events_since", {"event_seq": 0}, observed)
        print(json.dumps(response, ensure_ascii=False))
        events = response.get("result", {}).get("events", [])
        if not any(event.get("method") == "event.process_exit" for event in events):
            raise RuntimeError("process.terminate did not produce event.process_exit")
        if not any(event.get("method") == "event.module_unloaded" for event in events):
            raise RuntimeError("process.terminate did not produce event.module_unloaded")
        if not any(event.get("method") == "event.thread_exited" for event in events):
            raise RuntimeError("process.terminate did not produce event.thread_exited")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def detach_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        response = await call(socket, "missing-confirm", "process.detach", {}, observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("error", {}).get("code") != -32602:
            raise RuntimeError("process.detach accepted without confirm=true")
        response = await call(socket, "detach", "process.detach", {"confirm": True}, observed)
        print(json.dumps(response, ensure_ascii=False))
        detached = False
        for request_id in range(340, 540):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") == "detached":
                detached = True
                break
            await asyncio.sleep(0.05)
        if not detached or not any(message.get("method") == "event.process_detached" for message in observed):
            raise RuntimeError("process.detach did not produce detached state and event")
        await asyncio.sleep(0.25)
        response = await call(socket, "detached-state", "session.get", observed=observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("state") != "detached":
            raise RuntimeError("daemon did not preserve detached session state")
        response = await call(socket, "close", "session.close", observed=observed)
        print(json.dumps(response, ensure_ascii=False))


async def limit_test(uri):
    async with websockets.connect(uri, ping_interval=None) as socket:
        response = await call(socket, "bad-params", "session.get", [])
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(64):
            await socket.send(json.dumps({"jsonrpc": "2.0", "id": f"wait-{request_id}", "method": "debug.wait_for", "params": {"event": "event.never", "timeout_ms": 30000}}))
        response = await call(socket, "wait-limit", "debug.wait_for", {"event": "event.never", "timeout_ms": 30000})
        print(json.dumps(response, ensure_ascii=False))
        if response.get("error", {}).get("code") != -32006:
            raise RuntimeError("pending wait limit was not enforced")
        oversized = {"jsonrpc": "2.0", "id": "oversized", "method": "session.get", "params": {"data": "x" * (5 * 1024 * 1024)}}
        await socket.send(json.dumps(oversized))
        try:
            print(json.dumps(json.loads(await socket.recv()), ensure_ascii=False))
        except Exception as error:
            print(json.dumps({"closed": type(error).__name__}, ensure_ascii=False))
    async with websockets.connect(uri, ping_interval=None) as socket:
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def run_until_context_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["example.com"]}, observed)
        print(json.dumps(response, ensure_ascii=False))
        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") in ("paused", "stopped"):
                break
            await asyncio.sleep(0.1)
        dump_path = Path(tempfile.gettempdir()) / f"x64dbg-agent-{Path(program).stem}-{id(socket)}.dmp"
        response = await call(socket, "minidump", "debug.minidump", {"path": str(dump_path)}, observed=observed)
        print(json.dumps(response, ensure_ascii=False))
        dump_operation = response.get("result", {}).get("operation_id")
        if not dump_operation:
            raise RuntimeError("debug.minidump did not return operation_id")
        for request_id in range(340, 380):
            status = await call(socket, request_id, "debug.operation_status", {"operation_id": dump_operation}, observed=observed)
            if status.get("result", {}).get("status") in ("completed", "failed"):
                if status.get("result", {}).get("status") != "completed":
                    raise RuntimeError("debug.minidump operation failed")
                break
            await asyncio.sleep(0.1)
        if not dump_path.exists() or dump_path.stat().st_size == 0:
            raise RuntimeError("debug.minidump did not create a non-empty dump")
        baseline = await call(socket, "baseline", "session.get", observed=observed)
        response = await call(socket, "run-until", "debug.run_until", {
            "expression": "resolve_hostname",
            "condition": "1",
            "stop_on": ["breakpoint", "exception", "process_exit"],
        }, observed)
        print(json.dumps(response, ensure_ascii=False))
        operation_id = response.get("result", {}).get("operation_id")
        if not operation_id:
            raise RuntimeError("debug.run_until did not return operation_id")
        wait = await call(socket, "wait-until", "debug.wait_for", {
            "event": "event.breakpoint_hit",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": operation_id,
            "kind": "run_to",
            "timeout_ms": 10000,
        }, observed)
        print(json.dumps(wait, ensure_ascii=False))
        event = wait.get("result", {}).get("event", {})
        params = event.get("params", {})
        stop_id = params.get("stop_id")
        if not stop_id or params.get("reason") != "run_until" or not params.get("registers", {}).get("cip"):
            raise RuntimeError("run_until event did not contain stop_id and register snapshot")
        context = await call(socket, "context", "debug.context", {"include_simd": True}, observed)
        print(json.dumps(context, ensure_ascii=False))
        context_result = context.get("result", {})
        if context_result.get("stop_id") != stop_id:
            raise RuntimeError("debug.context stop_id does not match stop event")
        simd = context_result.get("simd", {})
        zmm = simd.get("zmm", [])
        if len(zmm) not in (8, 32) or not all(len(item.get("data_hex", "")) == 128 for item in zmm) \
                or len(simd.get("opmask", [])) != 8 or "mxcsr" not in simd:
            raise RuntimeError("debug.context SIMD snapshot is incomplete")
        stale = await call(socket, "stale-stop", "debug.step_over", {"stop_id": stop_id - 1}, observed=observed)
        print(json.dumps(stale, ensure_ascii=False))
        if stale.get("error", {}).get("code") != -32011:
            raise RuntimeError("stale stop_id was not rejected")
        response = await call(socket, "close", "session.close", observed=observed)
        print(json.dumps(response, ensure_ascii=False))


async def exception_dump_test(uri, program):
    program = str(Path(program).resolve())
    dump_path = Path(tempfile.gettempdir()) / f"x64dbg-agent-exception-{id(program)}.dmp"
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["access"],
            "initial_break": "none",
        }, observed)
        print(json.dumps(response, ensure_ascii=False))
        response = await call(socket, "policy", "debug.exception_dump_policy", {
            "enabled": True,
            "path": str(dump_path),
            "codes": [0xC0000005],
        }, observed)
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("codes") != [0xC0000005]:
            raise RuntimeError("exception dump policy did not preserve code filters")
        baseline = await call(socket, "baseline", "session.get", observed=observed)
        wait = await call(socket, "exception", "debug.wait_for", {
            "event": "event.exception",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 10000,
        }, observed)
        print(json.dumps(wait, ensure_ascii=False))
        exception_event = wait.get("result", {}).get("event", {})
        exception_params = exception_event.get("params", {})
        if not exception_params.get("code") or not exception_params.get("registers", {}).get("cip") \
                or not isinstance(exception_params.get("source"), dict) \
                or not isinstance(exception_params.get("instruction"), dict) \
                or not exception_params.get("instruction", {}).get("instruction") \
                or not isinstance(exception_params.get("information"), list) \
                or "first_chance" not in exception_params:
            raise RuntimeError("exception event did not contain structured exception context")
        last_exception = await call(socket, "last-exception", "debug.last_exception", observed=observed)
        if last_exception.get("result", {}).get("found") is not True:
            raise RuntimeError("debug.last_exception did not find the observed exception")
        triage = await call(socket, "exception-triage", "debug.auto_triage", {
            "instruction_count": 4,
            "recent_events": 8,
        }, observed)
        triage_result = triage.get("result", {})
        if not triage_result.get("exception_code") or not triage_result.get("exception_address") \
                or not isinstance(triage_result.get("exception"), dict) \
                or not isinstance(triage_result.get("source"), dict) \
                or not isinstance(triage_result.get("exception_source"), dict):
            raise RuntimeError("debug.auto_triage did not aggregate exception context")
        for request_id in range(340, 400):
            events = await call(socket, request_id, "session.events_since", {
                "event_seq": exception_params.get("event_seq", 0),
            }, observed)
            event_list = events.get("result", {}).get("events", [])
            scheduled = next((event for event in event_list if event.get("method") == "event.exception_dump_scheduled"), None)
            completed = next((event for event in event_list if event.get("method") == "event.command_completed"
                              and str(event.get("params", {}).get("command", "")).startswith("minidump ")), None)
            if scheduled and completed:
                if completed.get("params", {}).get("success") is not True:
                    raise RuntimeError("automatic exception minidump failed")
                break
            await asyncio.sleep(0.1)
        if not dump_path.exists() or dump_path.stat().st_size == 0:
            raise RuntimeError("automatic exception minidump did not create a non-empty dump")
        response = await call(socket, "close", "session.close", observed=observed)
        print(json.dumps(response, ensure_ascii=False))


async def ignore_count_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        response = await call(socket, "launch", "session.launch", {"program": program, "args": ["hits"]}, observed)
        print(json.dumps(response, ensure_ascii=False))

        for request_id in range(100, 340):
            response = await call(socket, request_id, "session.get", observed=observed)
            if response.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        baseline = await call(socket, "baseline", "session.get", observed=observed)
        response = await call(socket, "run-until", "debug.run_until", {
            "expression": "hit_target",
            "ignore_count": 1,
        }, observed)
        print(json.dumps(response, ensure_ascii=False))
        operation_id = response.get("result", {}).get("operation_id")
        wait = await call(socket, "hit", "debug.wait_for", {
            "event": "event.breakpoint_hit",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": operation_id,
            "timeout_ms": 10000,
        }, observed)
        print(json.dumps(wait, ensure_ascii=False))
        if not wait.get("result", {}).get("matched"):
            raise RuntimeError("ignore_count run_until did not reach the breakpoint")
        response = await call(socket, "close", "session.close", observed=observed)
        print(json.dumps(response, ensure_ascii=False))


async def launch_timeout_test(uri, program):
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        response = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["example.com"],
            "timeout_ms": 1,
        })
        print(json.dumps(response, ensure_ascii=False))
        operation_id = response.get("result", {}).get("operation_id")
        if not operation_id:
            raise RuntimeError("launch timeout test did not return operation_id")
        timeout_event = await call(socket, "launch-timeout", "debug.wait_for", {
            "event": "event.launch_timeout",
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "operation_id": operation_id,
            "timeout_ms": 5000,
        })
        if timeout_event.get("result", {}).get("matched") is not True:
            raise RuntimeError("session.launch timeout did not publish event.launch_timeout")
        status = await call(socket, "launch-status", "debug.operation_status", {
            "operation_id": operation_id,
        })
        if status.get("result", {}).get("status") != "failed" \
                or status.get("result", {}).get("error") != "launch timeout":
            raise RuntimeError("launch timeout did not update operation status")
        response = await call(socket, "close", "session.close")
        print(json.dumps(response, ensure_ascii=False))


async def control_lock_test(uri):
    async with websockets.connect(uri, ping_interval=None) as first, websockets.connect(uri, ping_interval=None) as second:
        response = await call(first, "acquire", "debug.control_acquire")
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("acquired") is not True:
            raise RuntimeError("first client could not acquire debug control")
        response = await call(second, "status", "debug.control_status")
        print(json.dumps(response, ensure_ascii=False))
        response = await call(second, "blocked", "debug.pause")
        print(json.dumps(response, ensure_ascii=False))
        if response.get("error", {}).get("code") != -32012:
            raise RuntimeError("second client was not blocked by control owner")
        response = await call(first, "release", "debug.control_release")
        print(json.dumps(response, ensure_ascii=False))
        response = await call(second, "acquire", "debug.control_acquire")
        print(json.dumps(response, ensure_ascii=False))
        if response.get("result", {}).get("acquired") is not True:
            raise RuntimeError("control was not transferable after release")
        response = await call(second, "release", "debug.control_release")
        print(json.dumps(response, ensure_ascii=False))


if __name__ == "__main__":
    uri = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18765/ws"
    if "--disconnect-test" in sys.argv:
        asyncio.run(disconnect_test(uri))
    elif "--auth-test" in sys.argv:
        asyncio.run(auth_test(uri, sys.argv[3] if len(sys.argv) > 3 else "dev-secret"))
    elif "--readonly-test" in sys.argv:
        asyncio.run(readonly_test(uri, sys.argv[3] if len(sys.argv) > 3 else "readonly-secret"))
    elif "--launch-test" in sys.argv:
        asyncio.run(launch_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--typed-breakpoint-test" in sys.argv:
        asyncio.run(typed_breakpoint_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--execution-test" in sys.argv:
        asyncio.run(execution_capability_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--initial-break-test" in sys.argv:
        asyncio.run(initial_break_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--environment-test" in sys.argv:
        asyncio.run(environment_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--exit-policy-test" in sys.argv:
        asyncio.run(exit_policy_test(uri, sys.argv[3] if len(sys.argv) > 3 else "keep", sys.argv[4] if len(sys.argv) > 4 else ".\\demo\\dns_demo.exe"))
    elif "--trace-test" in sys.argv:
        asyncio.run(trace_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--attach-test" in sys.argv:
        asyncio.run(attach_test(uri, sys.argv[3] if len(sys.argv) > 3 else "0"))
    elif "--run-to-test" in sys.argv:
        asyncio.run(run_to_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--run-to-pause-test" in sys.argv:
        asyncio.run(run_to_pause_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--run-until-context-test" in sys.argv:
        asyncio.run(run_until_context_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--exception-dump-test" in sys.argv:
        asyncio.run(exception_dump_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\exception_demo.exe"))
    elif "--ignore-count-test" in sys.argv:
        asyncio.run(ignore_count_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\exception_demo.exe"))
    elif "--launch-timeout-test" in sys.argv:
        asyncio.run(launch_timeout_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--control-lock-test" in sys.argv:
        asyncio.run(control_lock_test(uri))
    elif "--terminate-test" in sys.argv:
        asyncio.run(terminate_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--detach-test" in sys.argv:
        asyncio.run(detach_test(uri, sys.argv[3] if len(sys.argv) > 3 else ".\\demo\\dns_demo.exe"))
    elif "--limit-test" in sys.argv:
        asyncio.run(limit_test(uri))
    else:
        asyncio.run(main(uri, "--probe" in sys.argv))
