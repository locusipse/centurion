-- The child run of the workflow-gate test bundle's `child` mode (ADR-0089 section 1): a gate inside a child run. The
-- input is {"name": "<gate name>"} and optionally {"drain": true}. It completes with the gate's decision, so the parent can read
-- it, and with the texts of the steering notes it drained after the gate when it was asked to (ADR-0094 section 6).

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local approved, answer = wf.gate(input.name, "child run asks: proceed?")
local texts = {}
if input.drain then
  for _, entry in ipairs(wf.steering()) do
    texts[#texts + 1] = entry.note
  end
end
return workflow.complete(json.encode({
  approved = approved,
  decision = answer.decision,
  reason = answer.reason,
  notes = json.array(texts),
  drained = input.drain == true,
}))
