-- A test workflow for the `centurion.store@1` activity (ADR-0093 section 5). The input is {calls = {JSON text, ...},
-- attempts = N}: each entry is the exact JSON text of one activity input, so an empty list stays a list. The calls run in
-- order, each under its own key, and the run completes with one reply per call: the activity's result, or {failed = true,
-- error = the raw failure text}. A failed call does not stop the next.
local input = json.decode(workflow.input())
local attempts = input.attempts or 1

local replies = {}
for index, text in ipairs(input.calls) do
  local body, failure = workflow.try_activity("put-" .. index, "centurion.store@1", text, {
    retry = { max_attempts = attempts, initial_ms = 1, backoff = 1, jitter = false },
  })
  if body == nil then
    replies[index] = { failed = true, error = failure }
  else
    replies[index] = json.decode(body)
  end
end
return workflow.complete(json.encode({ replies = json.array(replies) }))
