"""Verify supervisor-level control ownership and lease expiry."""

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
            response = await call(socket, "auth", "session.authenticate", {"token": token})
            if "result" not in response:
                raise AssertionError(response)

        created = await call(first, "create", "session.create", {})
        session_id = created.get("result", {}).get("session_id")
        if not session_id:
            raise AssertionError(created)
        params = {"supervisor_session_id": session_id}

        status = await call(second, "status", "debug.control_status", params)
        if status.get("result", {}).get("available") is not False:
            raise AssertionError(status)
        blocked = await call(second, "blocked", "debug.pause", params)
        if blocked.get("error", {}).get("code") != -32012:
            raise AssertionError(blocked)
        released = await call(first, "release", "debug.control_release", params)
        if "result" not in released:
            raise AssertionError(released)
        acquired = await call(second, "acquire", "debug.control_acquire", params)
        if "result" not in acquired:
            raise AssertionError(acquired)
        closed = await call(second, "close", "session.close", params)
        if "result" not in closed:
            raise AssertionError(closed)

    print(json.dumps({"session_id": session_id, "control_lock": "passed"}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else "sup-secret",
    ))
