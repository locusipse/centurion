-- The workflow library's test bundle: one main.lua, and the input's mode selects the case. Every call passes
-- limits inside the bench grant (max_budget_usd 0.5, max_deadline_ms 120000), so the grant never refuses a call.
-- Input: {"mode": "..."}. It runs against the fake claude, whose marker in a prompt selects the answer.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local LIMITS = { max_budget_usd = 0.5, deadline_ms = 60000 }

local modes = {}

-- A thunk that raises must not leave the parallel guard set: a later wf.agent still runs.
modes["guard-reset"] = function()
  local thunks = {
    function()
      error("boom")
    end,
  }
  local ok = pcall(wf.parallel, thunks)
  local answer = wf.agent("ok-text", LIMITS)
  return wf.finish({ parallel_raised = not ok, answer = answer })
end

local SCHEMA = { type = "object", properties = { colour = { type = "string" } } }

-- Three items, the middle one a schema_unmet outcome: a value, not a failure. The result keeps n and a nil slot.
modes["partial"] = function()
  local thunks = {
    function()
      return "ok-text", LIMITS
    end,
    function()
      return "schema-unmet", { schema = SCHEMA, max_budget_usd = LIMITS.max_budget_usd, deadline_ms = LIMITS.deadline_ms }
    end,
    function()
      return "ok-text", LIMITS
    end,
  }
  local results, failures = wf.parallel(thunks)
  return wf.finish({
    n = results.n,
    compact = #wf.compact(results),
    first = results[1],
    second_is_nil = results[2] == nil,
    failures = failures,
  })
end

-- A sequential call whose outcome is not completed returns nil and the reply.
modes["agent-value"] = function()
  local answer, reply = wf.agent("schema-unmet", { schema = SCHEMA, max_budget_usd = LIMITS.max_budget_usd, deadline_ms = LIMITS.deadline_ms })
  return wf.finish({ answer_is_nil = answer == nil, outcome = reply.outcome })
end

-- The recorded cost: wf.agent returns the reply as its second value, and wf.parallel returns the costs of its calls.
modes["costs"] = function()
  local answer, reply = wf.agent("ok-text", LIMITS)
  local results, failures, costs = wf.parallel({
    function()
      return "ok-text", LIMITS
    end,
    function()
      return "schema-unmet", { schema = SCHEMA, max_budget_usd = LIMITS.max_budget_usd, deadline_ms = LIMITS.deadline_ms }
    end,
  })
  local empty_results, _, empty_costs = wf.parallel({})
  return wf.finish({
    answer = answer,
    reply_outcome = reply.outcome,
    agent_cost = reply.cost_usd,
    n = results.n,
    failures = #failures,
    cost_n = costs.n,
    cost_first = costs[1],
    cost_second = costs[2],
    cost_total = costs.total,
    empty_n = empty_costs.n,
    empty_total = empty_costs.total,
  })
end

-- Library refusals end the run through workflow.fail, with the code and the log in the record.
modes["bad-option"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { bogus = true })
end

modes["agent-type"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { agentType = "explorer" })
end

modes["in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      return wf.agent("ok-text", LIMITS)
    end,
  })
end

-- label and phase are metadata: accepted, logged and never sent to the agent call.
modes["label-phase"] = function()
  local first = wf.agent("ok-text", { label = "lone", phase = "Alpha", max_budget_usd = 0.5, deadline_ms = 60000 })
  local results = wf.parallel({
    function()
      return "ok-text", { label = "fanned", phase = "Beta", max_budget_usd = 0.5, deadline_ms = 60000 }
    end,
  })
  return wf.finish({ first = first, second = results[1] })
end

-- One parallel item. With the child bundle not installed the child run is refused.
modes["parallel-one"] = function()
  local results = wf.parallel({
    function()
      return "ok-text", LIMITS
    end,
  })
  return wf.finish({ answer = results[1] })
end

-- 17 items against the tree's 16 attempts, at the default concurrency of 4.
modes["ceiling"] = function()
  local thunks = {}
  for index = 1, 17 do
    thunks[index] = function()
      return "ok-text", LIMITS
    end
  end
  local results = wf.parallel(thunks, { concurrency = 4 })
  return wf.finish({ n = results.n })
end

-- A call the vendor refused a tool use: by default it is a value (nil and the reply, outcome blocked).
modes["refusal-default"] = function()
  local answer, reply = wf.agent("denial", LIMITS)
  return wf.finish({ answer_is_nil = answer == nil, outcome = reply.outcome })
end

-- With on_refusal = "return" the call returns the vendor's answer and the refusals, sequentially and in a parallel, and
-- the run's result lists every refusal.
modes["refusal-return"] = function()
  local options = { on_refusal = "return", max_budget_usd = LIMITS.max_budget_usd, deadline_ms = LIMITS.deadline_ms }
  local answer, reply = wf.agent("denial", options)
  local results, failures = wf.parallel({
    function()
      return "denial", options
    end,
    function()
      return "ok-text", options
    end,
  })
  return wf.finish({
    answer = answer,
    outcome = reply.outcome,
    refusals = reply.refusals,
    parallel_first = results[1],
    parallel_second = results[2],
    failures = #failures,
    seen = #wf.refusals(),
  })
end

-- on_refusal takes "fail" or "return" only.
modes["refusal-bad"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { on_refusal = "ignore" })
end

local run = modes[input.mode]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
