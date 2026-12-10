-- A test workflow for resuming after a store write (ADR-0093 section 5). The input is {call = JSON text}: the one
-- activity input. The run records it, then waits for the signal "go", so a test can reopen the runtime between the write
-- and the end. It completes with the activity's result and the signal's payload.
local input = json.decode(workflow.input())
local body = workflow.activity("put", "centurion.store@1", input.call)
local go = workflow.receive("go", "go")
return workflow.complete(json.encode({ stored = json.decode(body), go = json.decode(go) }))
