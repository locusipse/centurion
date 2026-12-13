-- Answer a question about a repository with a short tool loop: the model sees only the files it asks for, and each
-- read is its own activity. Input: {"question": "..."}. Needs the turn.call grant and a workspace.read grant whose
-- repository is replaced with an absolute path (ADR-0110, ADR-0111).

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local result = wf.tool_loop({
  vendor = "claude",
  model = "sonnet",
  effort = "low",
  system = "Answer the question from the repository's files. Read only what you need. Name the files you read.",
  messages = { { role = "user", content = { { type = "text", text = input.question } } } },
  tools = { wf.tools.read_file },
  -- The strict subset, so the same request runs on Codex with vendor = "codex" and model = "gpt-6.2-astra".
  response_schema = {
    type = "object",
    required = json.array({ "answer", "files" }),
    additionalProperties = false,
    properties = {
      answer = { type = "string" },
      files = { type = "array", items = { type = "string" } },
    },
  },
  max_budget_usd = 0.4,
  deadline_ms = 120000,
}, { max_turns = 6 })

-- An outcome that is not completed (turn_limit, budget_exceeded, a turn's own failure) is a value: the workflow decides.
if result.outcome ~= "completed" then
  return wf.fail("loop_not_completed", "the loop ended " .. result.outcome)
end
local cost = 0
for _, call in ipairs(result.model_calls) do
  cost = cost + (type(call.cost_usd) == "number" and call.cost_usd or 0)
end
return workflow.complete(json.encode({
  answer = result.structured.answer,
  files = json.array(result.structured.files),
  turns = #result.model_calls,
  reads = #result.tool_calls,
  cost_usd = cost,
}))
