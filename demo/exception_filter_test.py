"""Verify that continue_until_any can pass first-chance exceptions."""

import asyncio
import json
from pathlib import Path
import sys

import websockets

from agent_client import call


async def main(uri: str, program: str) -> None:
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        launched = await call(socket, "launch", "session.launch", {
            "program": str(Path(program).resolve()),
            "initial_break": "entry",
        })
        if launched.get("result", {}).get("success") is not True:
            raise RuntimeError(launched)
        operation_id = launched["result"]["operation_id"]
        completed = await call(socket, "launch-done", "debug.wait_for", {
            "event": "event.command_completed",
            "operation_id": operation_id,
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        })
        if completed.get("result", {}).get("matched") is not True:
            raise RuntimeError(completed)
        for request_id in range(20, 80):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.05)
        else:
            raise RuntimeError("target did not reach a paused state")
        result = await call(socket, "continue", "debug.continue_until_any", {
            "events": ["event.exception", "event.process_exit"],
            "ignore_first_chance_exceptions": True,
            "timeout_ms": 15000,
        })
        event = result.get("result", {}).get("event", {})
        params = event.get("params", {})
        if result.get("result", {}).get("matched") is not True \
                or event.get("method") != "event.exception" \
                or params.get("first_chance") is not False:
            raise RuntimeError({"continue_until_any": result})
        await call(socket, "close", "session.close")
        print(json.dumps({"exception_filter": "passed", "first_chance": "ignored",
                          "terminal_exception": "matched"}))


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19105/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\exception_demo.exe",
    ))
