-- centurion.commit@1, a Lua activity over `process.exec`: commits the run's worktree once, under a
-- step key, and says which commit it made. The input is data, never argv. Every git call runs with hooks, the file-system
-- monitor, signing and the user's global excludes and attributes files off, with Centurion's own identity and without -s.
-- It never fetches, pushes or touches a remote.
--
-- The calls, in order: look the step's trailer up (a commit that carries it is the answer), read the current branch,
-- switch to the branch if it is not the current one, stage everything, refuse what a gate could not have shown (a type
-- change, a path a gate cannot name, more than LISTED_PATHS paths changed since the base, a path an earlier commit since the
-- base changed that the net diff would no longer name), see whether anything is staged, commit, read HEAD.
-- Every call but the commit is read fresh and may repeat. The commit is a `once` call: if its outcome is unclear after a
-- failure the activity parks and a person decides.

local GIT = "git"
local CONFIG = {
  "-c", "core.hooksPath=/dev/null",
  "-c", "core.fsmonitor=false",
  -- The snapshot a gate shows reads without the user's excludes and attributes; so does the commit.
  "-c", "core.excludesFile=/dev/null",
  "-c", "core.attributesFile=/dev/null",
  "-c", "commit.gpgsign=false",
  "-c", "user.name=Centurion",
  "-c", "user.email=centurion@centurion.invalid",
}
local TRAILER = "Centurion-Step"
local MESSAGE_MAX = 16 * 1024
local STEP_KEY_MAX = 160
local BRANCH_MAX = 128
local LOG_LIMIT = "1000"
-- What a gate names: a gate that lists a branch's changed paths by name can show at most LISTED_PATHS paths
-- of at most LISTED_PATH_BYTES bytes each. More, or a longer path, cannot be shown whole, so it is not staged.
local LISTED_PATHS = 64
local LISTED_PATH_BYTES = 100

local function refuse(code, message)
  error({ code = code, message = message, retryable = false }, 0)
end

-- A message that is a person's or an agent's text. It may not carry a trailer of its own named like the step trailer: the
-- lookup below trusts that trailer to come from this activity alone.
local function check_message(message)
  if type(message) ~= "string" or regex.find(message, [[\S]]) == nil or #message > MESSAGE_MAX then
    refuse("invalid_input", "message must be a non-empty string of at most " .. MESSAGE_MAX .. " bytes")
  end
  if regex.find(message, [[\x00]]) then
    refuse("invalid_input", "message must not contain a NUL byte")
  end
  if regex.find(message, [[(?im)^[ \t]*centurion-step[ \t]*:]]) then
    refuse("invalid_input", "message must not carry a " .. TRAILER .. " trailer")
  end
end

local function check_step_key(key)
  if type(key) ~= "string" or #key < 1 or #key > STEP_KEY_MAX or regex.find(key, [[^[A-Za-z0-9._/-]+$]]) == nil then
    refuse("invalid_input", "step_key must be 1 to " .. STEP_KEY_MAX .. " characters of A-Z, a-z, 0-9, '.', '_', '/' and '-'")
  end
end

