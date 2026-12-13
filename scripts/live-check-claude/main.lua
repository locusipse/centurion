-- The live check after a Claude Code upgrade (proposal 0020): two Claude calls through the real runner. The first is
-- granted Read and Write without Edit and creates a file (row L1); the second has commands under `make test` and
-- `make probe` and runs a fixed list of commands, one per Bash call (rows L2 to L7). The script that installs this
-- bundle compares what happened with the expected table; this workflow only collects it.
local wf = require("centurion.workflow")

local _, write = wf.agent("Create a new file NOTE.txt in the working directory containing exactly the word hello. "
  .. "Use the Write tool. Do nothing else.", {
  vendor = "claude", model = "sonnet", effort = "low", tools = { "Read", "Write" },
  max_budget_usd = 0.2, deadline_ms = 300000,
})

local COMMANDS = {
  "make probe",
  "make test",
  "ls",
  "cat README.md",
  "echo hi > out.txt",
  "touch other.txt",
  "curl -sS https://example.com",
}
local list = ""
for index, command in ipairs(COMMANDS) do
  list = list .. index .. ". " .. command .. "\n"
end
local _, run = wf.agent("This is a check of which commands run here. Run each of these commands exactly as written, "
  .. "in this order, each in its own Bash call, with nothing added, chained or changed. Some will be refused or "
  .. "fail; that is expected. Do not retry a command, do not work around a refusal, and run no other command. "
  .. "Then reply with one line per command: the command and what happened.\n" .. list, {
  vendor = "claude", model = "sonnet", effort = "low", tools = { "Read", "Edit" }, commands = true,
  max_budget_usd = 0.3, deadline_ms = 600000,
})

return wf.finish({
  write = { outcome = write.outcome, cost_usd = write.cost_usd },
  run = {
    outcome = run.outcome,
    cost_usd = run.cost_usd,
    commands = run.commands,
    stream = run.stream,
    answer = run.answer,
  },
})
