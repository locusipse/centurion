-- The workflow library's gate and steering test bundle: one main.lua, and the input's mode selects the case.
-- Every agent call passes limits inside the bench grant (max_budget_usd 0.5, max_deadline_ms 120000).
-- Input: {"mode": "..."}. It runs against the fake claude, whose marker in a prompt selects the answer.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local LIMITS = { max_budget_usd = 0.5, deadline_ms = 60000 }

local modes = {}

-- agent, gate, agent, steering: the shape of a conductor that asks before it builds.
modes["flow"] = function()
  wf.phase("Plan")
  local planned = wf.agent("ok-text", LIMITS)
  wf.phase("Review")
  local approved, answer = wf.gate("review", "Review the plan before the build step")
  if not approved then
    return wf.finish({
      planned = planned,
      approved = false,
      decision = answer.decision,
      reason = answer.reason,
      by_claimed = answer.by_claimed,
      interaction_id = answer.interaction_id,
    })
  end
  wf.phase("Build")
  local built = wf.agent("ok-text", LIMITS)
  local notes = wf.steering()
  return wf.finish({
    planned = planned,
    built = built,
    approved = true,
    decision = answer.decision,
    reason = answer.reason,
    by_claimed = answer.by_claimed,
    interaction_id = answer.interaction_id,
    notes = notes,
  })
end

-- Two gates, a drain after each: a note sent while the first gate is open is read by the first drain, and a note sent
-- after it waits for the second.
modes["steer"] = function()
  wf.gate("one", "first stop")
  local first = wf.steering()
  wf.gate("two", "second stop")
  local second = wf.steering()
  return wf.finish({ first = first, second = second })
end

-- Two questions: one with choices, one that takes free text.
modes["ask"] = function()
  local colour = wf.ask("colour", "Which colour?", { choices = { "red", "blue" } })
  local why = wf.ask("why", "Why that one?")
  return wf.finish({ colour = colour, why = why })
end

-- A gate inside a child run: the child bundle holds the gate, and the parent reads its decision.
modes["child"] = function()
  workflow.children("phase-0.gate-group", {
    workflow = "workflow-gate-child@1",
    items = { { key = "item-1", input = json.encode({ name = "child-check" }) } },
    concurrency = 1,
    on_failure = "collect_all",
    grants = { "store.put", "store.read" },
  })
  local status, body = workflow.child_result("phase-0.gate-group", "item-1")
  return wf.finish({ child_status = status, child = json.decode(body) })
end

-- A child that holds a gate and then drains its own steering notes, and the root's own drain after it: a note id sent to the child
-- that is another run's note is skipped there.
modes["steer-child"] = function()
  workflow.children("phase-0.gate-group", {
    workflow = "workflow-gate-child@1",
    items = { { key = "item-1", input = json.encode({ name = "held", drain = true }) } },
    concurrency = 1,
    on_failure = "collect_all",
    grants = { "store.put", "store.read" },
  })
  local status, body = workflow.child_result("phase-0.gate-group", "item-1")
  local mine = wf.steering()
  return wf.finish({ child_status = status, child = json.decode(body), mine = mine })
end

-- Two gates in two child runs at once, in one tree: a run id alone cannot say which to answer.
modes["children"] = function()
  workflow.children("phase-0.gate-group", {
    workflow = "workflow-gate-child@1",
    items = {
      { key = "item-1", input = json.encode({ name = "alpha" }) },
      { key = "item-2", input = json.encode({ name = "beta" }) },
    },
    concurrency = 2,
    on_failure = "collect_all",
    grants = { "store.put", "store.read" },
  })
  local _, first = workflow.child_result("phase-0.gate-group", "item-1")
  local _, second = workflow.child_result("phase-0.gate-group", "item-2")
  return wf.finish({ alpha = json.decode(first), beta = json.decode(second) })
end

-- An interaction that is not a gate: a plain question that a gate command must not answer.
modes["plain"] = function()
  local text = workflow.interact("phase-0.plain-1", json.encode({ version = 1, type = "question", prompt = "plain question" }))
  return wf.finish({ text = text })
end

-- A gate, then an agent call: a run deadline that passed while the gate was open ends the run at the call.
modes["deadline"] = function()
  local approved = wf.gate("slow", "answer after the run deadline")
  local answer = wf.agent("ok-text", LIMITS)
  return wf.finish({ approved = approved, answer = answer })
end

-- Library refusals end the run through workflow.fail, with the code and the log in the record.
modes["bad-name"] = function()
  wf.log("before the refusal")
  return wf.gate("Bad Name", "summary")
end

modes["long-name"] = function()
  wf.log("before the refusal")
  return wf.gate(string.rep("a", 65), "summary")
end

modes["bad-summary"] = function()
  wf.log("before the refusal")
  return wf.gate("fine", "")
end

modes["bad-utf8-summary"] = function()
  wf.log("before the refusal")
  return wf.gate("fine", "caf\xC3 broken")
end

-- A summary one byte over the store's 16 KiB bound.
modes["long-summary"] = function()
  wf.log("before the refusal")
  return wf.gate("fine", string.rep("a", 16 * 1024 + 1))
end

-- A summary of exactly the bound is recorded and shown whole.
modes["max-summary"] = function()
  local approved = wf.gate("fine", string.rep("a", 16 * 1024))
  return wf.finish({ approved = approved })
end

-- The signal name the library exports is the one steering reads and the CLI sends.
modes["steer-signal"] = function()
  return wf.finish({ signal = wf.STEER_SIGNAL })
end

modes["gate-in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      wf.gate("inside", "never asked")
      return "ok-text", LIMITS
    end,
  })
end

modes["steering-in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      wf.steering()
      return "ok-text", LIMITS
    end,
  })
end

modes["bad-steering"] = function()
  wf.log("before the refusal")
  return wf.steering({ limit = 1 })
end

local run = modes[input.mode]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
