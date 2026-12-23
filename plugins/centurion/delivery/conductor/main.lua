-- centurion-delivery-conductor@1: the root run of the delivery chain. It carries a change from a task
-- to a branch that a person can push, through the stage bundles, with a person at four gates.
--
--   1. spec      the spec stage writes the specification; wf.changes; the conductor records its first version in Centurion's store
--                (wf.spec_version);
--                the `spec` gate. Approve commits the specification (centurion.commit@1); reject ends the run (`spec_rejected`);
--                a person may also answer `revise` with a batch of comments on its lines (`centurion annotate`): the
--                revise stage answers each comment and edits the specification, the conductor records the new version with the
--                answers, and the gate is asked again, up to `max_revisions` times (the last gate is asked without the option).
--   2. plan      the plan stage returns a validated plan (a bad plan ends the run with `invalid_plan`); the conductor records
--                it in Centurion's store (centurion.store@1, `store_unavailable` or `record_conflict` when it cannot); the
--                `plan` gate shows a digest of at most 12 KiB, the run id and the revision, and the command that reads the
--                record (`centurion plan show`). Reject ends the run (`plan_rejected`).
--   3. a round   build (each step: edit, checks, step review, fix passes, commit), then the person's acceptance checks on the
--                whole tree, then the review (1 to 3 lenses), then the decide stage:
--                  done          every acceptance check passed and no finding blocks: the `pr` gate
--                  rework_build  another round builds one step that addresses the findings
--                  rework_plan   back to the plan stage and through the `plan` gate again
--                  escalate      the `escalate` gate; approve goes to the `pr` gate with the verdict `escalated`
--   4. pr        wf.changes, then the pull request text is recorded in Centurion's store and the `pr` gate presents the branch, its head and the text, and names `centurion pr show`. Approve completes
--                the run; reject ends it (`pr_rejected`). The workflow never fetches or pushes: a person pushes, unless the chain was
--                installed with `--publish-url`: then the gate shows the text the host rendered (wf.publish_prepare), only a person
--                who holds the action `publish` can approve it, and the approval pushes the approved head to the branch and opens a
--                draft pull request (wf.publish), which the result names as `pull_request`.
--
-- What the chain decides is recorded in Centurion's store too, not left in the stages' results: each round's review
-- after the review stage (the verdict the conductor synthesizes when a step failed and no review ran included), each round's
-- decision after the decide stage (an escalation before that stage records a decision with the action escalate, under the round
-- that did not complete) and the pull request text between rendering it and the `pr` gate. Each is one attempt of
-- `centurion.store@1` (delivery.RECORD_ATTEMPTS): a refusal of other content under a key ends the run `record_conflict` and any
-- other failure `store_unavailable`, as the plan's does. The results of the stages and this run's own result keep the same data,
-- which is history and a by-product: readers (`centurion pr show`, `centurion review show`) read the store.
--
-- The request comes before everything: the task, the specification path, the branch and the limits are recorded in Centurion's
-- store as the run's first attempt of `centurion.store@1`, with the same failure codes. The run's input keeps
-- the same data as history and a by-product.
--
-- Step 0 follows: one read of the repository's refs (a `workspace.changes` call with the branch, which needs no worktree)
-- ends the run with `branch_exists` when the branch is already there, before any agent call, so a restart onto the branch of a
-- rejected or failed run spends nothing.
--
-- Before each stage the conductor compares what is left (the budget in USD, the attempts and the owned child runs of the
-- tree) with that stage's worst case (delivery.stage_bounds) and escalates when the stage might not fit, so an engine limit
-- never ends the run first. Spend counts the cost recorded in each stage's result, so replay repeats it; the attempts and
-- the children are counted by the worst case of every stage that ran. It drains wf.steering() before each stage and passes
-- the notes to the stage as input; steering reaches the root only, so it is not read between the steps of a build. A note is
-- recorded in Centurion's store by `centurion steer` and the signal carries its id: the drain reads the
-- ids it received in one store read, which every stage's bound reserves (delivery.STEER_ATTEMPTS, 2 attempts).
--
-- Input: see delivery.conductor_input. Start it only with `centurion delivery start` (a plain `run start` has the default
-- 30-minute budget, which no gate wait fits). Completes with {actor, verdict = done | escalated, branch, head, pr_title,
-- pr_body, rounds, plan_revisions, spend_usd, reason?, files, uncommitted}: `files` are the paths the branch's commits hold since
-- its base, `uncommitted` the work only in the worktree.
-- Every path the chain commits is named in a gate the person answers before the pull request and in the pull request text:
-- a gate names at most delivery.LISTED_PATHS paths of delivery.LISTED_PATH_BYTES bytes, and the path list
-- comes before the diff so only the diff is cut. centurion.commit@1 refuses to stage more than that since the worktree's base,
-- and a commit that drops a path an earlier commit changed (`path_dropped`), so the net diff the gates list is every path the
-- branch's commits touched. Before the escalate and pr gates it reads what the commits changed (a read-only check call) and ends
-- the run with `path_dropped` when uncommitted work undid a path the snapshot then does not list; those two reads (the escalate
-- gate's and the pr gate's) are held back from `attempt_budget`, so a stage does not start that would leave less than
-- delivery.PATH_READ_ATTEMPTS attempts. A worktree that cannot be read after the chain committed ends the run with
-- `workspace_unavailable`: "No worktree yet" is shown only while nothing was committed.
-- When the worktree holds more, or a longer path, the run ends with `too_many_paths` or `path_not_listable` instead of asking
-- a gate that hides some, and the branch stays as it is.
-- Before each spec gate it drains ready verdicts (wf.ready): a verdict on the current version asks the gate
-- without `revise` and names the verdict; a verdict on another version is logged and ignored. Ready never answers the gate.
-- The spec gate's loop: `revise` wakes the conductor, which reads the batch the answer names from Centurion's
-- store (wf.spec_batch), validates it against the current version and this gate (delivery.validate_batch), and asks the gate
-- again, at most delivery.MAX_REASKS times in a row, when the batch is not there or does not fit (`batch_missing`,
-- `stale_version`, `invalid_batch`); a further failure ends the run with that code. Then it runs the revise stage, checks its
-- answers (exactly one for each comment: `invalid_revision`) and that only `spec_path` changed between the snapshots either side
-- (`revision_out_of_bounds`; a cut snapshot fails too), records the new version with the batch's answers in the store, and asks
-- again. A spec that cannot be read back, or is over 64 KiB, ends the run (`spec_unreadable`, `spec_too_large`), as does a store that
-- cannot be written (`store_unavailable`) or that holds the same revision with other content (`record_conflict`: the spec file
-- changed between a committed write and its retry); `max_revisions` 0 records no version and offers no revise. Every revision,
-- and every batch read, is checked against the bounds first, like any stage. The store is the record of versions, batches and
-- answers; what the engine keeps of a call, a child's input or a gate's text is a by-product that nothing reads.
-- A chain installed with `--publish-url` also holds the `git.publish` grant.
-- Grants: agent.run (the union of the stages' models, efforts and tools, and the per-call ceiling), process.exec (the root
-- run's worktree: git for the commits and the check programs), workspace.changes, store.document (the spec's versions and
-- batches in Centurion's store), store.put (records: plan, gate, gate_settlement, delivery_request, pull_request, review,
-- decision) and store.read (records: gate_answer, steering_note), which wf.gate needs. Its children hold less: spec
-- and review agent.run and workspace.changes, plan and revise agent.run, build all three, decide none. Narrowing drops
-- capabilities and not
-- limits, so read-only review and git only through centurion.commit@1 are rules of the stage bundles.
-- Checks run code the agent wrote, on the host: this is not a sandbox.

