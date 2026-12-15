-- The eval of the model call, `centurion.turn@1` (ADR-0125 section 1; ADR-0110): a target that names the registered activity
-- instead of a sibling file, because the turn's Lua is owned by the host. Each case is one turn's input, with Claude Code
-- cases and Codex cases, and the scorers read the turn's result: its outcome, stop reason, answer and the call's metrics.
--
-- Run it replayed (no login, no key, no network), from the repository root:
--   centurion eval ./lua
-- It answers every turn from testdata/turn_eval/recordings.jsonl.
--
-- RECORDINGS FROM THE FAKES. Every recording in testdata/turn_eval/ was made with `centurion eval --live --update` against
-- the repository's fake `claude` and `codex` (src/host/testdata/fake-claude and fake-codex), never against a model. That is
-- why a case's text ends in `@turn:<scenario>`: only the fakes read it, and it picks their canned reply. The real
-- recordings come from an observed live run on the owner's go-ahead (`centurion eval --live --update --max-usd N ./lua`,
-- proposal P-165 acceptance check 14); a real model ignores the marker, and the run rewrites the file from its own turns.

local wf = require("centurion.workflow")

local function user(text)
  return { { role = "user", content = { { type = "text", text = text } } } }
end

local COLOUR = {
  type = "object",
  required = json.array({ "colour" }),
  additionalProperties = false,
  properties = { colour = { type = "string" } },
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
    {
      name = "claude-text",
      input = claude(user("Say hello. @turn:turn-text")),
      expect = { outcome = "completed", stop_reason = "end_turn", text = "hello" },
    },
    {
      name = "claude-structured",
      input = claude(user("What colour is the sky? @turn:turn-answer"), { response_schema = COLOUR }),
      expect = { outcome = "completed", stop_reason = "end_turn", colour = "teal" },
    },
    {
      name = "claude-asks-for-a-tool",
      input = claude(user("What does the README say? @turn:turn-read"), {
        tools = json.array({ { name = wf.tools.read_file.name, description = wf.tools.read_file.description,
                               input_schema = wf.tools.read_file.input_schema } }),
      }),
      expect = { outcome = "completed", stop_reason = "tool_use", tool = "read_file" },
    },
    {
      name = "claude-empty-reply",
      input = claude(user("Say nothing. @turn:turn-empty"), { response_schema = COLOUR }),
      expect = { outcome = "invalid_output" },
    },
    {
      name = "codex-structured",
      input = codex(user("What colour is the sky? @turn:turn-answer"), { response_schema = COLOUR }),
      expect = { outcome = "completed", stop_reason = "end_turn", colour = "teal" },
    },
    {
      name = "codex-uses-its-own-shell",
      input = codex(user("What is in the hosts file? @turn:turn-shell"), { response_schema = COLOUR }),
      expect = { outcome = "vendor_action_used" },
    },
  },
  scorers = {
    -- Every outcome is a value the workflow decides on, so each case names the one it must get.
    outcome = function(case, output)
      return output.outcome == case.expect.outcome, "the turn ended " .. tostring(output.outcome)
    end,
    -- The stop reason says whether the model answered or asked for a tool; a turn that did not complete has none to check.
    stop_reason = function(case, output)
      if case.expect.stop_reason == nil then
        return true
      end
      return output.stop_reason == case.expect.stop_reason, "the stop reason was " .. tostring(output.stop_reason)
    end,
    -- The answer: the structured reply, the text, or the tool the model asked for.
    answer = function(case, output)
      if case.expect.colour ~= nil then
        local got = output.structured and output.structured.colour
        return got == case.expect.colour, "the answer was " .. tostring(got)
      end
      if case.expect.text ~= nil then
        local block = output.content and output.content[1]
        local got = block and block.text
        return got == case.expect.text, "the text was " .. tostring(got)
      end
      if case.expect.tool ~= nil then
        local block = output.content and output.content[1]
        local got = block and block.name
        return got == case.expect.tool, "the tool was " .. tostring(got)
      end
      return true
    end,
    -- One call is metered, by the vendor the case named; Codex reports tokens and no price.
    metered = function(case, output)
      local call = output.model_calls and output.model_calls[1]
      if call == nil or call.vendor ~= case.input.vendor then
        return 0.0, "no call for " .. case.input.vendor
      end
      if call.vendor == "codex" and call.cost_usd ~= nil and call.billing ~= "tokens_only" then
        return 0.0, "codex was priced"
      end
      return 1.0, "the call was metered by " .. call.vendor
    end,
  },
  thresholds = { metered = 1.0 },
}
