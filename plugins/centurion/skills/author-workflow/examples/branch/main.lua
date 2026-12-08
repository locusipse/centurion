-- Return the supplied key or a requested failure. Input: {"key":"red","fail":false}. Host surface: v7.

local input = json.decode(workflow.input())
if input.fail then
  return workflow.fail(json.encode({ code = "requested_failure", key = input.key }))
end
return workflow.complete(json.encode({ key = input.key }))
