-- A reviewer workflow for the `centurion.review@1` tests (ADR-0102 section 4). The input is {calls = {JSON text, ...}}: each
-- entry is the exact JSON text of one activity input, run in order under its own key. The run completes with one reply per
-- call: the activity's result (the operation's result, or {error, reason, message}), or {failed = true, error = the raw
-- failure text}.
local input = json.decode(workflow.input())

local replies = {}
for index, text in ipairs(input.calls) do
  local body, failure = workflow.try_activity("review-" .. index, "centurion.review@1", text, {
    retry = { max_attempts = 1, initial_ms = 1, backoff = 1, jitter = false },
  })
  if body == nil then
    replies[index] = { failed = true, error = failure }
  else
    replies[index] = json.decode(body)
  end
end
return workflow.complete(json.encode({ replies = json.array(replies) }))
