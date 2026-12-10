-- Hold for review: an agent edits the run's worktree, the person sees what changed and answers a gate, and the run reads the
-- notes sent to it with `centurion steer` before it finishes. The shape of one stage of the delivery chain, on its own.
-- Input: {"task": "..."}. Host surface: lua-5.5-v11. Needs the agent.run and workspace.changes grants in bundle.json, with
-- their repository replaced, and store.put (gate, gate_settlement) and store.read (gate_answer, steering_note) for wf.gate. A run that waits at a gate needs a budget that covers the wait: start it with
-- `centurion delivery start` (24 hours), not `run start` (30 minutes, absolute from the start).
--
--   centurion delivery start example-hold-for-review --input '{"task":"..."}' --wait --local
--   centurion gate list RUN          then   centurion gate approve RUN --gate review      (or: gate reject RUN --reason ...)
--   centurion steer RUN "a note"     (read after the gate)

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

-- The agent may edit: Edit and Write are in the grant. Its edits are in the root run's worktree, not in the repository.
wf.phase("Edit")
local answer, reply = wf.agent(input.task, {
  tools = { "Read", "Grep", "Glob", "Edit", "Write" },
  max_budget_usd = 0.5,
  deadline_ms = 120000,
  label = "edit",
})
if answer == nil then
  return wf.fail("agent_" .. reply.outcome, "the agent did not complete: " .. reply.outcome)
end

-- wf.changes is a recorded, read-only snapshot. It returns nil and a reply when there is nothing to read.
wf.phase("Review")
local snapshot, problem = wf.changes("before the review gate")
if snapshot == nil then
  return wf.fail("workspace_unavailable", "the change could not be read: " .. tostring(problem.error))
end

-- One gate: the run waits in waiting_user and holds no worker. Anything but an approval rejects. The summary may quote the
-- agent, so a client treats it as untrusted text.
local paths = {}
for index, file in ipairs(snapshot.files) do
  paths[index] = file.status .. " " .. file.path
end
local approved, decision = wf.gate("review", "The agent changed " .. #snapshot.files .. " file(s):\n" ..
  table.concat(paths, "\n") .. "\n\nApprove to finish the run.")
if not approved then
  -- The reason is the person's and stays in Centurion's store; the engine's failure record names the gate and where to read it.
  return wf.fail("review_rejected", "the review gate (" .. decision.key .. ") was rejected. Its reason is in Centurion's store: " ..
    "centurion gate list <run>")
end

-- The notes sent to the run since the last read, oldest first. Steering reaches the root run only.
local notes = {}
for index, entry in ipairs(wf.steering()) do
  notes[index] = entry.note
end

return wf.finish({ files = json.array(paths), notes = json.array(notes), cost_usd = reply.cost_usd })
