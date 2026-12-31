-- centurion.check@1, a Lua activity over `process.exec`: runs one granted command in the run's
-- worktree and says whether it passed. A failing command is a value, `passed = false`; only a call that could not run
-- raises. It passes `again = true`, so every program in the grant is declared safe to repeat.
--
-- With `remove_new_files = true` it also keeps what the command writes out of the worktree's changes: it lists
-- the untracked paths git does not ignore before and after the command, removes the ones that appeared, and names them in
-- `removed`. Nothing else runs in that window, so a path that appeared is the command's. A tracked file the command changed
-- and an ignored file it wrote are left alone. The listing and the removal run git through the same grant, with hooks,
-- the file-system monitor and the user's global excludes and attributes off, as `centurion.commit@1` runs it; the grant
-- must hold a program named `git`. `hold_folder` goes to the git calls too.

local GIT_CONFIG = {
  "-c", "core.hooksPath=/dev/null",
  "-c", "core.fsmonitor=false",
  -- The snapshot a gate shows reads without the user's excludes and attributes, and so does the commit: so does this.
  "-c", "core.excludesFile=/dev/null",
  "-c", "core.attributesFile=/dev/null",
  -- Paths as they are, one per line: only a newline, tab, quote or backslash is still quoted.
  "-c", "core.quotePath=false",
}
-- Paths removed by one git call: well inside process.exec's 256 arguments.
local REMOVE_BATCH = 64

local function refuse(code, message)
  error({ code = code, message = message, retryable = false }, 0)
end

local request = {}
for key, value in pairs(input) do
  request[key] = value
end

local name = request.name
request.name = nil
if name == nil then
  name = json.null
elseif type(name) ~= "string" or #name > 128 then
  refuse("invalid_input", "name must be a string of at most 128 bytes")
end

local remove_new_files = request.remove_new_files
request.remove_new_files = nil
if remove_new_files ~= nil and type(remove_new_files) ~= "boolean" then
  refuse("invalid_input", "remove_new_files must be a boolean")
end

local function exec(call_request)
  local ok, result = pcall(capability.call, "process.exec", call_request, { again = true })
  if not ok then
    -- A cancelled call may have run; this activity's declaration makes repeating it safe.
    if type(result) == "table" and result.code == "cancelled" then
      result = { code = result.code, message = result.message, retryable = true }
    end
    error(result, 0)
  end
  return result
end

-- One git call in the command's directory.
local function git(args)
  local argv = { "git" }
  for _, word in ipairs(GIT_CONFIG) do
    argv[#argv + 1] = word
  end
  for _, word in ipairs(args) do
    argv[#argv + 1] = word
  end
  -- A held git call may wait for the folder, at most as long as the call itself may take.
  local result = exec({
    argv = argv,
    cwd = request.cwd,
    hold_folder = request.hold_folder,
    deadline_ms = request.hold_folder and request.deadline_ms or nil,
  })
  if result.exit_status ~= 0 or result.timed_out then
    local text = result.stderr.text
    if #text > 400 then
      text = string.sub(text, 1, 400)
    end
    refuse("git_failed", "git " .. args[1] .. " failed" .. (text ~= "" and (": " .. text) or ""))
  end
  return result
end

-- The untracked paths git does not ignore, as a set: one per line, as git prints them with quotePath off. A path with a
-- character git still quotes (a newline, tab, quote or backslash) is kept in its quoted form: it is never removed, and a new
-- one raises. A listing cut short cannot say what the command wrote, so it raises too.
local function untracked()
  local result = git({ "ls-files", "--others", "--exclude-standard" })
  if result.stdout.truncated or result.stdout.lossy then
    refuse("untracked_unreadable", "the untracked paths do not fit one read of " .. result.stdout.bytes .. " bytes")
  end
  local paths = {}
  for line in regex.gmatch(result.stdout.text, [[[^\n]+]]) do
    paths[line] = true
  end
  return paths
end

local before = remove_new_files and untracked() or nil
local result = exec(request)

local output = {
  name = name,
  passed = result.exit_status == 0 and not result.timed_out,
  exit_status = result.exit_status,
  signal = result.signal,
  timed_out = result.timed_out,
  stdout = result.stdout,
  stderr = result.stderr,
}

if remove_new_files then
  local removed = {}
  for path in pairs(untracked()) do
    if not before[path] then
      if string.sub(path, 1, 1) == '"' then
        refuse("untracked_unreadable", "the command wrote a path git quotes, which this check does not remove")
      end
      removed[#removed + 1] = path
    end
  end
  table.sort(removed)
  for first = 1, #removed, REMOVE_BATCH do
    local args = { "clean", "-f", "-q", "--" }
    for index = first, math.min(first + REMOVE_BATCH - 1, #removed) do
      -- Literal pathspecs: a path is a name, never a pattern.
      args[#args + 1] = ":(literal)" .. removed[index]
    end
    git(args)
  end
  output.removed = json.array(removed)
end

return output
