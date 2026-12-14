-- centurion.delivery (ADR-0091 section 4): the data of the delivery chain and the rules that read it.
--
--   local delivery = require("centurion.delivery")
--   local plan, why = delivery.validate_plan(candidate, { check_programs = { "sh" }, attempts_left = 400, fix_rounds = 1 })
--   local decision = delivery.decide({ acceptance = ..., steps = ..., verdict = ..., round = 1, max_rounds = 2 })
--
-- The host embeds this module beside centurion.workflow, so a bundle reads it with require and no copy is needed. It is
-- pure: it makes no call to the world, keeps no state and never raises for bad data. Every validator fails closed: it
-- returns the normalized value, or `nil` and a message, and a value with a key it does not know, a field out of bounds,
-- a path that leaves the repository or a name that is not in its list is refused. The stage bundles end the run on a
-- refusal. `decide` returns `escalate` for anything it cannot read, so a malformed verdict can never give `done`.
--
-- The plan, the findings and the verdict are what a model writes, so they are untrusted text: every bound here is a
-- bound on text a client will show a person.

local delivery = {}

delivery.PLAN_BUNDLE = "centurion-delivery-plan@1"
delivery.REVIEW_ACTOR = "centurion-delivery-review@1"

-- What a plan holds, and what its steps cost.
local MAX_STEPS = 12
local MAX_PATHS = 16
local MAX_CHECKS = 4
local MAX_ARGV = 16
local MAX_ARG_BYTES = 1024
local MAX_FINDINGS = 64
local MAX_REWORK_CHECKS = 8
local MAX_PLAN_BYTES = 49152
local RENDER_PLAN_BYTES = 12288
-- A commit that did not land the first time is tried once more (ADR-0091 section 3).
local COMMIT_ATTEMPTS = 2

delivery.MAX_STEPS = MAX_STEPS
delivery.MAX_CHECKS = MAX_CHECKS
delivery.MAX_FINDINGS = MAX_FINDINGS
delivery.MAX_REWORK_CHECKS = MAX_REWORK_CHECKS
delivery.RENDER_PLAN_BYTES = RENDER_PLAN_BYTES
delivery.COMMIT_ATTEMPTS = COMMIT_ATTEMPTS

local SEVERITIES = { blocking = true, major = true, minor = true, nit = true }
local SCOPES = { build = true, plan = true }
local EFFORTS = { low = true, medium = true, high = true, xhigh = true, max = true }

-- The lenses a review may use, in the order the review lists them (ADR-0091 section 5).
local LENSES = {
  { name = "correctness", focus = "Does the change do what the specification says, and is it correct? Look for defects, requirements that were missed and edge cases that are wrong." },
  { name = "coverage", focus = "Do the checks and tests cover the specified behaviour? Look for paths nothing exercises and checks that cannot fail." },
  { name = "risk", focus = "What risks does the change add? Look at safety, data loss, compatibility, error handling and what a maintainer will trip over." },
}
local LENS_FOCUS = {}
for _, lens in ipairs(LENSES) do
  LENS_FOCUS[lens.name] = lens.focus
end
delivery.LENSES = LENSES

---------------------------------------------------------------------------------------------------------------------
-- Small helpers
---------------------------------------------------------------------------------------------------------------------

local function absent(value)
  return value == nil or value == json.null
end

-- A sequence: a table whose keys are exactly 1..n (the empty table counts).
local function is_list(value)
  if type(value) ~= "table" then
    return false
  end
  local count = 0
  for key in pairs(value) do
    if math.type(key) ~= "integer" then
      return false
    end
    count = count + 1
  end
  for index = 1, count do
    if value[index] == nil then
      return false
    end
  end
  return true
end

-- A table with string keys only (the empty table counts).
local function is_object(value)
  if type(value) ~= "table" then
    return false
  end
  for key in pairs(value) do
    if type(key) ~= "string" then
      return false
    end
  end
  return true
end

