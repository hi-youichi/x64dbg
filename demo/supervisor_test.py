"""Smoke test for the multi-process supervisor."""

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


async def main(uri: str, token: str | None) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        if token:
            authenticated = await call(socket, "auth", "session.authenticate", {"token": token})
            if "result" not in authenticated:
                raise AssertionError(authenticated)
        session_ids = []
        for request_id in (1, 2):
            created = await call(socket, request_id, "session.create", {})
            if "result" not in created:
                raise AssertionError(created)
            session_ids.append(created["result"]["session_id"])
        states = []
        for request_id, session_id in enumerate(session_ids, 10):
            state = await call(socket, request_id, "session.get", {"supervisor_session_id": session_id})
            if state.get("result", {}).get("session_id") != session_id:
                raise AssertionError(state)
            states.append(state["result"]["state"])
        listed = await call(socket, 20, "session.list")
        if not all(any(item.get("session_id") == session_id for item in listed.get("result", [])) for session_id in session_ids):
            raise AssertionError(listed)
        for request_id, session_id in enumerate(session_ids, 30):
            closed = await call(socket, request_id, "session.close", {"supervisor_session_id": session_id})
            if "result" not in closed:
                raise AssertionError(closed)
    print(json.dumps({"session_ids": session_ids, "states": states}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else None,
    ))
