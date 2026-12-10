-- A test bundle for centurion.delivery (ADR-0091 section 4): it calls one function of the module for each case of its input
-- and completes with what each returned, so a table of cases runs in one run. It needs no capability.
-- Input: {"fn": "<name>", "cases": [{"a": ..., "b": ..., "c": ...}, ...]}. A case is called as fn(a, b, c). `fn` is "schemas" for the
-- encoded size of each schema, which takes no cases. A case's `raw`, a list of byte values, is appended to its `a` after the
-- JSON is decoded, so a case can hold text that is not UTF-8. A function's second result is the case's `message` and its third
-- its `detail` (validate_batch returns nil, code, message).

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
  if case.raw then
    for _, byte in ipairs(case.raw) do
      case.a = case.a .. string.char(byte)
    end
  end
  local ok, first, second, third = pcall(fn, case.a, case.b, case.c)
  if not ok then
    results[index] = { raised = tostring(first) }
  else
    results[index] = { value = first, message = second, detail = third }
  end
end
return workflow.complete(json.encode({ results = results }))