-- A conservative branch name: git would accept more, and a leading '-' or an '@' has no place here.
local function check_branch(branch)
  if type(branch) ~= "string" or #branch < 1 or #branch > BRANCH_MAX
    or regex.find(branch, [[^[A-Za-z0-9][A-Za-z0-9._/-]*$]]) == nil
    or regex.find(branch, [[\.\.|//|/$|\.lock$|/\.|\.$]]) then
    refuse("invalid_input", "branch must be a plain branch name of at most " .. BRANCH_MAX .. " characters")
  end
end

for key in pairs(input) do
  if key ~= "message" and key ~= "step_key" and key ~= "branch" and key ~= "base" then
    refuse("invalid_input", "unknown input key " .. tostring(key))
  end
end
check_message(input.message)
check_step_key(input.step_key)
if input.branch ~= nil then
  check_branch(input.branch)
end
-- The commit the changed paths are counted from: the base of the worktree, as a gate's snapshot names it (the spec commit and
-- the build's commits all pass it). Without it the paths are counted from HEAD, which is the same set only for the first
-- commit of a worktree, and a path an earlier commit changed is not checked.
if input.base ~= nil and (type(input.base) ~= "string" or regex.find(input.base, [[^[0-9a-f]{40}$]]) == nil) then
  refuse("invalid_input", "base must be a 40-digit lowercase hex commit")
end

-- One git call through process.exec. `rule` is the call's capability.call options.
local function git(args, rule, stdin)
  local argv = { GIT }
  for _, word in ipairs(CONFIG) do
    argv[#argv + 1] = word
  end
  for _, word in ipairs(args) do
    argv[#argv + 1] = word
  end
  local request = { argv = argv }
  if stdin ~= nil then
    request.stdin = stdin
  end
  local ok, result = pcall(capability.call, "process.exec", request, rule)
  if not ok then
    -- A cancelled call may or may not have run. The failure is marked retryable, so the step is tried again: a read
    -- repeats, and the step looks its trailer up before anything else, so a commit that was made is returned. Without
    -- one it commits again when the log holds the cancelled call as failed, as after a stop or a timeout. When the log
    -- holds it as unsettled, as after a lost lease, the commit is unclear and parks.
    if type(result) == "table" and result.code == "cancelled" then
      result = { code = result.code, message = result.message, retryable = true }
    end
    error(result, 0)
  end
  return result
end

local function read(args)
  return git(args, { again = true, fresh = true })
end

local function succeeded(result)
  return result.exit_status == 0 and not result.timed_out
end

local function fail_git(what, result)
  local text = result.stderr.text
  if #text > 400 then
    text = string.sub(text, 1, 400)
  end
  refuse("git_failed", "git " .. what .. " failed" .. (text ~= "" and (": " .. text) or ""))
end

local function trim(text)
  local stripped = regex.gsub(text, [[^\s+|\s+$]], "")
  return stripped
end

local function head()
  local result = read({ "rev-parse", "--verify", "HEAD" })
  if not succeeded(result) then
    fail_git("rev-parse HEAD", result)
  end
  return trim(result.stdout.text)
end

local function current_branch()
  local result = read({ "symbolic-ref", "-q", "--short", "HEAD" })
  if succeeded(result) then
    return trim(result.stdout.text)
  end
  if result.exit_status == 1 then
    return nil -- a detached HEAD
  end
  fail_git("symbolic-ref", result)
end

local step_key = input.step_key

-- 1. A commit that already carries this step's trailer is the answer: the step ran before, and its result is the same.
-- process.exec writes control characters as text, so the log uses lines: "C <hash>", then the commit's trailer values, each
-- unfolded onto one line. A value cannot span lines, and a step key has no space, so a value never passes for a "C" line.
do
  local result = read({
    "log", "-n", LOG_LIMIT,
    "--format=C %H%n%(trailers:key=" .. TRAILER .. ",valueonly,unfold)",
  })
  if not succeeded(result) then
    fail_git("log", result)
  end
  local commit = nil
  for line in regex.gmatch(result.stdout.text, [[([^\n]*)\n]]) do
    local hash = regex.match(line, [[^C ([0-9a-f]{40,64})$]])
    if hash then
      commit = hash
    elseif commit ~= nil and line == step_key then
      return { step_key = step_key, commit = commit, branch = current_branch() or json.null, created = true }
    end
  end
end

-- 2. Switch to the branch. Being on it already counts as done; a branch that exists elsewhere is refused.
local branch = current_branch()
if input.branch ~= nil and branch ~= input.branch then
  local exists = read({ "show-ref", "--verify", "--quiet", "refs/heads/" .. input.branch })
  if succeeded(exists) then
    refuse("branch_exists", "branch " .. input.branch .. " exists and is not the worktree's HEAD")
  end
  local switched = git({ "switch", "-c", input.branch }, { again = true, fresh = true })
  if not succeeded(switched) then
    fail_git("switch", switched)
  end
  branch = input.branch
end

-- 3. Stage everything the worktree holds, and see whether that is anything.
local staged = read({ "add", "-A" })
if not succeeded(staged) then
  fail_git("add", staged)
end

-- What is staged must be what a gate showed: a person approving a gate sees every changed path by name, at most LISTED_PATHS
-- of at most LISTED_PATH_BYTES bytes. Refuse a type change (a link made a file or a file made a link: the agent's tools may
-- not have meant it, and a link's content is its target) and a set the gate would not name whole, and leave nothing staged.
-- The activity cannot read the gate's snapshot, so it checks the staged set against the limits the gate has.
local function unstage_and_refuse(code, message)
  read({ "reset", "-q" })
  refuse(code, message)
end

local typed = read({ "diff", "--cached", "--no-renames", "--name-only", "--diff-filter=T" })
if not succeeded(typed) then
  fail_git("diff", typed)
end
if typed.stdout.text ~= "" then
  unstage_and_refuse("type_change", "a tracked path changed type (a symlink became a file or the reverse): " ..
    string.sub(typed.stdout.text, 1, 200))
end
-- The paths changed since the base (or HEAD), named as a gate names them: git's own names, quoted only when a character needs
-- it (a control character, a quote or a backslash), which a gate text would not show as it is.
local listed_args = { "-c", "core.quotePath=false", "diff", "--cached", "--no-renames", "--name-only" }
if input.base ~= nil then
  listed_args[#listed_args + 1] = input.base
end
local listed = read(listed_args)
if not succeeded(listed) then
  fail_git("diff", listed)
end
if listed.stdout.truncated then
  unstage_and_refuse("too_many_paths", "more than " .. LISTED_PATHS .. " changed paths: a gate lists at most that many")
end
local count = 0
for name in regex.gmatch(listed.stdout.text, [[([^\n]+)\n]]) do
  count = count + 1
  if #name > LISTED_PATH_BYTES or string.byte(name, 1) == 34 then
    unstage_and_refuse("path_not_listable", "a changed path is longer than " .. LISTED_PATH_BYTES ..
      " bytes or holds a character a gate shows differently: a gate could not name it: " .. string.sub(name, 1, 120))
  end
end
if count > LISTED_PATHS then
  unstage_and_refuse("too_many_paths", "more than " .. LISTED_PATHS .. " changed paths" ..
    (input.base ~= nil and " since the base" or "") .. ": a gate lists at most that many")
end

-- The pull request's list is the net diff since the base, and the branch holds every commit since it. A path an earlier commit
-- touched that the net diff no longer names (deleted, or returned to its base content) would be in the history the person
-- pushes and in no gate and no pull request text, so a commit after which that is the case is refused. With this check the net
-- diff the gates list is the union of the paths the commits touched, and the count above is a count of that union.
if input.base ~= nil then
  local net = {}
  for name in regex.gmatch(listed.stdout.text, [[([^\n]+)\n]]) do
    net[name] = true
  end
  local function refuse_dropped(args, what)
    local result = read(args)
    if not succeeded(result) then
      fail_git(what, result)
    end
    if result.stdout.truncated then
      unstage_and_refuse("too_many_paths", "the paths changed since the base do not fit one read: a gate lists at most " ..
        LISTED_PATHS)
    end
    for name in regex.gmatch(result.stdout.text, [[([^\n]+)\n]]) do
      if not net[name] then
        unstage_and_refuse("path_dropped", "this commit would remove or revert " .. string.sub(name, 1, 120) ..
          ", which a commit since the base changed: it would stay in the branch's history and no gate or pull request text " ..
          "would name it")
      end
    end
  end
  refuse_dropped({ "-c", "core.quotePath=false", "log", "--no-renames", "--name-only", "--format=", input.base .. "..HEAD" },
    "log")
  refuse_dropped({ "-c", "core.quotePath=false", "diff", "--cached", "--no-renames", "--name-only", "HEAD" }, "diff")
end

local diff = read({ "diff", "--cached", "--quiet", "--exit-code" })
if succeeded(diff) then
  return { step_key = step_key, commit = head(), branch = branch or json.null, created = false }
elseif diff.exit_status ~= 1 or diff.timed_out then
  fail_git("diff", diff)
end

-- 4. The commit: once, from the message on stdin, with the step trailer and no sign-off.
local committed = git({
  "commit", "--no-verify", "--no-gpg-sign", "-q", "-F", "-", "--trailer", TRAILER .. "=" .. step_key,
}, { once = true }, input.message)
if not succeeded(committed) then
  fail_git("commit", committed)
end
return { step_key = step_key, commit = head(), branch = branch or json.null, created = true }
