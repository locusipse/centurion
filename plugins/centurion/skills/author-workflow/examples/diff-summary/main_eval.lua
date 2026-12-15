-- The eval of the diff-summary example (ADR-0125): three small diffs, checked in as cases under testdata/main_eval/cases/
-- (`input.diff` is the unified diff; `files` lists what it changes). The scorers check what needs no model, as the
-- construction plan's piece l says: every changed file is covered, no file is invented, the summary stays short, and the
-- workflow revised the summary when, and only when, Codex found something missed.
--
-- Run it replayed (no login, no key, no network): `centurion eval <this folder>`; it answers every turn from
-- testdata/main_eval/recordings.jsonl.
--
-- RECORDINGS FROM THE FAKES. testdata/main_eval/recordings.jsonl was made with `centurion eval --live --update` against the
-- repository's fake `claude` and `codex` (src/host/testdata/fake-claude and fake-codex), never against a model. The fakes
-- read the diff's `diff --git` lines: their first summary leaves out the last changed file, their Codex check reports that
-- file as missed when the diff changes two or more, and their revision names every file. The real recordings come from an
-- observed live run on the owner's go-ahead (`centurion eval --live --update --max-usd N`, proposal P-165 acceptance check
-- 14), which rewrites the file from the models' own turns; a real summary may need the scorers' wording looked at again.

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

return {
  cases_from = { "cases/sine-model.json", "cases/three-files.json", "cases/one-file.json" },
  scorers = {
    -- Every file the diff changes is in the summary's file list and named in its text.
    covers = function(case, output)
      for _, name in ipairs(case.files) do
        if not listed(output.files, name) then
          return false, name .. " is not in the file list"
        end
        if not contains(output.summary, name) then
          return false, name .. " is not in the summary"
        end
      end
      return true, "all " .. #case.files .. " changed files are covered"
    end,
    -- No file the diff does not change.
    no_invented_file = function(case, output)
      for _, name in ipairs(output.files) do
        if not listed(case.files, name) then
          return false, name .. " is not in the diff"
        end
      end
      return true, "every named file is in the diff"
    end,
    -- A summary of at most three sentences stays under 600 bytes.
    short = function(case, output)
      return #output.summary <= 600, "the summary is " .. #output.summary .. " bytes"
    end,
    -- The revision happened exactly when Codex listed something, and it changed the summary.
    revised_when_missed = function(case, output)
      local missed = #output.missed > 0
      if output.revised ~= missed then
        return false, "revised was " .. tostring(output.revised) .. " with " .. #output.missed .. " missed"
      end
      if missed and output.summary == output.first_summary then
        return false, "the revision left the summary as it was"
      end
      return true, missed and "revised once, after the check" or "nothing missed, no revision"
    end,
  },
}
