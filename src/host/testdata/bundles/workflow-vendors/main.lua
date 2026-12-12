-- The workflow library's vendor test bundle (ADR-0106 section 7): its grant names Claude and Codex, with commands for
-- Claude, and the input's mode selects the case. It runs against the fake claude and the fake codex, whose marker in a
-- prompt selects the answer.
-- Input: {"mode": "..."}.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

-- A schema inside the strict subset a Codex call needs (ADR-0106 section 2).
local FINDINGS = {
  type = "object",
  required = { "verdict", "findings" },
  additionalProperties = false,
  properties = {
    verdict = { type = "string" },
    findings = { type = "array", items = { type = "string" } },
  },
}

local modes = {}

-- The proposal's worked example: Claude builds and runs `make test`, Codex reviews, in one run.
modes["worked-example"] = function()
  wf.phase("Build")
  local built, reply = wf.agent("Implement TASK.md. Run make test until it passes. stream-build", {
    vendor = "claude", model = "haiku", effort = "low",
    tools = { "Read", "Grep", "Glob", "Edit" }, commands = true,
    max_budget_usd = 0.5, deadline_ms = 60000,
  })
  if not built then
    return wf.fail("build_not_completed", reply.outcome)
  end
  wf.phase("Review")
  local review, why = wf.agent("Review the uncommitted change against TASK.md. ok-schema", {
    vendor = "codex", model = "gpt-6.2-astra", effort = "high",
    tools = { "Read", "Grep", "Glob" }, schema = FINDINGS, deadline_ms = 60000,
  })
  if not review then
    return wf.fail("review_not_completed", why.outcome)
  end
  return wf.finish({
    summary = built,
    verdict = review.verdict,
    build_vendor = reply.vendor,
    review_vendor = why.vendor,
    review_cost = why.cost_usd == nil and "absent" or "present",
    commands = reply.commands,
  })
end

-- A parallel of two items, one per vendor.
modes["mixed-parallel"] = function()
  local results, failures, costs = wf.parallel({
    function()
      return "ok-text", { max_budget_usd = 0.5, deadline_ms = 60000 }
    end,
    function()
      return "ok-text", { vendor = "codex", model = "gpt-6.2-astra", deadline_ms = 60000 }
    end,
  })
  return wf.finish({ n = results.n, first = results[1], second = results[2], failures = #failures,
                     codex_cost = costs[2] })
end

-- The bundle's defaults name Codex and its model; a Claude call still gets Claude's defaults.
modes["defaults"] = function()
  wf.defaults({ vendor = "codex", model = "gpt-6.2-astra" })
  local first, first_reply = wf.agent("ok-text", { deadline_ms = 60000 })
  local second, second_reply = wf.agent("ok-text", { vendor = "claude", max_budget_usd = 0.5, deadline_ms = 60000 })
  return wf.finish({ first = first_reply.vendor, second = second_reply.vendor, answered = first ~= nil and second ~= nil })
end

-- Library refusals end the run through workflow.fail, with the code and the log in the record.
modes["codex-no-model"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { vendor = "codex" })
end

modes["codex-budget"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { vendor = "codex", model = "gpt-6.2-astra", max_budget_usd = 0.5 })
end

modes["bad-vendor"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { vendor = "gemini", model = "x" })
end

modes["bad-commands"] = function()
  wf.log("before the refusal")
  return wf.agent("ok-text", { commands = "yes", max_budget_usd = 0.5 })
end

modes["defaults-late"] = function()
  wf.agent("ok-text", { max_budget_usd = 0.5, deadline_ms = 60000 })
  wf.log("before the refusal")
  return wf.defaults({ vendor = "codex" })
end

modes["defaults-bad-key"] = function()
  wf.log("before the refusal")
  return wf.defaults({ tools = "Read" })
end

local run = modes[input.mode]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
