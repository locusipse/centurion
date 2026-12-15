-- The eval of the read-and-answer example (ADR-0125): two questions about a small repository checked in under
-- testdata/main_eval/repo, which the eval's own grant names in place of the bundle's placeholder (a relative `repository`
-- resolves against testdata/main_eval/). The scorers check what needs no model: the answer, the files the loop named, and
-- the loop's cost against its budget.
--
-- Run it replayed (no login, no key, no network): `centurion eval <this folder>`; it answers every turn from
-- testdata/main_eval/recordings.jsonl. A `workspace.read` grant needs a git work tree and a checked-in folder cannot hold a
-- `.git`, so run `git init -q testdata/main_eval/repo` first (the test of this eval does, in a copy of the example).
--
-- RECORDINGS FROM THE FAKES. testdata/main_eval/recordings.jsonl was made with `centurion eval --live --update` against the
-- repository's fake `claude` (src/host/testdata/fake-claude), never against a model. That is why each question ends in
-- `@turn:turn-loop`: only the fake reads it, and it makes the fake ask for two reads and then answer "teal". The real
-- recordings come from an observed live run on the owner's go-ahead (`centurion eval --live --update --max-usd N`, proposal
-- P-165 acceptance check 14); a real model ignores the marker, and the run rewrites the file from its own turns.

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
      name = "colour-of-the-sky",
      input = { question = "What colour is the sky over the harbour? @turn:turn-loop" },
      expect = { answer = "teal", files = { "README.md", "src/main.c" } },
    },
    {
      name = "which-files-say-so",
      input = { question = "Which files say what colour the sky is? @turn:turn-loop" },
      expect = { answer = "teal", files = { "README.md", "src/main.c" } },
    },
  },
  scorers = {
    answer = function(case, output)
      return output.answer == case.expect.answer, "the answer was " .. tostring(output.answer)
    end,
    -- Every file the loop names is a file it was asked to find, and none is left out.
    files = function(case, output)
      if #output.files ~= #case.expect.files then
        return false, "the loop named " .. #output.files .. " files, not " .. #case.expect.files
      end
      for index, name in ipairs(case.expect.files) do
        if output.files[index] ~= name then
          return false, "file " .. index .. " was " .. tostring(output.files[index])
        end
      end
      return true, "the files are the expected ones"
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
