-- The eval of the read-and-answer example (ADR-0125): two questions about a small repository checked in under
-- testdata/main_eval/repo, which the eval's own grant names in place of the bundle's placeholder (a relative `repository`
-- resolves against testdata/main_eval/). Each answer is literally in one file of that repository, so a real model can read it
-- and say it. The scorers check structure and facts, not wording: the answer holds the fact, the files the loop names are
-- files of the repository and include the one that holds it, the loop read before it answered, and its cost stayed inside the
-- request's budget.
--
-- Run it replayed (no login, no key, no network): `centurion eval <this folder>`; it answers every turn from
-- testdata/main_eval/recordings.jsonl. A `workspace.read` grant needs a git work tree and a checked-in folder cannot hold a
-- `.git`, so run `git init -q testdata/main_eval/repo` first (the test of this eval does, in a copy of the example).
--
-- RECORDINGS FROM THE FAKES. testdata/main_eval/recordings.jsonl was made with `centurion eval --live --update` against the
-- repository's fake `claude` (src/host/testdata/fake-claude), never against a model: the fake asks for the file a question
-- names and answers from the wording of the question, as a model would. The real recordings come from an observed live run on
-- the owner's go-ahead (`centurion eval --live --update --max-usd N`, proposal P-165 acceptance check 14), which rewrites the
-- file from the model's own turns.
--
-- LIVE RESULT, 2026-12-15: both cases failed on Claude Code (claude-sonnet-5-5). The model tried to call `read_file` as a
-- tool of its own instead of returning it in the reply's `tool_calls`, read nothing and said it could not answer. The
-- recordings stay the fakes' until that is fixed (an item in Centurion's inbox); a live run then refreshes them.

-- True when @p needle is in @p text. The sandbox has no string patterns, so this compares slices.
local function contains(text, needle)
  for at = 1, #text - #needle + 1 do
    if string.sub(text, at, at + #needle - 1) == needle then
      return true
    end
  end
  return false
end

local function listed(names, name)
  for _, each in ipairs(names) do
    if each == name then
      return true
    end
  end
  return false
end

-- The files of the fixture repository.
local FIXTURE = { "README.md", "src/main.c" }

return {
  grants = {
    {
      capability = "turn.call",
      limits = {
        vendors = { "claude" },
        models = { claude = { "sonnet" } },
        efforts = { claude = { "low" } },
        max_budget_usd = 0.5,
        max_deadline_ms = 300000,
      },
    },
    { capability = "workspace.read", limits = { repository = "repo" } },
  },
  cases = {
    {
      name = "colour-at-dusk",
      input = { question = "According to the files in the repository, what colour is the sky over the harbour at dusk?" },
      expect = { fact = "teal", file = "README.md" },
    },
    {
      name = "what-the-program-prints",
      input = { question = "What text does the program under src print when it runs?" },
      expect = { fact = "harbour lights on", file = "src/main.c" },
    },
  },
  scorers = {
    -- The answer holds the fact the repository states.
    answer = function(case, output)
      return contains(string.lower(output.answer), case.expect.fact), "the answer was " .. output.answer
    end,
    -- Every file the loop names is a file of the repository, and the one with the fact is among them.
    files = function(case, output)
      for _, name in ipairs(output.files) do
        if not listed(FIXTURE, name) then
          return false, name .. " is not a file of the repository"
        end
      end
      return listed(output.files, case.expect.file), "the loop named " .. #output.files .. " file(s)"
    end,
    -- The loop reads before it answers, and stays inside its six turns.
    reads = function(case, output)
      return output.reads >= 1 and output.turns <= 6, output.reads .. " reads in " .. output.turns .. " turns"
    end,
    -- The loop's cost against the request's budget of 0.4.
    cost = function(case, output)
      return output.cost_usd <= 0.4 and 1.0 or 0.0, "cost " .. output.cost_usd
    end,
  },
  thresholds = { cost = 1.0 },
}
