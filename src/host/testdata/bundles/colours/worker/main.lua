-- The host's test activity performs one fixed task against temporary files.
local input = json.decode(workflow.input())
if input.task == "notes" then
  local red = workflow.child("T-001", "colours-worker", json.encode({ task = "T-001" }))
  local blue = workflow.child("T-002", "colours-worker", json.encode({ task = "T-002" }))
  return workflow.complete(json.encode({ red = json.decode(red).task, blue = json.decode(blue).task }))
end
return workflow.complete(workflow.activity("write", "test.write_colour@1", workflow.input()))
