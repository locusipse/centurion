-- The eval of the diff-summary example (ADR-0125): three small diffs, checked in as cases under testdata/main_eval/cases/
-- (`input.diff` is the unified diff; `files` lists what it changes; `mentions` lists facts of the diff, each a group of
-- alternative words, one of which a summary of that change would hold). The scorers check what needs no model, as the
-- construction plan's piece l says, and what a real model would also satisfy: every changed file is covered, no file is
-- invented, the summary states the facts of the change, it stays short, and the workflow revised the summary when, and only
-- when, Codex found something missed. None of them compares wording.
--
-- Run it replayed (no login, no key, no network): `centurion eval <this folder>`; it answers every turn from
-- testdata/main_eval/recordings.jsonl.
--
-- RECORDINGS FROM THE FAKES. testdata/main_eval/recordings.jsonl was made with `centurion eval --live --update` against the
-- repository's fake `claude` and `codex` (src/host/testdata/fake-claude and fake-codex), never against a model. The fakes
-- read the diff's `diff --git` lines and the first line it adds to each file: their first summary leaves out the last changed
-- file, their Codex check reports that file as missed when the diff changes two or more, and their revision names every file.
-- The real recordings come from an observed live run on the owner's go-ahead (`centurion eval --live --update --max-usd N`,
-- proposal P-165 acceptance check 14), which rewrites the file from the models' own turns.
--
-- LIVE RESULT, 2026-12-15: two of three cases passed on Claude Code and Codex. In `sine-model` the first summary left out
-- README.md and Codex did not report it missed, so the workflow did not revise. The recordings stay the fakes' until the
-- owner decides what that case should show (an item in Centurion's inbox).

-- True when @p needle is in @p text. The sandbox has no string patterns, so this compares slices.
local function contains(text, needle)
  for at = 1, #text - #needle + 1 do
    if string.sub(text, at, at + #needle - 1) == needle then
      return true
    end
  end
  return false
end

-- The last path component: a summary may name `tides.txt` for `docs/tides.txt`.
local function basename(path)
  local last = 0
  for at = 1, #path do
    if string.sub(path, at, at) == "/" then
      last = at
    end
  end
  return string.sub(path, last + 1)
end

-- True when @p names lists @p path, whole or by its last component.
local function names_file(names, path)
  for _, each in ipairs(names) do
    if each == path or basename(each) == basename(path) then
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
      local text = string.lower(output.summary)
      for _, name in ipairs(case.files) do
        if not names_file(output.files, name) then
          return false, name .. " is not in the file list"
        end
        if not contains(text, string.lower(basename(name))) then
          return false, name .. " is not in the summary"
        end
      end
      return true, "all " .. #case.files .. " changed files are covered"
    end,
    -- No file the diff does not change.
    no_invented_file = function(case, output)
      for _, name in ipairs(output.files) do
        if not names_file(case.files, name) then
          return false, name .. " is not in the diff"
        end
      end
      return true, "every named file is in the diff"
    end,
    -- The summary states the facts of the change: in each group, one of its words.
    states_the_change = function(case, output)
      local text = string.lower(output.summary)
      for index, group in ipairs(case.mentions) do
        local found = false
        for _, word in ipairs(group) do
          if contains(text, word) then
            found = true
          end
        end
        if not found then
          return false, "no word of group " .. index .. " is in the summary"
        end
      end
      return true, "the summary states the change"
    end,
    -- A summary of at most three sentences stays well under a kilobyte.
    short = function(case, output)
      return #output.summary <= 900, "the summary is " .. #output.summary .. " bytes"
    end,
    -- The revision happened exactly when Codex listed something.
    revised_when_missed = function(case, output)
      local missed = #output.missed > 0
      if output.revised ~= missed then
        return false, "revised was " .. tostring(output.revised) .. " with " .. #output.missed .. " missed"
      end
      return true, missed and "revised once, after the check" or "nothing missed, no revision"
    end,
  },
}