-- The smallest key of @p value that @p allowed (a set) does not name, or nil.
local function unknown_key(value, allowed)
  local extra = {}
  for key in pairs(value) do
    if type(key) ~= "string" or not allowed[key] then
      extra[#extra + 1] = tostring(key)
    end
  end
  if #extra == 0 then
    return nil
  end
  table.sort(extra)
  return extra[1]
end

local function set_of(names)
  local set = {}
  for _, name in ipairs(names) do
    set[name] = true
  end
  return set
end

local function array(items)
  return json.array(items)
end

-- Why @p value is not valid text of @p min to @p max bytes, or nil. Text is UTF-8 without control characters; a
-- multiline text may hold line feeds and tabs.
local function text_problem(value, min, max, multiline)
  if type(value) ~= "string" then
    return "must be a string"
  end
  if #value < min or #value > max then
    return "must be " .. min .. " to " .. max .. " bytes"
  end
  if utf8.len(value) == nil then
    return "must be UTF-8"
  end
  if multiline then
    if regex.find(value, [=[[\x00-\x08\x0b-\x1f\x7f]]=]) then
      return "must not hold a control character"
    end
  elseif regex.find(value, [=[[\x00-\x1f\x7f]]=]) then
    return "must be one line without control characters"
  end
  if min > 0 and regex.find(value, [[\S]]) == nil then
    return "must not be blank"
  end
  return nil
end

-- @p text cut to at most @p max bytes on a character boundary.
function delivery.cut(text, max)
  if #text <= max then
    return text
  end
  local keep = max
  while keep > 0 and (string.byte(text, keep + 1) & 0xC0) == 0x80 do
    keep = keep - 1
  end
  return string.sub(text, 1, keep)
end

-- The last @p max bytes of @p text, starting on a character boundary.
function delivery.tail(text, max)
  if #text <= max then
    return text
  end
  local start = #text - max + 1
  while start <= #text and (string.byte(text, start) & 0xC0) == 0x80 do
    start = start + 1
  end
  return string.sub(text, start)
end

-- The first @p head and the last @p tail bytes of @p text, on character boundaries, joined by a line that says how many bytes
-- were left out between them; a text of at most @p head + @p tail bytes is kept whole. A failing check's output, for a fix pass:
-- a compiler's first error is at the start and a test runner's summary at the end (ADR-0118 section 1).
function delivery.ends(text, head, tail)
  if #text <= head + tail then
    return text
  end
  local first = delivery.cut(text, head)
  local last = delivery.tail(text, tail)
  return first .. "\n[... " .. (#text - #first - #last) .. " bytes left out ...]\n" .. last
end

-- @p text cut to at most @p max bytes between words, on a character boundary: when the cut falls inside a word that word goes
-- too, and the spaces, commas, semicolons and colons the cut leaves at the end go with it. A text of one word that no space
-- breaks is cut at @p max like delivery.cut does. Meant for a short line, such as a title.
function delivery.cut_words(text, max)
  if #text <= max then
    return text
  end
  local kept = delivery.cut(text, max)
  if string.byte(text, #kept + 1) ~= 32 then
    local stop = #kept
    while stop > 0 and string.byte(kept, stop) ~= 32 do
      stop = stop - 1
    end
    if stop > 0 then
      kept = string.sub(kept, 1, stop - 1)
    end
  end
  local last = #kept
  while last > 0 do
    local byte = string.byte(kept, last)
    if byte ~= 32 and byte ~= 44 and byte ~= 58 and byte ~= 59 then
      break
    end
    last = last - 1
  end
  return string.sub(kept, 1, last)
end

-- @p text cut to @p max bytes, with a marker that says how long it was when it was cut.
local function bounded(text, max)
  if #text <= max then
    return text
  end
  local marker = "\n[cut: " .. #text .. " bytes, " .. max .. " shown]"
  return delivery.cut(text, max - #marker) .. marker
end
delivery.bounded = bounded

-- Why @p path is not a relative path inside a repository, or nil: no leading slash, no backslash, no empty, `.` or `..`
-- segment and no `.git` segment, in any case.
function delivery.path_problem(path, max)
  local problem = text_problem(path, 1, max or 256, false)
  if problem then
    return problem
  end
  if string.byte(path, 1) == 47 then
    return "must be relative to the repository"
  end
  if regex.find(path, [[\\]]) then
    return "must not hold a backslash"
  end
  local start = 1
  while start <= #path + 1 do
    local stop = start
    while stop <= #path and string.byte(path, stop) ~= 47 do
      stop = stop + 1
    end
    local segment = string.sub(path, start, stop - 1)
    if segment == "" then
      return "must not hold an empty segment"
    end
    if segment == "." or segment == ".." then
      return "must not hold a . or .. segment"
    end
    if string.lower(segment) == ".git" then
      return "must not name .git"
    end
    start = stop + 1
  end
  return nil
end

-- Why @p branch is not a plain branch name, or nil. It is the rule of centurion.commit@1 with a shorter bound.
function delivery.branch_problem(branch)
  if type(branch) ~= "string" or #branch < 1 or #branch > 100
    or regex.find(branch, [[^[A-Za-z0-9][A-Za-z0-9._/-]*$]]) == nil
    or regex.find(branch, [[\.\.|//|/$|\.lock$|/\.|\.$]]) then
    return "must be a plain branch name of at most 100 characters"
  end
  return nil
end

local function integer_problem(value, min, max)
  if math.type(value) ~= "integer" or value < min or value > max then
    return "must be an integer from " .. min .. " to " .. max
  end
  return nil
end

---------------------------------------------------------------------------------------------------------------------
-- Schemas
---------------------------------------------------------------------------------------------------------------------

local function text_schema(description)
  return { type = "string", description = description }
end

local check_schema = {
  type = "object",
  additionalProperties = false,
  required = { "name", "argv" },
  properties = {
    name = text_schema("A short name for the check."),
    argv = { type = "array", items = { type = "string" }, description = "The command and its arguments; the first is a bare program name." },
  },
}

local step_schema = {
  type = "object",
  additionalProperties = false,
  required = { "id", "title", "instructions", "commit", "paths", "checks" },
  properties = {
    id = text_schema("A short id: lowercase letters, digits, - and _."),
    title = text_schema("What the step does, in one line."),
    instructions = text_schema("What to change and why, enough for a developer who has read the specification."),
    commit = text_schema("The commit subject, one line, in conventional commit form."),
    paths = { type = "array", items = { type = "string" }, description = "Repository-relative paths the step touches." },
    checks = { type = "array", items = check_schema, description = "Commands that must pass after the step." },
  },
}

local finding_properties = {
  severity = { type = "string", enum = { "blocking", "major", "minor", "nit" } },
  scope = { type = "string", enum = { "build", "plan" }, description = "plan when the plan itself must change." },
  title = text_schema("One line."),
  detail = text_schema("What is wrong, where and why it matters."),
  path = text_schema("A repository-relative path, when the finding is about one file."),
  line = { type = "integer" },
}

local finding_schema = {
  type = "object",
  additionalProperties = false,
  required = { "severity", "scope", "title", "detail" },
  properties = finding_properties,
}

local verdict_finding_properties = {}
for key, value in pairs(finding_properties) do
  verdict_finding_properties[key] = value
end
verdict_finding_properties.lens = text_schema("The review lens that raised it.")

-- What `schemas` holds: the JSON schemas passed to the agent, each well under 16 KiB. The validators below hold the
-- bounds; a model cannot be trusted to keep to the schema's words, so a reply is validated again.
delivery.schemas = {
  plan = {
    type = "object",
    additionalProperties = false,
    required = { "summary", "steps" },
    properties = {
      summary = text_schema("What the plan builds, in a few lines."),
      steps = { type = "array", items = step_schema, description = "At most 12 steps, done in order." },
    },
  },
  findings = {
    type = "object",
    additionalProperties = false,
    required = { "summary", "findings" },
    properties = {
      summary = text_schema("The review in two or three lines."),
      findings = { type = "array", items = finding_schema, description = "At most 64; empty when there is nothing to report." },
    },
  },
  verdict = {
    type = "object",
    additionalProperties = false,
    required = { "actor", "summary", "findings" },
    properties = {
      actor = text_schema("The bundle that gave the verdict, as name@version."),
      summary = text_schema("The review in a few lines."),
      round = { type = "integer" },
      lenses = { type = "array", items = { type = "string" } },
      truncated = { type = "boolean" },
      findings = {
        type = "array",
        items = {
          type = "object",
          additionalProperties = false,
          required = { "severity", "scope", "title", "detail" },
          properties = verdict_finding_properties,
        },
      },
    },
  },
}

---------------------------------------------------------------------------------------------------------------------
-- The plan
---------------------------------------------------------------------------------------------------------------------

-- The worst case of attempts one step costs: per pass an edit, its checks, a snapshot and a review, and as many passes
-- as the fix rounds allow after the first, then the commit.
function delivery.step_attempts(step, fix_rounds)
  return (#step.checks + 3) * (1 + fix_rounds) + COMMIT_ATTEMPTS
end

-- The attempts one round of the plan can cost at most, which the conductor compares with the attempts the run has left:
-- every step, then the acceptance checks (`opts.acceptance`, a count) and a review of `opts.lenses` lenses (a count) with
-- its snapshot. `opts.fix_rounds` defaults to 1.
function delivery.worst_case_attempts(plan, opts)
  opts = opts or {}
  local fix_rounds = opts.fix_rounds or 1
  local total = 0
  for _, step in ipairs(plan.steps) do
    total = total + delivery.step_attempts(step, fix_rounds)
  end
  total = total + (opts.acceptance or 0)
  if (opts.lenses or 0) > 0 then
    total = total + 1 + opts.lenses
  end
  return total
end

local STEP_KEYS = set_of({ "id", "title", "instructions", "commit", "paths", "checks" })
local CHECK_KEYS = set_of({ "name", "argv" })
local PLAN_KEYS = set_of({ "summary", "steps" })

local function check_problem(check, programs)
  if not is_object(check) then
    return "must be an object"
  end
  local extra = unknown_key(check, CHECK_KEYS)
  if extra then
    return "unknown key " .. extra
  end
  local problem = text_problem(check.name, 1, 64, false)
  if problem then
    return "name " .. problem
  end
  if not is_list(check.argv) or #check.argv < 1 or #check.argv > MAX_ARGV then
    return "argv must be a list of 1 to " .. MAX_ARGV .. " strings"
  end
  for index, word in ipairs(check.argv) do
    problem = text_problem(word, 1, MAX_ARG_BYTES, true)
    if index == 1 and not problem and regex.find(word, [[\n]]) then
      problem = "must be one line"
    end
    if problem then
      return "argv[" .. index .. "] " .. problem
    end
  end
  local program = check.argv[1]
  if regex.find(program, [[/]]) then
    return "argv[1] must be a bare program name, not a path"
  end
  if program == "git" then
    return "argv[1] must not be git: a step reaches git only through its commit"
  end
  if not programs[program] then
    return "argv[1] " .. program .. " is not one of the granted check programs"
  end
  return nil
end

-- Validates one step, and returns its normalized copy or nil and a message.
local function validate_step(step, programs)
  if not is_object(step) then
    return nil, "must be an object"
  end
  local extra = unknown_key(step, STEP_KEYS)
  if extra then
    return nil, "unknown key " .. extra
  end
  local problem = text_problem(step.id, 1, 32, false)
  if problem or regex.find(step.id, [[^[a-z0-9][a-z0-9_-]*$]]) == nil then
    return nil, "id must be 1 to 32 characters of a-z, 0-9, '_' and '-'"
  end
  for _, field in ipairs({ { "title", 120, false }, { "commit", 100, false }, { "instructions", 4000, true } }) do
    problem = text_problem(step[field[1]], 1, field[2], field[3])
    if problem then
      return nil, field[1] .. " " .. problem
    end
  end
  if not is_list(step.paths) or #step.paths > MAX_PATHS then
    return nil, "paths must be a list of at most " .. MAX_PATHS .. " paths"
  end
  local paths = {}
  for index, path in ipairs(step.paths) do
    problem = delivery.path_problem(path, 256)
    if problem then
      return nil, "paths[" .. index .. "] " .. problem
    end
    paths[index] = path
  end
  if not is_list(step.checks) or #step.checks > MAX_CHECKS then
    return nil, "checks must be a list of at most " .. MAX_CHECKS .. " checks"
  end
  local checks = {}
  local names = {}
  for index, check in ipairs(step.checks) do
    problem = check_problem(check, programs)
    if problem then
      return nil, "checks[" .. index .. "] " .. problem
    end
    if names[check.name] then
      return nil, "checks[" .. index .. "] repeats the name " .. check.name
    end
    names[check.name] = true
    local argv = {}
    for word_index, word in ipairs(check.argv) do
      argv[word_index] = word
    end
    checks[index] = { name = check.name, argv = array(argv) }
  end
  return {
    id = step.id,
    title = step.title,
    instructions = step.instructions,
    commit = step.commit,
    paths = array(paths),
    checks = array(checks),
  }
end

-- Validates a plan: `{summary, steps}`. It returns the normalized plan, or nil and a message, for
--   - a key, a field or a list that is not in the schema or is out of bounds,
--   - a duplicate step id,
--   - an absolute path, a `..` or a `.git` segment in a step's paths,
--   - a check whose argv[1] is not a bare name from `opts.check_programs`, or is git,
--   - and, when `opts.attempts_left` is given, a plan whose worst case of attempts (worst_case_attempts, with
--     `opts.fix_rounds`, `opts.acceptance` and `opts.lenses`) is more than the attempts left.
-- `opts.check_programs` is required: a list of the programs the checks may name.
function delivery.validate_plan(plan, opts)
  opts = opts or {}
  if not is_list(opts.check_programs) then
    return nil, "plan: check_programs must be given"
  end
  local fix_rounds = opts.fix_rounds
  if fix_rounds == nil then
    fix_rounds = 1
  end
  if integer_problem(fix_rounds, 0, 3) then
    return nil, "plan: fix_rounds " .. integer_problem(fix_rounds, 0, 3)
  end
  local programs = {}
  for _, program in ipairs(opts.check_programs) do
    programs[program] = true
  end
  if not is_object(plan) then
    return nil, "plan must be an object"
  end
  local extra = unknown_key(plan, PLAN_KEYS)
  if extra then
    return nil, "plan: unknown key " .. extra
  end
  local problem = text_problem(plan.summary, 1, 2000, true)
  if problem then
    return nil, "plan: summary " .. problem
  end
  if not is_list(plan.steps) or #plan.steps < 1 or #plan.steps > MAX_STEPS then
    return nil, "plan: steps must be a list of 1 to " .. MAX_STEPS .. " steps"
  end
  local steps = {}
  local seen = {}
  for index, step in ipairs(plan.steps) do
    local normalized, why = validate_step(step, programs)
    if normalized == nil then
      return nil, "plan: steps[" .. index .. "] " .. why
    end
    if seen[normalized.id] then
      return nil, "plan: steps[" .. index .. "] repeats the id " .. normalized.id
    end
    seen[normalized.id] = true
    steps[index] = normalized
  end
  local normalized = { summary = plan.summary, steps = array(steps) }
  if #json.encode(normalized) > MAX_PLAN_BYTES then
    return nil, "plan: more than " .. MAX_PLAN_BYTES .. " bytes"
  end
  if opts.attempts_left ~= nil then
    local needed = delivery.worst_case_attempts(normalized,
      { fix_rounds = fix_rounds, acceptance = opts.acceptance, lenses = opts.lenses })
    if needed > opts.attempts_left then
      return nil, "plan: worst case of " .. needed .. " attempts is more than the " .. opts.attempts_left .. " left"
    end
  end
  return normalized
end

-- The plan as the rows Centurion's store keeps (ADR-0093): `{summary, steps}` with the closed keys of centurion.store@1's
-- `plan` value, the steps in plan order. It is a pure copy of a validated plan, so a key the plan stage added never reaches
-- the store.
function delivery.store_plan(plan)
  local steps = {}
  for index, step in ipairs(plan.steps) do
    local checks = {}
    for check_index, check in ipairs(step.checks) do
      local argv = {}
      for word_index, word in ipairs(check.argv) do
        argv[word_index] = word
      end
      checks[check_index] = { name = check.name, argv = array(argv) }
    end
    local paths = {}
    for path_index, path in ipairs(step.paths) do
      paths[path_index] = path
    end
    steps[index] = {
      id = step.id,
      title = step.title,
      commit = step.commit,
      instructions = step.instructions,
      paths = array(paths),
      checks = array(checks),
    }
  end
  return { summary = plan.summary, steps = array(steps) }
end

-- The command that reads a recorded plan revision, for a gate or a cut marker (ADR-0093 section 7).
function delivery.plan_show_command(run_id, revision)
  return "centurion plan show " .. run_id .. " --revision " .. revision
end

-- The plan as text for a person at the plan gate, cut to @p limit bytes (default and most 12 KiB). Its text comes from a
-- model: a client treats it as untrusted. @p ref, `{run_id, revision}`, is where the plan is recorded in Centurion's store: a
-- cut plan names the command that reads all of it. Without a ref the marker only says that it was cut.
function delivery.render_plan(plan, limit, ref)
  limit = math.min(limit or RENDER_PLAN_BYTES, RENDER_PLAN_BYTES)
  local lines = { "Plan: " .. plan.summary, "Steps (" .. #plan.steps .. "):" }
  for index, step in ipairs(plan.steps) do
    lines[#lines + 1] = index .. ". [" .. step.id .. "] " .. step.title
    lines[#lines + 1] = "   commit: " .. step.commit
    if #step.paths > 0 then
      lines[#lines + 1] = "   paths: " .. table.concat(step.paths, ", ")
    end
    for _, check in ipairs(step.checks) do
      lines[#lines + 1] = "   check " .. check.name .. ": " .. table.concat(check.argv, " ")
    end
    lines[#lines + 1] = "   " .. step.instructions
  end
  local text = table.concat(lines, "\n")
  if #text <= limit then
    return text
  end
  local reading = ""
  if ref ~= nil then
    reading = "; the full plan: " .. delivery.plan_show_command(ref.run_id, ref.revision)
  end
  local marker = "\n[plan cut at " .. limit .. " of " .. #text .. " bytes" .. reading .. "]"
  return delivery.cut(text, limit - #marker) .. marker
end

-- The step a rework round runs (ADR-0091 section 5): one step that addresses the findings and the failing checks, and runs
-- the plan's checks once more (the same argv once, at most 8). It is shaped like a plan step.
function delivery.rework_step(plan, findings)
  local checks = {}
  local seen = {}
  local names = {}
  for _, step in ipairs(plan.steps) do
    for _, check in ipairs(step.checks) do
      local identity = json.encode(check.argv)
      if not seen[identity] and #checks < MAX_REWORK_CHECKS then
        seen[identity] = true
        local name = check.name
        local suffix = 1
        while names[name] do
          suffix = suffix + 1
          name = delivery.cut(check.name, 58) .. "-" .. suffix
        end
        names[name] = true
        checks[#checks + 1] = { name = name, argv = check.argv }
      end
    end
  end
  return {
    id = "rework",
    title = "Address the review findings",
    instructions = bounded("Address these findings and keep the plan's checks passing:\n" .. delivery.render_findings(findings, 3000), 4000),
    commit = "fix: address the review findings",
    paths = array({}),
    checks = array(checks),
  }
end

---------------------------------------------------------------------------------------------------------------------
-- Findings and the verdict
---------------------------------------------------------------------------------------------------------------------

local FINDING_KEYS = set_of({ "severity", "scope", "title", "detail", "path", "line" })
local VERDICT_FINDING_KEYS = set_of({ "severity", "scope", "title", "detail", "path", "line", "lens" })
local FINDINGS_KEYS = set_of({ "summary", "findings" })
local VERDICT_KEYS = set_of({ "actor", "summary", "findings", "round", "lenses", "truncated" })

local function validate_finding(finding, allowed)
  if not is_object(finding) then
    return nil, "must be an object"
  end
  local extra = unknown_key(finding, allowed)
  if extra then
    return nil, "unknown key " .. extra
  end
  if type(finding.severity) ~= "string" or not SEVERITIES[finding.severity] then
    return nil, "severity must be blocking, major, minor or nit"
  end
  if type(finding.scope) ~= "string" or not SCOPES[finding.scope] then
    return nil, "scope must be build or plan"
  end
  local problem = text_problem(finding.title, 1, 200, false)
  if problem then
    return nil, "title " .. problem
  end
  problem = text_problem(finding.detail, 1, 2000, true)
  if problem then
    return nil, "detail " .. problem
  end
  local normalized = { severity = finding.severity, scope = finding.scope, title = finding.title, detail = finding.detail }
  if not absent(finding.path) then
    problem = delivery.path_problem(finding.path, 256)
    if problem then
      return nil, "path " .. problem
    end
    normalized.path = finding.path
  end
  if not absent(finding.line) then
    problem = integer_problem(finding.line, 1, 10000000)
    if problem then
      return nil, "line " .. problem
    end
    normalized.line = finding.line
  end
  if allowed.lens and not absent(finding.lens) then
    problem = text_problem(finding.lens, 1, 32, false)
    if problem then
      return nil, "lens " .. problem
    end
    normalized.lens = finding.lens
  end
  return normalized
end

local function validate_finding_list(list, allowed)
  if not is_list(list) or #list > MAX_FINDINGS then
    return nil, "findings must be a list of at most " .. MAX_FINDINGS .. " findings"
  end
  local findings = {}
  for index, finding in ipairs(list) do
    local normalized, why = validate_finding(finding, allowed)
    if normalized == nil then
      return nil, "findings[" .. index .. "] " .. why
    end
    findings[index] = normalized
  end
  return array(findings)
end

-- Validates a reviewer's reply: `{summary, findings}` with at most 64 findings, each a severity (blocking, major, minor
-- or nit), a scope (build, or plan when the plan itself must change), a title, a detail and optionally a relative path
-- and a line. It returns the normalized value, or nil and a message.
function delivery.validate_findings(value)
  if not is_object(value) then
    return nil, "findings reply must be an object"
  end
  local extra = unknown_key(value, FINDINGS_KEYS)
  if extra then
    return nil, "findings reply: unknown key " .. extra
  end
  local problem = text_problem(value.summary, 1, 2000, true)
  if problem then
    return nil, "findings reply: summary " .. problem
  end
  local findings, why = validate_finding_list(value.findings, FINDING_KEYS)
  if findings == nil then
    return nil, "findings reply: " .. why
  end
  return { summary = value.summary, findings = findings }
end

local ACTOR_PATTERN = [[^[a-z0-9][a-z0-9._-]*@[0-9]+$]]

-- Validates a verdict: a review's merged findings and the bundle that gave it. `actor` is `name@version` and is required,
-- so a verdict always says who gave it. It returns the normalized verdict, or nil and a message.
function delivery.validate_verdict(value)
  if not is_object(value) then
    return nil, "verdict must be an object"
  end
  local extra = unknown_key(value, VERDICT_KEYS)
  if extra then
    return nil, "verdict: unknown key " .. extra
  end
  if text_problem(value.actor, 3, 96, false) or regex.find(value.actor, ACTOR_PATTERN) == nil then
    return nil, "verdict: actor must be name@version"
  end
  local problem = text_problem(value.summary, 1, 2000, true)
  if problem then
    return nil, "verdict: summary " .. problem
  end
  local findings, why = validate_finding_list(value.findings, VERDICT_FINDING_KEYS)
  if findings == nil then
    return nil, "verdict: " .. why
  end
  local verdict = { actor = value.actor, summary = value.summary, findings = findings }
  if not absent(value.round) then
    problem = integer_problem(value.round, 1, 99)
    if problem then
      return nil, "verdict: round " .. problem
    end
    verdict.round = value.round
  end
  if not absent(value.lenses) then
    if not is_list(value.lenses) or #value.lenses > 3 then
      return nil, "verdict: lenses must be a list of at most 3 names"
    end
    local lenses = {}
    for index, lens in ipairs(value.lenses) do
      if type(lens) ~= "string" or not LENS_FOCUS[lens] then
        return nil, "verdict: lenses[" .. index .. "] is not a known lens"
      end
      lenses[index] = lens
    end
    verdict.lenses = array(lenses)
  end
  if not absent(value.truncated) then
    if type(value.truncated) ~= "boolean" then
      return nil, "verdict: truncated must be a boolean"
    end
    verdict.truncated = value.truncated
  end
  return verdict
end

local SEVERITY_RANK = { blocking = 1, major = 2, minor = 3, nit = 4 }

-- Merges the validated findings of several lenses into one list: each finding tagged with its lens, the same finding
-- from two lenses once, the most severe first (ties in the order of the lenses), at most 64. `lists` is
-- `{ {lens = name, findings = {...}}, ... }`. It returns the list and whether findings were dropped.
function delivery.merge_findings(lists)
  local merged = {}
  local seen = {}
  for _, entry in ipairs(lists) do
    for _, finding in ipairs(entry.findings) do
      local identity = json.encode({ finding.severity, finding.scope, finding.title, finding.path, finding.line })
      if not seen[identity] then
        seen[identity] = true
        local copy = {}
        for key, value in pairs(finding) do
          copy[key] = value
        end
        copy.lens = entry.lens
        merged[#merged + 1] = { rank = SEVERITY_RANK[finding.severity], order = #merged, finding = copy }
      end
    end
  end
  table.sort(merged, function(left, right)
    if left.rank ~= right.rank then
      return left.rank < right.rank
    end
    return left.order < right.order
  end)
  local findings = {}
  for index = 1, math.min(#merged, MAX_FINDINGS) do
    findings[index] = merged[index].finding
  end
  return array(findings), #merged > MAX_FINDINGS
end

-- The findings as text for a prompt or a gate, one per finding, cut to @p limit bytes. It is untrusted text.
function delivery.render_findings(findings, limit)
  local lines = {}
  for _, finding in ipairs(findings) do
    local where = ""
    if finding.path ~= nil then
      where = " (" .. finding.path .. (finding.line ~= nil and (":" .. finding.line) or "") .. ")"
    end
    lines[#lines + 1] = "- [" .. finding.severity .. "/" .. finding.scope .. "] " .. finding.title .. where .. ": " .. finding.detail
  end
  return bounded(table.concat(lines, "\n"), limit or 8192)
end

-- Whether @p finding stops the work: a blocking one, and a major one when @p block_on_major.
local function blocks(finding, block_on_major)
  return finding.severity == "blocking" or (block_on_major == true and finding.severity == "major")
end

-- The findings of @p list that stop the work, with @p scope (build or plan) when given.
function delivery.blocking(list, scope, block_on_major)
  local found = {}
  for _, finding in ipairs(list) do
    if blocks(finding, block_on_major) and (scope == nil or finding.scope == scope) then
      found[#found + 1] = finding
    end
  end
  return array(found)
end

---------------------------------------------------------------------------------------------------------------------
-- Decide
---------------------------------------------------------------------------------------------------------------------

local function decision(action, reason, extra)
  local result = extra or {}
  result.action = action
  result.reason = bounded(reason, 1024)
  result.blocking = result.blocking or array({})
  result.failing_checks = result.failing_checks or array({})
  result.failed_steps = result.failed_steps or array({})
  return result
end

-- What the chain does next, from what one round produced. A pure function of `state`:
--   acceptance  a list of {name, passed}, at least one: the checks the person supplied, run on the whole tree
--   steps       a list of {id, passed}: what the build did
--   verdict     the review's verdict (validated here); absent when the review did not complete
--   incomplete  set (true or a text) when a stage ended without completing
--   round, max_rounds   this round and the most rounds
--   block_on_major      whether a major finding blocks (default: only blocking ones do)
-- It returns {action, reason, blocking, failing_checks, failed_steps} with `action` one of
--   done          every acceptance check passed, every step passed and no finding blocks
--   rework_plan   a blocking finding has scope plan, or a step failed after its fix rounds
--   rework_build  an acceptance check failed, or a blocking finding has scope build
--   escalate      a stage did not complete, the state or the verdict cannot be read, or a rework would pass the last round
-- It never gives done on state it cannot read, and a passing review never gives done while an acceptance check fails.
function delivery.decide(state)
  if type(state) ~= "table" then
    return decision("escalate", "invalid state: not an object")
  end
  local round, max_rounds = state.round, state.max_rounds
  if integer_problem(round, 1, 99) or integer_problem(max_rounds, 1, 99) then
    return decision("escalate", "invalid state: round and max_rounds must be integers from 1 to 99")
  end
  if not is_list(state.acceptance) or #state.acceptance < 1 or #state.acceptance > 8 then
    return decision("escalate", "invalid state: acceptance must list 1 to 8 checks")
  end
  local failing_checks = {}
  for index, check in ipairs(state.acceptance) do
    if not is_object(check) or type(check.name) ~= "string" or type(check.passed) ~= "boolean" then
      return decision("escalate", "invalid state: acceptance[" .. index .. "] must be {name, passed}")
    end
    if not check.passed then
      failing_checks[#failing_checks + 1] = check.name
    end
  end
  if not is_list(state.steps) or #state.steps > 64 then
    return decision("escalate", "invalid state: steps must be a list of at most 64 results")
  end
  local failed_steps = {}
  for index, step in ipairs(state.steps) do
    if not is_object(step) or type(step.id) ~= "string" or type(step.passed) ~= "boolean" then
      return decision("escalate", "invalid state: steps[" .. index .. "] must be {id, passed}")
    end
    if not step.passed then
      failed_steps[#failed_steps + 1] = step.id
    end
  end
  local extra = { failing_checks = array(failing_checks), failed_steps = array(failed_steps) }
  if not absent(state.incomplete) and state.incomplete ~= false then
    local why = type(state.incomplete) == "string" and state.incomplete or "a stage"
    return decision("escalate", "a stage ended without completing: " .. why, extra)
  end
  if absent(state.verdict) then
    return decision("escalate", "the review gave no verdict", extra)
  end
  local verdict, why = delivery.validate_verdict(state.verdict)
  if verdict == nil then
    return decision("escalate", "invalid verdict: " .. why, extra)
  end
  local block_on_major = state.block_on_major == true
  local plan_blocking = delivery.blocking(verdict.findings, "plan", block_on_major)
  local build_blocking = delivery.blocking(verdict.findings, "build", block_on_major)
  extra.blocking = array({})
  for _, finding in ipairs(plan_blocking) do
    extra.blocking[#extra.blocking + 1] = finding
  end
  for _, finding in ipairs(build_blocking) do
    extra.blocking[#extra.blocking + 1] = finding
  end

  local action, reason
  if #plan_blocking > 0 then
    action, reason = "rework_plan", "a blocking finding is about the plan"
  elseif #failed_steps > 0 then
    action, reason = "rework_plan", "a step failed after its fix rounds: " .. table.concat(failed_steps, ", ")
  elseif #failing_checks > 0 then
    action, reason = "rework_build", "an acceptance check failed: " .. table.concat(failing_checks, ", ")
  elseif #build_blocking > 0 then
    action, reason = "rework_build", #build_blocking .. " blocking finding(s) about the build"
  else
    return decision("done", "every acceptance check passed and no finding blocks", extra)
  end
  if round >= max_rounds then
    return decision("escalate", "round " .. round .. " of " .. max_rounds .. " ends with " .. action .. ": " .. reason, extra)
  end
  return decision(action, reason, extra)
end

---------------------------------------------------------------------------------------------------------------------
-- Stage inputs
---------------------------------------------------------------------------------------------------------------------

-- The rules for the fields that more than one stage reads. Each returns the normalized value or nil and a message.
local FIELDS = {}

local function text_field(min, max, multiline)
  return function(value)
    local problem = text_problem(value, min, max, multiline)
    if problem then
      return nil, problem
    end
    return value
  end
end

local function integer_field(min, max)
  return function(value)
    local problem = integer_problem(value, min, max)
    if problem then
      return nil, problem
    end
    return value
  end
end

local function model_field(value)
  if type(value) ~= "string" or #value < 1 or #value > 64 or regex.find(value, [[^[A-Za-z0-9._-]+$]]) == nil then
    return nil, "must be 1 to 64 characters of A-Z, a-z, 0-9, '.', '_' and '-'"
  end
  return value
end

local function effort_field(value)
  if type(value) ~= "string" or not EFFORTS[value] then
    return nil, "must be low, medium, high, xhigh or max"
  end
  return value
end

local function boolean_field(value)
  if type(value) ~= "boolean" then
    return nil, "must be a boolean"
  end
  return value
end

FIELDS.prompt = text_field(1, 40960, true)
FIELDS.repository_note = text_field(1, 2048, true)
FIELDS.spec_path = function(value)
  local problem = delivery.path_problem(value, 256)
  if problem then
    return nil, problem
  end
  return value
end
FIELDS.branch = function(value)
  local problem = delivery.branch_problem(value)
  if problem then
    return nil, problem
  end
  return value
end
FIELDS.model = model_field
FIELDS.effort = effort_field
FIELDS.review_model = model_field
FIELDS.review_effort = effort_field
-- The per-call limit of every delivery bundle's agent.run grant (`max_budget_usd` in plugins/centurion/delivery/*/bundle.json):
-- a call above it is refused at the grant, so an input above it is refused here, before any stage runs (ADR-0118 section 3). A
-- test holds this number and the bundles' grants together.
delivery.MAX_CALL_USD = 0.5

FIELDS.max_call_usd = function(value)
  if (math.type(value) ~= "integer" and math.type(value) ~= "float") or not (value > 0 and value <= delivery.MAX_CALL_USD) then
    return nil, "must be a number above 0 and at most " .. tostring(delivery.MAX_CALL_USD) ..
      ", the per-call limit of the delivery bundles' agent grants"
  end
  return value
end
FIELDS.deadline_ms = integer_field(1000, 1500000)
FIELDS.attempts_left = integer_field(0, 1000000)
FIELDS.fix_rounds = integer_field(0, 3)
FIELDS.round = integer_field(1, 99)
FIELDS.plan_revision = integer_field(1, 99)
FIELDS.acceptance_count = integer_field(0, 8)
FIELDS.review_lenses = integer_field(0, 3)
FIELDS.block_on_major = boolean_field
FIELDS.notes = function(value)
  if not is_list(value) or #value > 4 then
    return nil, "must be a list of at most 4 notes"
  end
  local notes = {}
  for index, note in ipairs(value) do
    local problem = text_problem(note, 1, 1024, true)
    if problem then
      return nil, "[" .. index .. "] " .. problem
    end
    notes[index] = note
  end
  return array(notes)
end
FIELDS.check_programs = function(value)
  if not is_list(value) or #value > 16 then
    return nil, "must be a list of at most 16 program names"
  end
  local programs = {}
  for index, program in ipairs(value) do
    if type(program) ~= "string" or #program < 1 or #program > 64 or regex.find(program, [[^[A-Za-z0-9._+-]+$]]) == nil
      or program == "git" then
      return nil, "[" .. index .. "] must be a bare program name other than git"
    end
    programs[index] = program
  end
  return array(programs)
end
FIELDS.shape = function(value)
  if not is_object(value) then
    return nil, "must be an object"
  end
  local extra = unknown_key(value, set_of({ "name", "instructions", "template" }))
  if extra then
    return nil, "unknown key " .. extra
  end
  for _, field in ipairs({ { "name", 64, false }, { "instructions", 32768, true }, { "template", 32768, true } }) do
    local problem = text_problem(value[field[1]], 1, field[2], field[3])
    if problem then
      return nil, field[1] .. " " .. problem
    end
  end
  return { name = value.name, instructions = value.instructions, template = value.template }
end
FIELDS.lenses = function(value)
  if not is_list(value) or #value < 1 or #value > 3 then
    return nil, "must be a list of 1 to 3 lens names"
  end
  local lenses = {}
  local seen = {}
  for index, lens in ipairs(value) do
    if type(lens) ~= "string" or not LENS_FOCUS[lens] or seen[lens] then
      return nil, "[" .. index .. "] must be a lens name (correctness, coverage or risk) used once"
    end
    seen[lens] = true
    lenses[index] = lens
  end
  return array(lenses)
end
FIELDS.rework = function(value)
  if not is_object(value) then
    return nil, "must be an object"
  end
  local extra = unknown_key(value, set_of({ "summary", "findings" }))
  if extra then
    return nil, "unknown key " .. extra
  end
  local checked, why = delivery.validate_findings({ summary = value.summary, findings = value.findings })
  if checked == nil then
    return nil, why
  end
  return checked
end
FIELDS.acceptance = function(value)
  if not is_list(value) or #value > 8 then
    return nil, "must be a list of at most 8 results"
  end
  local results = {}
  for index, result in ipairs(value) do
    if not is_object(result) or text_problem(result.name, 1, 128, false) or type(result.passed) ~= "boolean" then
      return nil, "[" .. index .. "] must be {name, passed}"
    end
    results[index] = { name = result.name, passed = result.passed }
  end
  return array(results)
end
FIELDS.plan_summary = text_field(1, 4096, true)

-- Reads @p input against a stage's fields: `required` and `optional` list names from FIELDS. An unknown key, a missing
-- required field or a bad value is refused. A null counts as absent for an optional field. It returns the normalized
-- table, or nil and a message.
local function read_fields(input, required, optional)
  if not is_object(input) then
    return nil, "input must be an object"
  end
  local allowed = {}
  for _, name in ipairs(required) do
    allowed[name] = true
  end
  for _, name in ipairs(optional) do
    allowed[name] = true
  end
  local extra = unknown_key(input, allowed)
  if extra then
    return nil, "unknown input key " .. extra
  end
  local result = {}
  for _, name in ipairs(required) do
    if absent(input[name]) then
      return nil, "input " .. name .. " is required"
    end
    local value, why = FIELDS[name](input[name])
    if value == nil then
      return nil, "input " .. name .. " " .. why
    end
    result[name] = value
  end
  for _, name in ipairs(optional) do
    if not absent(input[name]) then
      local value, why = FIELDS[name](input[name])
      if value == nil then
        return nil, "input " .. name .. " " .. why
      end
      result[name] = value
    end
  end
  return result
end

-- The input of the spec stage: {prompt, shape, spec_path} and optionally repository_note, notes, model, effort,
-- max_call_usd and deadline_ms. The prompt and the shape together are at most 40 KiB.
function delivery.spec_input(input)
  local checked, why = read_fields(input, { "prompt", "shape", "spec_path" },
    { "repository_note", "notes", "model", "effort", "max_call_usd", "deadline_ms" })
  if checked == nil then
    return nil, why
  end
  local size = #checked.prompt + #checked.shape.name + #checked.shape.instructions + #checked.shape.template
  if size > 40960 then
    return nil, "input prompt and shape are " .. size .. " bytes, more than 40960"
  end
  return checked
end

-- The input of the plan stage: {prompt, spec_path, check_programs, attempts_left} and optionally fix_rounds,
-- acceptance_count, review_lenses, rework ({summary, findings}), notes, model, effort, max_call_usd and deadline_ms.
function delivery.plan_input(input)
  return read_fields(input, { "prompt", "spec_path", "check_programs", "attempts_left" },
    { "fix_rounds", "acceptance_count", "review_lenses", "rework", "notes", "model", "effort", "max_call_usd", "deadline_ms" })
end

-- The input of the build stage: {prompt, plan, branch, check_programs, spec_path} and optionally plan_revision, round,
-- fix_rounds, rework ({summary, findings}: build the rework step instead of the plan's steps), block_on_major, notes, model,
-- effort, review_model, review_effort, max_call_usd and deadline_ms. The plan is validated again.
function delivery.build_input(input)
  if is_object(input) and input.plan ~= nil then
    local rest = {}
    for key, value in pairs(input) do
      if key ~= "plan" then
        rest[key] = value
      end
    end
    local checked, why = read_fields(rest, { "prompt", "branch", "check_programs", "spec_path" },
      { "plan_revision", "round", "fix_rounds", "rework", "block_on_major", "notes", "model", "effort", "review_model",
        "review_effort", "max_call_usd", "deadline_ms" })
    if checked == nil then
      return nil, why
    end
    local plan, plan_why = delivery.validate_plan(input.plan,
      { check_programs = checked.check_programs, fix_rounds = checked.fix_rounds })
    if plan == nil then
      return nil, plan_why
    end
    checked.plan = plan
    return checked
  end
  return nil, "input plan is required"
end

-- The input of the review stage: {prompt, spec_path, plan_summary, lenses} and optionally round, acceptance (a list of
-- {name, passed}), notes, review_model, review_effort, max_call_usd and deadline_ms.
function delivery.review_input(input)
  return read_fields(input, { "prompt", "spec_path", "plan_summary", "lenses" },
    { "round", "acceptance", "notes", "review_model", "review_effort", "max_call_usd", "deadline_ms" })
end

-- The text of @p lens for a reviewer's prompt.
function delivery.lens_focus(name)
  return LENS_FOCUS[name]
end

-- What a gate names (ADR-0091 section 3): every changed path, by name, in the text the person answers. At most LISTED_PATHS paths
-- of at most LISTED_PATH_BYTES bytes each: the numbers of centurion.commit@1 (lua/commit.lua), which refuses to stage more, and a
-- test holds the two together. A snapshot with more, or with a longer path, is not shown at a gate: the run ends instead.
delivery.LISTED_PATHS = 64
delivery.LISTED_PATH_BYTES = 100

-- The lines that name the files of @p snapshot, the first @p most of them.
-- When the worktree holds work no commit has (a file marked `uncommitted`), the committed paths and that work are listed apart
-- (ADR-0118 section 4); `most` bounds the two lists together.
local function path_lines(snapshot, most)
  local committed, pending = {}, {}
  for _, file in ipairs(snapshot.files) do
    if file.uncommitted == true then
      pending[#pending + 1] = file
    else
      committed[#committed + 1] = file
    end
  end
  local lines = {}
  local shown = 0
  local function list(heading, files)
    lines[#lines + 1] = heading .. " (" .. #files .. "):"
    for index, file in ipairs(files) do
      if shown >= most then
        lines[#lines + 1] = "  ... and " .. (#files - index + 1) .. " more"
        break
      end
      shown = shown + 1
      lines[#lines + 1] = "  " .. file.status .. " " .. file.path .. " (+" .. file.added .. " -" .. file.removed .. ")"
    end
  end
  if #pending == 0 then
    list("Files changed since the branch base", committed)
  else
    list("Committed on the branch since its base", committed)
    list("In the worktree, not committed", pending)
  end
  return lines
end

-- Why a gate could not name every path of @p snapshot, as a code and a message, or nil when it can: `too_many_paths` (more than
-- LISTED_PATHS files) or `path_not_listable` (a path longer than LISTED_PATH_BYTES, cut by the snapshot, or holding a control
-- character or U+FFFD, which the gate text would show differently). The snapshot's own file list is cut at 256 files and 32 KiB,
-- so a list within these limits is the whole list.
function delivery.listing_problem(snapshot)
  if #snapshot.files > delivery.LISTED_PATHS then
    return "too_many_paths", #snapshot.files .. " paths changed since the branch base (at least; the snapshot lists at most 256): a gate " ..
      "names at most " .. delivery.LISTED_PATHS .. ", so the person could not see them all"
  end
  for _, file in ipairs(snapshot.files) do
    if file.path_truncated or #file.path > delivery.LISTED_PATH_BYTES or regex.find(file.path, [=[[\x00-\x1f\x7f]|\x{FFFD}]=]) then
      return "path_not_listable", "a changed path is longer than " .. delivery.LISTED_PATH_BYTES ..
        " bytes or holds a control character: a gate could not name it whole: " .. delivery.cut(file.path, 80)
    end
  end
  return nil
end

-- The names `git ... --name-only` printed, one per non-empty line of @p text.
function delivery.name_lines(text)
  local names = {}
  for name in regex.gmatch(text, [[([^\n]+)\n]]) do
    names[#names + 1] = name
  end
  return names
end

-- The files and diff of a workspace snapshot (wf.changes) as text for a prompt, at most @p limit bytes (default 40 KiB). The
-- first LISTED_PATHS files come first and the diff after them; the diff is cut at 32 KiB by the snapshot, so the text says so.
-- A prompt is no gate: use render_gate for the text a person answers.
function delivery.render_snapshot(snapshot, limit)
  limit = limit or 40960
  local lines = path_lines(snapshot, delivery.LISTED_PATHS)
  lines[#lines + 1] = ""
  lines[#lines + 1] = snapshot.truncated and "Diff (cut at 32 KiB: the rest is not shown, Read the files):"
    or "Diff:"
  lines[#lines + 1] = snapshot.diff
  return bounded(table.concat(lines, "\n"), limit)
end

-- The text of a gate that shows what changed: `state.before` (the question, and whatever the person needs to answer it), then
-- the name of every changed path of `state.snapshot`, then the diff, in at most @p limit bytes. The diff is what is cut, then
-- `before`; the path list never is. Returns the text, or nil, a code and a message when the snapshot has a path the gate cannot
-- name (delivery.listing_problem) or the paths alone do not fit. A nil snapshot means no worktree yet.
function delivery.render_gate(state, limit)
  local before = state.before
  local snapshot = state.snapshot
  if snapshot == nil then
    return bounded(before .. "\n\nNo worktree yet: nothing has been changed.", limit)
  end
  local code, message = delivery.listing_problem(snapshot)
  if code ~= nil then
    return nil, code, message
  end
  local paths = table.concat(path_lines(snapshot, delivery.LISTED_PATHS), "\n")
  local heading = snapshot.truncated and "Diff (cut at 32 KiB: the rest is not shown, Read the files):" or "Diff:"
  if #paths + #heading + 600 > limit then
    return nil, "path_not_listable", "the changed paths take " .. #paths .. " bytes, more than a gate of " .. limit .. " bytes holds"
  end
  local kept = bounded(before, limit - #paths - #heading - 600)
  local room = limit - #kept - #paths - #heading - 5
  local diff = room >= 100 and bounded(snapshot.diff, room) or "(not shown: no room)"
  return kept .. "\n\n" .. paths .. "\n\n" .. heading .. "\n" .. diff
end

---------------------------------------------------------------------------------------------------------------------
-- What the conductor records in Centurion's store (ADR-0096)
---------------------------------------------------------------------------------------------------------------------

-- The findings as the closed rows of the store: a copy of the keys the store knows, in list order. @p lens says whether the
-- lens that raised a finding is kept (a review's findings have one, a rework's do not).
local function store_findings(list, with_lens)
  local findings = {}
  for index, finding in ipairs(list or {}) do
    findings[index] = {
      severity = finding.severity,
      scope = finding.scope,
      title = finding.title,
      detail = finding.detail,
      path = finding.path,
      line = finding.line,
      lens = with_lens and finding.lens or nil,
    }
  end
  return array(findings)
end

-- A review as the value of centurion.store@1's `review` record: the verdict the review stage gave, or the one the conductor
-- synthesized. @p files_changed is how many files the reviewed change touched, when the stage said (an integer), else nil.
function delivery.store_review(verdict, files_changed)
  local lenses = {}
  for index, lens in ipairs(verdict.lenses or {}) do
    lenses[index] = lens
  end
  if math.type(files_changed) ~= "integer" or files_changed < 0 then
    files_changed = nil
  end
  return {
    actor = verdict.actor,
    summary = verdict.summary,
    lenses = array(lenses),
    truncated = verdict.truncated == true,
    files_changed = files_changed,
    findings = store_findings(verdict.findings, true),
  }
end

-- A round's decision as the value of the `decision` record. `state`: action, reason, blocking (the findings that stop the work: a
-- count or a list), acceptance ([{name, passed}]: every check the round ran, none when it did not get that far), steps
-- ([{id, passed, commit?, failure?}]) and rework (the findings sent back, `{summary, findings}`) when the round was sent back.
function delivery.store_decision(state)
  local acceptance = {}
  for index, check in ipairs(state.acceptance or {}) do
    acceptance[index] = { name = check.name, passed = check.passed == true }
  end
  local steps = {}
  for index, step in ipairs(state.steps or {}) do
    steps[index] = {
      id = step.id,
      passed = step.passed == true,
      commit = step.commit,
      failure = step.failure ~= nil and delivery.cut(tostring(step.failure), 64) or nil,
    }
  end
  local blocking = state.blocking
  if type(blocking) == "table" then
    blocking = #blocking
  end
  local value = {
    action = state.action,
    reason = delivery.clean_text(state.reason or "", 1024, "no reason given"),
    blocking = math.min(blocking or 0, MAX_FINDINGS),
    acceptance = array(acceptance),
    steps = array(steps),
  }
  if state.rework ~= nil then
    value.rework = { summary = state.rework.summary, findings = store_findings(state.rework.findings, false) }
  end
  return value
end

-- What a person asked the run to do, as the value of the `delivery_request` record (ADR-0096 section 4). @p input is the
-- conductor's validated input (delivery.conductor_input), defaults included. The two sums of money are whole micro-USD, so the
-- record holds no fraction.
function delivery.store_request(input)
  local function micro_usd(dollars)
    return math.floor(dollars * 1000000 + 0.5)
  end
  local lenses = {}
  for index, lens in ipairs(input.lenses) do
    lenses[index] = lens
  end
  return {
    prompt = input.prompt,
    spec_path = input.spec_path,
    branch = input.branch,
    shape_name = input.shape.name,
    max_rounds = input.max_rounds,
    fix_rounds = input.fix_rounds,
    max_revisions = input.max_revisions,
    attempt_budget = input.attempt_budget,
    budget_micro_usd = micro_usd(input.budget_usd),
    max_call_micro_usd = micro_usd(input.max_call_usd),
    lenses = array(lenses),
    block_on_major = input.block_on_major,
  }
end

-- The pull request text as the value of the `pull_request` record. `state`: verdict, reason, title, body, branch and head (nil when
-- no worktree was ever read).
function delivery.store_pull_request(state)
  return {
    verdict = state.verdict,
    reason = delivery.clean_text(state.reason or "", 1024, ""),
    title = state.title,
    body = state.body,
    branch = state.branch,
    head = state.head,
  }
end

-- The commands that read a recorded pull request and a round's review and decision, for a gate (ADR-0096 section 3).
function delivery.pr_show_command(run_id)
  return "centurion pr show " .. run_id
end

function delivery.review_show_command(run_id, round)
  return "centurion review show " .. run_id .. " --round " .. round
end

---------------------------------------------------------------------------------------------------------------------
-- The conductor (ADR-0091 section 5)
---------------------------------------------------------------------------------------------------------------------

-- The most owned child runs a tree may start over its life: the engine's fixed ceiling (engine ADR-0015), which no start
-- profile changes. The conductor counts its stages and lenses against it.
delivery.CHILD_CEILING = 64
-- What the conductor itself uses around a stage: a snapshot before a gate, a commit with one retry. The spec stage's fourth is
-- the read that finds the branch free, which comes first.
local CONDUCTOR_ATTEMPTS = 4
delivery.CONDUCTOR_ATTEMPTS = CONDUCTOR_ATTEMPTS

-- The attempts the run holds back from every stage's bound: the reads that name the committed paths before the escalate gate and
-- before the pr gate (one `centurion.check@1` call each). They happen only at the end of a run, escalate then pr at most, so two
-- cover every run, and a stage that would leave less than this does not start.
delivery.PATH_READ_ATTEMPTS = 2
-- The attempts of one write of a plan revision to Centurion's store (`centurion.store@1`, one attempt: the conductor ends the
-- run by name when it fails). Every revision reserves it in the plan stage's bounds.
delivery.STORE_ATTEMPTS = 1
-- The attempts one gate reserves (ADR-0094 section 8): the store calls of `wf.gate`, which are one to record the gate, up to two to
-- read the answer attempt and one to record the outcome, and one more for safety. A stage that ends in a gate (spec, plan) reserves
-- them in its own bounds; the escalate and pr gates, which come at the end of a run, are held back from every stage's bound with the
-- path reads.
delivery.GATE_ATTEMPTS = 4
-- The attempts one steering drain reserves (ADR-0094 section 8): the one `store.read` of the notes that arrived, which takes up to two.
-- The conductor drains before the spec, plan, build, review and decide stages, so each of them includes it in its bound, whether or
-- not a note came.
delivery.STEER_ATTEMPTS = 2
-- The attempts of one write of a delivery record to Centurion's store (`centurion.store@1`, ADR-0096): a review, a decision or the
-- pull request. The conductor ends the run by name when it fails, so each is one attempt. The review stage's bound includes the
-- review's, the decide stage's the decision's; the last stretch of a run (an escalation's decision, the pull request) is held back.
delivery.RECORD_ATTEMPTS = 1
-- What the run holds back from `attempt_budget` for its last stretch: the escalate gate, the pr gate, the two reads that name the
-- committed paths before them, the decision an escalation before the decide stage records and the pull request's record.
delivery.HELD_ATTEMPTS = delivery.PATH_READ_ATTEMPTS + 2 * delivery.GATE_ATTEMPTS + 2 * delivery.RECORD_ATTEMPTS

-- @p text cut to @p max bytes (on a character boundary) and then without control characters (a line feed and a tab stay).
-- Text that is not UTF-8 keeps only its ASCII. Blank text becomes @p fallback (default "(none)"), so the result always passes a
-- one-line or multiline text rule that wants at least one character.
-- The engine charges every library call by the size of its string arguments (engine ADR-0007), so a loop over the bytes costs the
-- square of the length. The text is cut first, so no byte past @p max is read, and cleaned in one pass of RE2: linear in @p max.
function delivery.clean_text(text, max, fallback)
  if type(text) ~= "string" then
    text = ""
  end
  local cut = delivery.cut(text, max)
  local cleaned
  if utf8.len(cut) ~= nil then
    cleaned = regex.gsub(cut, [=[[\x00-\x08\x0b-\x1f\x7f]+]=], "")
  else
    local runs = {}
    for run in regex.gmatch(cut, [=[[\t\n\x20-\x7e]+]=]) do
      runs[#runs + 1] = run
    end
    cleaned = table.concat(runs)
  end
  if regex.find(cleaned, [[\S]]) == nil then
    return fallback or "(none)"
  end
  return cleaned
end

-- A steering note as a stage's `notes` entry: cleaned, at most 1000 bytes, or nil when nothing is left.
function delivery.note_text(note)
  local cleaned = delivery.clean_text(note, 1000, "")
  if cleaned == "" then
    return nil
  end
  return cleaned
end

FIELDS.budget_usd = function(value)
  if (math.type(value) ~= "integer" and math.type(value) ~= "float") or not (value > 0 and value <= 100) then
    return nil, "must be a number above 0 and at most 100"
  end
  return value
end
FIELDS.max_rounds = integer_field(1, 5)
FIELDS.max_revisions = integer_field(0, 8)
FIELDS.attempt_budget = integer_field(1, 4096)
FIELDS.acceptance_checks = function(value)
  if not is_list(value) or #value < 1 or #value > 8 then
    return nil, "must be a list of 1 to 8 checks"
  end
  return value
end

-- The input of the conductor (the root run of the chain): {prompt, shape, spec_path, branch, acceptance_checks,
-- check_programs, budget_usd, max_call_usd} and optionally repository_note, max_rounds (1 to 5, default 2), fix_rounds (0
-- to 3, default 1), max_revisions (0 to 8, default 3: the most spec revisions a person may ask for at the spec gate, ADR-0092
-- section 7), attempt_budget (at most 4096, default 4096), lenses (default all three), block_on_major, model, effort,
-- review_model, review_effort and deadline_ms. The acceptance checks are the person's: each is {name, argv} with the argv
-- of a plan check (a bare program from check_programs, never git). The prompt and the shape together are at most 40 KiB.
-- It returns the normalized input with its defaults, or nil and a message.
function delivery.conductor_input(input)
  local checked, why = read_fields(input, { "prompt", "shape", "spec_path", "branch", "acceptance_checks", "check_programs",
    "budget_usd", "max_call_usd" },
    { "repository_note", "max_rounds", "max_revisions", "fix_rounds", "attempt_budget", "lenses", "block_on_major", "model",
      "effort", "review_model", "review_effort", "deadline_ms" })
  if checked == nil then
    return nil, why
  end
  local size = #checked.prompt + #checked.shape.name + #checked.shape.instructions + #checked.shape.template
  if size > 40960 then
    return nil, "input prompt and shape are " .. size .. " bytes, more than 40960"
  end
  if #checked.check_programs < 1 then
    return nil, "input check_programs must list at least one program"
  end
  if checked.max_call_usd > checked.budget_usd then
    return nil, "input max_call_usd is more than budget_usd"
  end
  local programs = {}
  for _, program in ipairs(checked.check_programs) do
    programs[program] = true
  end
  local acceptance = {}
  local names = {}
  for index, check in ipairs(checked.acceptance_checks) do
    local problem = check_problem(check, programs)
    if problem then
      return nil, "input acceptance_checks[" .. index .. "] " .. problem
    end
    if names[check.name] then
      return nil, "input acceptance_checks[" .. index .. "] repeats the name " .. check.name
    end
    names[check.name] = true
    local argv = {}
    for word_index, word in ipairs(check.argv) do
      argv[word_index] = word
    end
    acceptance[index] = { name = check.name, argv = array(argv) }
  end
  checked.acceptance_checks = array(acceptance)
  if checked.max_rounds == nil then
    checked.max_rounds = 2
  end
  if checked.fix_rounds == nil then
    checked.fix_rounds = 1
  end
  if checked.max_revisions == nil then
    checked.max_revisions = delivery.DEFAULT_REVISIONS
  end
  if checked.attempt_budget == nil then
    checked.attempt_budget = 4096
  end
  if checked.lenses == nil then
    checked.lenses = array({ "correctness", "coverage", "risk" })
  end
  checked.block_on_major = checked.block_on_major == true
  return checked
end

-- The most one stage can use, so the conductor can compare it with what is left before it starts the stage:
-- `{calls, attempts, children}`, the agent calls (each costs at most max_call_usd), the activity attempts (every call is
-- made with one attempt) and the owned child runs, the stage's own and its lenses'. `stage` is spec, plan, build, review,
-- decide or acceptance. `opts`: `steps` (the steps a build runs), `fix_rounds` (default 1), `lenses` (a count) and
-- `acceptance` (a count) and, for the spec stage, `version` (true when the conductor records the spec's first version, one more
-- read). Two more names are stages of the spec gate's revision loop (ADR-0092 section 7): `comments` (the read of one stored
-- comment batch, one attempt, and the spec gate asked after it) and `revise` (the steering drain, one agent call, then the
-- snapshot and the version read that follow it). It returns nil and a message for a stage it does not know.
function delivery.stage_bounds(stage, opts)
  opts = opts or {}
  local fix_rounds = opts.fix_rounds
  if fix_rounds == nil then
    fix_rounds = 1
  end
  if stage == "spec" then
    -- The stage's own attempt and the conductor's, the record of the request that opens the run (ADR-0096 section 4), the
    -- steering drain before the stage, the read that records the spec's first version when revisions are allowed (ADR-0092)
    -- and the spec gate that follows it (ADR-0094 section 8).
    return {
      calls = 1,
      attempts = 1 + CONDUCTOR_ATTEMPTS + delivery.RECORD_ATTEMPTS + delivery.STEER_ATTEMPTS + delivery.GATE_ATTEMPTS +
        (opts.version and 1 or 0),
      children = 1,
    }
  elseif stage == "plan" then
    -- The stage's own attempt and the conductor's, the steering drain before it, the one that records the plan revision in the
    -- store (ADR-0093), and the plan gate that follows it.
    return {
      calls = 1,
      attempts = 1 + CONDUCTOR_ATTEMPTS + delivery.STEER_ATTEMPTS + delivery.STORE_ATTEMPTS + delivery.GATE_ATTEMPTS,
      children = 1,
    }
  elseif stage == "build" then
    local calls, attempts = 0, CONDUCTOR_ATTEMPTS + delivery.STEER_ATTEMPTS
    for _, step in ipairs(opts.steps or {}) do
      calls = calls + 2 * (1 + fix_rounds)
      attempts = attempts + delivery.step_attempts(step, fix_rounds)
    end
    return { calls = calls, attempts = attempts, children = 1 }
  elseif stage == "review" then
    local lenses = opts.lenses or 0
    -- The stage's own attempts and the conductor's, the steering drain before it and the store write of the review it gives.
    return {
      calls = lenses,
      attempts = 1 + lenses + CONDUCTOR_ATTEMPTS + delivery.STEER_ATTEMPTS + delivery.RECORD_ATTEMPTS,
      children = 1 + lenses,
    }
  elseif stage == "decide" then
    -- The conductor's own attempts, the steering drain before the stage and the store write of the decision it gives.
    return { calls = 0, attempts = CONDUCTOR_ATTEMPTS + delivery.STEER_ATTEMPTS + delivery.RECORD_ATTEMPTS, children = 1 }
  elseif stage == "acceptance" then
    return { calls = 0, attempts = opts.acceptance or 0, children = 0 }
  elseif stage == "comments" then
    -- The read of the batch, and the spec gate asked again after it, whether the batch was refused or a revision follows: every
    -- later ask of the gate comes after one read (ADR-0094 section 8).
    return { calls = 0, attempts = 1 + delivery.GATE_ATTEMPTS, children = 0 }
  elseif stage == "revise" then
    -- The stage's own attempt, the steering drain before it, the snapshot after it and the record of the new version.
    return { calls = 1, attempts = 1 + delivery.STEER_ATTEMPTS + 2, children = 1 }
  end
  return nil, "unknown stage " .. tostring(stage)
end

-- The findings that send a round back (to the build, or to the plan), as the `rework` input of a stage: `{summary,
-- findings}`, validated. `state`: `reason`, `blocking` (the verdict's blocking findings), `acceptance` (a list of {name,
-- passed, detail?}) and `steps` (a list of {id, passed, failure?, detail?}). Each failing acceptance check becomes a
-- blocking finding of scope build and each failed step one of scope plan, so a rework never starts from nothing. At most 64.
function delivery.rework_findings(state)
  local findings = {}
  local function add(finding)
    if #findings < MAX_FINDINGS then
      findings[#findings + 1] = finding
    end
  end
  for _, finding in ipairs(state.blocking or {}) do
    add({ severity = finding.severity, scope = finding.scope, title = finding.title, detail = finding.detail,
      path = finding.path, line = finding.line })
  end
  for _, check in ipairs(state.acceptance or {}) do
    if check.passed == false then
      add({ severity = "blocking", scope = "build", title = delivery.clean_text("Acceptance check failed: " .. tostring(check.name), 190, "Acceptance check failed"),
        detail = delivery.clean_text(check.detail or "The check did not pass.", 1900, "The check did not pass.") })
    end
  end
  for _, step in ipairs(state.steps or {}) do
    if step.passed == false then
      add({ severity = "blocking", scope = "plan", title = delivery.clean_text("Step " .. tostring(step.id) .. " failed: " .. tostring(step.failure or "unknown"), 190, "A step failed"),
        detail = delivery.clean_text(step.detail or "The step did not pass its checks and review after its fix passes.", 1900, "The step failed.") })
    end
  end
  local summary = delivery.clean_text(state.reason or "The round did not pass.", 1900, "The round did not pass.")
  local checked = delivery.validate_findings({ summary = summary, findings = array(findings) })
  if checked == nil or #checked.findings == 0 then
    checked = { summary = "The round did not pass.", findings = array({ { severity = "blocking", scope = "build",
      title = "The round did not pass", detail = "No finding could be read; see the round's history." } }) }
  end
  return checked
end

-- The title and body of the pull request the last gate presents, from what the run did. `state`: prompt, branch, head,
-- verdict ("done" or "escalated"), reason, rounds, spend_usd, spec_path, plan_summary, acceptance ({name, passed}), steps
-- ({id, passed, commit?}), blocking (open blocking findings), review_summary and files (paths). An escalated body starts
-- with what failed. The body is at most 14000 bytes and the title one line of at most 72 bytes, cut between words (delivery.cut_words). It is untrusted text. The body names
-- every path of `files` (the most a gate names: LISTED_PATHS) whatever the other parts hold: the parts before the list are cut
-- to 4500 bytes and the parts after it to what is left, so only they are cut.
function delivery.render_pr(state)
  local first = delivery.clean_text(state.prompt or "", 400, "")
  local stop = 1
  while stop <= #first and string.byte(first, stop) ~= 10 do
    stop = stop + 1
  end
  first = string.sub(first, 1, stop - 1)
  local title = delivery.clean_text(delivery.cut_words(first, 72), 72, "Change by the delivery chain")
  if regex.find(title, [=[[\t]]=]) then
    title = "Change by the delivery chain"
  end
  local lines = {}
  local function add(text)
    lines[#lines + 1] = text
  end
  local head_text, files_text
  if state.verdict == "escalated" then
    add("## Escalated: the chain did not accept this change")
    add(delivery.clean_text(state.reason or "", 1000, "The chain stopped before the change was accepted."))
    local failing = {}
    for _, check in ipairs(state.acceptance or {}) do
      if check.passed == false then
        failing[#failing + 1] = "- failing check: " .. check.name
      end
    end
    for _, step in ipairs(state.steps or {}) do
      if step.passed == false then
        failing[#failing + 1] = "- failed step: " .. step.id
      end
    end
    for _, finding in ipairs(state.blocking or {}) do
      failing[#failing + 1] = "- open blocking finding [" .. finding.scope .. "]: " .. finding.title
    end
    if #failing == 0 then
      failing[1] = "- nothing recorded as failing"
    end
    for _, text in ipairs(failing) do
      add(text)
    end
    add("")
  end
  add("## Summary")
  add(delivery.clean_text(state.prompt or "", 1500, "(no description)"))
  add("")
  add("## Delivery")
  add("- verdict: " .. tostring(state.verdict))
  add("- branch: " .. tostring(state.branch))
  add("- head: " .. (state.head ~= nil and tostring(state.head) or "none (no worktree)"))
  add("- rounds: " .. tostring(state.rounds))
  add("- spend (recorded, USD): " .. tostring(math.floor((state.spend_usd or 0) * 10000 + 0.5) / 10000))
  if state.spec_path ~= nil then
    add("- specification: " .. state.spec_path)
  end
  add("")
  head_text = bounded(table.concat(lines, "\n"), 4500)
  lines = {}
  add("## Files changed")
  for index, path in ipairs(state.files or {}) do
    if index > delivery.LISTED_PATHS then
      add("- ... and " .. (#state.files - delivery.LISTED_PATHS) .. " more")
      break
    end
    add("- " .. path)
  end
  -- Work the branch does not hold: a step that failed is not committed (ADR-0118 section 4).
  if state.uncommitted ~= nil and #state.uncommitted > 0 then
    add("")
    add("## In the worktree, not committed")
    for index, path in ipairs(state.uncommitted) do
      if index > delivery.LISTED_PATHS then
        add("- ... and " .. (#state.uncommitted - delivery.LISTED_PATHS) .. " more")
        break
      end
      add("- " .. path)
    end
  end
  files_text = table.concat(lines, "\n")
  lines = {}
  add("")
  add("## Acceptance checks")
  for _, check in ipairs(state.acceptance or {}) do
    add("- " .. check.name .. ": " .. (check.passed and "passed" or "FAILED"))
  end
  add("")
  add("## Steps")
  for _, step in ipairs(state.steps or {}) do
    add("- " .. step.id .. ": " .. (step.passed and "passed" or "FAILED") .. (step.commit ~= nil and (", commit " .. step.commit) or ""))
  end
  if state.plan_summary ~= nil then
    add("")
    add("## Plan")
    add(delivery.clean_text(state.plan_summary, 1500))
  end
  if state.review_summary ~= nil then
    add("")
    add("## Review")
    add(delivery.clean_text(state.review_summary, 1500))
  end
  add("")
  add("The chain's commits carry a Centurion-Step trailer and no sign-off. The chain never pushes: push the branch and open the pull request yourself.")
  local room = 14000 - #head_text - #files_text - 4
  local tail_text = room >= 200 and bounded(table.concat(lines, "\n"), room) or ""
  return title, head_text .. "\n\n" .. files_text .. "\n" .. tail_text
end

---------------------------------------------------------------------------------------------------------------------
-- Spec comments (ADR-0092 section 2)
---------------------------------------------------------------------------------------------------------------------

-- What a comment batch holds: at most 64 comments in at most 60 KiB, a bound that the store's canonical form of a batch repeats.
delivery.BATCH_VERSION = 1
delivery.MAX_COMMENTS = 64
delivery.MAX_BATCH_BYTES = 61440
delivery.MAX_COMMENT_BYTES = 2048
delivery.MAX_QUOTE_BYTES = 2048
delivery.MAX_REPLACEMENT_BYTES = 4096

local BATCH_KEYS = set_of({
  "version", "batch_id", "gate_run_id", "gate_key", "spec_path", "blob", "actor_kind", "by_claimed", "comments",
})
local COMMENT_KEYS = set_of({ "id", "kind", "lines", "quote", "requirement_id", "text", "replacement" })
local LINES_KEYS = set_of({ "start", "end" })
local COMMENT_KINDS = set_of({ "delete", "insert", "replace", "remark" })
local ACTOR_KINDS = set_of({ "person", "workflow" })

-- The schema of a comment batch, version 1: what `centurion annotate send` stores for the run. The validator below holds the
-- rules a schema cannot state (unique ids, ranges inside the version, a quote equal to its lines).
delivery.schemas.batch = {
  type = "object",
  additionalProperties = false,
  required = {
    "version", "batch_id", "gate_run_id", "gate_key", "spec_path", "blob", "actor_kind", "by_claimed", "comments",
  },
  properties = {
    version = { type = "integer", const = 1 },
    batch_id = text_schema("The SHA-256 of the canonical batch without this field: 64 lowercase hex digits."),
    gate_run_id = text_schema("The run that opened the spec gate the batch answers: the conductor."),
    gate_key = text_schema("The key of that gate in Centurion's store, phase-N.gate-M."),
    spec_path = text_schema("The spec's path in the worktree."),
    blob = text_schema("The spec version the comments are on: the git blob id."),
    actor_kind = { type = "string", enum = { "person", "workflow" } },
    by_claimed = text_schema("Who the sender says they are: a copy, not an authority."),
    comments = {
      type = "array",
      maxItems = 64,
      items = {
        type = "object",
        additionalProperties = false,
        required = { "id", "kind", "lines", "quote", "text" },
        properties = {
          id = text_schema("1 to 32 characters of a-z, 0-9, '.', '_' and '-', unique in the batch."),
          kind = { type = "string", enum = { "delete", "insert", "replace", "remark" } },
          lines = {
            type = "object",
            additionalProperties = false,
            required = { "start", "end" },
            properties = { start = { type = "integer" }, ["end"] = { type = "integer" } },
          },
          quote = text_schema("The text of those lines in the version, at most 2 KiB."),
          requirement_id = text_schema("A requirement the comment is about."),
          text = text_schema("The comment, at most 2 KiB; empty only for a delete."),
          replacement = text_schema("The new text, 1 to 4 KiB; required for insert and replace and refused otherwise."),
        },
      },
    },
  },
}

-- The lines of @p text as a list, split on line feeds: a final line without one counts, and a text that ends in a line feed
-- has no empty last line. The empty text has none. One RE2 pass, linear in the text.
function delivery.spec_lines(text)
  local lines = {}
  for terminated, rest in regex.gmatch(text, [=[([^\n]*)\n|([^\n]+)]=]) do
    lines[#lines + 1] = terminated or rest
  end
  return lines
end

local function invalid_batch(message)
  return nil, "invalid_batch", message
end

local function stale_batch(message)
  return nil, "stale_version", message
end

-- Validates the shape of one comment, and the replacement rules by kind. Returns nil, or a message.
local function comment_problem(comment, seen)
  if not is_object(comment) then
    return "must be an object"
  end
  local extra = unknown_key(comment, COMMENT_KEYS)
  if extra then
    return "unknown key " .. extra
  end
  if type(comment.id) ~= "string" or regex.find(comment.id, [[^[a-z0-9._-]{1,32}$]]) == nil then
    return "id must be 1 to 32 characters of a-z, 0-9, '.', '_' and '-'"
  end
  if seen[comment.id] then
    return "id " .. comment.id .. " is used twice"
  end
  seen[comment.id] = true
  if type(comment.kind) ~= "string" or not COMMENT_KINDS[comment.kind] then
    return "kind must be delete, insert, replace or remark"
  end
  local lines = comment.lines
  if not is_object(lines) or unknown_key(lines, LINES_KEYS) or integer_problem(lines.start, 1, 10000000)
    or integer_problem(lines["end"], 1, 10000000) or lines.start > lines["end"] then
    return "lines must be {start, end} with 1 <= start <= end"
  end
  if type(comment.quote) ~= "string" or #comment.quote > delivery.MAX_QUOTE_BYTES or utf8.len(comment.quote) == nil then
    return "quote must be UTF-8 of at most " .. delivery.MAX_QUOTE_BYTES .. " bytes"
  end
  if not absent(comment.requirement_id) and (type(comment.requirement_id) ~= "string"
    or regex.find(comment.requirement_id, [[^[A-Za-z0-9._-]{1,64}$]]) == nil) then
    return "requirement_id must be 1 to 64 characters of letters, digits, '.', '_' and '-'"
  end
  local problem
  if comment.kind == "delete" and comment.text == "" then
    problem = nil
  else
    problem = text_problem(comment.text, 1, delivery.MAX_COMMENT_BYTES, true)
  end
  if problem then
    return "text " .. problem
  end
  if comment.kind == "insert" or comment.kind == "replace" then
    problem = text_problem(comment.replacement, 1, delivery.MAX_REPLACEMENT_BYTES, true)
    if problem then
      return "replacement " .. problem .. " (required for " .. comment.kind .. ")"
    end
  elseif not absent(comment.replacement) then
    return "replacement is refused for " .. comment.kind
  end
  return nil
end

-- Validates a comment batch (ADR-0092 section 2) against the version it was written on and the gate it answers. It returns the
-- batch when every rule holds, and otherwise `nil, code, message`:
--   `invalid_batch`  the shape is wrong: a key it does not know, a kind, an id, a text or a size out of bounds, a replacement
--                    where it is required or refused, more than 64 comments or more than 60 KiB encoded;
--   `stale_version`  the shape is right but the batch is not about this version and round: another blob or spec path, another
--                    gate, a range past the version's last line, or a quote that is not the text of its lines.
-- It does not check the batch id: the id is a digest, and the store recomputes it and returns only a batch that hashes to it (wf.spec_batch).
-- @param batch The decoded batch.
-- @param version The recorded version, as wf.spec_version returns it: {path, blob, lines, text}.
-- @param gate_key The key of the gate whose `revise` answer named the batch (`answer.key`, which wf.gate returns). The batch's
--        `gate_run_id` is not compared here: wf.spec_batch reads only a batch whose gate the calling run (the conductor) opened.
function delivery.validate_batch(batch, version, gate_key)
  if not is_object(batch) then
    return invalid_batch("batch must be an object")
  end
  local extra = unknown_key(batch, BATCH_KEYS)
  if extra then
    return invalid_batch("batch: unknown key " .. extra)
  end
  if batch.version ~= delivery.BATCH_VERSION or math.type(batch.version) ~= "integer" then
    return invalid_batch("batch: version must be 1")
  end
  if type(batch.batch_id) ~= "string" or regex.find(batch.batch_id, [[^[0-9a-f]{64}$]]) == nil then
    return invalid_batch("batch: batch_id must be 64 lowercase hex digits")
  end
  local problem = text_problem(batch.gate_run_id, 1, 128, false)
  if problem then
    return invalid_batch("batch: gate_run_id " .. problem)
  end
  problem = text_problem(batch.gate_key, 1, 64, false)
  if problem then
    return invalid_batch("batch: gate_key " .. problem)
  end
  problem = delivery.path_problem(batch.spec_path, 256)
  if problem then
    return invalid_batch("batch: spec_path " .. problem)
  end
  if type(batch.blob) ~= "string" or regex.find(batch.blob, [[^(?:[0-9a-f]{40}|[0-9a-f]{64})$]]) == nil then
    return invalid_batch("batch: blob must be a git object id")
  end
  if type(batch.actor_kind) ~= "string" or not ACTOR_KINDS[batch.actor_kind] then
    return invalid_batch("batch: actor_kind must be person or workflow")
  end
  problem = text_problem(batch.by_claimed, 1, 128, false)
  if problem then
    return invalid_batch("batch: by_claimed " .. problem)
  end
  if not is_list(batch.comments) or #batch.comments < 1 or #batch.comments > delivery.MAX_COMMENTS then
    return invalid_batch("batch: comments must be a list of 1 to " .. delivery.MAX_COMMENTS .. " comments")
  end
  if #json.encode(batch) > delivery.MAX_BATCH_BYTES then
    return invalid_batch("batch: more than " .. delivery.MAX_BATCH_BYTES .. " bytes encoded")
  end
  local seen = {}
  for index, comment in ipairs(batch.comments) do
    problem = comment_problem(comment, seen)
    if problem then
      return invalid_batch("comments[" .. index .. "] " .. problem)
    end
  end

  -- The shape is right: now read it against the version and the round.
  if not is_object(version) or type(version.blob) ~= "string" or type(version.path) ~= "string" or type(version.text) ~= "string"
    or math.type(version.lines) ~= "integer" then
    return stale_batch("there is no version to read the batch against")
  end
  if batch.blob ~= version.blob or batch.spec_path ~= version.path then
    return stale_batch("the batch is on another version of the spec")
  end
  if type(gate_key) ~= "string" or batch.gate_key ~= gate_key then
    return stale_batch("the batch answers another gate")
  end
  local lines = delivery.spec_lines(version.text)
  for index, comment in ipairs(batch.comments) do
    local first = comment.lines.start
    local last = comment.lines["end"]
    if last > #lines or last > version.lines then
      return stale_batch("comments[" .. index .. "] names lines past the end of the version")
    end
    -- A range longer than a quote may be is refused, not cut: add up its bytes line by line and stop at the bound.
    local size = last - first
    for line = first, last do
      size = size + #lines[line]
      if size > delivery.MAX_QUOTE_BYTES then
        return invalid_batch("comments[" .. index .. "] names more than " .. delivery.MAX_QUOTE_BYTES .. " bytes of lines")
      end
    end
    if comment.quote ~= table.concat(lines, "\n", first, last) then
      return stale_batch("comments[" .. index .. "] quotes text that is not on those lines")
    end
  end
  return batch
end

---------------------------------------------------------------------------------------------------------------------
-- The spec revision (ADR-0092 section 7)
---------------------------------------------------------------------------------------------------------------------

-- The revise stage's bundle, the revisions a conductor allows by default and at most, and how many times in a row the spec gate is
-- asked again after a comment batch that did not arrive or did not fit the version.
delivery.REVISE_BUNDLE = "centurion-delivery-revise@1"
delivery.DEFAULT_REVISIONS = 3
delivery.MAX_REVISIONS = 8
delivery.MAX_REASKS = 3
-- The most bytes of one answer to a comment, which the `store.document` capability also holds to.
delivery.MAX_ANSWER_BYTES = 1024

local VERDICTS = set_of({ "applied", "declined", "answered" })
local ANSWER_KEYS = set_of({ "id", "verdict", "text" })
local REVISION_KEYS = set_of({ "summary", "answers" })

-- What the revise agent answers: a summary and exactly one answer for each comment. The validator holds the rule a schema cannot
-- state (each id once, and only the batch's ids).
delivery.schemas.revision = {
  type = "object",
  additionalProperties = false,
  required = { "summary", "answers" },
  properties = {
    summary = text_schema("What changed in the specification, in two or three lines."),
    answers = {
      type = "array",
      maxItems = 64,
      description = "Exactly one answer for each comment, by its id.",
      items = {
        type = "object",
        additionalProperties = false,
        required = { "id", "verdict", "text" },
        properties = {
          id = text_schema("The comment's id."),
          verdict = {
            type = "string",
            enum = { "applied", "declined", "answered" },
            description = "applied: the specification changed as asked. declined: it did not, and the text says why. answered: the comment was a remark and needed no change.",
          },
          text = text_schema("The answer to the person, 1 to 1,024 bytes."),
        },
      },
    },
  },
}

-- The comments of a batch, as the revise stage's `comments` input: each one validated by the batch's own rules.
FIELDS.comments = function(value)
  if not is_list(value) or #value < 1 or #value > delivery.MAX_COMMENTS then
    return nil, "must be a list of 1 to " .. delivery.MAX_COMMENTS .. " comments"
  end
  if #json.encode(value) > delivery.MAX_BATCH_BYTES then
    return nil, "is more than " .. delivery.MAX_BATCH_BYTES .. " bytes encoded"
  end
  local seen = {}
  local comments = {}
  for index, comment in ipairs(value) do
    local problem = comment_problem(comment, seen)
    if problem then
      return nil, "[" .. index .. "] " .. problem
    end
    comments[index] = comment
  end
  return array(comments)
end

-- The input of the revise stage: {prompt, spec_path, comments} and optionally notes, model, effort, max_call_usd and deadline_ms.
-- `comments` is the validated batch's comments; the stage never sees who sent them.
function delivery.revise_input(input)
  return read_fields(input, { "prompt", "spec_path", "comments" }, { "notes", "model", "effort", "max_call_usd", "deadline_ms" })
end

-- The lines of a comment's range as text: "3" or "3-5".
local function line_range(comment)
  local first = comment.lines.start
  local last = comment.lines["end"]
  if first == last then
    return tostring(first)
  end
  return first .. "-" .. last
end

-- The comments as text for the revise agent's prompt. Every field is a person's text and is untrusted: it is cut, cleaned of control
-- characters, and each of its lines starts with "| ", so a line a person wrote cannot pass for one of this
-- text's own. A header line `comment-id=<id> kind=<kind> lines=<range>` starts each comment.
function delivery.render_comments(comments)
  local out = {}
  for _, comment in ipairs(comments) do
    local function quoted(label, text, max)
      local cleaned = (regex.gsub(delivery.clean_text(text, max, "(empty)"), [[\s+\z]], ""))
      out[#out + 1] = label
      out[#out + 1] = (regex.gsub(cleaned, [=[(?m)^(.*)$]=], "| \\1"))
    end
    out[#out + 1] = "comment-id=" .. comment.id .. " kind=" .. comment.kind .. " lines=" .. line_range(comment) ..
      (comment.requirement_id ~= nil and (" requirement=" .. comment.requirement_id) or "")
    quoted("the lines it is about:", comment.quote, delivery.MAX_QUOTE_BYTES)
    if comment.text ~= "" then
      quoted("the comment:", comment.text, delivery.MAX_COMMENT_BYTES)
    end
    if comment.replacement ~= nil then
      quoted("the text the person proposes in its place:", comment.replacement, delivery.MAX_REPLACEMENT_BYTES)
    end
    out[#out + 1] = ""
  end
  return table.concat(out, "\n")
end

-- Reads the revise agent's answer against the comments it was asked about (ADR-0092 section 7 step 4). Exactly one answer for each
-- comment id: a missing, duplicate or unknown id, a verdict that is not applied, declined or answered, or an answer with no text
-- is refused. An answer's text is cut to 1,024 bytes and cleaned of control characters (it is untrusted text
-- that a gate and a terminal will show); the summary likewise to 2,048. It returns `{summary, answers}` with the answers in the
-- comments' order, or nil and a message.
-- @param value The decoded answer: {summary, answers}.
-- @param comments The batch's comments.
function delivery.validate_revision(value, comments)
  if not is_object(value) then
    return nil, "the revision must be an object"
  end
  local extra = unknown_key(value, REVISION_KEYS)
  if extra then
    return nil, "the revision has an unknown key " .. delivery.cut(tostring(extra), 40)
  end
  if type(value.summary) ~= "string" then
    return nil, "the revision's summary must be a string"
  end
  if not is_list(value.answers) then
    return nil, "the revision's answers must be a list"
  end
  local wanted = {}
  for _, comment in ipairs(comments) do
    wanted[comment.id] = true
  end
  local by_id = {}
  for index, answer in ipairs(value.answers) do
    if not is_object(answer) then
      return nil, "answers[" .. index .. "] must be an object"
    end
    extra = unknown_key(answer, ANSWER_KEYS)
    if extra then
      return nil, "answers[" .. index .. "] has an unknown key " .. delivery.cut(tostring(extra), 40)
    end
    if type(answer.id) ~= "string" or not wanted[answer.id] then
      return nil, "answers[" .. index .. "] answers " .. delivery.cut(tostring(answer.id), 40) .. ", which is not a comment of the batch"
    end
    if by_id[answer.id] ~= nil then
      return nil, "comment " .. answer.id .. " has more than one answer"
    end
    if type(answer.verdict) ~= "string" or not VERDICTS[answer.verdict] then
      return nil, "answers[" .. index .. "] verdict must be applied, declined or answered"
    end
    if type(answer.text) ~= "string" then
      return nil, "answers[" .. index .. "] text must be a string"
    end
    local text = delivery.clean_text(answer.text, delivery.MAX_ANSWER_BYTES, "")
    if text == "" then
      return nil, "answers[" .. index .. "] has no text"
    end
    by_id[answer.id] = { id = answer.id, verdict = answer.verdict, text = text }
  end
  local ordered = {}
  for index, comment in ipairs(comments) do
    local answer = by_id[comment.id]
    if answer == nil then
      return nil, "comment " .. comment.id .. " has no answer"
    end
    ordered[index] = answer
  end
  return { summary = delivery.clean_text(value.summary, 2048, "(no summary)"), answers = array(ordered) }
end

-- The answers for a gate, one line each (`- c1 [applied] replace lines 3: the text`), in at most @p limit bytes. An answer's text
-- is one line of at most 300 bytes; when the lines do not fit, the last line says how many answers are not shown. @p comments is the
-- batch's comments, for the kind and the lines of each. The text of an answer is cleaned by validate_revision.
function delivery.render_answers(answers, comments, limit)
  local by_id = {}
  for _, comment in ipairs(comments) do
    by_id[comment.id] = comment
  end
  local lines = {}
  local used = 0
  local shown = 0
  for _, answer in ipairs(answers) do
    local comment = by_id[answer.id]
    local where = comment ~= nil and (comment.kind .. " lines " .. line_range(comment)) or "?"
    local line = "- " .. answer.id .. " [" .. answer.verdict .. "] " .. where .. ": " ..
      delivery.cut((regex.gsub(answer.text, [[\s+]], " ")), 300)
    if used + #line + 1 > limit then
      break
    end
    lines[#lines + 1] = line
    used = used + #line + 1
    shown = shown + 1
  end
  if shown < #answers then
    lines[#lines + 1] = "... and " .. (#answers - shown) .. " more answers: centurion annotate list shows them all"
  end
  return table.concat(lines, "\n")
end

-- What changed between two versions of a spec, as a diff of the one region that differs: the lines both versions share at the start
-- and at the end are left out, the lines of @p before_text between are `-` lines and those of @p after_text `+` lines, in at most
-- @p limit bytes. It is not a minimal diff: two edits far apart show everything between them.
function delivery.render_spec_change(before_text, after_text, limit)
  local before = delivery.spec_lines(before_text)
  local after = delivery.spec_lines(after_text)
  local head = 0
  while head < #before and head < #after and before[head + 1] == after[head + 1] do
    head = head + 1
  end
  local tail = 0
  while tail < #before - head and tail < #after - head and before[#before - tail] == after[#after - tail] do
    tail = tail + 1
  end
  if head == #before and head == #after then
    return "The specification did not change."
  end
  -- A pure insertion or deletion has an empty range on one side, which is named by the lines it adds or removes and not as a
  -- range that runs backwards.
  local label
  if #before - tail == head then
    label = "@@ lines " .. (head + 1) .. "-" .. (#after - tail) .. " added " ..
      (head == 0 and "at the start" or ("after line " .. head)) .. " @@"
  elseif #after - tail == head then
    label = "@@ lines " .. (head + 1) .. "-" .. (#before - tail) .. " removed @@"
  else
    label = "@@ lines " .. (head + 1) .. "-" .. (#before - tail) .. " became " .. (head + 1) .. "-" .. (#after - tail) .. " @@"
  end
  local lines = { label }
  for index = head + 1, #before - tail do
    lines[#lines + 1] = "-" .. before[index]
  end
  for index = head + 1, #after - tail do
    lines[#lines + 1] = "+" .. after[index]
  end
  return bounded(table.concat(lines, "\n"), limit)
end

-- Whether a revision changed @p spec_path and nothing else (ADR-0092 section 7 step 5): @p before and @p after are the workspace
-- snapshots (wf.changes) taken either side of the revise agent. It returns true, or false and a message. A snapshot that is nil or
-- was cut (its diff passed 32 KiB, or a path was cut) cannot show that nothing else changed, so it fails. Every file but the spec
-- must be listed the same, with the same status and counts, and the diff must be the same once the spec's own section is gone, so
-- a change to a file that was already changed before the revision shows. A file the spec stage changed besides the spec is not a
-- failure while it stays as it was.
function delivery.revision_in_bounds(before, after, spec_path)
  if before == nil or after == nil then
    return false, "the worktree could not be read either side of the revision"
  end
  if before.truncated or after.truncated then
    return false, "a workspace snapshot was cut at its limits, so it cannot show that only " .. spec_path .. " changed"
  end
  local function others(snapshot)
    local list = {}
    for _, file in ipairs(snapshot.files) do
      if file.path_truncated then
        return nil
      end
      if file.path ~= spec_path then
        list[#list + 1] = file.status .. " " .. file.path .. " +" .. file.added .. " -" .. file.removed
      end
    end
    return table.concat(list, "\n")
  end
  local files_before = others(before)
  local files_after = others(after)
  if files_before == nil or files_after == nil then
    return false, "a changed path was cut, so the snapshot cannot show that only " .. spec_path .. " changed"
  end
  if files_before ~= files_after then
    return false, "the revision changed a file other than " .. spec_path
  end
  -- Take the spec's own section out of a diff: from its `diff --git` line to the next one, which stays.
  local header = "diff --git a/" .. spec_path .. " b/" .. spec_path .. "\n"
  local section = "(?ms)^" .. regex.escape(header) .. ".*?(^diff --git |\\z)"
  local diff_before = regex.gsub(before.diff, section, "\\1")
  local diff_after = regex.gsub(after.diff, section, "\\1")
  if diff_before ~= diff_after then
    return false, "the revision changed the text of a file other than " .. spec_path
  end
  return true
end

return delivery
