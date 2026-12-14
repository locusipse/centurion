-- centurion-delivery-build@1 (ADR-0091 section 5): carries out a plan, step by step, in the run's worktree. For each step
--   1. an agent edits (Edit, Write) from the step's instructions;
--   2. the step's checks run (centurion.check@1) in the same worktree;
--   3. when they pass, a read-only review agent reads this step's snapshot (wf.changes) and answers the findings schema;
--   4. a failing check or a blocking finding of scope build starts a fix pass, fed with the failing output and the
--      findings, up to `fix_rounds` times (default 1), and a pass runs steps 2 and 3 again;
--   5. a step that passes is committed once (centurion.commit@1); a step that fails after its fix passes is not, and the
--      build stops there: the steps after it are skipped.
-- A blocking finding of scope plan stops the step at once (no fix pass can answer it), and so does an agent call that did
-- not complete. Neither is a failure of the stage: they are results, and `decide` sends the run back to the plan.
--
-- A run with `rework` ({summary, findings}) builds one step, `rework`, that addresses the findings and runs the plan's
-- checks again (delivery.rework_step), instead of the plan's steps.
--
-- Input: {prompt, plan, branch, check_programs, spec_path, plan_revision?, round?, fix_rounds?, rework?, block_on_major?,
-- notes?, model?, effort?, review_model?, review_effort?, max_call_usd?, deadline_ms?}. The plan is validated again.
-- Completes with {actor, passed, steps = [{id, passed, committed, commit, passes, failure, checks, findings}], skipped,
-- head, cost_usd}. It fails (the conductor escalates) on an input it refuses, an activity that fails or is refused, an agent
-- call that must complete and does not (the review) and findings that are malformed (`invalid_findings`).
-- Grants: agent.run (Read, Grep, Glob, Edit, Write), process.exec (the root run's worktree: git for the commit and the
-- check programs) and workspace.changes. Prompts carry [stage:build], [stage:build-fix] or [stage:build-review].
-- Git runs only through centurion.commit@1, which counts the paths changed since the worktree's base (the snapshot's
-- base_commit) and refuses more than a gate names (delivery.LISTED_PATHS): the step then fails with `too_many_paths`, or with
-- `path_dropped` when its commit would remove a path an earlier commit changed. Checks run code the agent wrote, on the host:
-- this is not a sandbox.

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")

local ACTOR = "centurion-delivery-build@1"
local CHECK_ACTIVITY = "centurion.check@1"
local COMMIT_ACTIVITY = "centurion.commit@1"

local input, why = delivery.build_input(json.decode(workflow.input()))
if input == nil then
  return wf.fail("invalid_input", why)
end

local round = input.round or 1
local revision = input.plan_revision or 1
local fix_rounds = input.fix_rounds
if fix_rounds == nil then
  fix_rounds = 1
end
local block_on_major = input.block_on_major == true
local edit_model = input.model or "sonnet"
local edit_effort = input.effort or "low"
local review_model = input.review_model or "haiku"
local review_effort = input.review_effort or "low"
local max_call = input.max_call_usd or 0.5
local deadline = input.deadline_ms or 600000
local cost = 0
-- The commit the worktree began at, from the last snapshot a step review read: the commit counts the paths changed since it.
local base_commit = nil

local function add_cost(reply)
  if type(reply.cost_usd) == "number" then
    cost = cost + reply.cost_usd
  end
end

local function decode_cause(error_json)
  local ok, cause = pcall(json.decode, error_json)
  if ok and type(cause) == "table" then
    return cause
  end
  return { code = "activity_failed", message = tostring(error_json) }
end

-- Calls an activity once. A failure of the call itself (not a failing check) ends the run.
local function call(key, activity, request, attempts)
  local body, error_json = workflow.try_activity(key, activity, json.encode(request), {
    attempt_timeout_ms = 900000,
    retry = { max_attempts = attempts },
  })
  if body == nil then
    local cause = decode_cause(error_json)
    return wf.fail(type(cause.code) == "string" and cause.code or "activity_failed",
      activity .. " failed under " .. key .. ": " .. tostring(cause.message))
  end
  return json.decode(body)
end

