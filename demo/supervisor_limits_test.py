"""Verify Supervisor per-client request rate limiting."""

import asyncio
import json
import sys

import websockets


async def main(uri: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        responses = []
        for request_id in range(3):
            await socket.send(json.dumps({"jsonrpc": "2.0", "id": request_id, "method": "session.list"}))
            responses.append(json.loads(await socket.recv()))
    if "result" not in responses[0] or any(response.get("error", {}).get("code") != -32010 for response in responses[1:]):
        raise AssertionError(responses)
    print(json.dumps({"responses": responses}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws"))
