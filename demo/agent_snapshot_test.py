"""Verify the single-RPC paused-state debug snapshot."""

import asyncio
import json
from pathlib import Path
import sys

import websockets


async def call(socket, request_id, method, params=None, observed=None):
    request = {"jsonrpc": "2.0", "id": request_id, "method": method, "params": params or {}}
    await socket.send(json.dumps(request))
    while True:
        response = json.loads(await socket.recv())
        if response.get("id") == request_id:
            return response
        if observed is not None:
            observed.append(response)


async def wait_operation(socket, operation_id, prefix):
    for index in range(80):
        status = await call(socket, f"{prefix}-{index}", "debug.operation_status", {
            "operation_id": operation_id,
        })
        state = status.get("result", {}).get("status")
        if state in {"completed", "failed", "cancelled"}:
            return status
        await asyncio.sleep(0.025)
    raise AssertionError({"operation_id": operation_id, "status": "timeout"})


async def main(uri: str, program: str) -> int:
    async with websockets.connect(uri, ping_interval=None) as socket:
        baseline = await call(socket, "baseline", "session.get")
        launched = await call(socket, "launch", "session.launch", {
            "program": str(Path(program).resolve()),
            "args": ["localhost"],
            "initial_break": "entry",
        })
        if launched.get("result", {}).get("success") is not True:
            raise AssertionError(launched)
        leased = await call(socket, "control-lease", "debug.control_acquire", {"lease_ms": 1200})
        if leased.get("result", {}).get("acquired") is not True \
                or leased.get("result", {}).get("lease_ms") != 1200:
            raise AssertionError(leased)
        await asyncio.sleep(1.5)
        expired_status = await call(socket, "control-lease-expired", "debug.control_status")
        if expired_status.get("result", {}).get("available") is not True \
                or expired_status.get("result", {}).get("owner_connection_id") is not None:
            raise AssertionError(expired_status)
        reacquired = await call(socket, "control-reacquire", "debug.control_acquire", {"lease_ms": 600000})
        if reacquired.get("result", {}).get("acquired") is not True:
            raise AssertionError(reacquired)
        renewed = await call(socket, "control-renew", "debug.control_renew", {"lease_ms": 600000})
        if renewed.get("result", {}).get("renewed") is not True \
                or renewed.get("result", {}).get("lease_ms") != 600000:
            raise AssertionError(renewed)
        for request_id in range(10, 80):
            state = await call(socket, request_id, "session.get")
            if state.get("result", {}).get("state") == "paused":
                break
            await asyncio.sleep(0.1)
        else:
            raise AssertionError("target did not reach paused state")
        process_info = await call(socket, "process-info", "process.info")
        process_result = process_info.get("result", {})
        if not process_result.get("pid") or process_result.get("architecture") not in ("x86", "x64") \
                or process_result.get("state") != "paused" or not process_result.get("identity") \
                or not process_result.get("image") or not process_result.get("parent_pid"):
            raise AssertionError(process_info)
        children = await call(socket, "process-children", "process.children")
        children_result = children.get("result", {})
        if children_result.get("parent_pid") != process_result.get("pid") \
                or children_result.get("count") != len(children_result.get("children", [])):
            raise AssertionError(children)
        waited = await call(socket, "wait-any", "debug.wait_for_any", {
            "events": ["event.process_started", "event.debug_stopped"],
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
            "timeout_ms": 1000,
        })
        if waited.get("result", {}).get("matched") is not True:
            raise AssertionError(waited)
        lifecycle_history = await call(socket, "lifecycle-history", "session.events_since", {
            "event_seq": baseline.get("result", {}).get("event_seq", 0),
        })
        started_events = [event for event in lifecycle_history.get("result", {}).get("events", [])
                          if event.get("method") == "event.process_started"]
        if started_events and started_events[-1].get("params", {}).get("identity") != process_result.get("identity"):
            raise AssertionError(lifecycle_history)
        ack_state = await call(socket, "ack-state", "session.get")
        ack_seq = ack_state.get("result", {}).get("event_seq", 0)
        acknowledged = await call(socket, "ack-events", "events.ack", {"event_seq": ack_seq})
        if acknowledged.get("result", {}).get("acknowledged_event_seq") != ack_seq \
                or acknowledged.get("result", {}).get("unacked_event_count") != 0:
            raise AssertionError(acknowledged)
        if ack_seq > 0:
            backwards_ack = await call(socket, "ack-events-backwards", "events.ack", {"event_seq": 0})
            if backwards_ack.get("error", {}).get("code") != -32602:
                raise AssertionError(backwards_ack)
        reconnected = await call(socket, "reconnect-with-ack", "session.reconnect", {
            "session_id": ack_state.get("result", {}).get("session_id"),
            "ack_event_seq": ack_seq,
        })
        if reconnected.get("result", {}).get("acknowledged_event_seq") != ack_seq \
                or not isinstance(reconnected.get("result", {}).get("recoverable_operations"), list) \
                or "operation_floor" not in reconnected.get("result", {}) \
                or "latest_operation_id" not in reconnected.get("result", {}):
            raise AssertionError(reconnected)
        snapshot_annotation = await call(socket, "snapshot-annotation-set", "annotations.set", {
            "address": "cip",
            "comment": "snapshot-comment",
            "label": "snapshot-label",
            "bookmark": True,
        })
        if snapshot_annotation.get("result", {}).get("label") != "snapshot-label":
            raise AssertionError(snapshot_annotation)
        snapshot = await call(socket, "snapshot", "debug.snapshot", {
            "include": ["context", "registers", "threads", "thread_contexts", "instruction", "source", "annotations", "breakpoints", "stack", "stack_trace"],
            "stack_size": 128,
        })
        result = snapshot.get("result", {})
        if result.get("schema") != 1 or "context" not in result or "registers" not in result \
                or "instruction" not in result or "source" not in result or "annotations" not in result \
                or "breakpoints" not in result or "stack_trace" not in result:
            raise AssertionError(snapshot)
        if result.get("annotations", {}).get("label") != "snapshot-label" \
                or result.get("annotations", {}).get("comment") != "snapshot-comment" \
                or result.get("annotations", {}).get("bookmark") is not True:
            raise AssertionError({"snapshot_annotations": snapshot})
        await call(socket, "snapshot-annotation-clear", "annotations.set", {
            "address": "cip", "comment": None, "label": None, "bookmark": False,
        })
        stack_frames = result.get("stack_trace", {}).get("frames", [])
        if not stack_frames:
            raise AssertionError(snapshot)
        frame_probe = await call(socket, "stack-frame", "debug.stack_frame", {
            "index": 0, "stack_before": 8, "stack_after": 32,
        })
        frame_result = frame_probe.get("result", {})
        if frame_result.get("index") != 0 or not frame_result.get("stack_address") \
                or not frame_result.get("return_address") \
                or len(frame_result.get("data_hex", "")) != 80:
            raise AssertionError(frame_probe)
        if not result["context"].get("stop_id"):
            raise AssertionError(snapshot)
        context = await call(socket, "context-simd", "debug.context", {"include_simd": True, "include_debug": True})
        simd = context.get("result", {}).get("simd", {})
        zmm = simd.get("zmm", [])
        if len(zmm) not in (8, 32) or not all(len(item.get("data_hex", "")) == 128 for item in zmm) \
                or len(simd.get("opmask", [])) != 8 or "mxcsr" not in simd:
            raise AssertionError(context)
        debug_context = context.get("result", {}).get("debug", {})
        if not all(name in debug_context for name in ("dr0", "dr1", "dr2", "dr3", "dr6", "dr7")) \
                or set(debug_context.get("segments", {})) != {"cs", "ss", "ds", "es", "fs", "gs"}:
            raise AssertionError(context)
        simd_write = await call(socket, "simd-write", "registers.write", {
            "confirm": True,
            "simd": {"zmm0": zmm[0]["data_hex"]},
        })
        if simd_write.get("result", {}).get("count") != 1 \
                or simd_write["result"].get("simd_count") != 1:
            raise AssertionError(simd_write)
        partial_simd_write = await call(socket, "simd-partial-write", "registers.write", {
            "confirm": True,
            "simd": {
                "xmm0": zmm[0]["data_hex"][:32],
                "ymm0": zmm[0]["data_hex"][:64],
            },
        })
        if partial_simd_write.get("result", {}).get("count") != 2 \
                or partial_simd_write["result"].get("simd_count") != 2:
            raise AssertionError(partial_simd_write)
        invalid_simd_write = await call(socket, "simd-width-probe", "registers.write", {
            "confirm": True,
            "simd": {"zmm0": "00"},
        })
        if invalid_simd_write.get("error", {}).get("code") != -32004:
            raise AssertionError(invalid_simd_write)
        before_invalid_create = await call(socket, "before-invalid-create", "breakpoint.list")
        before_typed_count = len(before_invalid_create.get("result", {}).get("typed_breakpoints", []))
        invalid_create = await call(socket, "batch-create-invalid", "breakpoint.batch", {
            "operations": [
                {"action": "create", "kind": "software", "location": "cip"},
                {"action": "create", "kind": "not-a-breakpoint", "location": "cip+1"},
            ],
        })
        if invalid_create.get("error", {}).get("code") != -32602:
            raise AssertionError(invalid_create)
        after_invalid_create = await call(socket, "after-invalid-create", "breakpoint.list")
        if len(after_invalid_create.get("result", {}).get("typed_breakpoints", [])) != before_typed_count:
            raise AssertionError(after_invalid_create)
        created = await call(socket, "batch-create", "breakpoint.batch", {
            "operations": [
                {"action": "create", "kind": "software", "location": "cip",
                 "properties": {"name": "batch-created",
                                "condition": {"all": ["1", "1"]}}},
                {"action": "create", "kind": "software", "location": "cip+1"},
            ],
        })
        if created.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(created)
        created_breakpoints = [item.get("breakpoint_id") for item in created.get("result", {}).get("breakpoint_batch", [])]
        if len(created_breakpoints) != 2 or not all(created_breakpoints):
            raise AssertionError(created)
        created_items = created.get("result", {}).get("breakpoint_batch", [])
        if "&&" not in created_items[0].get("breakpoint_properties", {}).get("condition", ""):
            raise AssertionError(created)
        filtered_breakpoints = await call(socket, "typed-breakpoint-page", "breakpoint.list", {
            "typed_kind": "software",
            "typed_limit": 1,
        })
        if filtered_breakpoints.get("result", {}).get("typed_total", 0) < 2 \
                or len(filtered_breakpoints.get("result", {}).get("typed_breakpoints", [])) != 1 \
                or filtered_breakpoints.get("result", {}).get("typed_has_more") is not True:
            raise AssertionError(filtered_breakpoints)
        invalid_batch = await call(socket, "batch-invalid", "breakpoint.batch", {
            "operations": [
                {"action": "disable", "breakpoint_id": created_breakpoints[0]},
                {"action": "disable", "breakpoint_id": "missing-breakpoint-id"},
            ],
        })
        if invalid_batch.get("error", {}).get("code") != -32009:
            raise AssertionError(invalid_batch)
        disabled = await call(socket, "batch-disable", "breakpoint.batch", {
            "operations": [{"action": "disable", "breakpoint_id": item} for item in created_breakpoints],
        })
        if disabled.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(disabled)
        enabled = await call(socket, "batch-enable", "breakpoint.batch", {
            "operations": [{"action": "enable", "breakpoint_id": item} for item in created_breakpoints],
        })
        if enabled.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(enabled)
        invalid_update = await call(socket, "batch-update-invalid", "breakpoint.batch", {
            "operations": [
                {"action": "update", "breakpoint_id": created_breakpoints[0],
                 "properties": {"name": "must-not-apply"}},
                {"action": "update", "breakpoint_id": created_breakpoints[1],
                 "properties": {"unknown_property": "reject"}},
            ],
        })
        if invalid_update.get("error", {}).get("code") != -32602:
            raise AssertionError(invalid_update)
        updated = await call(socket, "batch-update", "breakpoint.batch", {
            "operations": [
                {"action": "update", "breakpoint_id": created_breakpoints[0],
                 "properties": {"name": "agent-batch", "condition": "1", "fast_resume": True}},
                {"action": "update", "breakpoint_id": created_breakpoints[1],
                 "properties": {"silent": True, "condition": {"any": ["1", "1"]}}},
            ],
        })
        if updated.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(updated)
        listed = await call(socket, "batch-update-list", "breakpoint.list")
        typed = {item.get("breakpoint_id"): item for item in listed.get("result", {}).get("typed_breakpoints", [])}
        if typed.get(created_breakpoints[0], {}).get("properties", {}).get("name") != "agent-batch" \
                or typed.get(created_breakpoints[0], {}).get("properties", {}).get("fast_resume") is not True \
                or typed.get(created_breakpoints[0], {}).get("properties", {}).get("condition") != "1" \
                or typed.get(created_breakpoints[1], {}).get("properties", {}).get("silent") is not True \
                or "||" not in typed.get(created_breakpoints[1], {}).get("properties", {}).get("condition", ""):
            raise AssertionError(listed)
        reset = await call(socket, "batch-reset-hit-count", "breakpoint.batch", {
            "operations": [
                {"action": "hit_count_reset", "breakpoint_id": created_breakpoints[0], "hit_count": 0},
                {"action": "hit_count_reset", "breakpoint_id": created_breakpoints[1]},
            ],
        })
        if reset.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(reset)
        reset_list = await call(socket, "batch-reset-status", "breakpoint.list")
        reset_typed = {item.get("breakpoint_id"): item for item in reset_list.get("result", {}).get("typed_breakpoints", [])}
        if any(reset_typed.get(item, {}).get("status", {}).get("agent_hit_count") != 0
               for item in created_breakpoints):
            raise AssertionError(reset_list)
        invalid_reset = await call(socket, "batch-reset-hit-count-invalid", "breakpoint.batch", {
            "operations": [{"action": "hit_count_reset", "breakpoint_id": created_breakpoints[0], "hit_count": -1}],
        })
        if invalid_reset.get("error", {}).get("code") != -32602:
            raise AssertionError(invalid_reset)
        deleted = await call(socket, "batch-delete", "breakpoint.batch", {
            "operations": [{"action": "delete", "breakpoint_id": item} for item in created_breakpoints],
        })
        if deleted.get("result", {}).get("breakpoint_batch_count") != 2:
            raise AssertionError(deleted)
        lightweight = await call(socket, "lightweight-snapshot", "debug.snapshot", {
            "include": ["context"],
            "stack_size": 0,
        })
        lightweight_result = lightweight.get("result", {})
        if "error" in lightweight or "context" not in lightweight_result \
                or "stack" in lightweight_result:
            raise AssertionError(lightweight)
        threads = await call(socket, "threads", "threads.list")
        thread_items = threads.get("result", {}).get("threads", [])
        if not thread_items:
            raise AssertionError(threads)
        thread_contexts = result.get("thread_contexts", {})
        context_items = thread_contexts.get("contexts", [])
        if thread_contexts.get("count") != len(thread_items) or not context_items \
                or context_items[0].get("thread_id") != thread_items[0]["id"] \
                or context_items[0].get("valid") is not True:
            raise AssertionError(snapshot)
        thread_context = await call(socket, "thread-context", "threads.context", {
            "thread_id": thread_items[0]["id"],
        })
        if "result" not in thread_context or thread_context["result"].get("thread_id") != thread_items[0]["id"] \
                or "registers" not in thread_context["result"]:
            raise AssertionError(thread_context)
        selected_thread = await call(socket, "select-thread", "threads.select", {
            "thread_id": thread_items[0]["id"],
        })
        if selected_thread.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(selected_thread)
        if (await wait_operation(socket, selected_thread["result"]["operation_id"], "select-status")) \
                .get("result", {}).get("status") != "completed":
            raise AssertionError(selected_thread)
        suspended_all = await call(socket, "suspend-all-threads", "threads.suspend_all")
        if suspended_all.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(suspended_all)
        if (await wait_operation(socket, suspended_all["result"]["operation_id"], "suspend-status")) \
                .get("result", {}).get("status") != "completed":
            raise AssertionError(suspended_all)
        resumed_all = await call(socket, "resume-all-threads", "threads.resume_all")
        if resumed_all.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(resumed_all)
        if (await wait_operation(socket, resumed_all["result"]["operation_id"], "resume-status")) \
                .get("result", {}).get("status") != "completed":
            raise AssertionError(resumed_all)
        named_thread = await call(socket, "set-thread-name", "threads.set_name", {
            "thread_id": thread_items[0]["id"], "name": "agent-thread",
        })
        if named_thread.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(named_thread)
        if (await wait_operation(socket, named_thread["result"]["operation_id"], "name-status")) \
                .get("result", {}).get("status") != "completed":
            raise AssertionError(named_thread)
        prioritized_thread = await call(socket, "set-thread-priority", "threads.set_priority", {
            "thread_id": thread_items[0]["id"], "priority": "normal",
        })
        if prioritized_thread.get("result", {}).get("operation_id", 0) < 1:
            raise AssertionError(prioritized_thread)
        if (await wait_operation(socket, prioritized_thread["result"]["operation_id"], "priority-status")) \
                .get("result", {}).get("status") != "completed":
            raise AssertionError(prioritized_thread)
        subscribed = await call(socket, "subscribe-thread", "events.subscribe", {
            "events": ["event.debug_stopped"],
            "thread_id": thread_items[0]["id"],
            "kind": "breakpoint",
        })
        if subscribed.get("result", {}).get("thread_id") != thread_items[0]["id"] \
                or subscribed.get("result", {}).get("kind") != "breakpoint":
            raise AssertionError(subscribed)
        unsubscribed = await call(socket, "unsubscribe-thread", "events.unsubscribe")
        if unsubscribed.get("result", {}).get("thread_id") is not None:
            raise AssertionError(unsubscribed)
        kind_subscription = await call(socket, "subscribe-kind", "events.subscribe", {
            "events": ["event.command_completed"],
            "kind": "agent_kind_that_does_not_exist",
        })
        if kind_subscription.get("result", {}).get("kind") != "agent_kind_that_does_not_exist":
            raise AssertionError(kind_subscription)
        kind_observed = []
        await call(socket, "kind-command", "debug.execute_command", {
            "command": "snapshot_kind_filter_probe",
        }, kind_observed)
        await call(socket, "kind-drain", "session.get", observed=kind_observed)
        if any(message.get("method") == "event.command_completed"
               and message.get("params", {}).get("command") == "snapshot_kind_filter_probe"
               for message in kind_observed):
            raise AssertionError("event kind filter leaked a non-matching event")
        await call(socket, "clear-kind", "events.unsubscribe")
        seed = await call(socket, "operation-seed", "debug.execute_command", {
            "command": "snapshot_operation_filter_seed",
        })
        seed_operation = seed.get("result", {}).get("operation_id")
        if not isinstance(seed_operation, int) or seed_operation < 1:
            raise AssertionError(seed)
        claimed = await call(socket, "claim-operation", "debug.operation_claim", {
            "operation_id": seed_operation,
        })
        if "error" in claimed:
            if claimed["error"].get("code") != -32009:
                raise AssertionError(claimed)
        elif claimed.get("result", {}).get("claimed") is not True \
                or claimed.get("result", {}).get("owner_connection_id") is None:
            raise AssertionError(claimed)
        next_operation = seed_operation + 1
        operation_subscription = await call(socket, "subscribe-operation", "events.subscribe", {
            "events": ["event.command_completed"],
            "operation_id": next_operation,
        })
        if operation_subscription.get("result", {}).get("operation_id") != next_operation:
            raise AssertionError(operation_subscription)
        operation_observed = []
        next_command = await call(socket, "operation-filtered-command", "debug.execute_command", {
            "command": "snapshot_operation_filter_probe",
        }, operation_observed)
        if next_command.get("result", {}).get("operation_id") != next_operation:
            raise AssertionError(next_command)
        await call(socket, "operation-drain", "session.get", observed=operation_observed)
        if not any(message.get("method") == "event.command_completed"
                   and message.get("params", {}).get("operation_id") == next_operation
                   for message in operation_observed):
            raise AssertionError("event operation_id filter did not deliver the matching event")
        await call(socket, "clear-operation", "events.unsubscribe")
        cip = result["context"].get("registers", {}).get("cip")
        annotation_set = await call(socket, "annotation-set", "annotations.set", {
            "address": cip,
            "label": "agent_test_label",
        })
        if "result" not in annotation_set or annotation_set["result"].get("label") != "agent_test_label":
            raise AssertionError(annotation_set)
        annotation_clear = await call(socket, "annotation-clear", "annotations.set", {
            "address": cip,
            "label": None,
        })
        if "result" not in annotation_clear or annotation_clear["result"].get("label") == "agent_test_label":
            raise AssertionError(annotation_clear)
        registers_write = await call(socket, "registers-write", "registers.write", {
            "confirm": True,
            "stop_id": result["context"].get("stop_id"),
            "registers": {"cax": result["context"]["registers"]["cax"]},
            "expected_registers": {"cax": result["context"]["registers"]["cax"]},
        })
        if "result" not in registers_write or registers_write["result"].get("count") != 1 \
                or registers_write["result"].get("updated", [{}])[0].get("register") != "cax" \
                or "old_value" not in registers_write["result"].get("updated", [{}])[0]:
            raise AssertionError(registers_write)
        wrong_register_precondition = await call(socket, "registers-write-precondition", "registers.write", {
            "confirm": True,
            "stop_id": result["context"].get("stop_id"),
            "registers": {"cax": result["context"]["registers"]["cax"]},
            "expected_registers": {"cax": "0xFFFFFFFFFFFFFFFF"},
        })
        if wrong_register_precondition.get("error", {}).get("code") != -32004 \
                or "precondition" not in wrong_register_precondition.get("error", {}).get("message", ""):
            raise AssertionError(wrong_register_precondition)
        disassembly = await call(socket, "disassembly", "disassemble", {"address": cip, "count": 4})
        instructions = disassembly.get("result", {}).get("instructions", [])
        if not instructions or "bytes" not in instructions[0] \
                or "arguments" not in instructions[0] \
                or len(instructions[0]["arguments"]) != instructions[0].get("argcount"):
            raise AssertionError(disassembly)
        memory_hash = await call(socket, "memory-hash", "memory.hash", {
            "address": cip,
            "size": 16,
        })
        if "result" not in memory_hash or memory_hash["result"].get("algorithm") != "sha256" \
                or len(memory_hash["result"].get("hash", "")) != 64:
            raise AssertionError(memory_hash)
        assembled = await call(socket, "assemble", "code.assemble", {
            "stop_id": result["context"].get("stop_id"),
            "confirm": True,
            "address": cip,
            "instruction": instructions[0]["instruction"],
        })
        if "result" not in assembled or assembled["result"].get("success") is not True \
                or assembled["result"].get("address") != cip:
            raise AssertionError(assembled)
        patch_byte = "90" if not instructions[0]["bytes"].lower().startswith("90") else "cc"
        patch_apply = await call(socket, "patch-apply", "patch.apply", {
            "address": cip,
            "data_hex": patch_byte,
            "confirm": True,
        })
        if "result" not in patch_apply or patch_apply["result"].get("new_data_hex") != patch_byte \
                or "old_data_hex" not in patch_apply["result"]:
            raise AssertionError(patch_apply)
        patch_restore = await call(socket, "patch-restore", "patch.restore", {
            "address": cip,
            "confirm": True,
        })
        if "result" not in patch_restore or patch_restore["result"].get("restored") is not True:
            raise AssertionError(patch_restore)
        search_page = await call(socket, "memory-search-page", "memory.search", {
            "pattern": "??",
            "offset": 0,
            "limit": 2,
        })
        search_result = search_page.get("result", {})
        if "matches" not in search_result or search_result.get("offset") != 0 \
                or search_result.get("limit") != 2:
            raise AssertionError(search_page)
        if search_result.get("next_offset") is not None:
            search_next = await call(socket, "memory-search-next", "memory.search", {
                "pattern": "??",
                "offset": search_result["next_offset"],
                "limit": 2,
            })
            if search_next.get("result", {}).get("offset") != search_result["next_offset"]:
                raise AssertionError(search_next)
        string_search = await call(socket, "string-search", "memory.search_string", {
            "text": "MZ",
            "encoding": "ascii",
            "limit": 2,
        })
        string_result = string_search.get("result", {})
        if string_result.get("query") != "MZ" or string_result.get("encoding") != "ascii" \
                or "matches" not in string_result:
            raise AssertionError(string_search)
        control_flow = await call(socket, "control-flow", "debug.control_flow", {
            "entry": cip,
            "max_nodes": 128,
        })
        if "result" not in control_flow or not control_flow["result"].get("nodes"):
            raise AssertionError(control_flow)
        modules = await call(socket, "modules", "modules.list")
        module_items = modules.get("result", {}).get("modules", [])
        if not module_items:
            raise AssertionError(modules)
        module_snapshot = await call(socket, "module-snapshot", "debug.module_snapshot", {
            "module": module_items[0]["name"],
        })
        if "result" not in module_snapshot or module_snapshot["result"].get("module") != module_items[0]["name"]:
            raise AssertionError(module_snapshot)
        pointer_chain = await call(socket, "pointer-chain", "memory.pointer_chain", {
            "base": "csp",
            "offsets": [0],
        })
        if not pointer_chain.get("result", {}).get("steps"):
            raise AssertionError(pointer_chain)
        pointer_search = await call(socket, "pointer-search", "memory.find_pointers", {
            "target": cip,
            "max_results": 16,
            "max_scan_bytes": 8 * 1024 * 1024,
        })
        if "result" not in pointer_search or "matches" not in pointer_search["result"]:
            raise AssertionError(pointer_search)
        references = await call(socket, "references", "search.references", {
            "target": cip,
            "offset": 0,
            "limit": 1,
        })
        reference_result = references.get("result", {})
        if "target" not in reference_result or reference_result.get("offset") != 0 \
                or reference_result.get("limit") != 1 or "references" not in reference_result:
            raise AssertionError(references)
        read_many = await call(socket, "read-many", "memory.read_many", {
            "reads": [
                {"address": result["context"]["registers"]["csp"], "size": 8},
                {"address": result["context"]["registers"]["cip"], "size": 8},
            ],
        })
        if "result" not in read_many or read_many["result"].get("count") != 2 \
                or not all(item.get("valid") for item in read_many["result"].get("reads", [])):
            raise AssertionError(read_many)
        first_read = read_many["result"]["reads"][0]["result"]
        direct_write = await call(socket, "direct-write", "memory.write", {
            "address": first_read["address"],
            "data_hex": first_read["data_hex"][:2],
            "expected_data_hex": first_read["data_hex"][:2],
            "confirm": True,
            "stop_id": result["context"]["stop_id"],
        })
        direct_result = direct_write.get("result", {})
        if direct_result.get("old_data_hex") != first_read["data_hex"][:2] \
                or direct_result.get("new_data_hex") != first_read["data_hex"][:2]:
            raise AssertionError(direct_write)
        protect = await call(socket, "protect-page", "memory.protect", {
            "address": result["context"]["registers"]["csp"],
            "rights": "ReadWrite",
            "confirm": True,
            "stop_id": result["context"]["stop_id"],
        })
        protect_result = protect.get("result", {})
        if "old_rights" not in protect_result or "new_rights" not in protect_result:
            raise AssertionError(protect)
        restore_protect = await call(socket, "restore-page-rights", "memory.protect", {
            "address": result["context"]["registers"]["csp"],
            "rights": protect_result["old_rights"],
            "expected_rights": protect_result["new_rights"],
            "confirm": True,
            "stop_id": result["context"]["stop_id"],
        })
        if "result" not in restore_protect \
                or restore_protect["result"].get("new_rights") != protect_result["old_rights"]:
            raise AssertionError(restore_protect)
        wrong_rights = "----" if protect_result["old_rights"] != "----" else "-R--"
        protect_precondition_failure = await call(socket, "protect-precondition", "memory.protect", {
            "address": result["context"]["registers"]["csp"],
            "rights": "ReadWrite",
            "expected_rights": wrong_rights,
            "confirm": True,
            "stop_id": result["context"]["stop_id"],
        })
        if protect_precondition_failure.get("error", {}).get("code") != -32004 \
                or "precondition" not in protect_precondition_failure.get("error", {}).get("message", ""):
            raise AssertionError(protect_precondition_failure)
        wrong_expected = "00" if first_read["data_hex"][:2].upper() != "00" else "FF"
        precondition_failure = await call(socket, "direct-write-precondition", "memory.write", {
            "address": first_read["address"], "data_hex": first_read["data_hex"][:2],
            "expected_data_hex": wrong_expected, "confirm": True,
            "stop_id": result["context"]["stop_id"],
        })
        if precondition_failure.get("error", {}).get("code") != -32004 \
                or "precondition" not in precondition_failure.get("error", {}).get("message", ""):
            raise AssertionError(precondition_failure)
        missing_write_confirm = await call(socket, "write-missing-confirm", "memory.write", {
            "address": result["context"]["registers"]["cip"],
            "data_hex": first_read["data_hex"][:2],
        })
        if missing_write_confirm.get("error", {}).get("code") != -32004 \
                or "confirm=true" not in missing_write_confirm.get("error", {}).get("message", ""):
            raise AssertionError(missing_write_confirm)
        write_many = await call(socket, "write-many", "memory.write_many", {
            "confirm": True,
            "atomic": True,
            "writes": [
                {"address": first_read["address"], "data_hex": first_read["data_hex"]},
                {"address": read_many["result"]["reads"][1]["result"]["address"],
                 "data_hex": read_many["result"]["reads"][1]["result"]["data_hex"]},
            ],
        })
        if "result" not in write_many or write_many["result"].get("count") != 2 \
                or not all(item.get("valid") for item in write_many["result"].get("writes", [])):
            raise AssertionError(write_many)
        if write_many["result"].get("atomic") is not True \
                or write_many["result"].get("committed") is not True \
                or write_many["result"].get("rolled_back") is not False:
            raise AssertionError(write_many)
        evaluations = await call(socket, "evaluate-many", "evaluate_many", {
            "expressions": ["cip", "csp", "this_is_not_an_expression"],
        })
        evaluation_results = evaluations.get("result", {}).get("results", [])
        if len(evaluation_results) != 3 or evaluation_results[2].get("valid") is not False:
            raise AssertionError(evaluations)
        trace_records = await call(socket, "trace-records", "debug.trace_records", {
            "offset": 0,
            "limit": 8,
        })
        if "result" not in trace_records or "records" not in trace_records["result"]:
            raise AssertionError(trace_records)
        coverage_summary = await call(socket, "coverage-summary", "debug.coverage.summary", {
            "offset": 0,
            "limit": 1,
        })
        coverage_result = coverage_summary.get("result", {})
        if "error" in coverage_summary or coverage_result.get("schema") != 1 \
                or "modules" not in coverage_result or "pages" not in coverage_result \
                or "executed_bytes" not in coverage_result:
            raise AssertionError(coverage_summary)
        event_summary = await call(socket, "event-summary", "session.event_summary", {
            "event_seq": 0,
            "methods": ["event.process_started", "event.debug_stopped"],
        })
        if "result" not in event_summary or "counts" not in event_summary["result"]:
            raise AssertionError(event_summary)
        operation_history = await call(socket, "operation-history", "debug.operation_history", {
            "limit": 16,
            "since_operation_id": 0,
        })
        if "result" not in operation_history or "operations" not in operation_history["result"] \
                or operation_history["result"].get("since_operation_id") != 0:
            raise AssertionError(operation_history)
        if operation_history["result"]["operations"] \
                and "operation_id" not in operation_history["result"]["operations"][-1]:
            raise AssertionError(operation_history)
        stop_history = await call(socket, "stop-history", "debug.stop_history", {
            "limit": 8,
            "after_stop_id": 0,
        })
        if "result" not in stop_history or "stops" not in stop_history["result"] \
                or stop_history["result"].get("after_stop_id") != 0:
            raise AssertionError(stop_history)
        stop_events = stop_history["result"]["stops"]
        stopped_thread_id = next(
            (event.get("params", {}).get("thread_id")
             for event in reversed(stop_events)
             if event.get("method") == "event.debug_stopped"
             and event.get("params", {}).get("thread_id") is not None),
            None,
        )
        if stopped_thread_id is not None:
            thread_wait = await call(socket, "wait-thread", "debug.wait_for", {
                "event": "event.debug_stopped",
                "event_seq": 0,
                "thread_id": stopped_thread_id,
                "timeout_ms": 1000,
            })
            if thread_wait.get("result", {}).get("matched") is not True \
                    or thread_wait["result"]["event"].get("params", {}).get("thread_id") != stopped_thread_id:
                raise AssertionError(thread_wait)
        stop_ids = []
        for stop_event in stop_events:
            stop_id = stop_event.get("params", {}).get("stop_id")
            if stop_id is not None and stop_id not in stop_ids:
                stop_ids.append(stop_id)
        if len(stop_ids) >= 2:
            stop_diff = await call(socket, "stop-diff", "debug.stop_diff", {
                "from_stop_id": stop_ids[-2],
                "to_stop_id": stop_ids[-1],
            })
            if "result" not in stop_diff or "changed" not in stop_diff["result"] \
                    or stop_diff["result"].get("from_stop_id") != stop_ids[-2]:
                raise AssertionError(stop_diff)
        triage = await call(socket, "triage", "debug.auto_triage", {
            "recent_events": 8,
        })
        triage_result = triage.get("result", {})
        if "context" not in triage_result or "stack_trace" not in triage_result \
                or "instruction" not in triage_result or "source" not in triage_result \
                or "annotations" not in triage_result \
                or "stop_reason" not in triage_result \
                or "stop_event" not in triage_result or "recent_events" not in triage_result \
                or "recent_operations" not in triage_result:
            raise AssertionError(triage)
        watch_created = await call(socket, "watch-create", "watch.create", {
            "expression": "cip", "name": "current-cip",
        })
        watch_id = watch_created.get("result", {}).get("watch_id")
        if not watch_id or watch_created.get("result", {}).get("current", {}).get("valid") is not True:
            raise AssertionError(watch_created)
        watch_list = await call(socket, "watch-list", "watch.list", {"include_values": True})
        watch_items = watch_list.get("result", {}).get("watches", [])
        if not any(item.get("watch_id") == watch_id and item.get("name") == "current-cip" for item in watch_items):
            raise AssertionError(watch_list)
        watch_updated = await call(socket, "watch-update", "watch.update", {
            "watch_id": watch_id, "name": "current-instruction-pointer",
        })
        if watch_updated.get("result", {}).get("name") != "current-instruction-pointer":
            raise AssertionError(watch_updated)
        misaligned_hardware = await call(socket, "hardware-alignment-check", "breakpoint.create", {
            "kind": "hardware", "location": "0x1003", "access": "w", "size": 4,
        })
        if misaligned_hardware.get("error", {}).get("code") != -32602 \
                or "aligned" not in misaligned_hardware.get("error", {}).get("message", ""):
            raise AssertionError(misaligned_hardware)
        execute_sized_hardware = await call(socket, "hardware-execute-size-check", "breakpoint.create", {
            "kind": "hardware", "location": "0x1000", "access": "x", "size": 4,
        })
        if execute_sized_hardware.get("error", {}).get("code") != -32602 \
                or "size 1" not in execute_sized_hardware.get("error", {}).get("message", ""):
            raise AssertionError(execute_sized_hardware)
        if "32" in Path(program).name:
            x86_sized_hardware = await call(socket, "hardware-x86-size-check", "breakpoint.create", {
                "kind": "hardware", "location": "0x1000", "access": "w", "size": 8,
            })
            if x86_sized_hardware.get("error", {}).get("code") != -32602 \
                    or "32-bit" not in x86_sized_hardware.get("error", {}).get("message", ""):
                raise AssertionError(x86_sized_hardware)
        hit_breakpoint = await call(socket, "hit-breakpoint-create", "breakpoint.create", {
            "kind": "software",
            "location": "resolve_hostname",
            "name": "hit-status-probe",
        })
        hit_breakpoint_id = hit_breakpoint.get("result", {}).get("breakpoint_id")
        if not hit_breakpoint_id:
            raise AssertionError(hit_breakpoint)
        before_hit = await call(socket, "before-hit", "session.get")
        hit_run = await call(socket, "hit-breakpoint-run", "debug.continue_until_any", {
            "events": ["event.breakpoint_hit", "event.process_exit", "event.exception"],
            "event_seq": before_hit.get("result", {}).get("event_seq", 0),
            "timeout_ms": 15000,
        })
        hit_event = hit_run.get("result", {}).get("event", {})
        hit_params = hit_event.get("params", {})
        if hit_run.get("result", {}).get("matched") is not True \
                or hit_event.get("method") != "event.breakpoint_hit" \
                or hit_params.get("breakpoint_id") != hit_breakpoint_id \
                or hit_params.get("breakpoint_hit_count") != 1 \
                or hit_params.get("breakpoint_hit_counts", {}).get(hit_breakpoint_id) != 1 \
                or not hit_params.get("instruction", {}).get("instruction") \
                or not hit_params.get("instruction", {}).get("bytes") \
                or "arguments" not in hit_params.get("instruction", {}):
            raise AssertionError(hit_run)
        if not any(item.get("watch_id") == watch_id and item.get("valid") is True
                   for item in hit_params.get("watch_values", [])):
            raise AssertionError({"watch_event": hit_run})
        hit_list = await call(socket, "hit-status-list", "breakpoint.list")
        hit_typed = {item.get("breakpoint_id"): item for item in hit_list.get("result", {}).get("typed_breakpoints", [])}
        if hit_typed.get(hit_breakpoint_id, {}).get("status", {}).get("agent_hit_count") != 1:
            raise AssertionError(hit_list)
        hit_deleted = await call(socket, "hit-breakpoint-delete", "breakpoint.delete", {
            "breakpoint_id": hit_breakpoint_id,
        })
        if "error" in hit_deleted:
            raise AssertionError(hit_deleted)
        watch_deleted = await call(socket, "watch-delete", "watch.delete", {"watch_id": watch_id})
        if watch_deleted.get("result", {}).get("deleted") is not True:
            raise AssertionError(watch_deleted)
        before_continue = await call(socket, "before-continue", "session.get")
        continued = await call(socket, "continue-until", "debug.continue_until_any", {
            "events": ["event.process_exit", "event.exception"],
            "event_seq": before_continue.get("result", {}).get("event_seq", 0),
            # The DNS demo may wait on the host resolver before exiting.
            "timeout_ms": 30000,
        })
        if continued.get("result", {}).get("matched") is not True:
            raise AssertionError(continued)
        exit_event = continued.get("result", {}).get("event", {})
        exit_params = exit_event.get("params", {})
        if exit_event.get("method") == "event.process_exit" \
            and (not exit_params.get("pid") or "exit_code" not in exit_params
                     or exit_params.get("architecture") not in ("x86", "x64")
                     or exit_params.get("identity") != process_result.get("identity")):
            raise AssertionError(continued)
        closed = await call(socket, "close", "session.close")
        if "result" not in closed:
            raise AssertionError(closed)
    print(json.dumps({"snapshot": "passed", "stop_id": result["context"].get("stop_id"), "instructions": len(instructions)}))
    return 0


if __name__ == "__main__":
    asyncio.run(main(
        sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:18765/ws",
        sys.argv[2] if len(sys.argv) > 2 else "demo/dns_demo.exe",
    ))
