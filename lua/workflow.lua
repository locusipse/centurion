-- centurion.workflow (ADR-0088): Claude Code's dynamic workflow calls over the agent activity and child runs.
--
--   local wf = require("centurion.workflow")
--   local answer = wf.agent("Summarise NOTES.md", { schema = { ... } })
--   local results = wf.parallel({ function() return "Review A", { schema = S } end, ... })
--   wf.phase("Verify")
--   wf.log("two reviewers returned")
--
-- The host embeds this module, so a bundle reads it with require("centurion.workflow") and no copy is needed. It
-- needs `lua-5.5-v11` (require and child grants) and an `agent.run` grant in the bundle's manifest. Every call that
-- reaches the world is a `centurion.agent@1` activity or a child run, so each one is recorded and replays from history.
-- The module keeps no state outside one evaluation: its counters restart with the run, so replay makes the same keys.

local wf = {}

-- The activity every agent call uses, and the bundle `parallel` runs once per item. It is installed beside the bundle
-- that calls parallel: `plugins/centurion/skills/author-workflow/library/agent-call`.
wf.AGENT_ACTIVITY = "centurion.agent@1"
wf.CHILD_BUNDLE = "centurion-agent-call@1"

-- Defaults for an agent call. A bundle's grant must allow them, or the call passes its own values.
wf.DEFAULT_MODEL = "haiku"
wf.DEFAULT_EFFORT = "low"
wf.DEFAULT_BUDGET_USD = 1
wf.DEFAULT_DEADLINE_MS = 600000

-- The attempt's timeout is the call's deadline plus this margin (centurion ADR-0085).
local ATTEMPT_MARGIN_MS = 60000
local MAX_CONCURRENCY = 256
local DEFAULT_CONCURRENCY = 4

local AGENT_OPTIONS = {
  model = true,
  effort = true,
  tools = true,
  system = true,
  schema = true,
  max_budget_usd = true,
  deadline_ms = true,
}

local phase_index = 0
local phase_title = "start"
local sequence = 0
local collecting = false
local log_lines = {}

local function refuse(code, message)
  error({ code = code, message = message, retryable = false }, 0)
end

local function check_options(opts)
  if opts == nil then
    return {}
  end
  if type(opts) ~= "table" then
    refuse("invalid_options", "agent options must be a table")
  end
  for key in pairs(opts) do
    if not AGENT_OPTIONS[key] then
      refuse("invalid_options", "agent option " .. tostring(key) .. " is not one of model, effort, tools, system, schema, max_budget_usd, deadline_ms")
    end
  end
  return opts
end

-- The closed request of centurion.agent@1 for one prompt and its options.
local function request_for(prompt, opts)
  if type(prompt) ~= "string" then
    refuse("invalid_prompt", "agent prompt must be a string")
  end
  opts = check_options(opts)
  local request = {
    vendor = "claude",
    prompt = prompt,
    model = opts.model or wf.DEFAULT_MODEL,
    effort = opts.effort or wf.DEFAULT_EFFORT,
    max_budget_usd = opts.max_budget_usd or wf.DEFAULT_BUDGET_USD,
    deadline_ms = opts.deadline_ms or wf.DEFAULT_DEADLINE_MS,
  }
  request.tools = opts.tools
  request.system = opts.system
  request.schema = opts.schema
  return request
end

-- Makes one centurion.agent@1 call under @p key and returns the answer: the structured object when the request had a
-- schema, the text otherwise. A call that did not complete raises a table with its outcome, which fails the run unless
-- the bundle catches it with pcall before any activity is scheduled. The key must be unique in the run.
local function call_agent(key, request)
  local reply = json.decode(workflow.activity(key, wf.AGENT_ACTIVITY, json.encode(request),
    { attempt_timeout_ms = request.deadline_ms + ATTEMPT_MARGIN_MS }))
  if reply.outcome ~= "completed" then
    refuse("agent_not_completed", "agent call " .. key .. " ended as " .. tostring(reply.outcome))
  end
  if request.schema ~= nil then
    return reply.structured
  end
  return reply.answer
end

