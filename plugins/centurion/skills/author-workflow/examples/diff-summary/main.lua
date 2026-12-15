-- Summarise a diff on two vendors in one run: Claude summarises it, Codex lists what the summary missed, and Claude revises
-- the summary once (the construction plan's piece l; ADR-0110). Each step is one model turn with no tool of the vendor's own,
-- and the decisions stay in the workflow: when Codex finds nothing missed, there is no revision.
-- Input: {"diff": "..."}, a unified diff of at most 64 KiB. Needs the turn.call grant in bundle.json, which names both
-- vendors and a token ceiling for Codex. Its eval is main_eval.lua beside it.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local function user(text)
  return { { role = "user", content = { { type = "text", text = text } } } }
end

-- Both vendors take the strict subset (every object lists all its properties in `required` and sets
-- `additionalProperties` to false), so one schema serves Claude's two turns and Codex's turn alike.
local SUMMARY = {
  type = "object",
  required = json.array({ "summary", "files" }),
  additionalProperties = false,
  properties = {
    summary = { type = "string" },
    files = { type = "array", items = { type = "string" } },
  },
}
local MISSED = {
  type = "object",
  required = json.array({ "missed" }),
  additionalProperties = false,
  properties = { missed = { type = "array", items = { type = "string" } } },
}

-- Claude has a dollar budget for each call; Codex has none and is bounded by the grant's token ceiling and its deadline.
local function claude(text, schema)
  return {
    vendor = "claude", model = "sonnet", effort = "low",
    system = "You summarise code diffs for a reviewer. Be accurate and brief, and never name a file the diff does not change.",
    messages = user(text), response_schema = schema, max_budget_usd = 0.2, deadline_ms = 120000,
  }
end

wf.phase("Summarise")
local first = wf.model(claude(
  "Summarise this diff in at most three sentences, and list every file it changes.\n\n" .. input.diff, SUMMARY))
if first.outcome ~= "completed" then
  return wf.fail("summary_not_completed", "the first summary ended " .. first.outcome)
end

-- Codex reads the diff and the summary and answers only what the summary left out. Its prompt carries Claude's answer as
-- data; it has no tool and no worktree.
wf.phase("Check")
local check = wf.model({
  vendor = "codex", model = "gpt-6.2-astra", effort = "low",
  system = "You check a summary of a code diff against the diff. List each change the summary leaves out, one short sentence each. List nothing the summary already covers.",
  messages = user("Diff:\n" .. input.diff .. "\n\nSummary:\n" .. first.structured.summary
    .. "\n\nList the changes of the diff that the summary does not mention."),
  response_schema = MISSED, deadline_ms = 120000,
})
if check.outcome ~= "completed" then
  return wf.fail("check_not_completed", "the check ended " .. check.outcome)
end

local final = first.structured
local revised = false
if #check.structured.missed > 0 then
  wf.phase("Revise")
  local revision = wf.model(claude(
    "Revise the summary so that it covers the changes it missed, in at most three sentences, and list every file the diff changes.\n\nDiff:\n"
      .. input.diff .. "\n\nSummary:\n" .. first.structured.summary .. "\n\nMissed:\n"
      .. table.concat(check.structured.missed, "\n"), SUMMARY))
  if revision.outcome ~= "completed" then
    return wf.fail("revision_not_completed", "the revision ended " .. revision.outcome)
  end
  final = revision.structured
  revised = true
end

return workflow.complete(json.encode({
  summary = final.summary,
  files = json.array(final.files),
  missed = json.array(check.structured.missed),
  revised = revised,
  first_summary = first.structured.summary,
}))
