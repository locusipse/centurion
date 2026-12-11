-- The run a reviewer workflow acts on in the `centurion.review@1` tests (ADR-0102 section 4). It asks one question whose
-- prompt is the reference of the gate the test records in Centurion's store, `centurion gate phase-0.gate-1`, as
-- `wf.gate` asks it, then completes with the answer and the ready verdicts waiting in its inbox.
local response = workflow.interact("phase-0.gate-1",
  json.encode({ version = 1, type = "question", prompt = "centurion gate phase-0.gate-1" }))
local verdicts = {}
while #verdicts < 32 do
  local signal = workflow.receive("phase-0.ready-" .. #verdicts, "spec.ready", { timeout_ms = 0 })
  if signal == nil then
    break
  end
  verdicts[#verdicts + 1] = signal
end
return workflow.complete(json.encode({ response = response, verdicts = json.array(verdicts) }))
