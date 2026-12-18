-- One child run of centurion.workflow's parallel when an item asks for a worktree of its own: one centurion.agent@3
-- call, on Claude or Codex, whose request is the input. It holds the parent's agent.run grant, narrowed to that grant, so
-- it declares no grant of its own; isolation needs that grant's isolated_worktrees.
-- Input: the agent request JSON. Completes with {outcome, value, cost_usd, reason, vendor, workspace} for every agent
-- outcome (value only when completed), and fails only on an activity failure, with the cause's code.

local wf = require("centurion.workflow")
return wf.run_child(3)
