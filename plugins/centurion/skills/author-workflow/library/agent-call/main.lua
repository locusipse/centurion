-- One child run of centurion.workflow's parallel (ADR-0088): one centurion.agent@1 call, whose request is the input.
-- It holds the parent's agent.run grant, narrowed to that grant, so it declares no grant of its own.
-- Input: the agent request JSON. Completes with {"value": ...}, or fails with the call's outcome.

local wf = require("centurion.workflow")
return wf.run_child()
