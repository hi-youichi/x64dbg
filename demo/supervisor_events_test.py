"""Verify Supervisor event journaling and replay through session.events_since."""

import asyncio
import json
import sys

import websockets


async def call(socket, request_id, method, params=None):
    request = {"jsonrpc": "2.0", "id": request_id, "method": method}
    if params is not None:
        request["params"] = params
    await socket.send(json.dumps(request))
    while True:
        response = json.loads(await socket.recv())
        if response.get("id") == request_id:
            return response


async def main(uri: str, token: str, program: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        authenticated = await call(socket, "auth", "session.authenticate", {"token": token})
        if "result" not in authenticated:
            raise AssertionError(authenticated)
        created = await call(socket, "create", "session.create", {})
        session_id = created.get("result", {}).get("session_id")
        if not session_id:
            raise AssertionError(created)
        params = {
            "supervisor_session_id": session_id,
            "program": program,
            "initial_break": "none",
        }
        launched = await call(socket, "launch", "session.launch", params)
        if "result" not in launched:
            raise AssertionError(launched)
        replay = await call(socket, "events", "session.events_since", {
            "supervisor_session_id": session_id,
            "event_seq": 0,
        })
        result = replay.get("result", {})
        events = result.get("events", [])
        if not events or not all("supervisor_event_seq" in event.get("params", {}) for event in events):
            raise AssertionError(replay)
        closed = await call(socket, "close", "session.close", {"supervisor_session_id": session_id})
        if "result" not in closed:
            raise AssertionError(closed)
    print(json.dumps({"session_id": session_id, "events": len(events), "replay": "passed"}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else "sup-secret",
        sys.argv[3] if len(sys.argv) > 3 else "demo/exception_demo.exe",
    ))
