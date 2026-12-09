-- A test bundle for centurion.delivery (ADR-0091 section 4): it calls one function of the module for each case of its input
-- and completes with what each returned, so a table of cases runs in one run. It needs no capability.
-- Input: {"fn": "<name>", "cases": [{"a": ..., "b": ...}, ...]}. A case is called as fn(a, b). `fn` is "schemas" for the
-- encoded size of each schema, which takes no cases.

local delivery = require("centurion.delivery")
local input = json.decode(workflow.input())

if input.fn == "schemas" then
  local sizes = {}
  for name, schema in pairs(delivery.schemas) do
    sizes[name] = #json.encode(schema)
  end
  return workflow.complete(json.encode({ sizes = sizes }))
end

local fn = delivery[input.fn]
if type(fn) ~= "function" then
  return workflow.fail(json.encode({ code = "unknown_function", message = tostring(input.fn) }))
end

local results = {}
for index, case in ipairs(input.cases) do
  local ok, first, second = pcall(fn, case.a, case.b)
  if not ok then
    results[index] = { raised = tostring(first) }
  else
    results[index] = { value = first, message = second }
  end
end
return workflow.complete(json.encode({ results = results }))
