"""Wait for a Supervisor child restart and verify the session remains addressable."""

import asyncio
import json
import sys

import websockets


async def receive_until(socket, predicate):
    while True:
        message = json.loads(await socket.recv())
        if predicate(message):
            return message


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
    async with websockets.connect(uri, ping_interval=None) as socket:
        await call(socket, "auth", "session.authenticate", {"token": token})
        created = await call(socket, "create", "session.create", {})
        session_id = created["result"]["session_id"]
        print(json.dumps({"session_id": session_id}), flush=True)
        await receive_until(socket, lambda message: message.get("method") == "event.supervisor_child_restarting")
        for request_id in range(10, 60):
            state = await call(socket, request_id, "session.get", {"supervisor_session_id": session_id})
            if state.get("result", {}).get("session_id") == session_id:
                print(json.dumps({"restarted": True, "state": state["result"]["state"]}))
                await call(socket, "close", "session.close", {"supervisor_session_id": session_id})
                return 0
            await asyncio.sleep(0.1)
    raise AssertionError("session did not become available after restart")


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else "sup-secret",
    ))
