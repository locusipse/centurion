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
--
-- An agent outcome that is not `completed` is a value: wf.agent returns nil and the reply, and wf.parallel leaves a nil
-- slot and lists the item in its failures. An infrastructure failure (an activity that failed, a child that did not
-- complete) and a refused call end the run through workflow.fail, with the code, the logs and the phase in its record.
-- Bounds (16 attempts, 4 live, 30 minutes, 1 MiB of results and of inputs, 64 owned children) are the engine's, tree
-- wide; this module counts none of them (ADR-0088 section 7).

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

-- Options sent to the agent call.
local AGENT_OPTIONS = {
  model = true,
  effort = true,
  tools = true,
  system = true,
  schema = true,
  max_budget_usd = true,
  deadline_ms = true,
}

-- Options past scripts pass that only describe the call: they are logged, never sent.
local METADATA_OPTIONS = {
  label = true,
  phase = true,
}

-- Options of Claude Code scripts this library cannot honour.
local UNSUPPORTED_OPTIONS = {
  agentType = true,
  isolation = true,
}

local phase_index = 0
local phase_title = "start"
local sequence = 0
local collecting = false
local log_lines = {}

local function logs_copy()
  local copy = {}
  for index, line in ipairs(log_lines) do
    copy[index] = line
  end
  return copy
end

-- Ends the run as failed, with the code, the message, the log and the phase in the record. It never returns.
local function end_run(code, message, extra)
  local failure = extra or {}
  failure.code = code
  failure.message = message
  failure.retryable = false
  failure.logs = logs_copy()
  failure.phase = phase_title
  return workflow.fail(json.encode(failure))
end

local function refuse(code, message)
  return end_run(code, message)
end

local function check_options(opts)
  if opts == nil then
    return {}
  end
  if type(opts) ~= "table" then
    refuse("invalid_options", "agent options must be a table")
  end
  for key in pairs(opts) do
    if UNSUPPORTED_OPTIONS[key] then
      refuse("unsupported_option", "agent option " .. tostring(key) .. " is not supported by the workflow library")
    end
    if not AGENT_OPTIONS[key] and not METADATA_OPTIONS[key] then
      refuse("invalid_options", "agent option " .. tostring(key) ..
        " is not one of model, effort, tools, system, schema, max_budget_usd, deadline_ms, label, phase")
    end
  end
  for key in pairs(METADATA_OPTIONS) do
    if opts[key] ~= nil and type(opts[key]) ~= "string" then
      refuse("invalid_options", "agent option " .. key .. " must be a string")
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
  return request, opts
end

-- One attempt per call: the engine's retry policy stays at a single attempt, and the attempt ends with the deadline.
local function call_options(request)
  return {
    attempt_timeout_ms = request.deadline_ms + ATTEMPT_MARGIN_MS,
    retry = { max_attempts = 1 },
  }
end

-- The error an activity failed with, as a table.
local function decode_cause(error_json)
  local ok, cause = pcall(json.decode, error_json)
  if ok and type(cause) == "table" then
    return cause
  end
  return { code = "agent_call_failed", message = tostring(error_json) }
end

local function failure_code(cause)
  if type(cause.code) == "string" and cause.code ~= "" then
    return cause.code
  end
  return "agent_call_failed"
end

-- Logs the label and phase an author gave a call, when it gave any.
local function log_metadata(key, opts)
  if opts.label ~= nil or opts.phase ~= nil then
    local line = "call " .. key
    if opts.label ~= nil then
      line = line .. ": " .. opts.label
    end
    if opts.phase ~= nil then
      line = line .. " (" .. opts.phase .. ")"
    end
    wf.log(line)
  end
end

-- Makes one centurion.agent@1 call under @p key. It returns the answer (the structured object when the request had a
-- schema, the text otherwise) when the outcome is `completed`, and nil and the reply for any other outcome. An activity
-- that failed ends the run. The key must be unique in the run.
local function call_agent(key, request)
  local body, error_json = workflow.try_activity(key, wf.AGENT_ACTIVITY, json.encode(request), call_options(request))
  if body == nil then
    local cause = decode_cause(error_json)
    end_run(failure_code(cause), "agent call " .. key .. " failed: " .. tostring(cause.message), { key = key, cause = cause })
  end
  local reply = json.decode(body)
  if reply.outcome ~= "completed" then
    return nil, reply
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
  return logs_copy()
end

-- Ends the run as failed with a code of the bundle's own, and the message, the log and the phase in the record.
function wf.fail(code, message)
  if type(code) ~= "string" or code == "" then
    code = "workflow_failed"
  end
  return end_run(code, type(message) == "string" and message or code)
end

