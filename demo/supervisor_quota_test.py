"""Verify per-client session quota enforcement."""

import asyncio
import json
import sys

import websockets


async def call(socket, request_id):
    await socket.send(json.dumps({"jsonrpc": "2.0", "id": request_id, "method": "session.create", "params": {}}))
    while True:
        response = json.loads(await socket.recv())
        if response.get("id") == request_id:
            return response


async def main(uri: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        first = await call(socket, 1)
        second = await call(socket, 2)
        if "result" not in first or second.get("error", {}).get("code") != -32024:
            raise AssertionError((first, second))
        await socket.send(json.dumps({"jsonrpc": "2.0", "id": 3, "method": "session.close", "params": {"supervisor_session_id": first["result"]["session_id"]}}))
        print(json.dumps({"quota_error": second["error"]["code"]}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws"))
