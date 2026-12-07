-- The notes lane owns the red-to-blue dependency. The count is independent.
local outcome = workflow.children("independent", {
  workflow = "colours-worker",
  items = {
    { key = "notes", input = json.encode({ task = "notes" }) },
    { key = "T-003", input = json.encode({ task = "T-003" }) },
  },
  concurrency = 2,
  on_failure = "fail_fast",
})
if outcome.succeeded ~= 2 then
  error("the Colours plan did not finish")
end

local _, notes = workflow.child_result("independent", "notes")
local _, count = workflow.child_result("independent", "T-003")
local result = json.decode(notes)
result.count = json.decode(count).task
return workflow.complete(json.encode(result))