local wf = require("centurion.workflow")
local delivery = require("centurion.delivery")

local ACTOR = "centurion-delivery-conductor@1"
local CHECK_ACTIVITY = "centurion.check@1"
local COMMIT_ACTIVITY = "centurion.commit@1"
local STORE_ACTIVITY = "centurion.store@1"
local GATE_BYTES = 15000
-- `centurion delivery install --publish-url` rewrites this line to `true` in the installed copy and adds the `git.publish`
-- grant to the manifest: the pr gate then shows a publication and an approval pushes the branch and opens a draft pull request.
local PUBLISH = false -- publish-installed
local ANSWER_LINES_BYTES = 4000
local CHANGE_LINES_BYTES = 3000

local input, why = delivery.conductor_input(json.decode(workflow.input()))
if input == nil then
  return wf.fail("invalid_input", why)
end

-- What the run has used, and what it shows a person.
local spend = 0
local attempts_used = 0
local children_used = 0
local stage_number = 0
local notes = {}
local round = 0
local rounds_done = 0 -- rounds whose build was started: what the result reports
local revision = 0
local plan = nil
local plan_text = nil
local last = { acceptance = {}, steps = {}, blocking = {}, review_summary = nil }
-- What the round that has no decision yet has produced, for the decision an escalation before the decide stage records.
local pending = { acceptance = {}, steps = {} }
local rounds_decided = 0 -- rounds that have a decision in the store
local store_run = nil -- the root run the records are kept under, as the last write returned it
local history_steps = {}
local spec_committed = false
local spec_pending = false -- the spec gate is open: the specification is in the worktree, not committed

---------------------------------------------------------------------------------------------------------------------
-- Calls
---------------------------------------------------------------------------------------------------------------------

local function decode_cause(error_json)
  local ok, cause = pcall(json.decode, error_json)
  if ok and type(cause) == "table" then
    return cause
  end
  return { code = "activity_failed", message = tostring(error_json) }
end

-- Calls an activity with at most @p attempts attempts. A failure of the call itself, not a failing check, ends the run.
local function call(key, activity, request, attempts)
  local body, error_json = workflow.try_activity(key, activity, json.encode(request), {
    attempt_timeout_ms = 900000,
    retry = { max_attempts = attempts },
  })
  if body == nil then
    local cause = decode_cause(error_json)
    return wf.fail(type(cause.code) == "string" and cause.code or "activity_failed",
      activity .. " failed under " .. key .. ": " .. tostring(cause.message))
  end
  return json.decode(body)
end

-- Runs one stage bundle as a child run holding only @p grants. Returns its status and its result, or the error it failed
-- with. The group name counts the stages, so replay makes the same names; it holds no word of what the stage does, because the
-- engine stores it.
local function run_stage(name, bundle, request, grants)
  stage_number = stage_number + 1
  local group = "stage-" .. stage_number
  workflow.children(group, {
    workflow = bundle,
    items = { { key = "item-1", input = json.encode(request) } },
    concurrency = 1,
    on_failure = "collect_all",
    grants = grants,
  })
  local status, body = workflow.child_result(group, "item-1")
  local ok, decoded = pcall(json.decode, body)
  if not ok or type(decoded) ~= "table" then
    decoded = { code = "unreadable_result", message = "the " .. name .. " stage's result could not be read" }
  end
  return status, decoded
end

