-- One child run of centurion.workflow's parallel (ADR-0088, ADR-0106 section 7): one centurion.agent@2 call, on Claude or
-- Codex, whose request is the input. It holds the parent's agent.run grant, narrowed to that grant, so it declares no
-- grant of its own.
-- Input: the agent request JSON. Completes with {outcome, value, cost_usd, reason, vendor} for every agent outcome (value
-- only when completed), and fails only on an activity failure, with the cause's code.

local wf = require("centurion.workflow")
return wf.run_child(2)