-- Starts a new phase. Phases number the keys of the calls under them, so the history shows which phase made each call.
function wf.phase(title)
  if type(title) ~= "string" or title == "" then
    refuse("invalid_phase", "phase title must be a non-empty string")
  end
  phase_index = phase_index + 1
  phase_title = title
  wf.log("phase: " .. title)
end

-- Adds a line to the run's log. The engine has no log sink yet: the lines return with wf.finish, or from wf.logs().
function wf.log(message)
  if type(message) ~= "string" then
    refuse("invalid_log", "log message must be a string")
  end
  log_lines[#log_lines + 1] = message
end

-- The log lines so far, oldest first.
function wf.logs()
  local copy = {}
  for index, line in ipairs(log_lines) do
    copy[index] = line
  end
  return copy
end

-- One agent call. Returns the answer, or the structured object when `opts.schema` is given. Raises when the call did
-- not complete (see call_agent). Not allowed inside a parallel thunk, which only describes its call.
function wf.agent(prompt, opts)
  if collecting then
    refuse("agent_in_thunk", "agent() cannot run inside a parallel thunk: return the prompt and options instead")
  end
  local request = request_for(prompt, opts)
  sequence = sequence + 1
  return call_agent("phase-" .. phase_index .. ".agent-" .. sequence, request)
end

-- The body of a child run: one centurion.agent@1 call whose request is the child's input. The child completes with
-- {"value": ...}, or fails with the outcome, so the parent sees the item's status. The bundle named by
-- wf.CHILD_BUNDLE calls this from its main.lua.
function wf.run_child()
  local request = json.decode(workflow.input())
  local reply = json.decode(workflow.activity("call", wf.AGENT_ACTIVITY, json.encode(request),
    { attempt_timeout_ms = request.deadline_ms + ATTEMPT_MARGIN_MS }))
  if reply.outcome ~= "completed" then
    return workflow.fail(json.encode({ code = "agent_not_completed", outcome = reply.outcome }))
  end
  local value = reply.answer
  if request.schema ~= nil then
    value = reply.structured
  end
  return workflow.complete(json.encode({ value = value }))
end

-- Runs each thunk and returns their results, in order, once every call has finished. A thunk is a function that
-- returns the prompt and, optionally, the options of one agent call; it runs in this run and must not call wf.agent.
-- Each call is a child run of wf.CHILD_BUNDLE, with the grant narrowed to agent.run (ADR-0030 section 2). The group
-- waits for all of them (collect_all), so one failure is reported after the others finish. Raises
-- parallel_not_completed with the first item that did not complete.
-- @param opts.concurrency Children running at once: 1 to 256, default 4.
function wf.parallel(thunks, opts)
  if type(thunks) ~= "table" then
    refuse("invalid_thunks", "parallel takes a list of functions")
  end
  opts = opts or {}
  local concurrency = opts.concurrency or DEFAULT_CONCURRENCY
  if math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > MAX_CONCURRENCY then
    refuse("invalid_options", "parallel concurrency must be an integer from 1 to 256")
  end
  local count = #thunks
  if count == 0 then
    return {}
  end

  local items = {}
  collecting = true
  for index = 1, count do
    local thunk = thunks[index]
    if type(thunk) ~= "function" then
      collecting = false
      refuse("invalid_thunks", "parallel item " .. index .. " is not a function")
    end
    local prompt, options = thunk()
    items[index] = { key = "item-" .. index, input = json.encode(request_for(prompt, options)) }
  end
  collecting = false

  sequence = sequence + 1
  local group = "phase-" .. phase_index .. ".parallel-" .. sequence
  workflow.children(group, {
    workflow = wf.CHILD_BUNDLE,
    items = items,
    concurrency = concurrency,
    on_failure = "collect_all",
    grants = { "agent.run" },
  })

  local results = {}
  for index = 1, count do
    local status, body = workflow.child_result(group, "item-" .. index)
    if status ~= "completed" then
      refuse("parallel_not_completed", "parallel item " .. index .. " ended as " .. tostring(status))
    end
    results[index] = json.decode(body).value
  end
  return results
end

-- The value a bundle completes with: the result and the log, so the record shows what the run decided and why.
function wf.finish(value)
  return workflow.complete(json.encode({ result = value, logs = wf.logs(), phase = phase_title }))
end

return wf
