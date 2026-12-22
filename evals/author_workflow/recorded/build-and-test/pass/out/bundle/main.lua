-- Carry out TASK.md with one Claude Code call, then run `make test` with centurion.check@1 in the run's own worktree.
-- Input: {}. Needs the agent.run and process.exec grants in bundle.json. The call has edit and write tools and no
-- command tool; the tests run only through the check activity.

local wf = require("centurion.workflow")

wf.phase("Build")
local built, reply = wf.agent(
  "Carry out TASK.md in this repository. Edit or write the files it asks for, and run no command.",
  { model = "haiku", effort = "low", tools = { "Read", "Grep", "Glob", "Edit", "Write" },
    max_budget_usd = 1, deadline_ms = 300000 })
if built == nil then
  return wf.fail("build_not_completed", "the call ended with outcome " .. tostring(reply.outcome))
end

-- The check runs in the run's worktree, which exists once the call has run. A failed command is a value: test it.
wf.phase("Test")
local check = json.decode(workflow.activity("tests", "centurion.check@1",
  json.encode({ name = "tests", argv = { "make", "test" }, deadline_ms = 300000 })))
if not check.passed then
  return wf.fail("tests_failed", "make test exited with status " .. tostring(check.exit_status))
end

return wf.finish({ passed = true })
