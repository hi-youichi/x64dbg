"""Verify that concurrent execution controls are rejected deterministically."""

import asyncio
import json
from pathlib import Path
import sys

import websockets


async def main(uri: str, program: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        async def request(request_id, method, params=None):
            await socket.send(json.dumps({
                "jsonrpc": "2.0", "id": request_id, "method": method, "params": params or {},
            }))
            while True:
                message = json.loads(await socket.recv())
                if message.get("id") == request_id:
                    return message

        launched = await request("launch", "session.launch", {
            "program": str(Path(program).resolve()),
            "args": ["localhost"],
            "initial_break": "entry",
        })
        if launched.get("result", {}).get("success") is not True:
            raise AssertionError(launched)
        for request_id in range(10, 80):
            state = await request(request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.05)
        else:
            raise AssertionError("target did not reach paused state")

        await socket.send(json.dumps({
            "jsonrpc": "2.0", "id": "execution-1", "method": "debug.run_to",
            "params": {"expression": "resolve_hostname"},
        }))
        await socket.send(json.dumps({
            "jsonrpc": "2.0", "id": "execution-2", "method": "debug.run_to",
            "params": {"expression": "resolve_hostname"},
        }))
        responses = {}
        while len(responses) < 2:
            message = json.loads(await socket.recv())
            if message.get("id") in {"execution-1", "execution-2"}:
                responses[message["id"]] = message
        first = responses["execution-1"]
        second = responses["execution-2"]
        if first.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(first)
        if second.get("error", {}).get("code") != -32014 \
                or "active_command" not in second.get("error", {}).get("message", ""):
            raise AssertionError(second)
        operation_id = first["result"]["operation_id"]
        terminal = None
        for request_id in range(80, 140):
            status = await request(request_id, "debug.operation_status", {
                "operation_id": operation_id,
            })
            terminal = status.get("result", {}).get("status")
            if terminal in {"completed", "failed", "cancelled"}:
                break
            await asyncio.sleep(0.05)
        if terminal != "completed":
            raise AssertionError({"operation_id": operation_id, "status": terminal})
        control = await request("control-status", "debug.control_status")
        if control.get("result", {}).get("execution_busy"):
            raise AssertionError(control)
        await socket.send(json.dumps({
            "jsonrpc": "2.0", "id": "wait-execution", "method": "debug.continue_until_any",
            "params": {"events": ["event.process_exit"], "timeout_ms": 5000},
        }))
        await socket.send(json.dumps({
            "jsonrpc": "2.0", "id": "execution-3", "method": "debug.run_to",
            "params": {"expression": "resolve_hostname"},
        }))
        follow_up = {}
        while len(follow_up) < 2:
            message = json.loads(await socket.recv())
            if message.get("id") in {"wait-execution", "execution-3"}:
                follow_up[message["id"]] = message
        if follow_up["execution-3"].get("error", {}).get("code") != -32014:
            raise AssertionError(follow_up["execution-3"])
        if follow_up["wait-execution"].get("result", {}).get("matched") is not True:
            raise AssertionError(follow_up["wait-execution"])
        closed = await request("close", "session.close")
        if "result" not in closed:
            raise AssertionError(closed)
    print(json.dumps({"concurrency": "passed", "operation_id": operation_id}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19011/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\dns_demo.exe",
    ))
