"""Verify structured CFG instructions are available to an Agent."""

import asyncio
import json
from pathlib import Path
import sys

import websockets

from agent_client import call


async def main(uri: str, program: str) -> None:
    program = str(Path(program).resolve())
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
        operation_id = launched.get("result", {}).get("operation_id")
        completed = await call(socket, "launch-done", "debug.wait_for", {
            "event": "event.command_completed",
            "operation_id": operation_id,
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        }, observed)
        if completed.get("result", {}).get("matched") is not True:
            raise RuntimeError(completed)
        for request_id in range(20, 100):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.05)
        else:
            raise RuntimeError("target did not reach a paused state")
        analysis = await call(socket, "cfg", "debug.control_flow", {
            "entry": "hit_target",
            "max_nodes": 64,
        })
        result = analysis.get("result", {})
        nodes = result.get("nodes", [])
        instructions = [instruction for node in nodes for instruction in node.get("instructions", [])]
        if not result.get("entry_point") or not nodes or not instructions:
            raise RuntimeError({"analysis": analysis})
        if not any(item.get("detail", {}).get("instruction") for item in instructions):
            raise RuntimeError({"missing_instruction_detail": analysis})
        function_analysis = await call(socket, "function", "code.analyze", {"entry": "hit_target"})
        function_result = function_analysis.get("result", {})
        if not function_result.get("entry") or "function" not in function_result \
                or "argument" not in function_result or "loops" not in function_result \
                or "xrefs" not in function_result or "cfg" not in function_result:
            raise RuntimeError({"function_analysis": function_analysis})
        marked = await call(socket, "function-add", "debug.execute_command", {
            "command": "functionadd hit_target, hit_target+0x20"
        }, observed)
        if marked.get("result", {}).get("accepted") is not True:
            raise RuntimeError({"function_add": marked})
        for request_id in range(100, 120):
            status = await call(socket, f"function-status-{request_id}", "debug.operation_status", {
                "operation_id": marked["result"]["operation_id"]
            }, observed)
            if status.get("result", {}).get("status") in ("completed", "failed", "cancelled"):
                if status["result"]["status"] != "completed":
                    raise RuntimeError({"function_add_status": status})
                break
            await asyncio.sleep(0.05)
        function_list = await call(socket, "functions", "function.list", {"offset": 0, "limit": 1})
        function_items = function_list.get("result", {}).get("functions", [])
        if not function_items or not isinstance(function_items[0].get("start"), str) \
                or not isinstance(function_items[0].get("end"), str) \
                or "module" not in function_items[0]:
            raise RuntimeError({"function_list": function_list})
        annotation_set = await call(socket, "annotation-set", "annotations.set", {
            "address": "hit_target",
            "comment": "agent-comment",
            "label": "agent-label",
            "bookmark": True,
        })
        if annotation_set.get("result", {}).get("comment") != "agent-comment" \
                or annotation_set.get("result", {}).get("label") != "agent-label" \
                or annotation_set.get("result", {}).get("bookmark") is not True:
            raise RuntimeError({"annotation_set": annotation_set})
        annotation_list = await call(socket, "annotations-list", "annotations.list", {
            "offset": 0,
            "limit": 256,
        })
        annotation_items = annotation_list.get("result", {}).get("annotations", [])
        if not any(isinstance(item.get("address"), str)
                   and item.get("comment") == "agent-comment"
                   and item.get("label") == "agent-label"
                   and item.get("bookmark") is True
                   for item in annotation_items):
            raise RuntimeError({"annotations_list": annotation_list})
        await call(socket, "annotation-clear", "annotations.set", {
            "address": "hit_target",
            "comment": None,
            "label": None,
            "bookmark": False,
        })
        deleted = await call(socket, "function-delete", "debug.execute_command", {
            "command": "functiondel hit_target"
        }, observed)
        if deleted.get("result", {}).get("accepted") is not True:
            raise RuntimeError({"function_delete": deleted})
        await call(socket, "close", "session.close", observed=observed)
        print(json.dumps({"control_flow": "passed", "nodes": len(nodes),
                          "instructions": len(instructions),
                          "code_analyze": "passed", "function_list": "passed",
                          "annotations_list": "passed"}))


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:19097/ws",
        sys.argv[2] if len(sys.argv) > 2 else ".\\demo\\exception_demo.exe",
    ))
