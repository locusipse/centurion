-- Name one colour of a thing. Input: {"thing": "..."}.
local input = json.decode(workflow.input())
local request = {
  vendor = "claude",
  model = "haiku",
  effort = "low",
  max_budget_usd = 0.5,
  deadline_ms = 300000,
  prompt = "Name one colour of " .. input.thing,
  schema = {
    type = "object",
    required = { "colour" },
    additionalProperties = false,
    properties = { colour = { type = "string" } },
  },
}
local reply = json.decode(workflow.activity("name", "centurion.agent@2", json.encode(request), { attempt_timeout_ms = 360000 }))
if reply.outcome ~= "completed" then
  return workflow.fail(json.encode({ code = "turn_not_completed" }))
end
return workflow.complete(json.encode({ colour = reply.structured.colour }))
