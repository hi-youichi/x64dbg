"""Verify two WebSocket clients can share one supervisor session."""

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


async def main(uri: str, token: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as first, websockets.connect(uri, ping_interval=None) as second:
        for socket in (first, second):
            authenticated = await call(socket, "auth", "session.authenticate", {"token": token})
            if "result" not in authenticated:
                raise AssertionError(authenticated)
        created = await call(first, "create", "session.create", {})
        session_id = created.get("result", {}).get("session_id")
        if not session_id:
            raise AssertionError(created)
        params = {"supervisor_session_id": session_id}
        first_result, second_result = await asyncio.gather(
            call(first, "same-id", "session.get", params),
            call(second, "same-id", "session.get", params),
        )
        for response in (first_result, second_result):
            if response.get("result", {}).get("session_id") != session_id:
                raise AssertionError(response)
        closed = await call(first, "close", "session.close", params)
        if "result" not in closed:
            raise AssertionError(closed)
    print(json.dumps({"session_id": session_id, "shared_clients": 2}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else "sup-secret",
    ))
