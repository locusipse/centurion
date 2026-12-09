-- centurion-delivery-review@1 (ADR-0091 section 5): an adversarial review of the whole change, by 1 to 3 lenses at once. Each
-- lens is one read-only agent call (Read, Grep, Glob) in a child run of centurion.workflow's parallel (ADR-0015); the
-- reviewers are told that the diff is cut at 32 KiB and to Read the files. A lens's reply is validated against the findings
-- schema (delivery.validate_findings); the findings of the lenses are merged, the same finding once, most severe first, at
-- most 64, and the verdict names its actor.
--
-- Input: {prompt, spec_path, plan_summary, lenses = [correctness | coverage | risk], round?, acceptance?, notes?,
-- review_model?, review_effort?, max_call_usd?, deadline_ms?}. `acceptance` is [{name, passed}], shown to the reviewers.
-- Completes with {actor, verdict = {actor, summary, findings, lenses, round, truncated?}, files_changed, diff_truncated,
-- cost_usd}. It fails, so the conductor escalates, when the input is refused, when a lens does not complete
-- (`review_incomplete`: a verdict with a lens missing would pass what it did not see) and when a reply is malformed
-- (`invalid_findings`).
-- Grants: agent.run (a bundle that holds Edit and Write still passes only the read tools) and workspace.changes, and the
-- bundle centurion-agent-call@1 installed beside it. Its prompts carry [stage:review] and [lens:<name>].

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")

local ACTOR = delivery.REVIEW_ACTOR

local input, why = delivery.review_input(json.decode(workflow.input()))
if input == nil then
  return wf.fail("invalid_input", why)
end
local round = input.round or 1

wf.phase("Review")
local snapshot, problem = wf.changes("review round " .. round)
if snapshot == nil then
  return wf.fail("workspace_unavailable", "the change could not be read: " .. tostring(problem.error))
end
local snapshot_text = delivery.render_snapshot(snapshot, 36000)

local function prompt_for(name)
  local lines = {
    "[stage:review] [lens:" .. name .. "]",
    "You are an adversarial reviewer of a change to the repository in your working directory. You change nothing: you may",
    "only read. Your lens: " .. delivery.lens_focus(name),
    "Report what you find as findings. A finding is blocking only when the change must not be accepted as it is. Give it the",
    "scope plan only when the plan itself must change. Paths are relative to the repository root. If you find nothing, say",
    "so and return no findings.",
    "",
    "spec-path=" .. input.spec_path,
    "",
    "## Task (excerpt)",
    delivery.cut(input.prompt, 4096),
    "",
    "## The plan",
    input.plan_summary,
  }
  if input.acceptance ~= nil and #input.acceptance > 0 then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "## Acceptance checks of this round"
    for _, check in ipairs(input.acceptance) do
      lines[#lines + 1] = "- " .. check.name .. ": " .. (check.passed and "passed" or "FAILED")
    end
  end
  if input.notes ~= nil and #input.notes > 0 then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "## Notes from the person steering the run"
    for _, note in ipairs(input.notes) do
      lines[#lines + 1] = "- " .. note
    end
  end
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## What changed"
  lines[#lines + 1] = "The text below is the snapshot of the worktree. Its diff is cut at 32 KiB and the list of files at 256, so"
  lines[#lines + 1] = "Read the files for what it does not show."
  lines[#lines + 1] = snapshot_text
  return table.concat(lines, "\n")
end

-- The prompts are built and checked before wf.parallel runs: a refusal then ends the run from the bundle's own code, not
-- from inside a thunk.
local prompts = {}
for index, name in ipairs(input.lenses) do
  prompts[index] = prompt_for(name)
  if #prompts[index] > 65536 then
    return wf.fail("prompt_too_large", "a review prompt is " .. #prompts[index] .. " bytes, more than 65536")
  end
end

local thunks = {}
for index, name in ipairs(input.lenses) do
  thunks[index] = function()
    return prompts[index], {
      model = input.review_model or "haiku",
      effort = input.review_effort or "low",
      tools = { "Read", "Grep", "Glob" },
      schema = delivery.schemas.findings,
      max_budget_usd = input.max_call_usd or 0.5,
      deadline_ms = input.deadline_ms or 600000,
      label = "lens " .. name,
    }
  end
end
local results, failures, costs = wf.parallel(thunks, { concurrency = #input.lenses })
if #failures > 0 then
  local named = {}
  for _, failure in ipairs(failures) do
    named[#named + 1] = input.lenses[failure.index] .. " (" .. tostring(failure.outcome) .. ")"
  end
  return wf.fail("review_incomplete", "a lens did not complete: " .. table.concat(named, ", "))
end

local lists = {}
local summaries = {}
for index, name in ipairs(input.lenses) do
  local checked, bad = delivery.validate_findings(results[index])
  if checked == nil then
    return wf.fail("invalid_findings", "the " .. name .. " lens: " .. bad)
  end
  lists[index] = { lens = name, findings = checked.findings }
  summaries[index] = name .. ": " .. checked.summary
end
local findings, dropped = delivery.merge_findings(lists)

local verdict = {
  actor = ACTOR,
  summary = delivery.cut(table.concat(summaries, "\n"), 2000),
  findings = findings,
  lenses = json.array(input.lenses),
  round = round,
}
if dropped then
  verdict.truncated = true
end
local valid, invalid = delivery.validate_verdict(verdict)
if valid == nil then
  return wf.fail("invalid_verdict", invalid)
end

return workflow.complete(json.encode({
  actor = ACTOR,
  verdict = valid,
  files_changed = #snapshot.files,
  diff_truncated = snapshot.truncated,
  cost_usd = costs.total,
}))
