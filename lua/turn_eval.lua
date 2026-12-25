-- The eval of the model call, `centurion.turn@1`: a target that names the registered activity
-- instead of a sibling file, because the turn's Lua is owned by the host. Each case is one turn's input, with Claude Code
-- cases and Codex cases, and the checks read the turn's result: its outcome, stop reason, answer and the call's metrics.
-- The cases are written for a real model: a plain question, a choice among values the schema lists, and a request to use a
-- tool. The checks test structure (the choice is one the schema allows, the tool and its input are well formed) and a fact
-- (the sky is blue), never exact wording. Replies that only a fake can produce on demand, such as an empty reply or a vendor
-- that runs a shell of its own, are tested in the C++ suite (src/capabilities/turn.t.cpp, src/cmds/centurion/tool_loop.t.cpp), not here.
--
-- Run it replayed (no login, no key, no network), from the repository root:
--   centurion eval ./lua
-- It answers every turn from testdata/turn_eval/recordings.jsonl.
--
-- REAL RECORDINGS. testdata/turn_eval/recordings.jsonl was written by an observed live run on 2026-12-15
-- (`centurion eval --live --update --max-usd 3`): Claude Code (claude-sonnet-5-5) and
-- Codex answered all six cases, and all six passed. The fake `claude` and `codex` (src/host/testdata/fake-claude and
-- fake-codex) still answer the same turns by their wording, for the C++ tests that run them live against the fakes.

local wf = require("centurion.workflow")

local function user(text)
  return { { role = "user", content = { { type = "text", text = text } } } }
end

-- The values the answer may take: a check tests the model's choice against this list, and the schema asks for it.
local COLOURS = { "blue", "red", "green", "yellow", "grey" }
local COLOUR = {
  type = "object",
  required = json.array({ "colour" }),
  additionalProperties = false,
  properties = { colour = { type = "string", enum = json.array(COLOURS) } },
}

local READ_FILE = {
  name = wf.tools.read_file.name,
  description = wf.tools.read_file.description,
  input_schema = wf.tools.read_file.input_schema,
}

-- A case's input is the turn's input. Claude needs a dollar budget per call; Codex has none and is bounded by the grant's
-- token ceiling.
local function claude(messages, extra)
  local input = {
    vendor = "claude", model = "sonnet", effort = "low", messages = messages,
    max_budget_usd = 0.2, deadline_ms = 60000,
  }
  for key, value in pairs(extra or {}) do
    input[key] = value
  end
  return input
end

local function codex(messages, extra)
  local input = {
    vendor = "codex", model = "gpt-6.2-astra", effort = "low", messages = messages, deadline_ms = 60000,
  }
  for key, value in pairs(extra or {}) do
    input[key] = value
  end
  return input
end

local HELLO = "Reply with the single word: hello"
local SKY = "What colour is the sky on a clear day? Answer with one of the colours the schema lists."
local READ = "Use the read_file tool to read README.md, then report what it says."

local function block_of(output)
  return output.content and output.content[1]
end

local function contains(text, needle)
  for at = 1, #text - #needle + 1 do
    if string.sub(text, at, at + #needle - 1) == needle then
      return true
    end
  end
  return false
end

return {
  target = { activity = wf.TURN_ACTIVITY },
  grants = {
    {
      capability = "turn.call",
      limits = {
        vendors = { "claude", "codex" },
        models = { claude = { "sonnet" }, codex = { "gpt-6.2-astra" } },
        efforts = { claude = { "low" }, codex = { "low" } },
        max_budget_usd = 0.5,
        max_deadline_ms = 300000,
        max_run_tokens = { codex = 200000 },
      },
    },
  },
  cases = {
    { name = "claude-text", input = claude(user(HELLO)), expect = { kind = "text", stop_reason = "end_turn" } },
    {
      name = "claude-structured",
      input = claude(user(SKY), { response_schema = COLOUR }),
      expect = { kind = "colour", stop_reason = "end_turn", colour = "blue" },
    },
    {
      name = "claude-asks-for-a-tool",
      input = claude(user(READ), { tools = json.array({ READ_FILE }) }),
      expect = { kind = "tool", stop_reason = "tool_use", tool = "read_file", path = "README.md" },
    },
    { name = "codex-text", input = codex(user(HELLO)), expect = { kind = "text", stop_reason = "end_turn" } },
    {
      name = "codex-structured",
      input = codex(user(SKY), { response_schema = COLOUR }),
      expect = { kind = "colour", stop_reason = "end_turn", colour = "blue" },
    },
    {
      name = "codex-asks-for-a-tool",
      input = codex(user(READ), { tools = json.array({ READ_FILE }) }),
      expect = { kind = "tool", stop_reason = "tool_use", tool = "read_file", path = "README.md" },
    },
  },
  checks = {
    -- Every case is a turn that completes; a failure to is a value the workflow would decide on.
    completed = function(case, output)
      return output.outcome == "completed", "the turn ended " .. tostring(output.outcome)
    end,
    -- The stop reason says whether the model answered or asked for a tool.
    stop_reason = function(case, output)
      return output.stop_reason == case.expect.stop_reason, "the stop reason was " .. tostring(output.stop_reason)
    end,
    -- The reply has the shape the case asked for: some text, a choice the schema allows, or a well-formed tool call.
    well_formed = function(case, output)
      local block = block_of(output)
      if case.expect.kind == "text" then
        local ok = block ~= nil and block.type == "text" and type(block.text) == "string" and #block.text > 0
        return ok, ok and "the reply is text" or "the reply has no text"
      end
      if case.expect.kind == "colour" then
        local got = output.structured and output.structured.colour
        for _, allowed in ipairs(COLOURS) do
          if got == allowed then
            return true, "the choice " .. got .. " is one the schema allows"
          end
        end
        return false, "the choice " .. tostring(got) .. " is not one the schema allows"
      end
      local ok = block ~= nil and block.type == "tool_use" and block.name == case.expect.tool and type(block.input) == "table"
        and block.input.path == case.expect.path
      return ok, ok and "the call names " .. case.expect.tool .. " and README.md" or "the tool call is not the one asked for"
    end,
    -- What the reply says: hello, or the sky's colour.
    says = function(case, output)
      local block = block_of(output)
      if case.expect.kind == "text" then
        local text = block and block.text or ""
        return contains(string.lower(text), "hello"), "the text was " .. text
      end
      if case.expect.kind == "colour" then
        local got = output.structured and output.structured.colour
        return got == case.expect.colour, "the sky was " .. tostring(got)
      end
      return true
    end,
  },
  scorers = {
    -- One call is metered, by the vendor the case named; Codex reports tokens and no price, so its cost is
    -- an estimate from the list prices, nothing for a subscription, or null (recordings made before the
    -- estimate say `tokens_only`).
    metered = function(case, output)
      local call = output.model_calls and output.model_calls[1]
      if call == nil or call.vendor ~= case.input.vendor then
        return 0.0, "no call for " .. case.input.vendor
      end
      if call.vendor == "codex" and call.billing == "cli_reported" then
        return 0.0, "codex was priced by its CLI"
      end
      return 1.0, "the call was metered by " .. call.vendor
    end,
  },
  thresholds = { metered = 1.0 },
}
