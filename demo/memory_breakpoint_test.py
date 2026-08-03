"""Exercise a real x64dbg memory write breakpoint through Agent RPC."""

import asyncio
import json
from pathlib import Path
import sys

import websockets

from agent_client import call


async def main(uri: str, program: str) -> None:
    program = str(Path(program).resolve())
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        baseline = await call(socket, "baseline", "session.get")
        launched = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["memory"],
            "initial_break": "entry",
        }, observed)
        if launched.get("result", {}).get("success") is not True:
            raise RuntimeError(launched)
        operation_id = launched.get("result", {}).get("operation_id")
        launch_done = await call(socket, "launch-done", "debug.wait_for", {
            "event": "event.command_completed",
            "operation_id": operation_id,
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        }, observed)
        if launch_done.get("result", {}).get("matched") is not True:
            raise RuntimeError(launch_done)
        for request_id in range(20, 100):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        else:
            raise RuntimeError("target did not reach a paused state")

        created = await call(socket, "create", "breakpoint.create", {
            "kind": "memory",
            "location": "watched_value",
            "access": "w",
            "restore": True,
            "name": "agent-memory-write",
        }, observed)
        breakpoint_id = created.get("result", {}).get("breakpoint_id")
        if not breakpoint_id or created.get("result", {}).get("success") is not True:
            raise RuntimeError(created)
        create_operation = created.get("result", {}).get("operation_id")
        for status_request_id in range(100, 120):
            status = await call(socket, status_request_id, "debug.operation_status", {
                "operation_id": create_operation,
            }, observed)
            state = status.get("result", {}).get("status")
            if state in ("completed", "failed", "cancelled"):
                if state != "completed":
                    raise RuntimeError({"create_status": status})
                break
            await asyncio.sleep(0.05)
        else:
            raise RuntimeError({"create_status": "timeout", "operation_id": create_operation})
        listed = await call(socket, "list", "breakpoint.list", {"typed_kind": "memory"})
        typed_entries = listed.get("result", {}).get("typed_breakpoints", [])
        matching = [item for item in typed_entries if item.get("breakpoint_id") == breakpoint_id]
        if not matching or not matching[0].get("native", {}).get("memory_size"):
            raise RuntimeError({"breakpoint_list": listed})
        before_hit = await call(socket, "before-hit", "session.get")
        hit = await call(socket, "hit", "debug.continue_until_any", {
            "events": ["event.breakpoint_hit", "event.process_exit", "event.exception"],
            "event_seq": before_hit.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        }, observed)
        event = hit.get("result", {}).get("event", {})
        params = event.get("params", {})
        detail = params.get("breakpoint_hit_detail", {})
        if hit.get("result", {}).get("matched") is not True \
                or event.get("method") != "event.breakpoint_hit" \
                or params.get("breakpoint_id") != breakpoint_id \
                or params.get("reason") != "memory_breakpoint" \
                or detail.get("kind") != "memory":
            raise RuntimeError({"hit": hit, "observed": observed[-12:]})
        if detail.get("access") != "write" or detail.get("configured_access") != "write" \
                or not detail.get("access_address") or not detail.get("breakpoint_address") \
                or detail.get("breakpoint_size", 0) <= 0:
            raise RuntimeError({"memory_detail": detail})
        await call(socket, "delete", "breakpoint.delete", {"breakpoint_id": breakpoint_id}, observed)
        await call(socket, "close", "session.close", observed=observed)
        print(json.dumps({"memory_breakpoint": "passed", "access": detail["access"],
                          "access_address": detail["access_address"]}))


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19095/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\exception_demo.exe",
    ))