-- The steering notes sent since the last drain, with the ones before them: the last four, passed to each stage.
local function drain_notes()
  for _, entry in ipairs(wf.steering()) do
    local text = delivery.note_text(entry.note)
    if text ~= nil then
      local kept = {}
      for index = math.max(1, #notes - 2), #notes do
        kept[#kept + 1] = notes[index]
      end
      kept[#kept + 1] = text
      notes = kept
    end
  end
  if #notes == 0 then
    return nil
  end
  return json.array(notes)
end

local function commit_spec(base)
  local result = call("commit.document", COMMIT_ACTIVITY, {
    message = "docs: add the specification\n\nThe specification at " .. input.spec_path .. ", approved at the spec gate.",
    step_key = input.branch .. "/spec",
    branch = input.branch,
    base = base,
  }, delivery.COMMIT_ATTEMPTS)
  return result.commit
end

-- Writes one record to Centurion's store through centurion.store@1, under this run (the store keeps it under the root run), with
-- delivery.RECORD_ATTEMPTS attempts and no USD cost. @p what names it for a message and @p after says what is true of the run
-- when the write fails. A refusal of other content under the same key ends the run `record_conflict`; any other failure (no
-- grant, a store that cannot be opened or written, or none configured) ends it `store_unavailable`. Returns the run id the record
-- is kept under (the root run).
local function record(activity_key, kind, key, value, what, after)
  local body, error_json = workflow.try_activity(activity_key, STORE_ACTIVITY, json.encode({
    record = kind,
    key = key,
    value = value,
  }), {
    attempt_timeout_ms = 60000,
    retry = { max_attempts = kind == "plan" and delivery.STORE_ATTEMPTS or delivery.RECORD_ATTEMPTS },
  })
  if body == nil then
    local cause = decode_cause(error_json)
    local code = cause.code == "record_conflict" and "record_conflict" or "store_unavailable"
    return wf.fail(code, what .. " could not be recorded in Centurion's store (" .. delivery.cut(tostring(cause.code), 64) .. ": " ..
      delivery.cut(tostring(cause.message), 300) .. "). " .. after)
  end
  local stored = json.decode(body)
  if type(stored) ~= "table" or type(stored.run_id) ~= "string" or stored.run_id == "" then
    return wf.fail("store_unavailable", "centurion.store@1 returned no run id for " .. what)
  end
  store_run = stored.run_id
  return stored.run_id
end

-- Records what the person asked for (the task, the specification path, the branch and the limits) in Centurion's store:
-- the first thing the run does, before it reads the repository, so a run that ends at once still has its
-- request on record. The run's input holds the same data as history, a by-product; `centurion pr show` reads the record.
local function record_request()
  record("request.store", "delivery_request", "request", delivery.store_request(input), "the delivery request",
    "Nothing was spent.")
end

-- Records plan revision @p revision in Centurion's store, under this run: the store is the record of the plan and a
-- reader reads it with `centurion plan show`; the plan in the stage's result and in this call's input is history, a by-product.
-- The failure ends the run after the plan stage spent, and the gate has not been asked. Returns the run id the plan is recorded
-- under.
local function record_plan(revision, plan)
  return record("record-r" .. revision .. ".store", "plan", tostring(revision), delivery.store_plan(plan),
    "plan revision " .. revision, "The plan stage had already spent; nothing was built. Branch " .. input.branch ..
    " holds what was committed.")
end

-- Records round @p round's review: the verdict the review stage gave or the one synthesized when a step failed.
local function record_review(round_number, verdict, files_changed)
  record("review-r" .. round_number .. ".store", "review", tostring(round_number), delivery.store_review(verdict, files_changed),
    "the review of round " .. round_number, "The review stage had already spent. Branch " .. input.branch ..
    " holds what was committed.")
end

-- Records the decision of the next round that has none: the round that was decided, or the one an escalation
-- before the decide stage ended. `state` is delivery.store_decision's: action, reason, blocking, and the rework when there is
-- one; the acceptance and step outcomes are the ones the round has produced so far.
local function record_decision(state)
  local round_number = math.min(rounds_decided + 1, 99)
  state.acceptance = pending.acceptance
  state.steps = pending.steps
  record("decision-r" .. round_number .. ".store", "decision", tostring(round_number), delivery.store_decision(state),
    "the decision of round " .. round_number, "Branch " .. input.branch .. " holds what was committed.")
  rounds_decided = round_number
  pending = { acceptance = {}, steps = {} }
end

-- The person's acceptance checks on the whole tree, one attempt each. Returns [{name, passed, detail?}].
local function run_acceptance()
  local results = {}
  for index, check in ipairs(input.acceptance_checks) do
    local result = call("acceptance.r" .. round .. "." .. index, CHECK_ACTIVITY,
      { name = check.name, argv = check.argv, remove_new_files = true }, 1)
    local entry = { name = check.name, passed = result.passed == true }
    if not entry.passed then
      local output = delivery.clean_text((result.stderr.text or "") .. (result.stdout.text or ""), 600, "")
      entry.detail = "exited " .. tostring(result.exit_status) .. (result.timed_out and " (timed out)" or "") ..
        (output ~= "" and (":\n" .. output) or "")
    end
    results[index] = entry
  end
  return results
end

---------------------------------------------------------------------------------------------------------------------
-- Gates and the end of the run
---------------------------------------------------------------------------------------------------------------------

local function failing_text(acceptance, steps, blocking)
  local lines = {}
  for _, check in ipairs(acceptance) do
    if not check.passed then
      lines[#lines + 1] = "failing check: " .. check.name .. (check.detail ~= nil and (" " .. check.detail) or "")
    end
  end
  for _, step in ipairs(steps) do
    if not step.passed then
      lines[#lines + 1] = "failed step: " .. step.id
    end
  end
  if #blocking > 0 then
    lines[#lines + 1] = "open blocking findings:"
    lines[#lines + 1] = delivery.render_findings(blocking, 3000)
  end
  return table.concat(lines, "\n")
end

-- Whether the branch holds a commit the chain made: the specification's, or a build step's.
local function anything_committed()
  if spec_committed then
    return true
  end
  for _, step in ipairs(history_steps) do
    if step.commit ~= nil then
      return true
    end
  end
  return false
end

-- Reads the worktree before a gate, so the person sees what changed. Returns the snapshot, or nil when no agent call made a
-- worktree yet. Once the chain has committed, a worktree that cannot be read (git_failed or no_worktree) ends the run by name:
-- no gate or pull request text could then name a path of the branch, and "No worktree yet" would be false.
local function snapshot_for(label)
  local snapshot, reply = wf.changes(label)
  if snapshot == nil and anything_committed() then
    return wf.fail("workspace_unavailable", label .. ": the worktree could not be read (" ..
      tostring(reply ~= nil and reply.error or "no reply") .. ") after the chain committed on branch " .. input.branch ..
      ", so no gate or pull request text could name the paths the branch holds. The branch keeps what was committed.")
  end
  return snapshot
end

-- Asks one gate. The text is cleaned and bounded. Returns approved, the gate's key and the answer (its `decision` is `revise`
-- only when @p opts.revise opened the gate with the option). The reason a person gave is Centurion's application data and stays
-- in its store: a rejection ends the run through `rejected`, which names the gate and where to read the reason, and never copies
-- the reason into the engine's failure record.
local function ask(name, text, opts)
  local approved, answer = wf.gate(name, delivery.clean_text(delivery.bounded(text, GATE_BYTES), GATE_BYTES), opts)
  return approved, answer.key, answer
end

-- Ends the run `code` because the person rejected gate @p name (its key is @p key). The engine's failure record holds the code and
-- a reference: the reason is in Centurion's store (`centurion gate list <run>`), and the reader reads it there.
local function rejected(code, name, key)
  return wf.fail(code, "the " .. name .. " gate (" .. key .. ") was rejected. Its reason is in Centurion's store: centurion gate list <run>")
end

-- The branch's committed paths against the paths a gate names. The snapshot lists the worktree against the base, and the person
-- pushes the branch: a path a commit changed that the uncommitted worktree has since deleted or reverted is in the branch and in
-- no list of the snapshot. centurion.commit@1 refuses a commit that drops such a path, so the only way to it is uncommitted work
-- (a fix pass that deleted a file, then failed). This reads what the commits since the base changed, from git itself, as a check
-- that only reads (the grant lists git, and a diff is safe to repeat), and ends the run by name when the gate would not name it.
-- The read counts one attempt, from the attempts the run holds back (delivery.PATH_READ_ATTEMPTS): at most the escalate gate and then
-- the pr gate read, so two, and no stage starts that would leave less than that.
local committed_reads = 0

local function require_committed_named(snapshot, what)
  if snapshot.head == snapshot.base_commit then
    return
  end
  committed_reads = committed_reads + 1
  attempts_used = attempts_used + 1
  local result = call("committed." .. committed_reads, CHECK_ACTIVITY, {
    name = "paths committed since the base",
    argv = {
      "git", "-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "-c", "core.quotePath=false",
      "diff", "--no-renames", "--name-only", snapshot.base_commit, snapshot.head,
    },
  }, 1)
  if not result.passed or result.stdout.truncated then
    return wf.fail(result.passed and "too_many_paths" or "git_failed", "before " .. what .. ": the paths committed on branch " ..
      input.branch .. " could not be read in full")
  end
  local named = {}
  for _, file in ipairs(snapshot.files) do
    named[file.path] = true
  end
  for _, path in ipairs(delivery.name_lines(result.stdout.text)) do
    if not named[path] then
      return wf.fail("path_dropped", "before " .. what .. ": branch " .. input.branch .. " holds a change to " ..
        delivery.cut(path, 100) .. " that the worktree no longer has (uncommitted work removes or reverts it), so no gate or " ..
        "pull request text would name it. The branch keeps what was committed.")
    end
  end
end

-- Ends the run, by name, when @p snapshot holds a path a gate cannot name (delivery.listing_problem), or when the branch holds a
-- committed path that the snapshot does not list. The branch keeps what was committed; nothing is pushed.
local function require_listable(snapshot, what)
  if snapshot == nil then
    return
  end
  local code, message = delivery.listing_problem(snapshot)
  if code ~= nil then
    return wf.fail(code, "before " .. what .. ": " .. message .. ". Branch " .. input.branch .. " holds what was committed.")
  end
  require_committed_named(snapshot, what)
end

-- Asks a gate that shows the worktree: @p before, then the name of every changed path, then the diff cut to what is left.
local function ask_with_paths(name, before, snapshot, opts)
  require_listable(snapshot, "the " .. name .. " gate")
  local text, code, message = delivery.render_gate({ before = before, snapshot = snapshot }, GATE_BYTES)
  if text == nil then
    return wf.fail(code, "before the " .. name .. " gate: " .. message .. ". Branch " .. input.branch .. " holds what was committed.")
  end
  return ask(name, text, opts)
end

-- The paths of @p snapshot: require_listable has been through it, so there are at most delivery.LISTED_PATHS. With @p pending
-- false, the paths a commit holds; with true, the work only in the worktree.
local function file_paths(snapshot, pending)
  local paths = {}
  if snapshot ~= nil then
    for _, file in ipairs(snapshot.files) do
      if (file.uncommitted == true) == pending then
        paths[#paths + 1] = file.path
      end
    end
  end
  return paths
end

-- The text of @p text as GitHub would not read a mention in it: an `@` before a name character is followed by a zero-width space,
-- and the characters the host refuses in published text (C1 controls and bidirectional controls) are dropped.
local function publishable(text)
  local cleaned = regex.gsub(text, [=[[\x{80}-\x{9f}\x{61c}\x{200e}\x{200f}\x{202a}-\x{202e}\x{2066}-\x{2069}]+]=], "")
  return (regex.gsub(cleaned, [=[@([A-Za-z0-9_-])]=], "@\u{200B}\\1"))
end

-- The last gate: the branch, its head and the pull request text. Approve returns the result the run completes with; without
-- `PUBLISH` nothing is pushed. (workflow.complete does not end the evaluation, so the chain returns its result up to the end of the script.)
local function present(verdict, reason)
  wf.phase("Pull request")
  attempts_used = attempts_used + delivery.GATE_ATTEMPTS -- held back from every stage (delivery.HELD_ATTEMPTS)
  local snapshot = snapshot_for("before the pr gate")
  require_listable(snapshot, "the pr gate")
  local head = snapshot ~= nil and snapshot.head or nil
  local title, body = delivery.render_pr({
    prompt = input.prompt,
    branch = input.branch,
    head = head,
    verdict = verdict,
    reason = reason,
    rounds = rounds_done,
    spend_usd = spend,
    spec_path = input.spec_path,
    plan_summary = plan_text,
    acceptance = last.acceptance,
    steps = history_steps,
    blocking = last.blocking,
    review_summary = last.review_summary,
    files = file_paths(snapshot, false),
    uncommitted = file_paths(snapshot, true),
    publish = PUBLISH,
  })
  if PUBLISH then
    title = publishable(title)
    body = publishable(body)
    attempts_used = attempts_used + delivery.PUBLISH_ATTEMPTS -- held back from every stage (delivery.HELD_ATTEMPTS)
  end
  -- The record: Centurion's store holds the pull request text before a person is asked to approve it.
  attempts_used = attempts_used + delivery.RECORD_ATTEMPTS -- held back from every stage (delivery.HELD_ATTEMPTS)
  local recorded_as = record("pr.store", "pull_request", "pr", delivery.store_pull_request({
    verdict = verdict,
    reason = reason,
    title = title,
    body = body,
    branch = input.branch,
    head = head,
  }), "the pull request text", "Branch " .. input.branch .. " holds what was committed; nothing was pushed.")
  local pull_request = nil
  if PUBLISH then
    -- The host renders what will be sent and the gate must show it as it is: no cut and no cleaning of the block.
    local prepared = wf.publish_prepare({ branch = input.branch, title = title, body = body })
    local approved, answer = wf.gate("pr", "Verdict: " .. verdict .. ". Branch " .. input.branch .. " at " .. tostring(head) ..
      ". Nothing has been pushed: approve to push the branch and open a draft pull request. Recorded as the pull request of run " ..
      recorded_as .. ": " .. delivery.pr_show_command(recorded_as) .. "\n\n" .. prepared.block,
      { publication = prepared.publication_id })
    if not approved then
      return rejected("pr_rejected", "pr", answer.key)
    end
    pull_request = wf.publish(prepared.publication_id, answer.key)
  else
    local approved, gate_key = ask("pr", "Verdict: " .. verdict .. ". Branch " .. input.branch .. " at " .. tostring(head) ..
      ". Nothing was pushed: approve to finish the run, then push the branch and open the pull request yourself. Recorded as the " ..
      "pull request of run " .. recorded_as .. ": " .. delivery.pr_show_command(recorded_as) .. "\n\nTitle: " .. title ..
      "\n\n" .. body)
    if not approved then
      return rejected("pr_rejected", "pr", gate_key)
    end
  end
  return {
    pull_request = pull_request,
    actor = ACTOR,
    verdict = verdict,
    branch = input.branch,
    head = head,
    pr_title = title,
    pr_body = body,
    rounds = rounds_done,
    plan_revisions = revision,
    spend_usd = spend,
    reason = reason,
    files = json.array(file_paths(snapshot, false)),
    uncommitted = json.array(file_paths(snapshot, true)),
  }
end

-- Stops the chain short of an accepted change: the `escalate` gate shows why, approve presents the branch as it is with the
-- verdict `escalated` and returns the result, reject ends the run.
local function escalate(reason, recorded)
  if spec_pending then
    reason = reason .. " The specification at " .. input.spec_path .. " was not approved, so it is in the worktree and not committed."
  end
  wf.phase("Escalate")
  attempts_used = attempts_used + delivery.GATE_ATTEMPTS -- held back from every stage (delivery.HELD_ATTEMPTS)
  -- An escalation before the decide stage gave a decision is itself the round's decision; one after it was recorded.
  if not recorded then
    attempts_used = attempts_used + delivery.RECORD_ATTEMPTS -- held back from every stage (delivery.HELD_ATTEMPTS)
    record_decision({ action = "escalate", reason = reason, blocking = 0 })
  end
  local snapshot = snapshot_for("before the escalate gate")
  local failing = failing_text(last.acceptance, last.steps, last.blocking)
  local approved, gate_key = ask_with_paths("escalate", "The chain stops here: " .. reason .. "\n\n" ..
    (failing ~= "" and (failing .. "\n\n") or "") .. "Approve to present the branch as it is, with the verdict escalated. " ..
    "Reject to end the run.\n\nRecorded as the decision of round " .. rounds_decided .. " of run " .. store_run .. ": " ..
    delivery.review_show_command(store_run, rounds_decided), snapshot)
  if not approved then
    return rejected("escalation_rejected", "escalate", gate_key)
  end
  return present("escalated", reason)
end

---------------------------------------------------------------------------------------------------------------------
-- Bounds
---------------------------------------------------------------------------------------------------------------------

-- An amount of USD for a message: at most four decimals, and no ".0".
local function usd(value)
  local rounded = math.floor(value * 10000 + 0.5) / 10000
  if rounded == math.floor(rounded) then
    return tostring(math.floor(rounded))
  end
  return tostring(rounded)
end

-- What the run holds back from the attempt budget for its last stretch; a publishing chain also holds the two calls that publish.
local function held_attempts()
  return delivery.HELD_ATTEMPTS + (PUBLISH and delivery.PUBLISH_ATTEMPTS or 0)
end

-- Whether @p bounds fit in what is left. Returns true, or false and the reason.
local function fits(name, bounds)
  local worst = spend + bounds.calls * input.max_call_usd
  if worst > input.budget_usd then
    return false, "the " .. name .. " stage could cost up to " .. usd(bounds.calls * input.max_call_usd) .. " USD with " ..
      usd(spend) .. " USD spent, over the budget of " .. usd(input.budget_usd) .. " USD"
  end
  if attempts_used + bounds.attempts > input.attempt_budget then
    return false, "the " .. name .. " stage needs up to " .. bounds.attempts .. " attempts with " .. attempts_used ..
      " used, over the " .. input.attempt_budget .. " the run may use"
  end
  -- The escalate and pr gates and the reads that name the committed paths before them are held back, so they never pass the budget.
  if attempts_used + bounds.attempts + held_attempts() > input.attempt_budget then
    return false, "the " .. name .. " stage needs up to " .. bounds.attempts .. " attempts with " .. attempts_used .. " used and " ..
      held_attempts() .. " held for the escalate and pr gates, their records and the reads of the committed paths, over the " ..
      input.attempt_budget .. " the run may use"
  end
  if children_used + bounds.children > delivery.CHILD_CEILING then
    return false, "the " .. name .. " stage starts up to " .. bounds.children .. " child runs with " .. children_used ..
      " started, over the engine's ceiling of " .. delivery.CHILD_CEILING
  end
  return true
end

local function reserve(bounds)
  attempts_used = attempts_used + bounds.attempts
  children_used = children_used + bounds.children
end

local function add_spend(body)
  if type(body.cost_usd) == "number" then
    spend = spend + body.cost_usd
  end
end

-- A stage that did not complete cost an unknown amount: count the most it could have.
local function add_worst_spend(bounds)
  spend = spend + bounds.calls * input.max_call_usd
end

local function step_detail(step)
  local parts = { "failure: " .. tostring(step.failure) }
  for _, check in ipairs(step.checks or {}) do
    if check.passed == false then
      parts[#parts + 1] = "check " .. check.name .. " exited " .. tostring(check.exit_status) .. (check.detail ~= nil and (": " .. check.detail) or "")
    end
  end
  for _, finding in ipairs(step.findings or {}) do
    if finding.severity == "blocking" then
      parts[#parts + 1] = "finding: " .. finding.title
    end
  end
  return table.concat(parts, "\n")
end

---------------------------------------------------------------------------------------------------------------------
-- The chain
---------------------------------------------------------------------------------------------------------------------

-- The input every stage shares, with @p extra added. The review stage takes no `model` or `effort` (it has review_model and
-- review_effort), so @p own_models is false for it.
local function stage_input(extra, own_models)
  local request = {
    prompt = input.prompt,
    spec_path = input.spec_path,
    model = input.model,
    effort = input.effort,
    max_call_usd = input.max_call_usd,
    deadline_ms = input.deadline_ms,
    notes = drain_notes(),
  }
  if own_models == false then
    request.model = nil
    request.effort = nil
  end
  for key, value in pairs(extra) do
    request[key] = value
  end
  return request
end

-- Starts a stage, or escalates when it might not fit. Returns the result of a stage that completed; a stage that did not
-- ends the run with its own code when @p fatal, and otherwise returns nil and the error. A third value is the result of the
-- run, when the stage was not started because it might not fit and the person accepted the escalation: the caller returns it.
local function stage(name, bundle, request, grants, bounds, fatal)
  local ok, reason = fits(name, bounds)
  if not ok then
    return nil, nil, escalate(reason)
  end
  reserve(bounds)
  wf.phase(name)
  local status, body = run_stage(name, bundle, request, grants)
  if status == "completed" then
    add_spend(body)
    return body
  end
  add_worst_spend(bounds)
  if fatal then
    return wf.fail(type(body.code) == "string" and body.code or ("stage_" .. tostring(status)),
      "the " .. name .. " stage ended as " .. tostring(status) .. ": " .. tostring(body.message))
  end
  return nil, body
end

-- The question the spec gate asks, with @p state: `version` (the latest recorded version, or nil when none is recorded),
-- `previous` (the version before it), `revision` (how many revisions were made), `offer` (whether the gate is opened with the
-- revise option), `why_not` (why it is not, when a revision is possible in principle), `note` (why the gate is asked again after
-- a batch that did not fit) and `latest` (the batch and answers of the last revision made).
local function spec_question(spec, state)
  local lines = {
    "Approve the specification at " .. input.spec_path .. "? Approve commits it on branch " .. input.branch ..
      "; reject ends the run.",
  }
  if state.note ~= nil then
    lines[#lines + 1] = ""
    lines[#lines + 1] = state.note
  end
  if state.version ~= nil then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "Version " .. state.version.revision .. " of the specification: blob " .. state.version.blob .. ", " ..
      state.version.lines .. " lines, " .. state.version.bytes .. " bytes."
    if state.offer then
      lines[#lines + 1] = "To comment on its lines: centurion annotate show " .. state.version.run_id .. ", then add and send (" ..
        (input.max_revisions - state.revision) .. " of " .. input.max_revisions .. " revisions left)."
    else
      lines[#lines + 1] = state.why_not or "No revision is left: approve or reject."
    end
  end
  if state.latest ~= nil then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "Version " .. state.version.revision .. " answers " .. #state.latest.comments .. " comment(s) of batch " ..
      state.latest.batch_id .. ":"
    lines[#lines + 1] = delivery.render_answers(state.latest.answers, state.latest.comments, ANSWER_LINES_BYTES)
    lines[#lines + 1] = ""
    lines[#lines + 1] = "Change since version " .. (state.version.revision - 1) .. ":"
    lines[#lines + 1] = delivery.render_spec_change(state.previous.text, state.version.text, CHANGE_LINES_BYTES)
  end
  lines[#lines + 1] = ""
  lines[#lines + 1] = "Summary from the spec stage:"
  lines[#lines + 1] = delivery.cut(spec.summary, 2000)
  return table.concat(lines, "\n")
end

-- A batch that is not there or does not fit: why the gate is asked again, or the end of the run after the third time in a row.
-- @p run_id is the root run's id, the one `centurion annotate` takes.
local function refuse_batch(failures, code, message, run_id)
  if failures > delivery.MAX_REASKS then
    return wf.fail(code, "the comment batch was refused " .. failures .. " times in a row, the last time as " .. code .. ": " ..
      delivery.cut(message, 300))
  end
  return "The comments sent were not used (" .. code .. "): " .. delivery.cut(message, 300) ..
    ". Run centurion annotate show " .. run_id .. ", then add and send them again, or approve or reject."
end

-- Records the specification as the next version, with the answers when given, in Centurion's store (wf.spec_version); the run ends
-- when it cannot be read back, is over 64 KiB, or cannot be recorded.
local function record_version(answered)
  local version, problem = wf.spec_version(input.spec_path, answered)
  if version == nil then
    if problem.error == "store_unavailable" then
      return wf.fail("store_unavailable", "the specification at " .. input.spec_path .. " could not be recorded as a version: " ..
        "Centurion's store is not configured, cannot be opened or cannot be written")
    elseif problem.error == "record_conflict" then
      return wf.fail("record_conflict", "the specification at " .. input.spec_path .. " could not be recorded as a version: " ..
        "this revision is already stored with other content (the file changed between a committed write and its retry)")
    end
    return wf.fail(problem.error, "the specification at " .. input.spec_path .. " could not be recorded as a version (" ..
      tostring(problem.error) .. "): it must be a regular file of valid UTF-8, not a link, of at most 64 KiB")
  end
  return version
end

-- The spec gate and the revision loop. Returns nil when the person approved and the specification is
-- committed, and otherwise the result the run ends with (an escalation a person accepted); every other way out ends the run.
local function spec_gate(spec)
  local version = nil
  if input.max_revisions > 0 then
    -- The read is one of the attempts the spec stage's bound holds (delivery.stage_bounds("spec", {version = true})).
    version = record_version(nil)
  end
  spec_pending = true
  local snapshot = snapshot_for("before the spec gate")
  local previous = nil
  local latest = nil
  local revisions = 0
  local failures = 0
  local note = nil
  local ready = nil -- the last ready verdict on the current version
  while true do
    -- Ready verdicts sent since the gate was last asked: one on the current version closes it to revisions; one on another
    -- version is history. The verdict's actor is in Centurion's store, which this drain does not read.
    for _, verdict in ipairs(wf.ready()) do
      if version ~= nil and verdict.blob == version.blob then
        ready = verdict
      else
        wf.log("ready: verdict " .. verdict.verdict_id .. " names version " .. verdict.blob .. ", not the current one; ignored")
      end
    end
    -- The option is offered while revisions are left and the snapshot is whole: a revision is checked against the snapshots
    -- either side of it, and a cut snapshot cannot show that only the spec changed.
    local why_not = nil
    if ready ~= nil and version ~= nil and ready.blob == version.blob then
      why_not = "Version " .. version.revision .. " was marked ready (verdict " .. ready.verdict_id .. "; who marked it: " ..
        "centurion annotate history " .. version.run_id .. "): no revision is offered; approve or reject."
    elseif version ~= nil and revisions < input.max_revisions and (snapshot == nil or snapshot.truncated) then
      why_not = "No revision is offered: the worktree snapshot is cut at its limits, so a revision could not be checked."
    end
    local offer = version ~= nil and revisions < input.max_revisions and why_not == nil
    local approved, gate_key, answer = ask_with_paths("spec", spec_question(spec, {
      version = version,
      previous = previous,
      revision = revisions,
      offer = offer,
      why_not = why_not,
      note = note,
      latest = latest,
    }), snapshot, { revise = offer })
    if approved then
      break
    end
    if answer.decision ~= "revise" then
      return rejected("spec_rejected", "spec", gate_key)
    end
    note = nil
    if revisions >= input.max_revisions then
      -- The option is offered only while revisions are left, so this cannot arrive; it is here so that a revise past the limit
      -- could never run another agent call.
      return escalate("revisions_exhausted: " .. revisions .. " revisions were made, the most max_revisions allows")
    end

    -- The comments: the batch the answer names, read from Centurion's store and checked against the current version and this gate.
    local read_bounds = delivery.stage_bounds("comments")
    local ok, bound_reason = fits("comments", read_bounds)
    if not ok then
      return escalate(bound_reason)
    end
    reserve(read_bounds)
    wf.phase("Revise")
    local batch, problem = wf.spec_batch(answer.batch)
    local code, message
    if batch == nil and problem.error == "store_unavailable" then
      return wf.fail("store_unavailable", "the comment batch " .. answer.batch .. " could not be read: Centurion's store is not " ..
        "configured or cannot be opened")
    elseif batch == nil then
      code = "batch_missing"
      message = "no comment batch " .. answer.batch .. " is recorded for this run"
    else
      local valid, problem_code, problem_message = delivery.validate_batch(batch, version, answer.key)
      if valid == nil then
        code, message = problem_code, problem_message
      end
    end
    if code ~= nil then
      failures = failures + 1
      note = refuse_batch(failures, code, message, version.run_id)
    else
      failures = 0
      -- The revision: the revise stage, checked against the bounds first like any stage.
      local body, _, final = stage("revise", delivery.REVISE_BUNDLE, stage_input({ comments = batch.comments }),
        { "agent.run" }, delivery.stage_bounds("revise"), true)
      if final ~= nil then
        return final
      end
      local revised, why = delivery.validate_revision({ summary = body.summary, answers = body.answers }, batch.comments)
      if revised == nil then
        return wf.fail("invalid_revision", "the revise stage's answers are not one for each comment: " .. why)
      end
      local after = snapshot_for("after revision " .. (revisions + 1))
      local inside, outside_message = delivery.revision_in_bounds(snapshot, after, input.spec_path)
      if not inside then
        return wf.fail("revision_out_of_bounds", "revision " .. (revisions + 1) .. ": " .. outside_message ..
          ". The worktree keeps what the agent wrote; nothing was committed.")
      end
      local recorded = record_version({ batch_id = batch.batch_id, answers = revised.answers })
      previous = version
      version = recorded
      snapshot = after
      revisions = revisions + 1
      latest = { batch_id = batch.batch_id, comments = batch.comments, answers = revised.answers }
    end
  end
  spec_pending = false
  commit_spec(snapshot ~= nil and snapshot.base_commit or nil)
  spec_committed = true
  return nil
end

-- The chain: returns what the run completes with. Every way out of it is a return of that table or an end of the run through
-- wf.fail, which never returns.
local function chain()
  -- Before anything is read or spent, the request is on record.
  record_request()

  -- 0. The branch is free. A rejected or failed run leaves its branch in the repository, and the commit after the spec gate would
  -- refuse it (`branch_exists`) only after the spec stage had spent. No worktree exists before the first agent call, so this asks
  -- the repository: one read of its refs, the first thing the run does.
  local probe = call("branch.free", wf.WORKSPACE_ACTIVITY, { label = "branch free", branch = input.branch }, 1)
  if probe.error ~= nil then
    return wf.fail("branch_unreadable", "the repository's branches could not be read (" .. tostring(probe.error) .. ") before any agent call")
  end
  if probe.branch_exists then
    return wf.fail("branch_exists", "branch " .. input.branch .. " already exists in the repository, left by an earlier run or made by " ..
      "a person. Nothing was spent. Look at what it holds, then delete it or start the run with another branch.")
  end

  -- 1. The specification.
  local spec, _, early = stage("spec", "centurion-delivery-spec@1", stage_input({
    shape = input.shape,
    repository_note = input.repository_note,
  }), { "agent.run", "workspace.changes" }, delivery.stage_bounds("spec", { version = input.max_revisions > 0 }), true)
  if early ~= nil then
    return early
  end
  local spec_final = spec_gate(spec)
  if spec_final ~= nil then
    return spec_final
  end

  -- 2. The plan, and again after every rework of the plan. Returns the result of the run when the stage did not fit.
  local function make_plan(rework)
    revision = revision + 1
    local lens_count = #input.lenses
    local bounds = delivery.stage_bounds("plan")
    -- The plan must leave room for this stage, the decide stage and its own worst case.
    local left = input.attempt_budget - attempts_used - bounds.attempts - delivery.stage_bounds("decide").attempts -
      held_attempts()
    local result, _, final = stage("plan", "centurion-delivery-plan@1", stage_input({
      check_programs = input.check_programs,
      attempts_left = math.max(left, 0),
      fix_rounds = input.fix_rounds,
      acceptance_count = #input.acceptance_checks,
      review_lenses = lens_count,
      rework = rework,
    }), { "agent.run" }, bounds, true)
    if final ~= nil then
      return final
    end
    plan = result.plan
    plan_text = plan.summary
    -- The record: Centurion's store holds the plan under this run, before a person is asked to approve it.
    local recorded_as = record_plan(revision, plan)
    local snapshot = snapshot_for("before the plan gate")
    local approved, gate_key = ask("plan", "Approve plan revision " .. revision .. " (round " .. (round + 1) .. ")? The build starts on " ..
      "approval; reject ends the run.\n\n" .. delivery.render_plan(plan, nil, { run_id = recorded_as, revision = revision }) ..
      "\n\nRecorded as plan revision " .. revision .. " of run " .. recorded_as .. ": " ..
      delivery.plan_show_command(recorded_as, revision) .. "\n\n" ..
      (snapshot ~= nil and ("Files changed so far: " .. #snapshot.files) or "No files changed yet."))
    if not approved then
      return rejected("plan_rejected", "plan", gate_key)
    end
    return nil
  end

  local ended = make_plan(nil)
  if ended ~= nil then
    return ended
  end

  -- 3. Rounds: build, the acceptance checks, review, decide.
  local rework = nil
  local rework_kind = nil
  while true do
    round = round + 1
    local steps_to_build = plan.steps
    if rework_kind == "build" then
      steps_to_build = { delivery.rework_step(plan, rework.findings) }
    end

    -- Build.
    local build, build_error, final = stage("build", "centurion-delivery-build@1", stage_input({
      plan = plan,
      branch = input.branch,
      check_programs = input.check_programs,
      plan_revision = revision,
      round = round,
      fix_rounds = input.fix_rounds,
      rework = rework_kind == "build" and rework or nil,
      block_on_major = input.block_on_major,
      review_model = input.review_model,
      review_effort = input.review_effort,
    }), { "agent.run", "process.exec", "workspace.changes" },
      delivery.stage_bounds("build", { steps = steps_to_build, fix_rounds = input.fix_rounds }), false)
    if final ~= nil then
      return final
    end
    rounds_done = round
    local incomplete = nil
    local steps = {}
    if build == nil then
      incomplete = "build: " .. tostring(build_error.code) .. ": " .. tostring(build_error.message)
    else
      for _, step in ipairs(build.steps) do
        steps[#steps + 1] = { id = step.id, passed = step.passed, commit = step.commit, failure = step.failure, checks = step.checks,
          findings = step.findings }
        history_steps[#history_steps + 1] = { id = "r" .. round .. "/" .. step.id, passed = step.passed, commit = step.commit }
      end
    end

    -- The person's acceptance checks, on the whole tree.
    local acceptance_bounds = delivery.stage_bounds("acceptance", { acceptance = #input.acceptance_checks })
    local acceptance_ok, acceptance_reason = fits("acceptance", acceptance_bounds)
    if not acceptance_ok then
      last.steps = steps
      pending.steps = steps
      return escalate(acceptance_reason)
    end
    reserve(acceptance_bounds)
    wf.phase("Acceptance")
    local acceptance = run_acceptance()
    last.acceptance = acceptance
    last.steps = steps
    local acceptance_brief = {}
    for index, check in ipairs(acceptance) do
      acceptance_brief[index] = { name = check.name, passed = check.passed }
    end
    pending.acceptance = acceptance_brief
    pending.steps = steps

    -- The review: skipped when the build did not complete or a step failed, since no review can undo that.
    local verdict = nil
    local files_changed = nil
    if build ~= nil and build.passed then
      local review, review_error, review_final = stage("review", "centurion-delivery-review@1", stage_input({
        plan_summary = plan_text,
        lenses = input.lenses,
        round = round,
        acceptance = json.array(acceptance_brief),
        review_model = input.review_model,
        review_effort = input.review_effort,
      }, false), { "agent.run", "workspace.changes" }, delivery.stage_bounds("review", { lenses = #input.lenses }), false)
      if review_final ~= nil then
        return review_final
      end
      if review == nil then
        incomplete = "review: " .. tostring(review_error.code) .. ": " .. tostring(review_error.message)
      else
        verdict = review.verdict
        files_changed = review.files_changed
      end
    elseif build ~= nil then
      -- No review stage ran, so its bound (which includes its record) was not reserved: the record of the verdict synthesized
      -- here is one attempt of its own, checked and reserved before it is written.
      local record_bounds = { calls = 0, attempts = delivery.RECORD_ATTEMPTS, children = 0 }
      local record_ok, record_reason = fits("review record", record_bounds)
      if not record_ok then
        return escalate(record_reason)
      end
      reserve(record_bounds)
      verdict = {
        actor = ACTOR,
        summary = "No review: a step failed after its fix passes.",
        findings = json.array({}),
        round = round,
      }
    end
    if verdict ~= nil then
      record_review(round, verdict, files_changed)
      last.review_summary = verdict.summary
    end

    -- Decide.
    local step_brief = {}
    for index, step in ipairs(steps) do
      step_brief[index] = { id = step.id, passed = step.passed }
    end
    local decide_bounds = delivery.stage_bounds("decide")
    local decide_ok, decide_reason = fits("decide", decide_bounds)
    if not decide_ok then
      return escalate(decide_reason)
    end
    reserve(decide_bounds)
    wf.phase("Decide")
    drain_notes()
    local status, decision = run_stage("decide", "centurion-delivery-decide@1", {
      acceptance = json.array(acceptance_brief),
      steps = json.array(step_brief),
      verdict = verdict,
      incomplete = incomplete,
      round = round,
      max_rounds = input.max_rounds,
      block_on_major = input.block_on_major,
    }, {})
    if status ~= "completed" then
      return escalate("the decide stage ended as " .. tostring(status) .. ": " .. tostring(decision.message))
    end
    last.blocking = decision.blocking or {}
    -- The log goes into the engine's record of the run: the action, never the reason (the store holds it).
    wf.log("round " .. round .. ": " .. tostring(decision.action))

    -- A rework: the findings that sent the round back, for the build or for the plan.
    local sent_back = nil
    if decision.action ~= "done" and decision.action ~= "escalate" then
      local failed = {}
      for _, step in ipairs(steps) do
        if not step.passed then
          failed[#failed + 1] = { id = step.id, passed = false, failure = step.failure, detail = step_detail(step) }
        end
      end
      sent_back = delivery.rework_findings({
        reason = decision.reason,
        blocking = decision.blocking,
        acceptance = acceptance,
        steps = failed,
      })
    end
    -- The record comes before the chain acts on the decision.
    record_decision({ action = decision.action, reason = decision.reason, blocking = last.blocking, rework = sent_back })

    if decision.action == "done" then
      return present("done", decision.reason)
    elseif decision.action == "escalate" then
      return escalate(decision.reason, true)
    end
    rework = sent_back
    if decision.action == "rework_build" then
      rework_kind = "build"
    else
      local replanned = make_plan(rework)
      if replanned ~= nil then
        return replanned
      end
      rework = nil
      rework_kind = nil
    end
  end
end

return workflow.complete(json.encode(chain()))
