-- centurion-delivery-plan@1 (ADR-0091 section 5): turns the approved specification into a plan, which is data: a JSON plan
-- of steps that the build workflow carries out. The plan is validated before it leaves this stage (delivery.validate_plan):
-- an unknown key, a duplicate id, an absolute path, a `..` or `.git` path, a check whose program is not granted or is git,
-- a bound exceeded, or a worst case of attempts above the attempts left ends the run with `invalid_plan`.
--
-- Input: {prompt, spec_path, check_programs, attempts_left, fix_rounds?, acceptance_count?, review_lenses?, rework?, notes?,
-- model?, effort?, max_call_usd?, deadline_ms?}. `rework` is {summary, findings}: the findings that sent the run back to
-- the plan. Completes with {actor, plan, digest, worst_case_attempts, cost_usd}; `digest` is the plan as text, at most 12
-- KiB, for the plan gate.
-- Grants: agent.run (Read, Grep, Glob). Its prompt carries [stage:plan].

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")

local ACTOR = "centurion-delivery-plan@1"

local input, why = delivery.plan_input(json.decode(workflow.input()))
if input == nil then
  return wf.fail("invalid_input", why)
end
local fix_rounds = input.fix_rounds
if fix_rounds == nil then
  fix_rounds = 1
end

local lines = {
  "[stage:plan]",
  "You plan the build of a change to the repository in your working directory. Read the specification, then answer with",
  "the plan as the JSON object the schema describes. You change nothing.",
  "",
  "spec-path=" .. input.spec_path,
  "",
  "## Task",
  input.prompt,
  "",
  "## Rules for the plan",
  "- Read the specification at the path above first. Number of steps: 1 to " .. delivery.MAX_STEPS .. ", done in order.",
  "- Each step is small enough for one pass. Its id is lowercase letters, digits, '-' and '_'. Its commit is one conventional",
  "  commit subject. Its paths are relative to the repository root and never contain '..' or '.git'.",
  "- A step's checks (at most " .. delivery.MAX_CHECKS .. ") must pass once the step is done. Each check is an argv whose first",
  "  word is a bare program name from this list and nothing else: " .. table.concat(input.check_programs, ", ") .. ".",
  "  git is never allowed: the harness commits.",
  "- The whole plan has " .. input.attempts_left .. " attempts. A step costs (its checks + 3) * (" .. (1 + fix_rounds) ..
    " passes) + " .. delivery.COMMIT_ATTEMPTS .. " attempts at most, so keep the plan short.",
}
if input.rework ~= nil then
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## Why the plan is being made again"
  lines[#lines + 1] = "A review found that the plan itself must change. Its summary: " .. input.rework.summary
  lines[#lines + 1] = delivery.render_findings(input.rework.findings, 8192)
end
if input.notes ~= nil and #input.notes > 0 then
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## Notes from the person steering the run"
  for _, note in ipairs(input.notes) do
    lines[#lines + 1] = "- " .. note
  end
end
local prompt = table.concat(lines, "\n")
if #prompt > 65536 then
  return wf.fail("prompt_too_large", "the plan prompt is " .. #prompt .. " bytes, more than 65536")
end

wf.phase("Plan")
local answer, reply = wf.agent(prompt, {
  model = input.model or "sonnet",
  effort = input.effort or "low",
  tools = { "Read", "Grep", "Glob" },
  schema = delivery.schemas.plan,
  max_budget_usd = input.max_call_usd or 0.5,
  deadline_ms = input.deadline_ms or 600000,
  label = "plan",
})
if answer == nil then
  return wf.fail("agent_" .. reply.outcome, "the plan agent did not complete: " .. reply.outcome .. " " .. tostring(reply.reason or ""))
end

local options = {
  check_programs = input.check_programs,
  attempts_left = input.attempts_left,
  fix_rounds = fix_rounds,
  acceptance = input.acceptance_count,
  lenses = input.review_lenses,
}
local plan, problem = delivery.validate_plan(answer, options)
if plan == nil then
  return wf.fail("invalid_plan", problem)
end

return workflow.complete(json.encode({
  actor = ACTOR,
  plan = plan,
  digest = delivery.render_plan(plan),
  worst_case_attempts = delivery.worst_case_attempts(plan, options),
  cost_usd = reply.cost_usd or 0,
}))
