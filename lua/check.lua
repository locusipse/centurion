-- centurion.check@1, a Lua activity over `process.exec` (ADR-0087 section 1): runs one granted command in the run's
-- worktree and says whether it passed. A failing command is a value, `passed = false`; only a call that could not run
-- raises. It passes `again = true`, so every program in the grant is declared safe to repeat.

local request = {}
for key, value in pairs(input) do
  request[key] = value
end

local name = request.name
request.name = nil
if name == nil then
  name = json.null
elseif type(name) ~= "string" or #name > 128 then
  error({ code = "invalid_input", message = "name must be a string of at most 128 bytes", retryable = false }, 0)
end

local ok, result = pcall(capability.call, "process.exec", request, { again = true })
if not ok then
  -- A cancelled call may have run; this activity's declaration makes repeating it safe (ADR-0087 section 7).
  if type(result) == "table" and result.code == "cancelled" then
    result = { code = result.code, message = result.message, retryable = true }
  end
  error(result, 0)
end

return {
  name = name,
  passed = result.exit_status == 0 and not result.timed_out,
  exit_status = result.exit_status,
  signal = result.signal,
  timed_out = result.timed_out,
  stdout = result.stdout,
  stderr = result.stderr,
}
