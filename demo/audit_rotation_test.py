"""Generate enough Supervisor audit traffic to verify .1 rotation."""

import asyncio
import json
import sys
from pathlib import Path

import websockets


async def main(uri: str, audit_path: str, method: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        for request_id in range(12000):
            await socket.send(json.dumps({"jsonrpc": "2.0", "id": request_id, "method": method}))
            response = json.loads(await socket.recv())
            if "result" not in response:
                raise AssertionError(response)
    rotated = Path(audit_path + ".1")
    if not rotated.exists() or rotated.stat().st_size == 0:
        raise AssertionError("audit rotation file was not created")
    print(json.dumps({"rotated": str(rotated), "bytes": rotated.stat().st_size}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18876/ws",
        sys.argv[2] if len(sys.argv) > 2 else "supervisor.jsonl",
        sys.argv[3] if len(sys.argv) > 3 else "session.list",
    ))