-- Runs the step's checks in order. Returns the results and the output of the failing ones (for the fix prompt).
local function run_checks(step, label)
  local results = {}
  local failing = {}
  for index, check in ipairs(step.checks) do
    local result = call(label .. ".check-" .. index, CHECK_ACTIVITY,
      { name = check.name, argv = check.argv, remove_new_files = true }, 1)
    local entry = { name = check.name, passed = result.passed == true, exit_status = result.exit_status, timed_out = result.timed_out }
    if not entry.passed then
      local full = (result.stderr.text or "") .. (result.stdout.text or "")
      local output = delivery.ends(full, 1024, 3072)
      entry.detail = delivery.tail(full, 500)
      failing[#failing + 1] = check.name .. " exited " .. tostring(result.exit_status) .. (result.timed_out and " (timed out)" or "") ..
        (output ~= "" and (":\n" .. output) or "")
    end
    results[index] = entry
  end
  return json.array(results), failing
end

local function notes_lines(lines)
  if input.notes ~= nil and #input.notes > 0 then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "## Notes from the person steering the run"
    for _, note in ipairs(input.notes) do
      lines[#lines + 1] = "- " .. note
    end
  end
end

local function step_lines(step, lines)
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## Task (excerpt)"
  lines[#lines + 1] = delivery.cut(input.prompt, 4096)
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## The step: " .. step.title
  lines[#lines + 1] = step.instructions
  if #step.paths > 0 then
    lines[#lines + 1] = "Paths it touches: " .. table.concat(step.paths, ", ")
  end
  for _, check in ipairs(step.checks) do
    lines[#lines + 1] = "It must pass the check " .. check.name .. ": " .. table.concat(check.argv, " ")
  end
end

-- The refused tool uses of a blocked call, each as "<tool> <target>: <why>" (ADR-0119): a target outside the worktree is
-- named as such; any other refusal is the call's permissions.
local function refused_lines(reply)
  local root = type(reply.workspace) == "table" and reply.workspace.path or nil
  local lines = {}
  for _, denial in ipairs(reply.permission_denials or {}) do
    local target = denial.target
    local why = "refused by the call's permissions"
    if type(target) == "string" and string.sub(target, 1, 1) == "/" and root ~= nil and target ~= root and
      string.sub(target, 1, #root + 1) ~= root .. "/" then
      why = "outside your working directory"
    end
    lines[#lines + 1] = { text = denial.tool_name .. (target ~= nil and (" " .. target) or ""), why = why }
  end
  return lines
end

-- The prompt of an edit (feedback is nil) or of a fix pass (feedback = {checks = {text}, findings = {finding},
-- refused = {line}?}).
local function edit_prompt(step, feedback)
  local lines = {
    feedback and "[stage:build-fix]" or "[stage:build]",
    feedback and "You fix one step of a change to the repository in your working directory, after its checks or its review failed."
      or "You carry out one step of a change to the repository in your working directory.",
    "Change only what the step needs. Do not run git and do not commit: the harness commits. Read the specification at the",
    "path below for context.",
    "Read, Edit and Write work only inside your working directory: a file written anywhere else is refused, and a refused",
    "tool use fails the step. Write no scratch files: the step's files are its changes.",
    "",
    "step-id=" .. step.id,
    "spec-path=" .. input.spec_path,
  }
  step_lines(step, lines)
  if feedback ~= nil then
    if #feedback.checks > 0 then
      lines[#lines + 1] = ""
      lines[#lines + 1] = "## Checks that failed"
      lines[#lines + 1] = delivery.bounded(table.concat(feedback.checks, "\n\n"), 6000)
    end
    if #feedback.findings > 0 then
      lines[#lines + 1] = ""
      lines[#lines + 1] = "## Blocking findings of the review"
      lines[#lines + 1] = delivery.render_findings(feedback.findings, 6000)
    end
    if feedback.refused ~= nil and #feedback.refused > 0 then
      lines[#lines + 1] = ""
      lines[#lines + 1] = "## Tool uses that were refused"
      lines[#lines + 1] = delivery.bounded(table.concat(feedback.refused, "\n"), 6000)
    end
  end
  notes_lines(lines)
  local prompt = table.concat(lines, "\n")
  if #prompt > 65536 then
    return wf.fail("prompt_too_large", "a build prompt is " .. #prompt .. " bytes, more than 65536")
  end
  return prompt
end

-- The review prompt of @p step after its checks passed: @p checks are their results, @p addressed what this pass fixed (nil on
-- the first pass), as lines (ADR-0118 section 2).
local function review_prompt(step, snapshot, checks, addressed)
  local lines = {
    "[stage:build-review]",
    "You review one step of a change to the repository in your working directory. You change nothing: you may only read.",
    "Report what is wrong with this step as findings. A finding is blocking only when the step must not be committed as it is.",
    "Give a finding the scope plan only when the plan itself must change. Paths are relative to the repository root.",
    "",
    "step-id=" .. step.id,
    "spec-path=" .. input.spec_path,
  }
  step_lines(step, lines)
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## The step's checks, which passed"
  for index, check in ipairs(step.checks) do
    local result = checks[index] or {}
    lines[#lines + 1] = "- " .. check.name .. ": " .. table.concat(check.argv, " ") .. " exited " .. tostring(result.exit_status)
  end
  if addressed ~= nil and #addressed > 0 then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "## What this fix pass addressed"
    for _, line in ipairs(addressed) do
      lines[#lines + 1] = "- " .. line
    end
  end
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## What changed"
  lines[#lines + 1] = "The text below is the snapshot of the worktree; its diff is cut at 32 KiB, so Read the files for the rest."
  lines[#lines + 1] = delivery.render_snapshot(snapshot, 24576)
  local prompt = table.concat(lines, "\n")
  if #prompt > 65536 then
    return wf.fail("prompt_too_large", "a review prompt is " .. #prompt .. " bytes, more than 65536")
  end
  return prompt
end

-- One step review: the findings of a read-only agent, validated.
local function review_step(step, snapshot, checks, addressed)
  local answer, reply = wf.agent(review_prompt(step, snapshot, checks, addressed), {
    model = review_model,
    effort = review_effort,
    tools = { "Read", "Grep", "Glob" },
    schema = delivery.schemas.findings,
    max_budget_usd = max_call,
    deadline_ms = deadline,
    label = "review " .. step.id,
  })
  if answer == nil then
    return wf.fail("agent_" .. reply.outcome, "the review of step " .. step.id .. " did not complete: " .. reply.outcome)
  end
  add_cost(reply)
  local findings, problem = delivery.validate_findings(answer)
  if findings == nil then
    return wf.fail("invalid_findings", "the review of step " .. step.id .. ": " .. problem)
  end
  return findings.findings
end

-- Runs one step. Returns its result and, when it was committed, the commit.
local function run_step(step)
  local label = "r" .. round .. "." .. step.id
  local result = { id = step.id, passed = false, committed = false, passes = 0, checks = json.array({}), findings = json.array({}) }
  local feedback = nil
  local addressed = nil -- what the current pass fixes, for its review
  wf.phase("step " .. step.id)
  for pass = 1, 1 + fix_rounds do
    result.passes = pass
    local answer, reply = wf.agent(edit_prompt(step, feedback), {
      model = edit_model,
      effort = edit_effort,
      tools = { "Read", "Grep", "Glob", "Edit", "Write" },
      max_budget_usd = max_call,
      deadline_ms = deadline,
      label = (pass == 1 and "edit " or "fix ") .. step.id,
    })
    add_cost(reply)
    local blocked = answer == nil and reply.outcome == "blocked" and #(reply.permission_denials or {}) > 0
    if answer == nil and not blocked then
      result.failure = "agent_" .. reply.outcome
      return result
    end

    if blocked then
      -- A refused tool use costs a fix pass, not the step (ADR-0119): the work stays in the worktree, and the next pass is
      -- told what was refused and why. The checks run after that pass.
      result.failure = "agent_blocked"
      local refused = refused_lines(reply)
      feedback = { checks = {}, findings = {}, refused = {} }
      addressed = {}
      for _, item in ipairs(refused) do
        feedback.refused[#feedback.refused + 1] = "- " .. item.text .. ": " .. item.why
        addressed[#addressed + 1] = "the refused " .. item.text
      end
    else
      local checks, failing = run_checks(step, label .. ".p" .. pass)
      result.checks = checks
      if #failing > 0 then
        result.failure = "checks_failed"
        feedback = { checks = failing, findings = {} }
        addressed = {}
        for _, entry in ipairs(checks) do
          if not entry.passed then
            addressed[#addressed + 1] = "the check " .. entry.name ..
              (entry.timed_out and ", which timed out" or (", which exited " .. tostring(entry.exit_status)))
          end
        end
      else
        local snapshot, problem = wf.changes("step " .. step.id .. " pass " .. pass)
        if snapshot == nil then
          return wf.fail("workspace_unavailable", "step " .. step.id .. " could not be read back: " .. tostring(problem.error))
        end
        base_commit = snapshot.base_commit
        local findings = review_step(step, snapshot, checks, addressed)
        result.findings = findings
        if #delivery.blocking(findings, "plan", block_on_major) > 0 then
          result.failure = "plan_finding"
          return result
        end
        local blocking = delivery.blocking(findings, "build", block_on_major)
        if #blocking == 0 then
          result.passed = true
          result.failure = nil
          return result
        end
        result.failure = "blocking_findings"
        feedback = { checks = {}, findings = blocking }
        addressed = {}
        for _, finding in ipairs(blocking) do
          addressed[#addressed + 1] = "the finding [" .. finding.severity .. "/" .. finding.scope .. "] " .. finding.title
        end
      end
    end
  end
  return result
end

local function commit_step(step, result)
  local message = step.commit .. "\n\nStep " .. step.id .. ": " .. step.title .. "\nPlan revision " .. revision .. ", round " .. round .. "."
  local committed = call("r" .. round .. "." .. step.id .. ".commit", COMMIT_ACTIVITY, {
    message = message,
    step_key = input.branch .. "/p" .. revision .. "/r" .. round .. "/" .. step.id,
    branch = input.branch,
    base = base_commit,
  }, delivery.COMMIT_ATTEMPTS)
  result.committed = committed.created == true
  result.commit = committed.commit
  return committed.commit
end

local steps = input.plan.steps
if input.rework ~= nil then
  steps = { delivery.rework_step(input.plan, input.rework.findings) }
end

local results = {}
local skipped = {}
local head = nil
local stopped = false
for _, step in ipairs(steps) do
  if stopped then
    skipped[#skipped + 1] = step.id
  else
    local result = run_step(step)
    if result.passed then
      head = commit_step(step, result) or head
    else
      stopped = true
    end
    results[#results + 1] = result
  end
end

return workflow.complete(json.encode({
  actor = ACTOR,
  round = round,
  plan_revision = revision,
  branch = input.branch,
  passed = not stopped,
  steps = json.array(results),
  skipped = json.array(skipped),
  head = head,
  cost_usd = cost,
}))
