-- Ask Claude Code one read-only question about the repository and return its answer.
-- Input: {"question": "..."}. Needs the agent.run grant in bundle.json.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

wf.phase("Ask")
local answer, reply = wf.agent(
  "Answer from the files of this repository, and change nothing. " .. input.question,
  { model = "haiku", effort = "low", tools = { "Read", "Grep", "Glob", "Edit", "Write" }, max_budget_usd = 0.5, deadline_ms = 300000 })

-- A call that did not complete is a value. It is not made again: the run fails with a code.
if answer == nil then
  return wf.fail("ask_not_completed", "the call ended with outcome " .. tostring(reply.outcome))
end

return wf.finish({ answer = answer })
