-- The workflow library's workspace snapshot test bundle (ADR-0089 section 7): one main.lua, and the input's mode selects
-- the case. Every agent call passes limits inside the bench grant. It runs against the fake claude, whose `edit-files`
-- marker appends to NOTES.md, creates NEW.txt and creates an ignored build.log in the worktree.
-- Input: {"mode": "..."}.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local LIMITS = { max_budget_usd = 0.5, deadline_ms = 60000 }

local modes = {}

-- An agent edits, then the run reads what changed: the snapshot a person sees before a gate.
modes["edit"] = function()
  wf.phase("Build")
  local built = wf.agent("edit-files", LIMITS)
  wf.phase("Review")
  local snapshot, err = wf.changes("after the build")
  return wf.finish({ built = built, snapshot = snapshot, err = err })
end

-- The first call, before any agent call made a worktree: nil and the reply, never a failure.
modes["before-worktree"] = function()
  local snapshot, err = wf.changes("too early")
  return wf.finish({ snapshot = snapshot, err = err })
end

-- Two snapshots with an edit between them: each has its own key, and the first does not change when the second is taken.
modes["twice"] = function()
  wf.agent("ok-text", LIMITS)
  local first = wf.changes("clean")
  wf.agent("edit-files", LIMITS)
  local second = wf.changes("edited")
  return wf.finish({ first = first, second = second })
end

-- The same capability key twice with an edit between: the second call returns the snapshot the first one recorded, because
-- the first write wins (ADR-0095 section 2). Raw activity calls, so both name the key themselves.
modes["repeat-key"] = function()
  wf.agent("ok-text", LIMITS)
  local first = json.decode(workflow.activity("snap-1", wf.WORKSPACE_ACTIVITY, json.encode({ label = "first", key = "same" })))
  wf.agent("edit-files", LIMITS)
  local second = json.decode(workflow.activity("snap-2", wf.WORKSPACE_ACTIVITY, json.encode({ label = "second", key = "same" })))
  return wf.finish({ first = first, second = second })
end

modes["default-label"] = function()
  wf.agent("ok-text", LIMITS)
  local snapshot = wf.changes()
  return wf.finish({ snapshot = snapshot })
end

modes["changes-in-thunk"] = function()
  wf.log("before the refusal")
  return wf.parallel({
    function()
      wf.changes("inside")
      return "ok-text", LIMITS
    end,
  })
end

modes["bad-label"] = function()
  wf.log("before the refusal")
  return wf.changes(42)
end

modes["long-label"] = function()
  wf.log("before the refusal")
  return wf.changes(string.rep("a", 129))
end

modes["control-label"] = function()
  wf.log("before the refusal")
  return wf.changes("two\nlines")
end

local run = modes[input.mode]
if run == nil then
  return workflow.fail(json.encode({ code = "unknown_mode", message = "no such mode: " .. input.mode }))
end
return run()
