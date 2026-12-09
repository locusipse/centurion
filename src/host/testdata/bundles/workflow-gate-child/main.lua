-- The child run of the workflow-gate test bundle's `child` mode (ADR-0089 section 1): a gate inside a child run. The
-- input is {"name": "<gate name>"}. It completes with the gate's decision, so the parent can read it.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local approved, answer = wf.gate(input.name, "child run asks: proceed?")
return workflow.complete(json.encode({ approved = approved, decision = answer.decision, reason = answer.reason }))
