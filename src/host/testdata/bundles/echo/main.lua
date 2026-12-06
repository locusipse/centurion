-- A test workflow: it asks the host's `test.echo@1` activity to echo its input
-- text, and completes with the reply.
local input = json.decode(workflow.input())
local reply = json.decode(workflow.activity("echo", "test.echo@1", json.encode({ text = input.text })))
workflow.complete(json.encode({ echoed = reply.text }))
