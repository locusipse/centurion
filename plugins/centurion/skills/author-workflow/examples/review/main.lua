-- Fan-out reviewers, then one verify call (the shape of a past dynamic workflow script: parallel review, then verify).
-- Each reviewer reads the repository for one concern; the verify call keeps only the findings that hold.
-- Input: {"focus": "..."}. Host surface: lua-5.5-v11. Needs the agent.run grant in bundle.json, with its repository replaced.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local FINDINGS = {
  type = "object",
  required = { "findings" },
  additionalProperties = false,
  properties = {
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

local VERDICT = {
  type = "object",
  required = { "done", "findings" },
  additionalProperties = false,
  properties = {
    done = { type = "boolean" },
    findings = { type = "array", items = { type = "string" } },
  },
}

local concerns = { "correctness", "tests", "docs" }
local limits = { max_budget_usd = 0.5, deadline_ms = 300000 }

-- A thunk describes its call; parallel runs each one as a child run and returns the answers in order.
local thunks = {}
for index, concern in ipairs(concerns) do
  thunks[index] = function()
    local prompt = "Review this repository for " .. concern .. ". Focus: " .. input.focus ..
      ". Read the files and change nothing. Report only findings you can point to in a file."
    local options = { schema = FINDINGS, max_budget_usd = limits.max_budget_usd, deadline_ms = limits.deadline_ms }
    return prompt, options
  end
end

wf.phase("Review")
local reviews = wf.parallel(thunks)

-- A reviewer whose outcome was not completed leaves a nil slot. Read every slot up to n, and keep the concern's name.
wf.phase("Verify")
local listed = {}
local reviewed = 0
for index = 1, reviews.n do
  local review = reviews[index]
  if review ~= nil then
    reviewed = reviewed + 1
    for _, finding in ipairs(review.findings) do
      listed[#listed + 1] = concerns[index] .. " / " .. finding.severity .. ": " .. finding.title .. " - " .. finding.detail
    end
  end
end
if reviewed == 0 then
  return wf.fail("no_review_completed", "no reviewer completed, so there is nothing to verify")
end

-- json.array: the manifest says `findings` is a list, and an empty table would encode as an object.
local verdict = { done = true, findings = json.array({}) }
if #listed > 0 then
  local lines = ""
  for _, line in ipairs(listed) do
    lines = lines .. "- " .. line .. "\n"
  end
  verdict = wf.agent("Check each finding below against the files and keep only those that hold. Change nothing. " ..
    "The change is done when no kept finding is blocking. Focus: " .. input.focus .. ". Findings:\n" .. lines,
    { schema = VERDICT, max_budget_usd = limits.max_budget_usd, deadline_ms = limits.deadline_ms })
  if verdict == nil then
    return wf.fail("verify_not_completed", "the verify call did not complete")
  end
end

return wf.finish({ done = verdict.done, findings = verdict.findings, reviewed = reviewed })
