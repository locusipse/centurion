-- centurion-delivery-spec@1 (ADR-0091 section 5): writes the technical specification of a change, in the shape the input
-- gives, to `spec_path` in the run's worktree. It writes nothing else and makes no commit; the conductor shows the file at
-- the `spec` gate and commits it when the person approves.
--
-- Input: {prompt, shape = {name, instructions, template}, spec_path, repository_note?, notes?, model?, effort?,
-- max_call_usd?, deadline_ms?}. Only a shape that needs no interview fits: the run cannot ask the model's questions.
-- Completes with {actor, spec_path, summary, other_files, head, cost_usd}. It fails, so the conductor escalates, when the
-- input is refused (`invalid_input`), the agent does not complete (`agent_<outcome>`) or the file is not in the worktree
-- afterwards (`spec_not_written`).
-- Grants: agent.run (Read, Grep, Glob, Edit, Write) and workspace.changes. Its prompt carries [stage:spec].

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")

local ACTOR = "centurion-delivery-spec@1"

local input, why = delivery.spec_input(json.decode(workflow.input()))
if input == nil then
  return wf.fail("invalid_input", why)
end

local lines = {
  "[stage:spec]",
  "You write the technical specification for a change to the repository in your working directory.",
  "Follow the shape below. Write only the specification file named here, and change nothing else.",
  "",
  "spec-path=" .. input.spec_path,
  "",
  "## Task",
  input.prompt,
}
if input.repository_note ~= nil then
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## About the repository"
  lines[#lines + 1] = input.repository_note
end
if input.notes ~= nil and #input.notes > 0 then
  lines[#lines + 1] = ""
  lines[#lines + 1] = "## Notes from the person steering the run"
  for _, note in ipairs(input.notes) do
    lines[#lines + 1] = "- " .. note
  end
end
lines[#lines + 1] = ""
lines[#lines + 1] = "## Shape: " .. input.shape.name
lines[#lines + 1] = input.shape.instructions
lines[#lines + 1] = ""
lines[#lines + 1] = "### Template"
lines[#lines + 1] = input.shape.template
lines[#lines + 1] = ""
lines[#lines + 1] = "Read what you need in the repository, then write the specification to the path above with the Write"
lines[#lines + 1] = "tool, creating directories as needed. Do not ask questions: decide, and state your assumptions in the"
lines[#lines + 1] = "specification. Reply with a summary of the specification in at most ten lines."
local prompt = table.concat(lines, "\n")
if #prompt > 65536 then
  return wf.fail("prompt_too_large", "the spec prompt is " .. #prompt .. " bytes, more than 65536")
end

wf.phase("Spec")
local answer, reply = wf.agent(prompt, {
  model = input.model or "sonnet",
  effort = input.effort or "low",
  tools = { "Read", "Grep", "Glob", "Edit", "Write" },
  max_budget_usd = input.max_call_usd or 0.5,
  deadline_ms = input.deadline_ms or 600000,
  label = "spec",
})
if answer == nil then
  return wf.fail("agent_" .. reply.outcome, "the spec agent did not complete: " .. reply.outcome .. " " .. tostring(reply.reason or ""))
end

local snapshot, problem = wf.changes("spec")
if snapshot == nil then
  return wf.fail("workspace_unavailable", "the spec could not be read back: " .. tostring(problem.error))
end
local written = nil
local others = {}
for _, file in ipairs(snapshot.files) do
  if file.path == input.spec_path and file.status ~= "D" then
    written = { path = file.path, status = file.status, added = file.added, removed = file.removed }
  elseif #others < 16 then
    others[#others + 1] = file.path
  end
end
if written == nil then
  return wf.fail("spec_not_written", "the spec agent finished but " .. input.spec_path .. " is not in the worktree")
end

return workflow.complete(json.encode({
  actor = ACTOR,
  spec_path = input.spec_path,
  file = written,
  summary = delivery.cut(answer, 4096),
  other_files = json.array(others),
  head = snapshot.head,
  cost_usd = reply.cost_usd or 0,
}))
