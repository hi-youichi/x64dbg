"""Verify typed debugger database persistence through Agent RPC."""

import asyncio
import json
from pathlib import Path
import sys

import websockets

from agent_client import call


async def wait_operation(socket, operation_id, observed, prefix):
    for request_id in range(100, 180):
        response = await call(socket, f"{prefix}-{request_id}", "debug.operation_status", {
            "operation_id": operation_id,
        }, observed)
        status = response.get("result", {}).get("status")
        if status in ("completed", "failed", "cancelled"):
            if status != "completed":
                raise RuntimeError({"operation": response})
            return
        await asyncio.sleep(0.05)
    raise RuntimeError({"operation_id": operation_id, "status": "timeout"})


async def main(uri: str, program: str, database_path: str) -> None:
    program = str(Path(program).resolve())
    database = Path(database_path).resolve()
    database.parent.mkdir(parents=True, exist_ok=True)
    if database.exists():
        database.unlink()
    async with websockets.connect(uri, ping_interval=None) as socket:
        observed = []
        baseline = await call(socket, "baseline", "session.get")
        launched = await call(socket, "launch", "session.launch", {
            "program": program,
            "args": ["hits"],
            "initial_break": "entry",
        }, observed)
        if launched.get("result", {}).get("success") is not True:
            raise RuntimeError(launched)
        launch_operation = launched["result"]["operation_id"]
        launch_done = await call(socket, "launch-done", "debug.wait_for", {
            "event": "event.command_completed",
            "operation_id": launch_operation,
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        }, observed)
        if launch_done.get("result", {}).get("matched") is not True:
            raise RuntimeError(launch_done)
        for request_id in range(20, 100):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.05)
        else:
            raise RuntimeError("target did not reach a paused state")
        created = await call(socket, "create", "breakpoint.create", {
            "kind": "software", "location": "hit_target", "name": "persisted-hit"
        }, observed)
        if created.get("result", {}).get("success") is not True:
            raise RuntimeError(created)
        await wait_operation(socket, created["result"]["operation_id"], observed, "create")
        saved = await call(socket, "save", "database.save", {
            "path": str(database), "confirm": True
        }, observed)
        if saved.get("result", {}).get("accepted") is not True:
            raise RuntimeError(saved)
        await wait_operation(socket, saved["result"]["operation_id"], observed, "save")
        if not database.exists() or database.stat().st_size == 0:
            raise RuntimeError({"database": str(database), "exists": database.exists()})
        cleared = await call(socket, "clear", "database.clear", {"confirm": True}, observed)
        await wait_operation(socket, cleared["result"]["operation_id"], observed, "clear")
        loaded = await call(socket, "load", "database.load", {
            "path": str(database), "confirm": True
        }, observed)
        if loaded.get("result", {}).get("accepted") is not True:
            raise RuntimeError(loaded)
        await wait_operation(socket, loaded["result"]["operation_id"], observed, "load")
        listed = await call(socket, "list", "breakpoint.list")
        native = listed.get("result", {}).get("breakpoints", [])
        if not any(item.get("name") == "persisted-hit" for item in native):
            raise RuntimeError({"breakpoint_list": listed})
        await call(socket, "close", "session.close", observed=observed)
    database.unlink(missing_ok=True)
    print(json.dumps({"database_persistence": "passed"}))


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19099/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\exception_demo.exe",
        sys.argv[3] if len(sys.argv) > 3 else ".\\demo-output\\agent-persistence.dd64",
    ))
