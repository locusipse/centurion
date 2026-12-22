-- Three read-only reviews at once, joined into one report: correctness and tests on Claude Code, docs on Codex.
-- Input: {"focus": "..."}. Needs the agent.run grant in bundle.json and the child bundle centurion-agent-call@2
-- (library/agent-call of the skill) installed beside this one.

local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local reviews = {
  { concern = "correctness", options = { vendor = "claude", model = "haiku", effort = "low" } },
  { concern = "tests", options = { vendor = "claude", model = "haiku", effort = "low" } },
  { concern = "docs", options = { vendor = "codex", model = "gpt-6.2-astra", effort = "low" } },
}

-- A thunk describes its call and never makes it; parallel runs each one as a child run. Every call only reads, and
-- the prompt carries the focus and the concern, never file contents.
local thunks = {}
for index, review in ipairs(reviews) do
  thunks[index] = function()
    local options = {
      vendor = review.options.vendor, model = review.options.model, effort = review.options.effort,
      tools = { "Read", "Grep", "Glob" }, deadline_ms = 300000,
    }
    if review.options.vendor == "claude" then
      options.max_budget_usd = 1
    end
    local prompt = "Review this repository for " .. review.concern .. ". Focus: " .. input.focus ..
      ". Read the files and change nothing."
    return prompt, options
  end
end

wf.phase("Review")
local answers = wf.parallel(thunks)

-- A review whose outcome was not completed leaves a nil slot: read every slot up to n.
wf.phase("Join")
local joined, failures = {}, {}
for index = 1, answers.n do
  if answers[index] ~= nil then
    joined[#joined + 1] = { concern = reviews[index].concern, answer = answers[index] }
  else
    failures[#failures + 1] = reviews[index].concern
  end
end

if #joined == 0 then
  return wf.fail("no_review_completed", "no review completed, so there is nothing to join")
end

return wf.finish({ reviews = joined, failures = json.array(failures) })
