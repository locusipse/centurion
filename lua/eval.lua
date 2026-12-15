-- centurion.eval (ADR-0125): the eval workflow `centurion eval` installs for each eval file, and the loader it runs first.
--
--   local eval = require("centurion.eval")
--   eval.describe()   -- the loader: reads the eval file (the module `eval_file`) and completes with what it declares
--   eval.run()        -- the eval workflow: one child run for each case, the scorers, and the records of the eval's store
--
-- `centurion eval` writes a bundle for each eval file whose entry is one of those two lines and whose module `eval_file` is
-- the eval file itself, so the engine freezes the file with the run. The bundle's grants are the eval's: the target's, or the
-- ones the eval file names, and `store.put` and `store.read` for the records below (ADR-0125 sections 1, 3 and 6).
--
-- An eval file returns a table with `target`, `cases` or `cases_from`, `scorers`, and optionally `thresholds`, `grants` and
-- `concurrency`. A scorer is a function of the case and the target's output; it returns a boolean (a pass) or a number from
-- 0 to 1 (a score), and optionally a note. A scorer may make a model turn through `wf.model` as a judge: that turn is a turn
-- of this run, recorded and replayed like the target's. A case passes when every pass holds and every score meets the
-- threshold its eval names for it (a score with no threshold is recorded and holds).
--
-- The workflow keeps no state outside one evaluation, and every key it uses is fixed by the case's place, so replay makes the
-- same keys.

local wf = require("centurion.workflow")

local eval = {}

-- The activities the records and the spend go through.
eval.STORE_ACTIVITY = "centurion.store@1"
eval.STORE_READ_ACTIVITY = "centurion.store-read@1"

-- The child bundle that runs an activity as a target (`target = {activity = ...}`): `centurion eval` installs it beside the eval.
eval.ACTIVITY_CASE_BUNDLE = "centurion-eval-activity"

local MAX_CASES = 64
local MAX_SCORERS = 32
local MAX_NOTE_BYTES = 512
local MAX_CONCURRENCY = 64
local DEFAULT_CONCURRENCY = 4
local STORE_ATTEMPT_TIMEOUT_MS = 60000

local DECLARED = {
  target = true,
  cases = true,
  cases_from = true,
  scorers = true,
  thresholds = true,
  grants = true,
  concurrency = true,
}

local function fail(code, message)
  return workflow.fail(json.encode({ code = code, message = message, retryable = false }))
end

local function invalid(message)
  return fail("invalid_eval", message)
end

-- True when @p name is 1 to @p limit bytes of letters, digits, `_`, `.` and `-`. The sandbox has no string patterns.
local function plain_name(name, limit)
  if type(name) ~= "string" or #name < 1 or #name > limit then
    return false
  end
  for index = 1, #name do
    local byte = string.byte(name, index)
    local letter = (byte >= 97 and byte <= 122) or (byte >= 65 and byte <= 90)
    local digit = byte >= 48 and byte <= 57
    if not (letter or digit or byte == 46 or byte == 95 or byte == 45) then
      return false
    end
  end
  return true
end

