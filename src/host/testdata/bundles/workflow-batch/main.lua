-- A test bundle for wf.validate_batch: it calls it once for each case of its input and completes with what each call
-- returned, so a table of cases runs in one run. It needs no capability.
-- Input: {"cases": [{"a": <batch>, "b": <version>, "c": <gate key>}, ...]}.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local results = {}
for index, case in ipairs(input.cases) do
  local ok, first, second, third = pcall(wf.validate_batch, case.a, case.b, case.c)
  if not ok then
    results[index] = { raised = tostring(first) }
  else
    results[index] = { value = first, message = second, detail = third }
  end
end
return workflow.complete(json.encode({ results = results }))
