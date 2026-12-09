-- The workflow library's test bundle (ADR-0088): one main.lua, and the input's mode selects the case. Every call passes
-- limits inside the bench grant (max_budget_usd 0.5, max_deadline_ms 120000), so the grant never refuses a call.
-- Input: {"mode": "..."}. It runs against the fake claude, whose marker in a prompt selects the answer.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local LIMITS = { max_budget_usd = 0.5, deadline_ms = 60000 }

local modes = {}

-- A thunk that raises must not leave the parallel guard set: a later wf.agent still runs.
function modes.guard_reset()
  local thunks = {
    function()
      error("boom")
    end,
  }
  local ok = pcall(wf.parallel, thunks)
  local answer = wf.agent("ok-text", LIMITS)
  return wf.finish({ parallel_raised = not ok, answer = answer })
end

local run = modes[(input.mode:gsub("%-", "_"))]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
