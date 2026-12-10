-- centurion-delivery-decide@1 (ADR-0091 section 5): what the chain does next, as a pure function of what the round produced.
-- It holds no capability and calls no activity: it reads its input, runs delivery.decide and completes with the decision.
--
-- Input: {acceptance = [{name, passed}], steps = [{id, passed}], verdict?, incomplete?, round, max_rounds, block_on_major?}.
-- Completes with {actor, action, reason, blocking, failing_checks, failed_steps}, `action` one of done, rework_build,
-- rework_plan and escalate. Input it cannot read gives escalate and never done: the stage does not refuse it, so a bad round
-- always reaches a person.

local delivery = require("centurion.delivery")

local ACTOR = "centurion-delivery-decide@1"

local decoded = json.decode(workflow.input())
local result = delivery.decide(decoded)
result.actor = ACTOR
return workflow.complete(json.encode(result))