-- One agent call. Returns the answer, or the structured object when `opts.schema` is given, when the outcome is
-- `completed`. For any other outcome it returns nil and the reply, whose `outcome` and `reason` say why. An activity
-- that failed ends the run. Not allowed inside a parallel thunk, which only describes its call.
-- @param opts model, effort, tools, system, schema, max_budget_usd, deadline_ms; label and phase are logged, not sent.
function wf.agent(prompt, opts)
  if collecting then
    refuse("agent_in_thunk", "agent() cannot run inside a parallel thunk: return the prompt and options instead")
  end
  local request, checked = request_for(prompt, opts)
  sequence = sequence + 1
  local key = "phase-" .. phase_index .. ".agent-" .. sequence
  log_metadata(key, checked)
  return call_agent(key, request)
end

-- The body of a child run: one centurion.agent@1 call whose request is the child's input. It completes with
-- {outcome, value, cost_usd, reason}: any agent outcome is a value, and `value` is set only when it completed. It fails
-- only when the activity failed, with that failure's code. The bundle named by wf.CHILD_BUNDLE calls this from its
-- main.lua.
function wf.run_child()
  local request = json.decode(workflow.input())
  local body, error_json = workflow.try_activity("call", wf.AGENT_ACTIVITY, json.encode(request), call_options(request))
  if body == nil then
    local cause = decode_cause(error_json)
    return workflow.fail(json.encode({
      code = failure_code(cause),
      message = "agent call failed: " .. tostring(cause.message),
      retryable = false,
      cause = cause,
    }))
  end
  local reply = json.decode(body)
  local value = nil
  if reply.outcome == "completed" then
    value = reply.answer
    if request.schema ~= nil then
      value = reply.structured
    end
  end
  return workflow.complete(json.encode({
    outcome = reply.outcome,
    value = value,
    cost_usd = reply.cost_usd,
    reason = reply.reason,
  }))
end

-- Runs each thunk and returns their results, in order, once every call has finished. A thunk is a function that
-- returns the prompt and, optionally, the options of one agent call; it runs in this run and must not call wf.agent.
-- Each call is a child run of wf.CHILD_BUNDLE, with the grant narrowed to agent.run (ADR-0030 section 2). The group
-- waits for all of them (collect_all).
--
-- Returns `results, failures`. `results.n` is the number of thunks and a slot is nil when that call's outcome was not
-- `completed`, so read it with `for i = 1, results.n`. `failures` lists {index, outcome, reason} for those calls. A child
-- that did not complete (failed, refused, cancelled, nondeterministic) is an infrastructure failure: the run ends with
-- parallel_child_failed, naming the item, its status and its error.
--
-- Every child shares the root run's one worktree, so parallel calls are for read-only tools or for writes to disjoint
-- paths. Each item is one attempt of the tree's 16.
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
    return { n = 0 }, {}
  end

  local items = {}
  local checked = {}
  collecting = true
  for index = 1, count do
    local thunk = thunks[index]
    if type(thunk) ~= "function" then
      collecting = false
      refuse("invalid_thunks", "parallel item " .. index .. " is not a function")
    end
    -- A thunk that raises must not leave the guard set: reset it, then raise the same error.
    local ok, prompt, options = pcall(thunk)
    if not ok then
      collecting = false
      error(prompt, 0)
    end
    local request, options_checked = request_for(prompt, options)
    items[index] = { key = "item-" .. index, input = json.encode(request) }
    checked[index] = options_checked
  end
  collecting = false

  sequence = sequence + 1
  local group = "phase-" .. phase_index .. ".parallel-" .. sequence
  for index = 1, count do
    log_metadata(group .. ".item-" .. index, checked[index])
  end
  workflow.children(group, {
    workflow = wf.CHILD_BUNDLE,
    items = items,
    concurrency = concurrency,
    on_failure = "collect_all",
    grants = { "agent.run" },
  })

  local results = { n = count }
  local failures = {}
  for index = 1, count do
    local status, body = workflow.child_result(group, "item-" .. index)
    if status ~= "completed" then
      local ok, decoded = pcall(json.decode, body)
      end_run("parallel_child_failed", "parallel item " .. index .. " ended as " .. tostring(status), {
        group = group,
        item = index,
        status = status,
        error = ok and decoded or body,
      })
    end
    local reply = json.decode(body)
    if reply.outcome == "completed" then
      results[index] = reply.value
    else
      failures[#failures + 1] = { index = index, outcome = reply.outcome, reason = reply.reason }
    end
  end
  return results, failures
end

-- The values of a parallel's results that are not nil, in order.
function wf.compact(results)
  local values = {}
  for index = 1, results.n or #results do
    if results[index] ~= nil then
      values[#values + 1] = results[index]
    end
  end
  return values
end

-- The value a bundle completes with: the result and the log, so the record shows what the run decided and why.
function wf.finish(value)
  return workflow.complete(json.encode({ result = value, logs = wf.logs(), phase = phase_title }))
end

return wf
