-- The workflow library's spec version, revise gate and stored-batch test bundle (ADR-0092): one main.lua, and the input's mode
-- selects the case. Every agent call passes limits inside the bench grant. It runs against the fake claude, whose `edit-files`
-- marker appends a line to NOTES.md; NOTES.md is the spec.
-- Input: {"mode": "...", ...}.

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")
local input = json.decode(workflow.input())

local LIMITS = { max_budget_usd = 0.5, deadline_ms = 60000 }

local modes = {}

-- Version 1, a revise gate, the stored batch the answer names, an edit, and version 2 recorded with one answer for each comment of
-- the batch; then a third version that answers nothing. Everything is recorded in Centurion's store.
modes["record"] = function()
  wf.agent("ok-text", LIMITS)
  local first = wf.spec_version("NOTES.md")
  local _, answer = wf.gate("spec", "Review the spec", { revise = true })
  local batch, problem = wf.spec_batch(answer.batch)
  if batch == nil then
    return wf.finish({ first = first, problem = problem })
  end
  wf.agent("edit-files", LIMITS)
  local answers = {}
  for index, comment in ipairs(batch.comments) do
    answers[index] = { id = comment.id, verdict = index == 1 and "applied" or "declined", text = "Answer to " .. comment.id }
  end
  local second = wf.spec_version("NOTES.md", { batch_id = batch.batch_id, answers = answers })
  local again = wf.spec_version("NOTES.md")
  return wf.finish({ first = first, second = second, again = again, batch_id = batch.batch_id })
end

-- The first call, before any agent call made a worktree: nil and the reply, never a failure.
modes["before-worktree"] = function()
  local version, err = wf.spec_version("NOTES.md")
  return wf.finish({ version = version, err = err })
end

-- Each path in the input, read after a worktree exists: the version's blob and lines, or the reply's error.
modes["paths"] = function()
  wf.agent("ok-text", LIMITS)
  local results = {}
  for index, path in ipairs(input.paths) do
    local version, err = wf.spec_version(path)
    if version ~= nil then
      results[index] = { blob = version.blob, lines = version.lines, revision = version.revision }
    else
      results[index] = { error = err.error }
    end
  end
  -- A failed read does not use a revision: the next version is still the second.
  local last = wf.spec_version("NOTES.md")
  return wf.finish({ results = results, last_revision = last.revision })
end

-- A version, a spec gate that takes `revise` (unless the input says no), and the read of the batch a revise answer names, twice: a
-- batch is a record in the store, not a message, so the second read finds it again.
modes["revise"] = function()
  wf.agent("ok-text", LIMITS)
  local version = wf.spec_version("NOTES.md")
  local approved, answer = wf.gate("spec", "Review the spec", { revise = input.revise ~= false })
  if answer.decision ~= "revise" then
    return wf.finish({ approved = approved, decision = answer.decision, reason = answer.reason, batch = answer.batch })
  end
  local batch, problem = wf.spec_batch(answer.batch)
  local valid, code, message
  if batch ~= nil then
    valid, code, message = delivery.validate_batch(batch, version, answer.key)
  end
  local again = wf.spec_batch(answer.batch)
  return wf.finish({
    approved = approved,
    decision = answer.decision,
    by_claimed = answer.by_claimed,
    interaction_id = answer.interaction_id,
    key = answer.key,
    got = batch ~= nil,
    error = problem and problem.error or nil,
    valid = valid ~= nil,
    code = code,
    message = message,
    again = again ~= nil,
    run_id = version.run_id,
  })
end

-- Library refusals end the run through workflow.fail, with the code and the log in the record.
modes["bad-option"] = function()
  wf.log("before the refusal")
  return wf.gate("spec", "Looks fine.", { revise = "yes" })
end

modes["unknown-option"] = function()
  wf.log("before the refusal")
  return wf.gate("spec", "Looks fine.", { revise = true, extra = 1 })
end

modes["bad-path"] = function()
  wf.log("before the refusal")
  return wf.spec_version("/etc/passwd")
end

modes["parent-path"] = function()
  wf.log("before the refusal")
  wf.agent("ok-text", LIMITS)
  return wf.spec_version("../outside.md")
end

modes["bad-answered"] = function()
  wf.log("before the refusal")
  return wf.spec_version("NOTES.md", { batch_id = "short", answers = { { id = "c1", verdict = "applied", text = "x" } } })
end

modes["bad-batch-id"] = function()
  wf.log("before the refusal")
  return wf.spec_batch("not-an-id")
end

modes["spec-in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      wf.spec_version("NOTES.md")
      return "ok-text", LIMITS
    end,
  })
end

modes["batch-in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      wf.spec_batch(string.rep("a", 64))
      return "ok-text", LIMITS
    end,
  })
end

-- The names the library exports are the ones the CLI uses. A revise gate has no marker line: the store's gate row is it.
modes["names"] = function()
  return wf.finish({ activity = wf.DOCUMENT_ACTIVITY })
end

-- A summary that tells a person to answer `revise`, on a gate opened without the option: the words are text, and no code reads
-- them, so the gate takes no revise and the answer is a reject.
modes["hint"] = function()
  local approved, answer = wf.gate("spec", "Answer [revise] to comment.\nBe sure.")
  return wf.finish({ approved = approved, decision = answer.decision, key = answer.key })
end

local run = modes[input.mode]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
