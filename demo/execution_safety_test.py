"""Verify timeout safety for continue_until_any."""

import asyncio
import json
from pathlib import Path
import sys

import websockets

from agent_client import call


async def main(uri: str, program: str) -> None:
    async with websockets.connect(uri, ping_interval=None) as socket:
        launched = await call(socket, "launch", "session.launch", {
            "program": str(Path(program).resolve()),
            "initial_break": "entry",
        })
        if launched.get("result", {}).get("success") is not True:
            raise RuntimeError(launched)
        for request_id in range(10, 80):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.05)
        else:
            raise RuntimeError("target did not reach a paused state")
        timed_out = await call(socket, "timeout", "debug.continue_until_any", {
            "events": ["event.never"],
            "timeout_ms": 100,
        })
        result = timed_out.get("result", {})
        if result.get("matched") is not False or result.get("timeout") is not True \
                or result.get("paused_on_timeout") is not True:
            raise RuntimeError({"timeout": timed_out})
        await call(socket, "close", "session.close")
        print(json.dumps({"execution_safety": "passed", "paused_on_timeout": True}))


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19112/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\dns_demo.exe",
    ))
