-- Summarise a diff on two vendors in one run: Claude summarises it, Codex lists what the summary missed, and Claude revises
-- the summary once. Each step is one model turn with no tool of the vendor's own,
-- and the decisions stay in the workflow: when Codex finds nothing missed, there is no revision.
-- Whether the summary's file list names every changed file is not a model's decision: the workflow reads the names from the
-- diff, sends a summary that leaves one out back with the missing names, at most twice, and then fails.
-- Input: {"diff": "..."}, a diff as `git diff` writes it with its a/ and b/ prefixes, of at most 64 KiB. Needs the turn.call grant in bundle.json, which names both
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

-- The changed files of a Git diff. Every string function is charged for the whole strings it is given, so the lines are
-- split in one `regex.gmatch` call and nothing walks the diff byte by byte.

-- How often a summary that leaves a file out is sent back.
local SEND_BACKS = 2

local function starts(text, prefix)
  return string.sub(text, 1, #prefix) == prefix
end

local ESCAPES = { a = "\a", b = "\b", f = "\f", n = "\n", r = "\r", t = "\t", v = "\v", ['"'] = '"', ["\\"] = "\\" }

-- The path Git wrote in quotes at the start of `text`, or nil when the quote is not closed. A byte that is not
-- printable ASCII is three octal digits.
local function unquote(text)
  local quoted = regex.match(text, '^"((?:[^"\\\\]|\\\\.)*)"')
  if quoted == nil then
    return nil
  end
  return (regex.gsub(quoted, "\\\\([0-7]{3}|.)", function(escaped)
    if #escaped == 3 then
      return string.char(tonumber(escaped, 8) % 256)
    end
    return ESCAPES[escaped] or escaped
  end))
end

-- A path as a header line holds it: quoted, or plain and ended by a tab when it holds a space.
local function path_of(field)
  if starts(field, '"') then
    return unquote(field) or field
  end
  if string.byte(field, #field) == 9 then
    return string.sub(field, 1, #field - 1)
  end
  return field
end

-- The path of `diff --git a/P b/P`, which alone names a binary file, an empty one or a change of mode. A rename's two
-- names are on lines of their own.
local function header_path(rest)
  if starts(rest, '"') then
    return string.sub(unquote(rest) or rest, 3)
  end
  return string.sub(rest, 3, 2 + (#rest - 5) // 2)
end

-- Whether a `diff --git` line names one path twice, as `git diff --no-prefix` writes it. With prefixes the halves differ.
local function unprefixed(rest)
  local half = (#rest - 1) // 2
  return string.sub(rest, 1, half) == string.sub(rest, half + 2)
end

-- The names, or nil when the diff has no prefixes and its names cannot be told from them.
local function changed_files(diff)
  local files, file, in_header = {}, nil, false
  for line in regex.gmatch(diff, "[^\\n]+") do
    -- Each comparison is charged for every line of the diff, so one test finds the three headers that start a file.
    if starts(line, "diff --") then
      local name
      if starts(line, "diff --git ") then
        local rest = string.sub(line, 12)
        if unprefixed(rest) then
          return nil
        end
        name = header_path(rest)
      elseif starts(line, "diff --cc ") then
        -- A merge's diff names one path, with no `a/` before it.
        name = path_of(string.sub(line, 11))
      elseif starts(line, "diff --combined ") then
        name = path_of(string.sub(line, 17))
      end
      if name then
        file = { name = name }
        files[#files + 1] = file
        in_header = true
      end
    elseif starts(line, "@@") then
      in_header = false
    elseif in_header then
      if starts(line, "rename to ") then
        file.name, file.renamed = path_of(string.sub(line, 11)), true
      elseif starts(line, "copy to ") then
        file.name, file.renamed = path_of(string.sub(line, 9)), true
      elseif starts(line, "+++ ") and line ~= "+++ /dev/null" and not file.renamed then
        file.name = string.sub(path_of(string.sub(line, 5)), 3)
      end
    end
  end
  local names = {}
  for index, each in ipairs(files) do
    names[index] = each.name
  end
  return names
end

-- The changed files a list does not name. A name is the whole path: no path stands for one it starts or ends.
local function left_out(changed, listed)
  local named, missing = {}, {}
  for _, each in ipairs(listed) do
    named[each] = true
  end
  for _, each in ipairs(changed) do
    if not named[each] then
      missing[#missing + 1] = json.encode(each)
    end
  end
  return missing
end

local changed = changed_files(input.diff)
if changed == nil then
  return wf.fail("diff_without_prefixes", "the diff has no a/ and b/ before its paths: make it without --no-prefix")
end
if #changed == 0 then
  return wf.fail("no_files_in_diff", "the input holds no `diff --git` line: give a diff as git writes it")
end

-- A result is JSON, which holds no other bytes.
for index, each in ipairs(changed) do
  if utf8.len(each) == nil then
    return wf.fail("path_not_utf8", "changed file " .. index .. " of the diff has a path that is not UTF-8")
  end
end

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
  "Summarise this diff in at most three sentences that name each changed file, and list every file it changes.\n\n" .. input.diff, SUMMARY))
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
    "Revise the summary so that it covers the changes it missed, in at most three sentences that name each changed file, and list every file the diff changes.\n\nDiff:\n"
      .. input.diff .. "\n\nSummary:\n" .. first.structured.summary .. "\n\nMissed:\n"
      .. table.concat(check.structured.missed, "\n"), SUMMARY))
  if revision.outcome ~= "completed" then
    return wf.fail("revision_not_completed", "the revision ended " .. revision.outcome)
  end
  final = revision.structured
  revised = true
end

local sent_back = 0
local missing = left_out(changed, final.files)
while #missing > 0 do
  if sent_back == SEND_BACKS then
    return wf.fail("files_not_named",
      "after " .. SEND_BACKS .. " returns the summary still leaves out: " .. table.concat(missing, ", "))
  end
  sent_back = sent_back + 1
  wf.phase("Name the files")
  local again = wf.model(claude(
    "The file list leaves out these changed files, each given as a JSON string. Return the summary again with a file list "
      .. "that holds every file the diff changes, each path exactly as written; for a rename, the new path.\n\n"
      .. table.concat(missing, "\n") .. "\n\nDiff:\n" .. input.diff .. "\n\nSummary:\n" .. final.summary, SUMMARY))
  if again.outcome ~= "completed" then
    return wf.fail("revision_not_completed", "the returned summary ended " .. again.outcome)
  end
  final = again.structured
  missing = left_out(changed, final.files)
end

return workflow.complete(json.encode({
  summary = final.summary,
  files = json.array(final.files),
  missed = json.array(check.structured.missed),
  revised = revised,
  sent_back = sent_back,
  first_summary = first.structured.summary,
}))