-- A note the store takes: at most MAX_NOTE_BYTES of UTF-8, control characters but the line break and the tab replaced by
-- spaces, and nil when nothing is left.
local function clean(text)
  if type(text) ~= "string" then
    return nil
  end
  local cut = string.sub(text, 1, MAX_NOTE_BYTES)
  while #cut > 0 and utf8.len(cut) == nil do
    cut = string.sub(cut, 1, #cut - 1)
  end
  local out = {}
  local visible = false
  for index = 1, #cut do
    local byte = string.byte(cut, index)
    if (byte < 32 and byte ~= 9 and byte ~= 10) or byte == 127 then
      out[#out + 1] = " "
    else
      out[#out + 1] = string.sub(cut, index, index)
      if byte ~= 9 and byte ~= 10 and byte ~= 32 then
        visible = true
      end
    end
  end
  if not visible then
    return nil
  end
  return table.concat(out)
end

-- The names of the members of @p map, in order (the sandbox's `table.sort` is not relied on).
local function sorted_names(map)
  local names = {}
  for name in pairs(map) do
    names[#names + 1] = name
  end
  for index = 2, #names do
    local name = names[index]
    local at = index - 1
    while at >= 1 and names[at] > name do
      names[at + 1] = names[at]
      at = at - 1
    end
    names[at + 1] = name
  end
  return names
end

local function is_list(value)
  if type(value) ~= "table" then
    return false
  end
  local count = 0
  for _ in pairs(value) do
    count = count + 1
  end
  return count == #value
end

-- The loader: reads the eval file, checks its shape and completes with what it declares as JSON. The functions stay in the
-- file; their names are the scorers' names, in order.
function eval.describe()
  local declared = require("eval_file")
  if type(declared) ~= "table" then
    return invalid("the eval file must return a table")
  end
  for key in pairs(declared) do
    if not DECLARED[key] then
      return invalid("the eval file has an unknown key: " .. tostring(key))
    end
  end

  local target = declared.target
  if target ~= nil then
    if type(target) ~= "table" then
      return invalid("target must be a table naming an activity")
    end
    if target.bundle ~= nil then
      return invalid("target.bundle is not supported: an eval tests the bundle beside it, or an activity named by target = {activity = \"type@N\"}")
    end
    if type(target.activity) ~= "string" then
      return invalid("target must name an activity as a string")
    end
    for key in pairs(target) do
      if key ~= "activity" then
        return invalid("target has an unknown key: " .. tostring(key))
      end
    end
  end

  if declared.cases ~= nil and declared.cases_from ~= nil then
    return invalid("an eval names cases or cases_from, not both")
  end
  local cases = declared.cases
  if cases ~= nil then
    if not is_list(cases) then
      return invalid("cases must be a list")
    end
    local seen = {}
    for index, each in ipairs(cases) do
      if type(each) ~= "table" or not plain_name(each.name, 128) or type(each.input) ~= "table" then
        return invalid("case " .. index .. " needs a name (letters, digits, _ . -, at most 128 bytes) and an input table")
      end
      if seen[each.name] then
        return invalid("two cases are named " .. each.name)
      end
      seen[each.name] = true
    end
    if #cases > MAX_CASES then
      return invalid("an eval has at most " .. MAX_CASES .. " cases")
    end
  end
  local cases_from = declared.cases_from
  if cases_from ~= nil then
    if not is_list(cases_from) or #cases_from < 1 or #cases_from > MAX_CASES then
      return invalid("cases_from must be a list of 1 to " .. MAX_CASES .. " files")
    end
    for _, file in ipairs(cases_from) do
      if type(file) ~= "string" or #file < 1 or #file > 256 then
        return invalid("cases_from must name files as strings")
      end
    end
  end
  if cases == nil and cases_from == nil then
    return invalid("an eval names cases or cases_from")
  end

  local scorers = declared.scorers
  if type(scorers) ~= "table" or is_list(scorers) and #scorers > 0 then
    return invalid("scorers must be a table of functions by name")
  end
  local names = sorted_names(scorers)
  if #names < 1 or #names > MAX_SCORERS then
    return invalid("an eval has 1 to " .. MAX_SCORERS .. " scorers")
  end
  for _, name in ipairs(names) do
    if not plain_name(name, 64) or type(scorers[name]) ~= "function" then
      return invalid("scorer " .. tostring(name) .. " must be a function with a name of letters, digits, _ . -")
    end
  end
  local thresholds = declared.thresholds
  if thresholds ~= nil then
    if type(thresholds) ~= "table" then
      return invalid("thresholds must be a table of numbers by scorer")
    end
    for name, value in pairs(thresholds) do
      if scorers[name] == nil then
        return invalid("a threshold names no scorer: " .. tostring(name))
      end
      if type(value) ~= "number" or value ~= value or value < 0 or value > 1 then
        return invalid("threshold " .. name .. " must be a number from 0 to 1")
      end
    end
  end
  local concurrency = declared.concurrency
  if concurrency ~= nil and (math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > MAX_CONCURRENCY) then
    return invalid("concurrency must be a whole number from 1 to " .. MAX_CONCURRENCY)
  end
  local grants = declared.grants
  if grants ~= nil then
    if not is_list(grants) then
      return invalid("grants must be a list")
    end
    for index, grant in ipairs(grants) do
      if type(grant) ~= "table" or type(grant.capability) ~= "string" or (grant.limits ~= nil and type(grant.limits) ~= "table") then
        return invalid("grant " .. index .. " needs a capability and optionally limits")
      end
    end
  end

  local description = {
    target = target,
    cases = cases and json.array(cases) or nil,
    cases_from = cases_from and json.array(cases_from) or nil,
    scorers = json.array(names),
    thresholds = thresholds,
    grants = grants and json.array(grants) or nil,
    concurrency = concurrency or DEFAULT_CONCURRENCY,
  }
  local ok, text = pcall(json.encode, description)
  if not ok then
    return invalid("the eval file declares something that is not JSON")
  end
  return workflow.complete(text)
end

-- One call to Centurion's store under the activity key @p key. A failure ends the run.
local function store_call(activity, key, request)
  local body, error_json = workflow.try_activity(key, activity, json.encode(request),
    { attempt_timeout_ms = STORE_ATTEMPT_TIMEOUT_MS, retry = { max_attempts = 2 } })
  if body == nil then
    local ok, cause = pcall(json.decode, error_json)
    local code = ok and type(cause) == "table" and type(cause.code) == "string" and cause.code or "store_call_failed"
    return fail(code, "the eval's store call " .. key .. " failed")
  end
  return json.decode(body)
end

local function put(key, record, record_key, value)
  return store_call(eval.STORE_ACTIVITY, key, { record = record, key = record_key, value = value })
end

-- What the root's real model calls have cost so far, in dollars, from the store's `model_calls` rows (ADR-0126).
local function spent(key)
  local result = store_call(eval.STORE_READ_ACTIVITY, key, { record = "model_calls", keys = json.array({ "total" }) })
  local item = type(result) == "table" and type(result.items) == "table" and result.items[1] or nil
  if type(item) ~= "table" or type(item.value) ~= "table" or type(item.value.cost_usd) ~= "number" then
    return 0
  end
  return item.value.cost_usd
end

-- The code a child's error carries, when it is a short name.
local function code_of(body)
  if type(body) ~= "string" then
    return nil
  end
  local ok, cause = pcall(json.decode, body)
  if ok and type(cause) == "table" and plain_name(cause.code, 64) then
    return cause.code
  end
  return nil
end

-- Runs the scorers on one case's output and returns its record: {name, verdict, scores, note}.
local function judge(case, output, input, declared)
  local scores = {}
  local verdict = "pass"
  for _, name in ipairs(input.scorers) do
    local ok, result, said = pcall(declared.scorers[name], case, output)
    if not ok then
      return { name = case.name, verdict = "error", scores = json.array(scores),
        note = clean("scorer " .. name .. " raised: " .. tostring(result)) or ("scorer " .. name .. " raised an error") }
    end
    local note = clean(said)
    if type(result) == "boolean" then
      scores[#scores + 1] = { name = name, kind = "pass", passed = result, met = result, note = note }
      if not result then
        verdict = "fail"
      end
    elseif type(result) == "number" and result == result and result >= 0 and result <= 1 then
      local threshold = declared.thresholds and declared.thresholds[name] or nil
      local met = threshold == nil or result >= threshold
      scores[#scores + 1] = { name = name, kind = "score", score = result, threshold = threshold, met = met, note = note }
      if not met then
        verdict = "fail"
      end
    else
      return { name = case.name, verdict = "error", scores = json.array(scores),
        note = "scorer " .. name .. " returned neither a boolean nor a number from 0 to 1" }
    end
  end
  return { name = case.name, verdict = verdict, scores = json.array(scores) }
end

-- The eval workflow. Its input is what `centurion eval` builds (see src/cmds/centurion/eval.cpp): the mode, the model
-- overrides, the ceiling, the target's reference, the cases to run, the scorers' names, the child grants and the hashes.
function eval.run()
  local input = json.decode(workflow.input())
  local declared = require("eval_file")
  local cases = input.cases
  local total = #cases
  local ceiling = input.ceiling_usd
  -- A ceiling runs the cases in waves of `concurrency`, so the spend is read between them; without one, in one group.
  local wave = ceiling ~= nil and input.concurrency or math.max(total, 1)
  local verdicts = {}
  -- The child group that ran each case: the host names the case's own run from it, which the workflow cannot see.
  local groups = {}
  local counts = { pass = 0, fail = 0, error = 0, skipped = 0 }
  local first = 1
  local group = 0
  local spend = 0
  while first <= total do
    local last = math.min(first + wave - 1, total)
    if ceiling ~= nil and spend >= ceiling then
      for index = first, total do
        verdicts[index] = { name = cases[index].name, verdict = "skipped", scores = json.array({}),
          note = "the cost ceiling was reached before this case started" }
      end
      break
    end
    group = group + 1
    local name = "cases-" .. group
    local items = {}
    for index = first, last do
      local item_input = cases[index].input
      if input.target.activity ~= nil then
        item_input = { activity = input.target.activity, input = cases[index].input }
      end
      items[#items + 1] = { key = "case-" .. index, input = json.encode(item_input) }
    end
    workflow.children(name, {
      workflow = input.target.activity ~= nil and eval.ACTIVITY_CASE_BUNDLE or input.target.bundle,
      items = items,
      concurrency = input.concurrency,
      on_failure = "collect_all",
      grants = json.array(input.child_grants),
    })
    for index = first, last do
      groups[index] = name
      local status, body = workflow.child_result(name, "case-" .. index)
      local record
      if status ~= "completed" then
        local code = code_of(body)
        record = { name = cases[index].name, verdict = "error", scores = json.array({}),
          note = "the case's run ended " .. tostring(status) .. (code and (" (" .. code .. ")") or "") }
      else
        local ok, output = pcall(json.decode, body)
        record = judge(cases[index], ok and output or body, input, declared)
      end
      verdicts[index] = record
    end
    if ceiling ~= nil then
      spend = spent("eval.spend." .. group)
    end
    first = last + 1
  end

  for index = 1, total do
    local record = verdicts[index]
    counts[record.verdict] = counts[record.verdict] + 1
    if groups[index] ~= nil then
      record.child_group = groups[index]
      record.child_item = "case-" .. index
    end
    put("eval.case-" .. index, "eval_case", tostring(index), record)
  end
  local final = spent("eval.spend.final")
  local summary = {
    mode = input.mode,
    models = input.models,
    spent_usd = final,
    ceiling_usd = ceiling,
    cases = total,
    passed = counts.pass,
    failed = counts.fail,
    errors = counts.error,
    skipped = counts.skipped,
    eval_sha256 = input.eval_sha256,
    case_files = input.case_files,
    recordings_sha256 = input.recordings_sha256,
  }
  put("eval.summary", "eval_summary", "summary", summary)
  return workflow.complete(json.encode({
    cases = total,
    passed = counts.pass,
    failed = counts.fail,
    errors = counts.error,
    skipped = counts.skipped,
    spent_usd = final,
  }))
end

return eval
