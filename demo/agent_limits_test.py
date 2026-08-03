"""Probe per-client request limiting and JSONL request auditing."""

import asyncio
import json
import sys

import websockets


async def main(uri: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        responses = []
        for request_id in range(3):
            await socket.send(json.dumps({
                "jsonrpc": "2.0",
                "id": request_id,
                "method": "session.get",
            }))
            responses.append(json.loads(await socket.recv()))

    if "result" not in responses[0]:
        raise AssertionError(f"first request was rejected: {responses[0]}")
    for response in responses[1:]:
        if response.get("error", {}).get("code") != -32010:
            raise AssertionError(f"request was not rate limited: {response}")
    print(json.dumps({"responses": responses}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18778/ws"))
