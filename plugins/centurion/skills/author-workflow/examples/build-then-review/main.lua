-- Build, then review, in one run on two vendors (proposal 0017's worked example; ADR-0106, ADR-0107).
-- Claude Code implements TASK.md and runs `make test` under the grant's command prefix; Codex then reviews the
-- uncommitted change in its read-only sandbox and returns findings in a strict schema. Both calls share the run's one
-- worktree, so the review sees what the build wrote.
-- Input: {"focus": "..."}. Host surface: lua-5.5-v11. Needs the agent.run grant in bundle.json, with its repository
-- replaced; the grant names both vendors, `make test` for Claude and a token ceiling for Codex.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

-- A Codex schema must be in the strict subset (ADR-0106 section 2): every object lists all its properties in
-- `required` and sets `additionalProperties` to false.
local FINDINGS = {
  type = "object",
  required = { "verdict", "findings" },
  additionalProperties = false,
  properties = {
    verdict = { type = "string", enum = { "clean", "changes_needed" } },
    findings = {
      type = "array",
      items = {
        type = "object",
        required = { "severity", "title", "detail" },
        additionalProperties = false,
        properties = {
          severity = { type = "string", enum = { "blocking", "minor" } },
          title = { type = "string" },
          detail = { type = "string" },
        },
      },
    },
  },
}

-- Claude writes and runs the tests. `commands = true` adds Bash under the grant's prefixes and Claude Code's sandbox,
-- with the network off; a command outside the prefixes is recorded as denied and does not end the call.
wf.phase("Build")
local built, reply = wf.agent("Implement TASK.md. Run make test until it passes. Focus: " .. input.focus, {
  vendor = "claude", model = "sonnet", effort = "medium",
  tools = { "Read", "Grep", "Glob", "Edit", "Write" }, commands = true,
  max_budget_usd = 3, deadline_ms = 900000,
})
if not built then
  return wf.fail("build_not_completed", reply.outcome)
end

-- Codex reads the change and writes nothing: read tools and no commands give it the read-only sandbox. It has no
-- dollar budget; the deadline and the grant's max_run_tokens bound it. Its prompt carries no earlier answer.
wf.phase("Review")
local review, why = wf.agent("Review the uncommitted change against TASK.md. Change nothing. Focus: " .. input.focus, {
  vendor = "codex", model = "gpt-6.2-astra", effort = "high",
  tools = { "Read", "Grep", "Glob" }, schema = FINDINGS, deadline_ms = 600000,
})
if not review then
  return wf.fail("review_not_completed", why.outcome)
end

-- `reply.commands` lists each command the build ran (`ran` with its exit code, `denied` or `failed`).
return wf.finish({
  summary = built,
  verdict = review.verdict,
  findings = review.findings,
  commands = reply.commands,
  vendors = { reply.vendor, why.vendor },
})
