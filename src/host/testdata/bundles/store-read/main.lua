-- A test workflow for the `centurion.store-read@1` activity (ADR-0094 section 2). The input is {calls = {JSON text, ...}}:
-- each entry is the exact JSON text of one activity input. The run waits for the signal "go", so a test can write the rows it
-- reads under this run's own identifier first. It then runs the calls in order, each under its own key, and waits for the
-- signal "done", so a test can reopen the runtime between the reads and the end. It completes with one reply per call: the
-- activity's result, or {failed = true, error = the raw failure text}. A failed call does not stop the next.
local input = json.decode(workflow.input())
workflow.receive("go", "go")

local replies = {}
for index, text in ipairs(input.calls) do
  local body, failure = workflow.try_activity("read-" .. index, "centurion.store-read@1", text, {
    retry = { max_attempts = 1, initial_ms = 1, backoff = 1, jitter = false },
  })
  if body == nil then
    replies[index] = { failed = true, error = failure }
  else
    replies[index] = json.decode(body)
  end
end
workflow.receive("done", "done")
return workflow.complete(json.encode({ replies = json.array(replies) }))
