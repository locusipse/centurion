-- Start three branches and join their outcomes. Input: {"fail":false}. Host surface: v7.

local input = json.decode(workflow.input())
local keys = { "red", "count", "green" }
local items = {}
for index, key in ipairs(keys) do
  items[index] = { key = key, input = json.encode({ key = key, fail = input.fail and key == "count" }) }
end

workflow.children("lanes", {
  workflow = "example-branch@1",
  items = items,
  concurrency = 3,
  on_failure = "collect_all",
})

local results = {}
for _, key in ipairs(keys) do
  local status, body = workflow.child_result("lanes", key)
  if status ~= "completed" then
    return workflow.fail(json.encode({ code = "branch_failed", key = key, status = status }))
  end
  results[key] = json.decode(body).key
end
return workflow.complete(json.encode(results))
