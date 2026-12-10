-- A test bundle that plays the conductor for one stage (ADR-0091 section 5): it runs the stage bundle as a child run, with the
-- grants the stage needs and no more, and completes with the child's status and its result or error.
-- Input: {"stage": "centurion-delivery-review@1", "input": {...}, "grants": ["agent.run", ...], "prepare": true}.
-- With `prepare`, an agent call first makes the run's worktree and edits it (the fake claude's `edit-files`), so a stage
-- that reads the worktree has one. Its own grants are the union of what the stages hold.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

if input.prepare then
  wf.agent("edit-files", { max_budget_usd = 0.5, deadline_ms = 60000 })
end

workflow.children("stage", {
  workflow = input.stage,
  items = { { key = "item-1", input = json.encode(input.input) } },
  concurrency = 1,
  on_failure = "collect_all",
  grants = input.grants or {},
})
local status, body = workflow.child_result("stage", "item-1")
local ok, decoded = pcall(json.decode, body)
return workflow.complete(json.encode({ status = status, body = ok and decoded or body }))
